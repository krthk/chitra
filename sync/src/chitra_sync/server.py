"""JSON-lines sidecar daemon (`chitra-sync serve`) for Chitra."""

from __future__ import annotations

import collections
import dataclasses
import datetime as dt
import gc
import heapq
import itertools
import json
import os
import shutil
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, TextIO

from pyicloud import PyiCloudService
from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.exceptions import (
    PyiCloud2FARequiredException,
    PyiCloudAPIResponseException,
    PyiCloudAuthRequiredException,
    PyiCloudConnectionException,
    PyiCloudException,
    PyiCloudFailedLoginException,
    PyiCloudPCSTimeoutException,
    PyiCloudTrustedDevicePromptException,
    PyiCloudTrustedDeviceVerificationException,
)
from pyicloud.services.photos.constants import DirectionEnum

from .db import AssetRow, SyncDatabase, ZoneState, compute_local_day, sharded_rel_path
from .probe import (
    _discover_libraries,
    _ensure_private_dir,
    clear_saved_apple_id,
    load_saved_apple_id,
    save_apple_id,
)
from .redact import redact_email, redact_text

# Immediately prefetch thumbnails for the newest items as the first crawl page arrives
# so the initial viewport fills right away while older years backfill in the background.
EAGER_THUMB_PREFETCH = 80
CRAWL_PAGE_SIZE = 100
DB_COMMIT_BATCH_SIZE = 200
LOOKUP_BATCH_ASSETS = 25
PINNED_HEAD_ASSET_LIMIT = 80
MAX_LIVE_ASSET_CACHE = 200
GC_COLLECT_EVERY_PAGES = 20
THUMB_DOWNLOAD_WORKERS = 6
VIEWER_DOWNLOAD_WORKERS = 2
DOWNLOAD_WORKERS = THUMB_DOWNLOAD_WORKERS + VIEWER_DOWNLOAD_WORKERS
STREAM_CHUNK_BYTES = 262144
SYNC_PROGRESS_MIN_INTERVAL_SEC = 0.8
ASSET_PROGRESS_MIN_INTERVAL_SEC = 0.25

# F0.8b scale limits (measured with sync/tests/scale_harness.py at 300k assets).
# Each crawl page after the first starts this many ranks before the last one stored,
# so a page that does not reach back to the stored frontier proves rows moved up
# (remote deletions) and the crawl rewinds instead of skipping assets.
CRAWL_OVERLAP = 1
# Asset ids remembered for de-duplicating overlapping crawl pages (not the whole library).
CRAWL_SEEN_WINDOW = 1000
# Gap rewinds allowed per crawl before alignment checks stop (guards against a
# remote ordering that isn't by capture date causing endless re-fetches).
CRAWL_MAX_REWINDS = 64
# changes/zone: changed assets resolved, converted and upserted per step, and
# tombstones per write transaction. Memory and lock hold stay flat for any delta size.
CHANGES_APPLY_CHUNK = 500
TOMBSTONE_APPLY_CHUNK = 2000  # read per step; written TOMBSTONE_TXN_ROWS per transaction
# catalog_batch: the first change goes out at once, later ones are summed and sent at
# most this often, and anything pending is flushed before sync_progress goes idle.
CATALOG_BATCH_MIN_INTERVAL_SEC = 1.0
# Download queue: assets resolved via records/lookup ahead of the download workers.
# Must stay below MAX_LIVE_ASSET_CACHE, or resolved assets are evicted before use.
RESOLVE_AHEAD = 100
# A failed lookup is remembered this long so queued items for it fail fast.
RESOLVE_MISS_TTL_SEC = 10.0
# How long a download worker waits for the resolver before looking up on its own.
RESOLVE_WAIT_SEC = 30.0
# Rebuild the download heap once this many cancelled/superseded entries pile up.
QUEUE_COMPACT_MIN_STALE = 1024

# Priority tiers (lower integer = higher priority in PriorityQueue).
PRIO_VIEWER_OR_EXPORT = 0
PRIO_VIEWPORT_THUMB = 1
PRIO_EAGER_NEWEST = 2
PRIO_BACKGROUND = 3

# Video container brands under ISO BMFF 'ftyp' box (excludes HEIC/HEIF: heic/mif1/heix/msf1).
VIDEO_FTYP_BRANDS = (b"mp42", b"isom", b"iso2", b"mp41", b"qt  ", b"M4V ")


class _VideoInImageTierError(RuntimeError):
    """Raised when a video container stream is returned for a thumb/display image tier."""


class _ExpiredAssetUrlError(RuntimeError):
    """Raised when an asset CDN URL returns 401/403/410 (signed URL expired, retry via lookup)."""


def _configure_session_pool(api: Any) -> None:
    """Enlarge requests.Session connection pools so resolver + download workers don't contend."""
    session = getattr(api, "session", None)
    adapters = getattr(session, "adapters", None)
    if not isinstance(adapters, dict):
        return
    try:
        from requests.adapters import HTTPAdapter
    except Exception:
        return
    for prefix in ("https://", "http://"):
        existing = adapters.get(prefix)
        if existing is None or type(existing) is HTTPAdapter:
            try:
                session.mount(prefix, HTTPAdapter(pool_connections=16, pool_maxsize=24))
            except Exception:
                pass


def _is_video_ftyp_header(hdr: bytes) -> bool:
    """Return True if the first 12 bytes identify an MP4/QuickTime video container."""
    return len(hdr) >= 12 and hdr[4:8] == b"ftyp" and hdr[8:12] in VIDEO_FTYP_BRANDS


def _make_zone_id_req(zone_id: Any, fallback_zone_name: str = "") -> CKZoneIDReq:
    if isinstance(zone_id, CKZoneIDReq):
        return zone_id
    if isinstance(zone_id, dict):
        return CKZoneIDReq(**zone_id)
    return CKZoneIDReq(zoneName=str(zone_id or fallback_zone_name))


def _field_val(record: Any, field_name: str, default: Any = None) -> Any:
    if isinstance(record, dict):
        fields = record.get("fields", record)
    else:
        fields = getattr(record, "fields", None)
    if fields is None:
        return default
    if hasattr(fields, "get_value"):
        val = fields.get_value(field_name)
        return default if val is None else val
    if isinstance(fields, dict):
        raw = fields.get(field_name)
        if isinstance(raw, dict) and "value" in raw:
            return raw["value"]
        return default if raw is None else raw
    return default


def _extract_master_ref_name(record: Any) -> str | None:
    ref = _field_val(record, "masterRef", None)
    if ref is None:
        return None
    name = getattr(ref, "recordName", None)
    if name:
        return str(name)
    if isinstance(ref, dict) and ref.get("recordName"):
        return str(ref["recordName"])
    return None


def _normalize_item_type(raw_type: Any) -> str:
    s = str(raw_type or "image").strip().lower()
    if s in ("movie", "video"):
        return "video"
    return "image"


def _extract_record_download_url(record: Any, field_name: str) -> str | None:
    token = _field_val(record, field_name, None)
    if token is None:
        return None
    if isinstance(token, dict):
        url = token.get("downloadURL")
        return str(url) if url else None
    url = getattr(token, "downloadURL", None)
    return str(url) if url else None


def _asset_to_row(asset: Any, zone_name: str, source_id: str = "icloud") -> AssetRow:
    asset_rec = getattr(asset, "asset_record", None) or {}
    master_rec = getattr(asset, "master_record", None) or {}

    created = getattr(asset, "created", None) or getattr(asset, "asset_date", None)
    if isinstance(created, dt.datetime):
        capture_ms = int(created.timestamp() * 1000)
    else:
        raw_ms = _field_val(asset_rec, "assetDate", 0) or 0
        capture_ms = int(raw_ms)

    added = getattr(asset, "added_date", None)
    if isinstance(added, dt.datetime):
        added_ms = int(added.timestamp() * 1000)
    else:
        added_ms = capture_ms or int(time.time() * 1000)

    tz_offset = int(_field_val(asset_rec, "timeZoneOffset", 0) or 0)
    local_day = compute_local_day(capture_ms, tz_offset)

    dims = getattr(asset, "dimensions", None) or (0, 0)
    width = int(dims[0] or 0) if len(dims) >= 2 else 0
    height = int(dims[1] or 0) if len(dims) >= 2 else 0

    item_type = _normalize_item_type(getattr(asset, "item_type", "image"))
    is_fav = bool(_field_val(asset_rec, "isFavorite", False))
    is_hidden = bool(_field_val(asset_rec, "isHidden", False))
    is_deleted = bool(_field_val(asset_rec, "isDeleted", False))
    has_adj = bool(_field_val(asset_rec, "adjustmentType", None) or _field_val(asset_rec, "resJPEGFullRes", None))

    versions = getattr(asset, "versions", {}) or {}

    def _checksum(keys: tuple[str, ...]) -> str:
        for k in keys:
            v = versions.get(k)
            if isinstance(v, dict):
                cs = v.get("checksum") or v.get("fileChecksum") or ""
                if cs:
                    return str(cs)
        return ""

    # For pyicloud movies, 'thumb'/'medium' are video streams; JPEG posters live under
    # 'thumb_image' and 'medium_image'.
    if item_type == "video":
        thumb_cs = _checksum(("thumb_image", "medium_image"))
        medium_cs = _checksum(("medium_image", "thumb_image"))
        edited_cs = medium_cs
    else:
        thumb_cs = _checksum(("thumb",))
        medium_cs = _checksum(("medium",))
        edited_cs = _checksum(("alternative", "medium", "original"))
    orig_cs = _checksum(("original",))

    asset_id = str(getattr(asset, "asset_id", None) or getattr(asset, "id", ""))
    master_id = str(getattr(asset, "master_id", None) or asset_id)

    is_live = bool(getattr(asset, "is_live_photo", False)) or (
        item_type == "image"
        and (
            _field_val(master_rec, "resOriginalVidComplRes", None) is not None
            or _field_val(master_rec, "resOriginalVidComplFileType", None) is not None
            or bool(_field_val(asset_rec, "vidComplDurValue", 0))
        )
    )

    return AssetRow(
        source_id=source_id,
        asset_id=asset_id,
        zone_name=zone_name,
        master_id=master_id,
        filename=str(getattr(asset, "filename", "") or ""),
        item_type=item_type,
        width=width,
        height=height,
        capture_epoch_ms=capture_ms,
        tz_offset_sec=tz_offset,
        local_day=local_day,
        added_epoch_ms=added_ms,
        is_favorite=is_fav,
        is_hidden=is_hidden,
        is_deleted=is_deleted,
        is_live_photo=is_live,
        has_adjustments=has_adj,
        thumb_checksum=thumb_cs,
        medium_checksum=medium_cs,
        edited_checksum=edited_cs,
        original_checksum=orig_cs,
        resources_meta={},
    )


def _cache_plan_for_info(asset_id: str, tier: str, info: dict[str, Any]) -> tuple[str, str, tuple[str, ...]]:
    filename = str(info.get("filename") or "")
    is_video = _normalize_item_type(info.get("item_type")) == "video"

    if tier == "thumb":
        cache_key = str(info.get("thumb_checksum") or f"icloud|{asset_id}")
        ext = "jpg"
        # Never fall back to "original" for thumbnails (avoids caching multi-MB originals as thumbs).
        candidate_versions = ("thumb_image", "medium_image") if is_video else ("thumb", "medium")
    elif tier == "display":
        cache_key = str(info.get("edited_checksum") or f"icloud|{asset_id}")
        ext = "jpg"
        candidate_versions = ("medium_image", "thumb_image") if is_video else ("alternative", "medium", "original", "thumb")
    elif tier == "video":
        cache_key = f"icloud|{asset_id}"
        if is_video:
            suffix = Path(filename).suffix.lstrip(".").lower()
            ext = suffix if suffix in ("mp4", "mov", "m4v", "mkv", "webm") else "mp4"
            candidate_versions = ("medium", "original", "thumb")
        else:
            ext = "mov"
            candidate_versions = ("original_video", "medium_video", "thumb_video")
    else:
        cache_key = str(info.get("original_checksum") or f"icloud|{asset_id}")
        ext = Path(filename).suffix.lstrip(".") or ("mov" if is_video else "heic")
        candidate_versions = ("original", "alternative", "medium")

    return cache_key, ext, candidate_versions


@dataclasses.dataclass(slots=True)
class _Fetch:
    """Live state of one (asset_id, tier) download; dropped when it finishes or is cancelled."""

    gen: int
    prio: int
    active: bool = False
    cancelled: bool = False
    requeue_prio: int | None = None


class _RecentIds:
    """A set that forgets the oldest ids beyond ``limit`` (bounded crawl de-duplication)."""

    def __init__(self, limit: int) -> None:
        self._limit = max(1, limit)
        self._order: collections.deque[str] = collections.deque()
        self._set: set[str] = set()

    def __contains__(self, item: str) -> bool:
        return item in self._set

    def __len__(self) -> int:
        return len(self._set)

    def add(self, item: str) -> None:
        if item in self._set:
            return
        self._set.add(item)
        self._order.append(item)
        while len(self._order) > self._limit:
            self._set.discard(self._order.popleft())


def _is_auth_error(exc: Exception) -> bool:
    if isinstance(exc, _ExpiredAssetUrlError):
        return False
    if isinstance(exc, PyiCloudAuthRequiredException):
        return True
    msg = str(exc).lower()
    return "401" in msg or "authentication" in msg or "unauthorized" in msg


class SyncServer:
    """Line-oriented JSON-RPC daemon bridging C++ SyncBridge to iCloud Photos."""

    def __init__(
        self,
        *,
        db_path: Path,
        cache_dir: Path,
        session_dir: Path,
        in_stream: TextIO = sys.stdin,
        out_stream: TextIO = sys.stdout,
        err_stream: TextIO = sys.stderr,
        service_factory: Callable[..., Any] | None = None,
        load_apple_id_fn: Callable[[], str | None] = load_saved_apple_id,
        save_apple_id_fn: Callable[[str], bool] = save_apple_id,
        clear_apple_id_fn: Callable[[], bool] = clear_saved_apple_id,
    ) -> None:
        self.db = SyncDatabase(db_path)
        self.cache_dir = cache_dir
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        self.session_dir = session_dir
        _ensure_private_dir(self.session_dir)

        self._in = in_stream
        self._out = out_stream
        self._err = err_stream
        self._factory = service_factory or PyiCloudService
        self._load_apple_id = load_apple_id_fn
        self._save_apple_id = save_apple_id_fn
        self._clear_apple_id = clear_apple_id_fn

        self._out_lock = threading.Lock()
        self._state_lock = threading.Lock()
        self._lib_lock = threading.Lock()
        self._stop_event = threading.Event()
        self._auth_ready = threading.Event()
        self._sync_thread: threading.Thread | None = None

        self._api: Any = None
        self._apple_id: str = ""
        self._libraries: dict[str, Any] = {}

        # Separate pinned newest-300 asset dict so background crawl never evicts
        # newest viewport items from the bounded LRU _live_assets cache.
        self._pinned_head_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()
        self._live_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()

        # Batch resolver coordination for fetch_assets: the resolver looks up assets at the
        # head of the download queue (and any a worker is waiting for) in batched RPCs.
        self._resolve_cond = threading.Condition()
        self._resolve_wakeup = False
        self._awaiting: set[str] = set()
        self._resolving_assets: set[str] = set()
        self._batch_resolved_miss: dict[str, float] = {}

        # Coalesced catalog_batch counts (see CATALOG_BATCH_MIN_INTERVAL_SEC).
        self._batch_lock = threading.Lock()
        self._batch_pending = [0, 0, 0]
        self._batch_last_emit_mono = 0.0

        # Throttled sync_progress tracking.
        self._progress_lock = threading.Lock()
        self._last_progress_emit_mono: float = 0.0
        self._last_progress_phase: str = ""
        self._last_progress_zone: str = ""

        # Startup maintenance & one-time migrations.
        self._run_startup_migrations()

        # Priority download heaps of (prio, order_key, seq, asset_id, tier, gen). Each
        # (asset_id, tier) has at most one live _Fetch; heap entries whose gen no longer
        # matches it (cancelled, or superseded by a higher-priority request) are stale and
        # skipped, and the heaps are compacted when they pile up. Viewer/export tiers use
        # a dedicated heap and worker pool so thumbnail bursts never starve viewer loads.
        # All guarded by _state_lock / _dl_cond.
        self._dl_heap: list[tuple[int, int, int, str, str, int]] = []
        self._viewer_heap: list[tuple[int, int, int, str, str, int]] = []
        self._dl_cond = threading.Condition(self._state_lock)
        self._dl_seq = itertools.count()
        self._dl_gen = itertools.count(1)
        self._fetch_state: dict[tuple[str, str], _Fetch] = {}
        self._dl_active: collections.Counter[str] = collections.Counter()  # asset ids being downloaded
        self._dl_stale = 0

        self._resolve_thread = threading.Thread(
            target=self._resolve_worker_loop, name="chitra-resolver", daemon=True
        )
        self._resolve_thread.start()

        thumb_workers = max(1, min(THUMB_DOWNLOAD_WORKERS, DOWNLOAD_WORKERS))
        self._workers: list[threading.Thread] = []
        for idx in range(thumb_workers):
            t = threading.Thread(
                target=self._download_worker_loop,
                kwargs={"viewer_only": False},
                name=f"chitra-dl-{idx}",
                daemon=True,
            )
            t.start()
            self._workers.append(t)
        for idx in range(VIEWER_DOWNLOAD_WORKERS):
            t = threading.Thread(
                target=self._download_worker_loop,
                kwargs={"viewer_only": True},
                name=f"chitra-viewer-dl-{idx}",
                daemon=True,
            )
            t.start()
            self._workers.append(t)

    def _run_startup_migrations(self) -> None:
        """Purge video containers from image cache tiers and sweep orphan temps.

        Schema and data migrations run in SyncDatabase via chitra_sync.schema.
        """
        mig = self.db.migration
        if mig.migrated:
            self._log(
                f"Catalog schema v{mig.from_version} -> v{mig.to_version} "
                f"(applied {list(mig.applied)}, skipped {list(mig.skipped)}, backup {mig.backup_path})"
            )
        try:
            entries = self.db.list_cache_entries_for_tiers(("thumb", "display"))
            bad_keys: list[tuple[str, str]] = []
            for cache_key, tier, rel_path in entries:
                abs_path = self.cache_dir / rel_path
                try:
                    with open(abs_path, "rb") as handle:
                        hdr = handle.read(12)
                except OSError:
                    continue
                if _is_video_ftyp_header(hdr):
                    try:
                        abs_path.unlink(missing_ok=True)
                    except OSError:
                        pass
                    bad_keys.append((cache_key, tier))
            if bad_keys:
                self.db.delete_cache_entries(bad_keys)
                self._log(f"Purged {len(bad_keys)} orphaned video files from thumb/display cache tiers")
        except Exception as exc:
            self._log(f"Cache tier MP4 purge error: {exc}")

        try:
            swept = 0
            for root, _dirs, files in os.walk(self.cache_dir):
                for name in files:
                    if name.startswith(".chitra_"):
                        try:
                            os.unlink(os.path.join(root, name))
                            swept += 1
                        except OSError:
                            pass
            if swept:
                self._log(f"Swept {swept} orphaned temporary cache files")
        except Exception as exc:
            self._log(f"Orphan temp sweep error: {exc}")

    def _emit(self, payload: dict[str, Any]) -> None:
        line = json.dumps(payload, separators=(",", ":"))
        with self._out_lock:
            self._out.write(line + "\n")
            self._out.flush()

    def _emit_sync_progress(
        self,
        zone: str,
        synced: int,
        total: int,
        phase: str,
        *,
        force: bool = False,
    ) -> None:
        now = time.monotonic()
        with self._progress_lock:
            phase_changed = phase != self._last_progress_phase or zone != self._last_progress_zone
            if not force and not phase_changed and (now - self._last_progress_emit_mono) < SYNC_PROGRESS_MIN_INTERVAL_SEC:
                return
            self._last_progress_emit_mono = now
            self._last_progress_phase = phase
            self._last_progress_zone = zone
        self._emit({
            "event": "sync_progress",
            "zone": zone,
            "synced": synced,
            "total": total,
            "phase": phase,
        })

    def _emit_session_expired(self) -> None:
        self._auth_ready.clear()
        self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})

    def _log(self, message: str) -> None:
        with self._out_lock:
            self._err.write(redact_text(message) + "\n")
            self._err.flush()

    def _cache_live_asset(self, asset_id: str, zone_name: str, asset: Any, *, pin: bool = False) -> None:
        with self._state_lock:
            self._batch_resolved_miss.pop(asset_id, None)
            if pin or asset_id in self._pinned_head_assets:
                self._pinned_head_assets[asset_id] = (zone_name, asset)
                self._pinned_head_assets.move_to_end(asset_id)
                while len(self._pinned_head_assets) > PINNED_HEAD_ASSET_LIMIT:
                    self._pinned_head_assets.popitem(last=False)
            self._live_assets[asset_id] = (zone_name, asset)
            self._live_assets.move_to_end(asset_id)
            while len(self._live_assets) > MAX_LIVE_ASSET_CACHE:
                self._live_assets.popitem(last=False)

    def _get_cached_live_asset(self, asset_id: str) -> tuple[str, Any] | None:
        with self._state_lock:
            pinned = self._pinned_head_assets.get(asset_id)
            if pinned is not None:
                return pinned
            found = self._live_assets.get(asset_id)
            if found is not None:
                self._live_assets.move_to_end(asset_id)
                return found
            return None

    def _wait_for_auth(self) -> bool:
        while not self._stop_event.is_set():
            if self._auth_ready.wait(timeout=0.1):
                return not self._stop_event.is_set()
        return False

    def run_forever(self) -> int:
        # Install a redacting thread exception hook so stray tracebacks never leak secrets.
        def _thread_excepthook(args: threading.ExceptHookArgs) -> None:
            self._log(f"Unhandled thread error in {args.thread}: {args.exc_type.__name__}: {args.exc_value}")

        prev_hook = threading.excepthook
        threading.excepthook = _thread_excepthook
        try:
            for raw_line in self._in:
                if self._stop_event.is_set():
                    break
                text = raw_line.strip()
                if not text:
                    continue
                try:
                    msg = json.loads(text)
                except json.JSONDecodeError as exc:
                    self._emit({"event": "error", "code": "protocol", "message": f"Invalid JSON: {exc}"})
                    continue
                if isinstance(msg, dict):
                    self.handle_command(msg)
        finally:
            threading.excepthook = prev_hook
            self.shutdown()
        return 0

    def shutdown(self) -> None:
        self._stop_event.set()
        with self._resolve_cond:
            self._resolve_cond.notify_all()
        with self._dl_cond:
            self._dl_cond.notify_all()
        if self._sync_thread and self._sync_thread.is_alive():
            self._sync_thread.join(timeout=2.0)
        if self._resolve_thread.is_alive():
            self._resolve_thread.join(timeout=1.0)
        for t in self._workers:
            t.join(timeout=0.5)
        self.db.close()

    def handle_command(self, msg: dict[str, Any]) -> None:
        cmd = str(msg.get("cmd", ""))
        req_id = msg.get("id")

        if cmd == "hello":
            self._emit({"event": "hello", "id": req_id, "protocol": 1, "ok": True})
            return
        if cmd == "shutdown":
            self._stop_event.set()
            self._emit({"event": "shutdown", "id": req_id, "ok": True})
            return
        if cmd == "sign_out":
            self._do_sign_out()
            return
        if cmd == "auth_resume":
            apple_id = str(msg.get("apple_id") or "").strip().lower()
            threading.Thread(target=self._do_auth_resume, args=(apple_id,), daemon=True).start()
            return
        if cmd == "auth_login":
            apple_id = str(msg.get("apple_id") or "").strip().lower()
            password = str(msg.get("password") or "")
            threading.Thread(target=self._do_auth_login, args=(apple_id, password), daemon=True).start()
            return
        if cmd == "auth_2fa":
            code = str(msg.get("code") or "").strip()
            threading.Thread(target=self._do_auth_2fa, args=(code,), daemon=True).start()
            return
        if cmd == "sync_start":
            mode = str(msg.get("mode") or "incremental")
            self._start_sync(mode=mode)
            return
        if cmd == "fetch_assets":
            tier = str(msg.get("tier") or "thumb")
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            priority = str(msg.get("priority") or "normal")
            if tier in ("display", "original", "video"):
                prio = PRIO_VIEWER_OR_EXPORT
            elif priority == "high":
                prio = PRIO_VIEWPORT_THUMB
            else:
                prio = PRIO_BACKGROUND
            self._queue_fetches(tier=tier, asset_ids=asset_ids, priority=prio)
            return
        if cmd == "cancel_fetches":
            tier = str(msg.get("tier") or "thumb")
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            self._cancel_fetches(tier=tier, asset_ids=asset_ids)
            return

        self._emit({"event": "error", "id": req_id, "code": "unknown_cmd", "message": f"Unknown command: {cmd}"})

    def _do_sign_out(self) -> None:
        self._auth_ready.clear()
        with self._state_lock:
            self._api = None
            self._apple_id = ""
            self._libraries.clear()
            self._live_assets.clear()
            self._pinned_head_assets.clear()
            self._batch_resolved_miss.clear()
        with self._resolve_cond:
            self._awaiting.clear()
            self._resolving_assets.clear()
            self._resolve_cond.notify_all()

        # Remove session cookies inside session_dir.
        try:
            if self.session_dir.exists():
                for child in self.session_dir.iterdir():
                    try:
                        if child.is_dir():
                            shutil.rmtree(child)
                        else:
                            child.unlink(missing_ok=True)
                    except OSError:
                        pass
        except OSError as exc:
            self._log(f"Error cleaning session_dir on sign_out: {exc}")

        try:
            self._clear_apple_id()
        except Exception as exc:
            self._log(f"Could not clear saved Apple ID from keyring: {exc}")

        self._emit({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})

    def _do_auth_resume(self, apple_id: str) -> None:
        try:
            resolved = apple_id or (self._load_apple_id() or "")
            if not resolved:
                self._auth_ready.clear()
                self._emit({"event": "auth_state", "state": "needs_login", "hint": ""})
                return

            self._apple_id = resolved
            candidate = self._factory(
                resolved,
                password=None,
                cookie_directory=str(self.session_dir),
                authenticate=False,
            )
            sess_data = getattr(getattr(candidate, "session", None), "data", {}) or {}
            reuse_fn = getattr(candidate, "_try_reuse_cached_session", None)
            if sess_data.get("session_token") and callable(reuse_fn) and reuse_fn(False, False):
                update_fn = getattr(candidate, "_update_state", None)
                if callable(update_fn):
                    update_fn()
                _configure_session_pool(candidate)
                with self._state_lock:
                    self._api = candidate
                    self._libraries.clear()
                self._auth_ready.set()
                self.db.ensure_icloud_source(redact_email(resolved))
                self._log(f"Resumed cached iCloud session for {resolved}")
                self._emit({"event": "auth_state", "state": "authenticated", "apple_id": resolved, "hint": ""})
                return
        except PyiCloudPCSTimeoutException as exc:
            self._auth_ready.clear()
            self._emit({
                "event": "auth_state",
                "state": "adp_blocked",
                "apple_id": self._apple_id,
                "hint": redact_text(f"Advanced Data Protection web access timed out: {exc}"),
            })
            return
        except PyiCloudConnectionException as exc:
            self._auth_ready.clear()
            self._log(f"Offline during auth_resume: {exc}")
            self._emit({"event": "auth_state", "state": "offline", "apple_id": self._apple_id, "hint": ""})
            return
        except Exception as exc:
            self._log(f"Cached session check failed: {exc}")

        self._emit_session_expired()

    def _do_auth_login(self, apple_id: str, password: str) -> None:
        if not apple_id or not password:
            self._auth_ready.clear()
            self._emit({"event": "auth_state", "state": "needs_login", "hint": "Apple ID and password required."})
            return
        self._apple_id = apple_id
        self._auth_ready.clear()
        try:
            api = self._factory(
                apple_id,
                password=password,
                cookie_directory=str(self.session_dir),
            )
        except PyiCloudPCSTimeoutException:
            self._emit({
                "event": "auth_state",
                "state": "adp_blocked",
                "apple_id": apple_id,
                "hint": "Enable 'Access iCloud Data on the Web' on a trusted Apple device and retry.",
            })
            return
        except PyiCloudFailedLoginException as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"Sign-in failed: {exc}")})
            self._emit({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except Exception as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"iCloud sign-in error: {exc}")})
            self._emit({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return

        _configure_session_pool(api)
        with self._state_lock:
            self._api = api
            self._libraries.clear()
        try:
            self._save_apple_id(apple_id)
        except Exception as exc:
            self._log(f"Could not save Apple ID in keyring: {exc}")

        if getattr(api, "requires_2fa", False):
            self._emit({
                "event": "auth_state",
                "state": "needs_2fa",
                "apple_id": apple_id,
                "hint": "Enter the 6-digit code sent to your trusted Apple device.",
            })
            return

        self._auth_ready.set()
        self.db.ensure_icloud_source(redact_email(apple_id))
        self._emit({"event": "auth_state", "state": "authenticated", "apple_id": apple_id, "hint": ""})

    def _do_auth_2fa(self, code: str) -> None:
        with self._state_lock:
            api = self._api
        if api is None:
            self._auth_ready.clear()
            self._emit({"event": "auth_state", "state": "needs_login", "hint": "Sign in first."})
            return
        try:
            ok = bool(api.validate_2fa_code(code))
            if not ok:
                self._emit({"event": "error", "code": "auth", "message": "Invalid 2FA verification code."})
                self._emit({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
                return
            if not getattr(api, "is_trusted_session", False):
                api.trust_session()
        except (
            PyiCloudTrustedDeviceVerificationException,
            PyiCloudTrustedDevicePromptException,
            PyiCloud2FARequiredException,
            PyiCloudAPIResponseException,
            PyiCloudFailedLoginException,
            PyiCloudException,
        ) as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"2FA failed: {exc}")})
            self._emit({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return
        except Exception as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"2FA error: {exc}")})
            self._emit({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return

        self._auth_ready.set()
        self.db.ensure_icloud_source(redact_email(self._apple_id))
        self._emit({"event": "auth_state", "state": "authenticated", "apple_id": self._apple_id, "hint": ""})

    def _start_sync(self, *, mode: str) -> None:
        with self._state_lock:
            if self._api is None:
                return
            if self._sync_thread and self._sync_thread.is_alive():
                return
            self._sync_thread = threading.Thread(target=self._run_sync, args=(mode,), daemon=True)
            self._sync_thread.start()

    def _ensure_libraries(self, *, force_refresh: bool = False) -> dict[str, Any]:
        with self._lib_lock:
            if not force_refresh:
                with self._state_lock:
                    if self._libraries:
                        return dict(self._libraries)
            with self._state_lock:
                api = self._api
            if api is None:
                return {}
            photos = api.photos
            libs = _discover_libraries(photos)
            cloudkit_libs = {
                k: v
                for k, v in libs.items()
                if type(v).__name__ != "PhotoStreamLibrary" and hasattr(v, "all")
            }
            with self._state_lock:
                self._libraries = cloudkit_libs
            return dict(cloudkit_libs)

    def _find_library_for_zone(self, zone_name: str) -> Any | None:
        libs = self._ensure_libraries()
        for lib in libs.values():
            zid = getattr(lib, "zone_id", None)
            zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
            if zname == zone_name:
                return lib
        return None

    def _batch_lookup_assets(
        self,
        lib: Any,
        zone_name: str,
        items: list[tuple[str, str | None]],
        *,
        pin: bool = False,
        cache: bool = True,
    ) -> dict[str, Any]:
        """O(1) batched CloudKit records/lookup replacing slow lib.all._get_photo() scans.

        For each ``(asset_id, master_id)`` pair:
        - When ``master_id`` is known, look up ``[asset_id, master_id]`` together in chunks of
          25 assets (50 recordNames per RPC).
        - When ``master_id`` is unknown, batch-lookup ``[asset_id]`` first, extract
          ``fields.get_value("masterRef").recordName``, then batch-lookup the ``CPLMaster``
          records in chunks of 25 assets.
        """
        if not items:
            return {}

        all_album = lib.all
        client = getattr(all_album, "_client", None)
        process_fn = getattr(all_album, "_process_photo_list_response", None)
        if client is None or not hasattr(client, "lookup") or not callable(process_fn):
            return {}

        zone_id_req = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)

        known_pairs: list[tuple[str, str]] = []
        unknown_ids: list[str] = []
        seen_ids: set[str] = set()
        for aid, mid in items:
            if not aid or aid in seen_ids:
                continue
            seen_ids.add(aid)
            if mid:
                known_pairs.append((aid, mid))
            else:
                unknown_ids.append(aid)

        found: dict[str, Any] = {}

        def _store_processed(records: list[Any]) -> None:
            for asset in process_fn(records):
                aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", ""))
                if not aid:
                    continue
                if cache or pin:
                    self._cache_live_asset(aid, zone_name, asset, pin=pin)
                found[aid] = asset

        # 1. Known (asset_id, master_id) pairs: 1 RPC per 25 assets (up to 50 recordNames).
        for start in range(0, len(known_pairs), LOOKUP_BATCH_ASSETS):
            if self._stop_event.is_set():
                break
            chunk = known_pairs[start : start + LOOKUP_BATCH_ASSETS]
            rec_names: list[str] = []
            seen_rec: set[str] = set()
            for aid, mid in chunk:
                for rn in (aid, mid):
                    if rn and rn not in seen_rec:
                        seen_rec.add(rn)
                        rec_names.append(rn)
            try:
                resp = client.lookup(record_names=rec_names, zone_id=zone_id_req)
                records = list(getattr(resp, "records", None) or [])
                _store_processed(records)

                # If an asset's masterRef differed from the cached master_id, fetch missing masters.
                extra_masters: list[str] = []
                for rec in records:
                    rtype = getattr(rec, "recordType", None) or (rec.get("recordType") if isinstance(rec, dict) else "")
                    rname = getattr(rec, "recordName", None) or (rec.get("recordName") if isinstance(rec, dict) else "")
                    if rtype == "CPLAsset" and rname and rname not in found:
                        mname = _extract_master_ref_name(rec)
                        if mname and mname not in seen_rec:
                            seen_rec.add(mname)
                            extra_masters.append(mname)
                if extra_masters:
                    resp_extra = client.lookup(record_names=extra_masters, zone_id=zone_id_req)
                    _store_processed(records + list(getattr(resp_extra, "records", None) or []))
            except Exception as exc:
                if _is_auth_error(exc):
                    raise
                self._log(f"Batched records/lookup failed in {zone_name}: {exc}")

        # 2. Unknown master_id (e.g. incremental changes/zone): lookup assets, read masterRef, lookup masters.
        for start in range(0, len(unknown_ids), LOOKUP_BATCH_ASSETS):
            if self._stop_event.is_set():
                break
            chunk_ids = unknown_ids[start : start + LOOKUP_BATCH_ASSETS]
            try:
                resp_assets = client.lookup(record_names=chunk_ids, zone_id=zone_id_req)
                asset_records = list(getattr(resp_assets, "records", None) or [])
                master_names: list[str] = []
                seen_m: set[str] = set()
                for rec in asset_records:
                    mname = _extract_master_ref_name(rec)
                    if mname and mname not in seen_m:
                        seen_m.add(mname)
                        master_names.append(mname)
                if not master_names:
                    continue
                resp_masters = client.lookup(record_names=master_names, zone_id=zone_id_req)
                master_records = list(getattr(resp_masters, "records", None) or [])
                _store_processed(asset_records + master_records)
            except Exception as exc:
                if _is_auth_error(exc):
                    raise
                self._log(f"Two-step records/lookup failed in {zone_name}: {exc}")

        return found

    def _run_sync(self, mode: str) -> None:
        try:
            try:
                libs = self._ensure_libraries(force_refresh=True)
            except PyiCloudPCSTimeoutException:
                self._auth_ready.clear()
                self._emit({
                    "event": "auth_state",
                    "state": "adp_blocked",
                    "apple_id": self._apple_id,
                    "hint": "Advanced Data Protection blocked Photos web access.",
                })
                return
            except PyiCloudAuthRequiredException:
                self._emit_session_expired()
                return
            except Exception as exc:
                if _is_auth_error(exc):
                    self._emit_session_expired()
                else:
                    self._emit({"event": "error", "code": "network", "message": redact_text(f"Sync discovery failed: {exc}")})
                return

            for lib_key, lib in libs.items():
                if self._stop_event.is_set():
                    return
                zone_id = getattr(lib, "zone_id", None)
                zone_name = str(zone_id["zoneName"]) if isinstance(zone_id, dict) and "zoneName" in zone_id else str(lib_key)
                state = self.db.get_zone_state(zone_name)

                if mode != "full" and state and state.initial_crawl_done and state.sync_token:
                    if self._sync_zone_incremental(zone_name, lib, state.sync_token, state.total_remote_count):
                        continue
                    self._log(f"Sync token stale for {zone_name}; falling back to newest-first crawl")

                self._crawl_zone_newest_first(zone_name, lib, mode=mode, existing_state=state)
        finally:
            # The UI reloads on the idle transition; never leave coalesced changes behind it.
            self._flush_catalog_batch()
            self.db.checkpoint()
            self._emit_sync_progress("", 0, 0, "idle", force=True)

    # ------------------------------------------------------------------
    # catalog_batch coalescing
    # ------------------------------------------------------------------
    def _note_catalog_change(self, inserted: int, updated: int = 0, deleted: int = 0) -> None:
        """Record committed catalog changes and emit a coalesced ``catalog_batch``.

        The first change after a quiet period is emitted at once (the UI shows the
        first crawl page immediately); further changes are summed and emitted at most
        every CATALOG_BATCH_MIN_INTERVAL_SEC. Counts in an event are totals since the
        previous event, so consumers that sum them see the same totals as before.
        Called after every crawl page and delta step, with zeros when nothing changed,
        so held-back changes go out within about a second even if no more arrive.
        """
        with self._batch_lock:
            self._batch_pending[0] += max(0, inserted)
            self._batch_pending[1] += max(0, updated)
            self._batch_pending[2] += max(0, deleted)
            if time.monotonic() - self._batch_last_emit_mono < CATALOG_BATCH_MIN_INTERVAL_SEC:
                return
        self._flush_catalog_batch()

    def _flush_catalog_batch(self) -> None:
        with self._batch_lock:
            ins, upd, dels = self._batch_pending
            if ins <= 0 and upd <= 0 and dels <= 0:
                return
            self._batch_pending = [0, 0, 0]
            self._batch_last_emit_mono = time.monotonic()
        self._emit({"event": "catalog_batch", "inserted": ins, "updated": upd, "deleted": dels})

    # ------------------------------------------------------------------
    # changes/zone
    # ------------------------------------------------------------------
    def _sync_zone_incremental(self, zone_name: str, lib: Any, sync_token: str, known_total: int) -> bool:
        """Apply one changes/zone delta in bounded steps.

        Changes are applied as they stream in, CHANGES_APPLY_CHUNK changed assets
        (looked up, converted, upserted, released) and TOMBSTONE_APPLY_CHUNK
        tombstones at a time, so memory and write-lock hold times don't grow with
        the delta. Whenever every change up to the end of a changes/zone page has
        been applied, that page's sync token is saved, so a delta interrupted after
        hours resumes there instead of starting over.
        """
        self._emit_sync_progress(zone_name, 0, known_total, "changes", force=True)
        iter_changes = getattr(lib, "iter_changes", None)
        if not callable(iter_changes):
            return False

        changed: dict[str, None] = {}  # insertion-ordered set of changed asset ids
        dead_assets: list[str] = []
        dead_masters: list[str] = []
        stats = {"upserted": 0, "deleted": 0, "applied": 0}
        eager: list[tuple[int, str]] = []
        safe_token: str | None = None  # every change up to this token has been read
        records_read = 0

        def _flush() -> None:
            if changed:
                ids = list(changed)
                changed.clear()
                known = self.db.lookup_assets_zone_batch(ids)
                items = [(rid, (known.get(rid) or {}).get("master_id") or None) for rid in ids]
                resolved = self._batch_lookup_assets(lib, zone_name, items, cache=False)
                rows: list[AssetRow] = []
                for rid in ids:
                    asset = resolved.pop(rid, None)
                    if asset is None:
                        continue
                    try:
                        rows.append(_asset_to_row(asset, zone_name))
                    except Exception as exc:
                        self._log(f"Skipping malformed changed record {rid}: {exc}")
                resolved.clear()
                for start in range(0, len(rows), DB_COMMIT_BATCH_SIZE):
                    u, d = self.db.upsert_asset_batch(rows[start : start + DB_COMMIT_BATCH_SIZE])
                    self.db.pace_bulk_write()
                    stats["upserted"] += u
                    stats["deleted"] += d
                    self._note_catalog_change(u, 0, d)
                for row in rows:
                    if not row.is_deleted and not row.is_hidden:
                        eager.append((row.capture_epoch_ms, row.asset_id))
                if len(eager) > EAGER_THUMB_PREFETCH:
                    eager.sort(reverse=True)
                    del eager[EAGER_THUMB_PREFETCH:]
                stats["applied"] += len(ids)
            if dead_assets or dead_masters:
                # After the upserts: a record changed and then deleted in one delta ends deleted.
                n = self.db.apply_tombstones(dead_assets, dead_masters)
                stats["applied"] += len(dead_assets) + len(dead_masters)
                dead_assets.clear()
                dead_masters.clear()
                stats["deleted"] += n
                self._note_catalog_change(0, 0, n)
            self._emit_sync_progress(zone_name, stats["applied"], known_total, "changes")

        def _checkpoint(token: str | None) -> None:
            if token and token != sync_token:
                self.db.save_sync_token(zone_name, token)

        try:
            # pyicloud 2026.11.2: iter_changes(*, since=...) is keyword-only and yields
            # PhotoChangeEvent; it sets lib.current_sync_token to a page's token just
            # before yielding that page's records.
            # Before the first record the attribute may hold a token from an unrelated
            # query, so only a token seen during this iteration can become safe.
            page_token: str | None = None
            for change in iter_changes(since=sync_token):
                if self._stop_event.is_set():
                    return True
                tok = getattr(lib, "current_sync_token", None)
                if tok != page_token:
                    # A new page started: every record of page_token's page has been read.
                    if page_token is not None:
                        safe_token = page_token
                    page_token = tok
                records_read += 1
                rec_name = str(getattr(change, "record_name", "") or "")
                rec_type = str(getattr(change, "record_type", "") or "")
                if not rec_name:
                    continue
                if bool(getattr(change, "deleted", False)):
                    if rec_type == "CPLMaster":
                        dead_masters.append(rec_name)
                    else:
                        dead_assets.append(rec_name)
                elif rec_type in ("CPLAsset", ""):
                    changed[rec_name] = None
                if len(changed) >= CHANGES_APPLY_CHUNK or len(dead_assets) + len(dead_masters) >= TOMBSTONE_APPLY_CHUNK:
                    # Flushes always run before the current record joins a new page,
                    # but the records collected so far may span the page boundary, so
                    # only safe_token (the previous page) can be checkpointed.
                    _flush()
                    _checkpoint(safe_token)
            _flush()
        except Exception as exc:
            auth = _is_auth_error(exc)
            if not auth:
                self._log(f"Incremental sync failed for {zone_name} after {records_read} change(s): {exc}")
            if records_read:
                # The token was good. Keep what was read, checkpoint the last page read in
                # full, and let the next sync continue from there.
                try:
                    _flush()
                    _checkpoint(safe_token)
                except Exception as flush_exc:
                    if _is_auth_error(flush_exc):
                        auth = True
                    else:
                        self._log(f"Could not apply partial delta for {zone_name}: {flush_exc}")
            self._flush_catalog_batch()
            if auth:
                self._emit_session_expired()
                return True
            # Failing before the first record may mean a stale token: fall back to the
            # newest-first crawl as before (see F2.14 for reconciling deletions then).
            return records_read > 0

        latest_token = getattr(lib, "current_sync_token", None) or sync_token
        self.db.upsert_zone_state(
            zone_name,
            sync_token=str(latest_token),
            total_remote_count=self.db.count_zone_assets(zone_name),
            initial_crawl_done=True,
        )
        self._flush_catalog_batch()

        if eager:
            eager.sort(reverse=True)
            self._queue_fetches(
                tier="thumb",
                asset_ids=[aid for _, aid in eager],
                priority=PRIO_EAGER_NEWEST,
                order_ms={aid: ms for ms, aid in eager},
            )
        return True

    # ------------------------------------------------------------------
    # Initial newest-first crawl
    # ------------------------------------------------------------------
    def _crawl_zone_newest_first(
        self,
        zone_name: str,
        lib: Any,
        *,
        mode: str = "incremental",
        existing_state: ZoneState | None = None,
    ) -> None:
        """Crawl a zone newest first in CRAWL_PAGE_SIZE pages, resumable at any point.

        Rows and ``crawl_offset`` commit together, so a crash loses at most the
        uncommitted pages, which the next run fetches again. Offsets are only an
        estimate of where to continue: remote deletions move later assets to lower
        ranks. Every page after the first therefore starts CRAWL_OVERLAP ranks early
        and must reach back to the crawl frontier (the capture time of the oldest
        asset stored); a page that starts below it proves assets moved up, and the
        crawl rewinds (doubling) until it overlaps again. Additions only cause
        harmless re-fetches. The crawl ends on an empty page or a short final page,
        never on the stale count from when it started.
        """
        # Preserve the initial pre-crawl sync_token while initial_crawl_done == 0
        # (only capture a fresh token when missing or mode == "full").
        existing_zone_count = self.db.count_zone_assets(zone_name)
        not_done = existing_state is None or not existing_state.initial_crawl_done
        stored_offset = existing_state.crawl_offset if existing_state is not None else 0

        is_resuming = False
        resume_base_offset = 0
        frontier: int | None = None
        if mode != "full" and not_done and (stored_offset > 0 or existing_zone_count > CRAWL_PAGE_SIZE):
            is_resuming = True
            resume_base_offset = max(stored_offset, existing_zone_count)
            frontier = self.db.zone_crawl_frontier_ms(zone_name)

        preserve_token = (
            mode != "full"
            and existing_state is not None
            and not existing_state.initial_crawl_done
            and bool(existing_state.sync_token)
        )
        if preserve_token and existing_state is not None:
            initial_token = existing_state.sync_token
        else:
            initial_token = getattr(lib, "current_sync_token", None)

        all_album = lib.all
        try:
            total = len(all_album)
        except Exception:
            total = 0

        self.db.upsert_zone_state(
            zone_name,
            sync_token=str(initial_token) if initial_token else None,
            total_remote_count=total,
            initial_crawl_done=False,
            crawl_offset=resume_base_offset if is_resuming else 0,
            preserve_sync_token=preserve_token,
        )

        get_at = getattr(all_album, "_get_photos_at", None)
        seen = _RecentIds(CRAWL_SEEN_WINDOW)
        eager_queued = 0
        pinned_count = 0
        pages_fetched = 0
        rewinds = 0
        pending_rows: list[AssetRow] = []
        pending_eager: list[tuple[str, int]] = []
        pending_commit_offset: int | None = None

        def _flush_pending(commit_offset: int | None) -> None:
            if not pending_rows and commit_offset is None:
                return
            upserted, dels = self.db.upsert_asset_batch(
                pending_rows,
                zone_name=zone_name,
                crawl_offset=commit_offset,
            )
            pending_rows.clear()
            self._note_catalog_change(upserted, 0, dels)
            if pending_eager:
                self._queue_fetches(
                    tier="thumb",
                    asset_ids=[aid for aid, _ in pending_eager],
                    priority=PRIO_EAGER_NEWEST,
                    order_ms=dict(pending_eager),
                )
                pending_eager.clear()

        def _fetch_page(page_offset: int) -> list[tuple[AssetRow, Any]] | None:
            try:
                if callable(get_at):
                    # Rank 0 is newest in CloudKit's CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted.
                    raw = list(get_at(page_offset, DirectionEnum.ASCENDING, CRAWL_PAGE_SIZE))
                elif page_offset > 0:
                    raw = []
                else:
                    raw = list(all_album.photos)
            except Exception as exc:
                if _is_auth_error(exc):
                    self._emit_session_expired()
                else:
                    code = "rate_limited" if isinstance(exc, PyiCloudAPIResponseException) else "network"
                    self._emit({"event": "error", "code": code, "message": redact_text(f"Crawl error: {exc}")})
                return None
            page: list[tuple[AssetRow, Any]] = []
            for asset in raw:
                try:
                    page.append((_asset_to_row(asset, zone_name), asset))
                except Exception as exc:
                    self._log(f"Skipping malformed asset in {zone_name}: {exc}")
            return page

        def _fetch_aligned(want: int) -> tuple[list[tuple[AssetRow, Any]] | None, int]:
            """Fetch the page continuing the crawl at rank ``want``, rewinding over gaps."""
            nonlocal rewinds
            start = max(0, want - CRAWL_OVERLAP) if frontier is not None else want
            back = CRAWL_PAGE_SIZE
            while True:
                page = _fetch_page(start)
                if page is None or start == 0 or frontier is None or rewinds >= CRAWL_MAX_REWINDS:
                    return page, start
                first_ms = page[0][0].capture_epoch_ms if page else -1
                if page and (first_ms <= 0 or first_ms >= frontier):
                    return page, start
                # The page starts below the frontier (or past the end): rows moved up.
                rewinds += 1
                self._log(f"Crawl gap in {zone_name} at rank {start}; rewinding {back}")
                start = max(0, start - back)
                back *= 2

        def _ingest_page(page: list[tuple[AssetRow, Any]], *, pin_head: bool) -> None:
            nonlocal eager_queued, pinned_count, frontier
            for row, asset in page:
                if row.capture_epoch_ms > 0 and (frontier is None or row.capture_epoch_ms < frontier):
                    frontier = row.capture_epoch_ms
                if not row.asset_id or row.asset_id in seen:
                    continue
                seen.add(row.asset_id)
                should_pin = pin_head and pinned_count < PINNED_HEAD_ASSET_LIMIT
                is_eager = eager_queued < EAGER_THUMB_PREFETCH
                # Only assets about to be downloaded are kept in memory; caching every
                # crawled asset would just churn the LRU (and evict resolved downloads).
                if should_pin or is_eager:
                    self._cache_live_asset(row.asset_id, zone_name, asset, pin=should_pin)
                if should_pin:
                    pinned_count += 1
                pending_rows.append(row)
                if is_eager:
                    pending_eager.append((row.asset_id, row.capture_epoch_ms))
                    eager_queued += 1

        offset = 0
        skip_backfill = False

        # On resume (or upgraded DB bootstrap): fetch page 0 first (newest items) so fresh
        # phone photos appear immediately, then continue just before the stored position.
        if is_resuming:
            self._emit_sync_progress(
                zone_name,
                max(resume_base_offset, existing_zone_count),
                total,
                "crawl",
                force=True,
            )
            page0 = _fetch_page(0)
            if page0 is None:
                return
            pages_fetched += 1
            if page0:
                _ingest_page(page0, pin_head=True)
                _flush_pending(commit_offset=None)
            if not page0 or not callable(get_at) or len(page0) < max(1, CRAWL_PAGE_SIZE // 2):
                offset = len(page0)
                skip_backfill = True
            else:
                # Page 0 already fetched [0, len(page0)); never re-fetch page 0 twice.
                offset = max(len(page0), resume_base_offset)

        while not skip_backfill and not self._stop_event.is_set():
            synced = max(offset, existing_zone_count)
            self._emit_sync_progress(zone_name, min(synced, total) if total > 0 else synced, total, "crawl")

            page, start = _fetch_aligned(offset)
            if page is None:
                if pending_rows or pending_commit_offset is not None:
                    _flush_pending(commit_offset=pending_commit_offset)
                return

            if not page:
                break

            pages_fetched += 1
            is_first_page = start == 0
            _ingest_page(page, pin_head=start < PINNED_HEAD_ASSET_LIMIT)
            page_len = len(page)
            page = []
            wanted = offset
            offset = start + page_len
            if page_len < CRAWL_PAGE_SIZE and offset <= wanted:
                # A short page that didn't get past the overlap: nothing exists past the
                # frontier. (A full page that ends before `wanted` follows a rewind.)
                offset = max(offset, wanted)
                break
            pending_commit_offset = offset

            if is_first_page or len(pending_rows) >= DB_COMMIT_BATCH_SIZE:
                _flush_pending(commit_offset=pending_commit_offset)
                pending_commit_offset = None

            if pages_fetched % GC_COLLECT_EVERY_PAGES == 0:
                gc.collect()
            self._note_catalog_change(0)  # send held-back changes once they are due

            if not callable(get_at):
                break
            # A short page is the end unless the album still reports more assets; then
            # one more (empty or not) page decides.
            if page_len < max(1, CRAWL_PAGE_SIZE // 2) and (total <= 0 or offset >= total):
                break

        if pending_rows or pending_commit_offset is not None:
            _flush_pending(commit_offset=pending_commit_offset)
        self._flush_catalog_batch()

        if not self._stop_event.is_set():
            # Save initial_token (captured pre-crawl) so anything arriving during crawl is replayed.
            saved_token = initial_token or getattr(lib, "current_sync_token", None)
            final_synced = max(offset, existing_zone_count)
            self._emit_sync_progress(
                zone_name,
                min(final_synced, total) if total > 0 else final_synced,
                total,
                "crawl",
                force=True,
            )
            self.db.upsert_zone_state(
                zone_name,
                sync_token=str(saved_token) if saved_token else None,
                total_remote_count=max(total, final_synced),
                initial_crawl_done=True,
                crawl_offset=max(offset, total),
                preserve_sync_token=preserve_token,
            )
            if rewinds:
                self._log(f"Crawl of {zone_name} rewound {rewinds} time(s) over remote deletions")

    # ------------------------------------------------------------------
    # Download queue
    # ------------------------------------------------------------------
    def _heap_for_tier(self, tier: str) -> list[tuple[int, int, int, str, str, int]]:
        return self._dl_heap if tier == "thumb" else self._viewer_heap

    def _queue_fetches(
        self,
        *,
        tier: str,
        asset_ids: list[str],
        priority: int,
        order_ms: dict[str, int] | None = None,
    ) -> None:
        """Queue downloads; a re-request at a higher priority moves the item up at once.

        Viewer/export and on-screen requests are served first-come first-served;
        eager and background thumbnails newest capture first.
        """
        ids = list(dict.fromkeys(a for a in asset_ids if a))
        if not ids:
            return
        if priority >= PRIO_EAGER_NEWEST and order_ms is None:
            infos = self.db.lookup_assets_zone_batch(ids)
            order_ms = {aid: int((infos.get(aid) or {}).get("capture_epoch_ms") or 0) for aid in ids}
        target_heap = self._heap_for_tier(tier)
        with self._dl_cond:
            for aid in ids:
                key = (aid, tier)
                order = -int((order_ms or {}).get(aid, 0)) if priority >= PRIO_EAGER_NEWEST else 0
                st = self._fetch_state.get(key)
                if st is None:
                    st = _Fetch(gen=next(self._dl_gen), prio=priority)
                    self._fetch_state[key] = st
                    heapq.heappush(target_heap, (priority, order, next(self._dl_seq), aid, tier, st.gen))
                elif st.active:
                    if st.cancelled:
                        # Cancelled mid-download and wanted again: the worker may already be
                        # abandoning it, so queue it once more when it finishes.
                        st.cancelled = False
                        st.requeue_prio = priority if st.requeue_prio is None else min(priority, st.requeue_prio)
                elif priority < st.prio:
                    # Supersede the queued entry; the old heap entry becomes stale.
                    st.gen = next(self._dl_gen)
                    st.prio = priority
                    heapq.heappush(target_heap, (priority, order, next(self._dl_seq), aid, tier, st.gen))
                    self._dl_stale += 1
            self._compact_heap_locked()
            self._dl_cond.notify_all()
        if tier == "thumb":
            self._wake_resolver()

    def _cancel_fetches(self, *, tier: str, asset_ids: list[str]) -> None:
        with self._dl_cond:
            for aid in asset_ids:
                key = (aid, tier)
                st = self._fetch_state.get(key)
                if st is None:
                    continue
                if st.active:
                    st.cancelled = True
                    st.requeue_prio = None
                else:
                    del self._fetch_state[key]
                    self._dl_stale += 1
            self._compact_heap_locked()
        with self._resolve_cond:
            self._resolve_cond.notify_all()

    def _compact_heap_locked(self) -> None:
        if self._dl_stale < QUEUE_COMPACT_MIN_STALE or self._dl_stale < len(self._fetch_state):
            return
        for attr in ("_dl_heap", "_viewer_heap"):
            live = []
            for entry in getattr(self, attr):
                st = self._fetch_state.get((entry[3], entry[4]))
                if st is not None and not st.active and st.gen == entry[5]:
                    live.append(entry)
            heapq.heapify(live)
            setattr(self, attr, live)
        self._dl_stale = 0

    def _pop_fetch_locked(self, *, viewer_only: bool = False) -> tuple[str, str, int] | None:
        heap = self._viewer_heap if viewer_only else self._dl_heap
        while heap:
            _prio, _order, _seq, aid, tier, gen = heapq.heappop(heap)
            st = self._fetch_state.get((aid, tier))
            if st is None or st.active or st.gen != gen:
                self._dl_stale = max(0, self._dl_stale - 1)
                continue
            st.active = True
            self._dl_active[aid] += 1
            return aid, tier, gen
        return None

    def _queue_head_ids_locked(self, limit: int) -> list[str]:
        """Assets being downloaded, then the next ``limit`` queued, in the order served."""
        out: list[str] = list(self._dl_active)
        for entry in heapq.nsmallest(limit + min(self._dl_stale, limit), self._dl_heap):
            st = self._fetch_state.get((entry[3], entry[4]))
            if st is not None and not st.active and st.gen == entry[5]:
                out.append(entry[3])
                if len(out) >= limit + len(self._dl_active):
                    break
        return out

    def fetches_pending(self) -> int:
        """Queued or active downloads (bounded by what the UI asked for and didn't cancel)."""
        with self._dl_cond:
            return len(self._fetch_state)

    def _is_cancelled(self, asset_id: str, tier: str, gen: int) -> bool:
        with self._state_lock:
            st = self._fetch_state.get((asset_id, tier))
            return st is not None and (st.gen != gen or st.cancelled)

    def _wake_resolver(self) -> None:
        with self._resolve_cond:
            self._resolve_wakeup = True
            self._resolve_cond.notify_all()

    def _resolve_worker_loop(self) -> None:
        """Resolve assets for thumbnail downloads in batched records/lookup RPCs.

        Each round takes the assets download workers are waiting for, then the head
        of the thumbnail download queue in priority order, up to RESOLVE_AHEAD ahead,
        so the assets resolved fit the live-asset cache until they are downloaded and
        an on-screen request is never stuck behind a background backlog.
        """
        while not self._stop_event.is_set():
            if not self._wait_for_auth():
                break
            with self._resolve_cond:
                while not self._resolve_wakeup and not self._awaiting and not self._stop_event.is_set():
                    self._resolve_cond.wait(timeout=0.2)
                if self._stop_event.is_set():
                    break
                self._resolve_wakeup = False
                awaiting = list(self._awaiting)
            with self._dl_cond:
                head = self._queue_head_ids_locked(RESOLVE_AHEAD)

            now = time.monotonic()
            with self._state_lock:
                for aid in [a for a, ts in self._batch_resolved_miss.items() if now - ts > RESOLVE_MISS_TTL_SEC]:
                    del self._batch_resolved_miss[aid]
                misses = dict(self._batch_resolved_miss)
            awaited = set(awaiting)
            batch_ids: list[str] = []
            with self._resolve_cond:
                for aid in dict.fromkeys(awaiting + head):
                    if len(batch_ids) >= LOOKUP_BATCH_ASSETS * 2:
                        self._resolve_wakeup = True  # more to do next round
                        break
                    if aid in self._resolving_assets or (aid not in awaited and aid in misses):
                        continue
                    if self._get_cached_live_asset(aid) is not None:
                        continue
                    self._resolving_assets.add(aid)
                    batch_ids.append(aid)
            if not batch_ids:
                continue

            try:
                self._resolve_batch(batch_ids, awaited)
            finally:
                with self._resolve_cond:
                    for aid in batch_ids:
                        self._resolving_assets.discard(aid)
                    self._resolve_cond.notify_all()

    def _resolve_batch(self, batch_ids: list[str], awaited: set[str]) -> None:
        infos = self.db.lookup_assets_zone_batch(batch_ids)
        by_zone: dict[str, list[tuple[str, str | None]]] = {}
        unresolvable: list[str] = []
        for aid in batch_ids:
            info = infos.get(aid)
            zone_name = str((info or {}).get("zone_name") or "")
            if not info or not zone_name:
                unresolvable.append(aid)
                continue
            if aid not in awaited:
                # Skip the CloudKit lookup when every tier this asset is queued for is on disk.
                with self._state_lock:
                    tiers = [t for t in ("thumb", "display", "original", "video") if (aid, t) in self._fetch_state]
                on_disk = bool(tiers)
                for tier in tiers:
                    cache_key, ext, _ = _cache_plan_for_info(aid, tier, info)
                    abs_path = self.cache_dir / sharded_rel_path(tier, cache_key, ext)
                    if not (abs_path.is_file() and abs_path.stat().st_size > 0):
                        on_disk = False
                        break
                if on_disk:
                    continue
            by_zone.setdefault(zone_name, []).append((aid, info.get("master_id") or None))

        now = time.monotonic()
        if by_zone:
            libs = self._ensure_libraries()
            lib_by_zone: dict[str, Any] = {}
            for lib in libs.values():
                zid = getattr(lib, "zone_id", None)
                zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
                if zname:
                    lib_by_zone[zname] = lib
            for zone_name, pairs in by_zone.items():
                target_lib = lib_by_zone.get(zone_name)
                resolved: dict[str, Any] = {}
                if target_lib is not None:
                    try:
                        resolved = self._batch_lookup_assets(target_lib, zone_name, pairs)
                    except Exception as exc:
                        if _is_auth_error(exc):
                            self._emit_session_expired()
                            return
                        self._log(f"Batch resolve failed for {zone_name}: {exc}")
                with self._state_lock:
                    for aid, _ in pairs:
                        if aid not in resolved and aid not in self._live_assets and aid not in self._pinned_head_assets:
                            self._batch_resolved_miss[aid] = now
        if unresolvable:
            with self._state_lock:
                for aid in unresolvable:
                    self._batch_resolved_miss[aid] = now

    def _download_worker_loop(self, *, viewer_only: bool = False) -> None:
        while not self._stop_event.is_set():
            if not self._wait_for_auth():
                break
            item: tuple[str, str, int] | None = None
            with self._dl_cond:
                while not self._stop_event.is_set() and self._auth_ready.is_set():
                    item = self._pop_fetch_locked(viewer_only=viewer_only)
                    if item is not None:
                        break
                    self._dl_cond.wait(timeout=0.2)
            if item is None or self._stop_event.is_set():
                continue
            aid, tier, gen = item
            if not viewer_only:
                self._wake_resolver()  # the queue head moved
            self._download_one(aid, tier, gen)

    def _lookup_live_asset(
        self,
        asset_id: str,
        force_refresh: bool = False,
        *,
        wait_for_batch: bool = True,
        tier: str = "thumb",
        gen: int = 0,
    ) -> tuple[str, Any] | None:
        if not force_refresh:
            found = self._get_cached_live_asset(asset_id)
            if found is not None:
                return found

            # Thumbnail workers coalesce on the batch resolver; viewer/export workers
            # bypass it (wait_for_batch=False) so opening a photo/video never stalls.
            if wait_for_batch:
                asked = time.monotonic()
                with self._state_lock:
                    miss_ts = self._batch_resolved_miss.get(asset_id, 0.0)
                if miss_ts and asked - miss_ts < RESOLVE_MISS_TTL_SEC:
                    return None
                with self._resolve_cond:
                    self._awaiting.add(asset_id)
                    self._resolve_wakeup = True
                    self._resolve_cond.notify_all()
                    try:
                        while (
                            not self._stop_event.is_set()
                            and time.monotonic() - asked < RESOLVE_WAIT_SEC
                            and not (gen > 0 and self._is_cancelled(asset_id, tier, gen))
                        ):
                            if self._get_cached_live_asset(asset_id) is not None:
                                break
                            with self._state_lock:
                                if self._batch_resolved_miss.get(asset_id, 0.0) >= asked:
                                    return None
                            self._resolve_cond.wait(timeout=0.2)
                    finally:
                        self._awaiting.discard(asset_id)
                if gen > 0 and self._is_cancelled(asset_id, tier, gen):
                    return None
                found = self._get_cached_live_asset(asset_id)
                if found is not None:
                    return found

        info = self.db.lookup_asset_zone(asset_id)
        if not info:
            return None
        zone_name = str(info.get("zone_name") or "")
        master_id = str(info.get("master_id") or "") or None
        if not zone_name:
            return None

        target_lib = self._find_library_for_zone(zone_name)
        if target_lib is None:
            return None

        resolved = self._batch_lookup_assets(target_lib, zone_name, [(asset_id, master_id)])
        fresh = resolved.get(asset_id)
        if fresh is not None:
            return (zone_name, fresh)
        return None

    def _download_one(self, asset_id: str, tier: str, gen: int = 0) -> None:
        key = (asset_id, tier)
        try:
            if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                return

            info = self.db.lookup_asset_zone(asset_id) or {}
            cache_key, ext, candidate_versions = _cache_plan_for_info(asset_id, tier, info)

            rel_path = sharded_rel_path(tier, cache_key, ext)
            abs_path = self.cache_dir / rel_path
            if abs_path.is_file() and abs_path.stat().st_size > 0:
                self.db.record_cache_entry(cache_key, tier, rel_path, abs_path.stat().st_size)
                self._emit({
                    "event": "asset_ready",
                    "asset_id": asset_id,
                    "tier": tier,
                    "cache_key": cache_key,
                    "rel_path": rel_path,
                })
                return

            written_bytes = self._download_to_path_with_retry(
                asset_id,
                candidate_versions,
                target=abs_path,
                tier=tier,
                gen=gen,
            )
            if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                return
            if not written_bytes:
                self._emit({
                    "event": "asset_failed",
                    "asset_id": asset_id,
                    "tier": tier,
                    "reason": "Download returned no data",
                })
                return

            self.db.record_cache_entry(cache_key, tier, rel_path, written_bytes)
            self._emit({
                "event": "asset_ready",
                "asset_id": asset_id,
                "tier": tier,
                "cache_key": cache_key,
                "rel_path": rel_path,
            })
        except _VideoInImageTierError as exc:
            self._log(f"Blocked video payload in image tier ({tier} {asset_id}): {exc}")
            self._emit({
                "event": "asset_failed",
                "asset_id": asset_id,
                "tier": tier,
                "reason": str(exc),
            })
        except Exception as exc:
            self._log(f"Download failed ({tier} {asset_id}): {exc}")
            if _is_auth_error(exc):
                self._emit_session_expired()
            self._emit({
                "event": "asset_failed",
                "asset_id": asset_id,
                "tier": tier,
                "reason": redact_text(str(exc)),
            })
        finally:
            with self._dl_cond:
                st = self._fetch_state.get(key)
                if st is not None and st.active and st.gen == gen:
                    self._dl_active[asset_id] -= 1
                    if self._dl_active[asset_id] <= 0:
                        del self._dl_active[asset_id]
                    if st.requeue_prio is not None and not self._stop_event.is_set():
                        st.active = False
                        st.cancelled = False
                        st.prio = st.requeue_prio
                        st.requeue_prio = None
                        st.gen = next(self._dl_gen)
                        heapq.heappush(self._heap_for_tier(tier), (st.prio, 0, next(self._dl_seq), asset_id, tier, st.gen))
                        self._dl_cond.notify_all()
                    else:
                        del self._fetch_state[key]

    def _open_url_download(self, asset: Any, url: str) -> Any:
        service = getattr(asset, "_service", None)
        session = getattr(service, "session", None)
        if session is not None and callable(getattr(session, "get", None)):
            resp = session.get(url, stream=True, timeout=(15, 120))
            status = getattr(resp, "status_code", 200)
            if isinstance(status, int) and status in (401, 403, 410):
                close_fn = getattr(resp, "close", None)
                if callable(close_fn):
                    close_fn()
                # Apple's signed CDN URLs return 401/403/410 when expired; retry via
                # CloudKit records/lookup instead of tearing down the iCloud session.
                raise _ExpiredAssetUrlError(f"HTTP {status} expired CDN URL")
            if isinstance(status, int) and status >= 400:
                close_fn = getattr(resp, "close", None)
                if callable(close_fn):
                    close_fn()
                raise RuntimeError(f"HTTP {status} on asset GET")
            return resp
        return None

    def _open_asset_download(self, asset: Any, version: str) -> Any:
        """Open a streaming response when possible, falling back to asset.download(version)."""
        dl_url_fn = getattr(asset, "download_url", None)
        if callable(dl_url_fn):
            url = dl_url_fn(version)
            if url:
                resp = self._open_url_download(asset, url)
                if resp is not None:
                    return resp
        return asset.download(version)

    def _adjusted_video_urls(self, asset: Any) -> list[tuple[str, str]]:
        """Return rendered video URLs from CPLAsset (e.g. edited/slo-mo videos and Live Photos)."""
        asset_rec = getattr(asset, "asset_record", None)
        if not asset_rec:
            return []
        is_video = _normalize_item_type(getattr(asset, "item_type", "image")) == "video"
        fields = (
            ("resVidMedRes", "resVidFullRes", "resVidSmallRes")
            if is_video
            else ("resVidComplRes", "resVidMedRes", "resVidSmallRes")
        )
        urls: list[tuple[str, str]] = []
        for field in fields:
            url = _extract_record_download_url(asset_rec, field)
            if url:
                urls.append((field, url))
        return urls

    def _stream_response_to_file(
        self,
        resp: Any,
        *,
        target: Path,
        asset_id: str,
        tier: str,
        gen: int,
    ) -> int:
        """Stream response chunks into a temp file and atomically replace target."""
        guard_video = tier in ("thumb", "display")
        emit_progress = tier == "video"
        expected_total = 0
        if emit_progress:
            headers = getattr(resp, "headers", None)
            if headers is not None and hasattr(headers, "get"):
                try:
                    expected_total = max(0, int(headers.get("content-length") or 0))
                except (TypeError, ValueError):
                    expected_total = 0
        last_progress_mono = 0.0
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(prefix=".chitra_", dir=str(target.parent))
        total_bytes = 0
        replaced = False
        try:
            with os.fdopen(fd, "wb") as handle:
                iter_content = getattr(resp, "iter_content", None)
                if callable(iter_content):
                    header_buf = bytearray()
                    header_checked = False
                    for chunk in iter_content(STREAM_CHUNK_BYTES):
                        if not chunk:
                            continue
                        if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                            return 0
                        if guard_video and not header_checked:
                            header_buf.extend(chunk[: max(0, 12 - len(header_buf))])
                            if len(header_buf) >= 12:
                                header_checked = True
                                if _is_video_ftyp_header(bytes(header_buf[:12])):
                                    raise _VideoInImageTierError(
                                        "Refused to cache video container in image tier"
                                    )
                        handle.write(chunk)
                        total_bytes += len(chunk)
                        if emit_progress:
                            now_mono = time.monotonic()
                            if now_mono - last_progress_mono >= ASSET_PROGRESS_MIN_INTERVAL_SEC:
                                last_progress_mono = now_mono
                                self._emit({
                                    "event": "asset_progress",
                                    "asset_id": asset_id,
                                    "tier": tier,
                                    "received": total_bytes,
                                    "total": expected_total,
                                })
                else:
                    raw = resp.content if hasattr(resp, "content") else bytes(resp)
                    if not raw:
                        return 0
                    if guard_video and _is_video_ftyp_header(raw[:12]):
                        raise _VideoInImageTierError("Refused to cache video container in image tier")
                    handle.write(raw)
                    total_bytes = len(raw)

                if total_bytes <= 0 or self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                    return 0
                handle.flush()
                os.fsync(handle.fileno())

            os.replace(tmp_name, target)
            replaced = True
            return total_bytes
        finally:
            if not replaced:
                try:
                    os.unlink(tmp_name)
                except OSError:
                    pass
            close_fn = getattr(resp, "close", None)
            if callable(close_fn):
                try:
                    close_fn()
                except Exception:
                    pass

    def _download_to_path_with_retry(
        self,
        asset_id: str,
        candidate_versions: tuple[str, ...],
        *,
        target: Path,
        tier: str,
        gen: int,
    ) -> int:
        for attempt in range(2):
            found = self._lookup_live_asset(
                asset_id,
                force_refresh=(attempt == 1),
                wait_for_batch=(tier == "thumb"),
                tier=tier,
                gen=gen,
            )
            if found is None:
                return 0
            _, asset = found

            # For rendered/adjusted videos (including slo-mo and trimmed clips), prefer
            # CPLAsset's rendered video derivatives before falling back to CPLMaster.
            if tier == "video":
                expired_adj = False
                for field_name, url in self._adjusted_video_urls(asset):
                    try:
                        resp = self._open_url_download(asset, url)
                        if resp is None:
                            continue
                        written = self._stream_response_to_file(
                            resp,
                            target=target,
                            asset_id=asset_id,
                            tier=tier,
                            gen=gen,
                        )
                        if written > 0:
                            return written
                        if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                            return 0
                    except _ExpiredAssetUrlError as exc:
                        self._log(
                            f"Adjusted video URL expired on attempt {attempt + 1} ({asset_id}/{field_name}): {exc}"
                        )
                        expired_adj = True
                        if attempt == 0:
                            break
                    except Exception as exc:
                        self._log(
                            f"Adjusted video download attempt {attempt + 1} failed ({asset_id}/{field_name}): {exc}"
                        )
                        if _is_auth_error(exc):
                            raise
                if expired_adj and attempt == 0:
                    continue

            versions = getattr(asset, "versions", {}) or {}
            available = [v for v in candidate_versions if v in versions]
            if not available:
                return 0
            # On attempt 0 try only the preferred version so an expired signed URL
            # triggers a fresh CloudKit records/lookup instead of falling back to a
            # secondary/larger version. On attempt 1 (fresh URLs), try fallbacks too.
            to_try = available[:1] if attempt == 0 else available
            for chosen in to_try:
                try:
                    resp = self._open_asset_download(asset, chosen)
                    if resp is None:
                        continue
                    written = self._stream_response_to_file(
                        resp,
                        target=target,
                        asset_id=asset_id,
                        tier=tier,
                        gen=gen,
                    )
                    if written > 0:
                        return written
                    if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                        return 0
                except _VideoInImageTierError:
                    raise
                except _ExpiredAssetUrlError as exc:
                    self._log(f"Asset URL expired on attempt {attempt + 1} ({asset_id}/{chosen}): {exc}")
                except Exception as exc:
                    self._log(f"Asset download attempt {attempt + 1} failed ({asset_id}/{chosen}): {exc}")
                    if _is_auth_error(exc):
                        raise
            if attempt == 0:
                continue
            return 0
        return 0
