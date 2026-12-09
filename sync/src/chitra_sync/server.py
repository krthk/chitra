"""JSON-lines sidecar daemon (`chitra-sync serve`) for Chitra."""

from __future__ import annotations

import collections
import datetime as dt
import itertools
import json
import os
import queue
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, TextIO

from pyicloud import PyiCloudService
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

from .db import AssetRow, SyncDatabase, compute_local_day, sharded_rel_path
from .probe import _discover_libraries, _ensure_private_dir, load_saved_apple_id, save_apple_id
from .redact import redact_email, redact_text

# Immediately prefetch thumbnails for the newest items as the first crawl page arrives
# so the initial viewport fills right away while older years backfill in the background.
EAGER_THUMB_PREFETCH = 80
CRAWL_PAGE_SIZE = 100
MAX_LIVE_ASSET_CACHE = 2000
DOWNLOAD_WORKERS = 8

# Priority tiers (lower integer = higher priority in PriorityQueue).
PRIO_VIEWER_OR_EXPORT = 0
PRIO_VIEWPORT_THUMB = 1
PRIO_EAGER_NEWEST = 2
PRIO_BACKGROUND = 3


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


def _normalize_item_type(raw_type: Any) -> str:
    s = str(raw_type or "image").strip().lower()
    if s in ("movie", "video"):
        return "video"
    return "image"


def _asset_to_row(asset: Any, zone_name: str, source_id: str = "icloud") -> AssetRow:
    asset_rec = getattr(asset, "asset_record", None) or {}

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

    meta: dict[str, Any] = {}
    for k, v in versions.items():
        if isinstance(v, dict):
            meta[str(k)] = {
                "size": v.get("size", 0),
                "type": v.get("type", ""),
                "checksum": v.get("checksum") or v.get("fileChecksum") or "",
            }

    asset_id = str(getattr(asset, "asset_id", None) or getattr(asset, "id", ""))
    master_id = str(getattr(asset, "master_id", None) or asset_id)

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
        is_live_photo=bool(getattr(asset, "is_live_photo", False)),
        has_adjustments=has_adj,
        thumb_checksum=thumb_cs,
        medium_checksum=medium_cs,
        edited_checksum=edited_cs,
        original_checksum=orig_cs,
        resources_meta=meta,
    )


def _atomic_write_bytes(target: Path, data: bytes) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=".chitra_", dir=str(target.parent))
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp_name, target)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _is_auth_error(exc: Exception) -> bool:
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

        self._out_lock = threading.Lock()
        self._state_lock = threading.Lock()
        self._stop_event = threading.Event()
        self._sync_thread: threading.Thread | None = None

        self._api: Any = None
        self._apple_id: str = ""
        self._libraries: dict[str, Any] = {}
        # Bounded LRU of live PhotoAsset handles so RAM stays flat on 60k+ libraries.
        self._live_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()

        # Priority download queue keyed by (asset_id, tier) with per-key generation counter
        # so re-requests after cancellation are never dropped.
        self._dl_queue: queue.PriorityQueue[tuple[int, int, str, str, int]] = queue.PriorityQueue()
        self._dl_seq = itertools.count()
        self._key_gen: dict[tuple[str, str], int] = {}
        self._cancelled_gen: dict[tuple[str, str], int] = {}
        self._queued_or_active: set[tuple[str, str]] = set()
        self._requeue_after_active: dict[tuple[str, str], int] = {}

        self._workers: list[threading.Thread] = []
        for idx in range(DOWNLOAD_WORKERS):
            t = threading.Thread(target=self._download_worker_loop, name=f"chitra-dl-{idx}", daemon=True)
            t.start()
            self._workers.append(t)

    def _emit(self, payload: dict[str, Any]) -> None:
        line = json.dumps(payload, separators=(",", ":"))
        with self._out_lock:
            self._out.write(line + "\n")
            self._out.flush()

    def _log(self, message: str) -> None:
        with self._out_lock:
            self._err.write(redact_text(message) + "\n")
            self._err.flush()

    def _cache_live_asset(self, asset_id: str, zone_name: str, asset: Any) -> None:
        with self._state_lock:
            self._live_assets[asset_id] = (zone_name, asset)
            self._live_assets.move_to_end(asset_id)
            while len(self._live_assets) > MAX_LIVE_ASSET_CACHE:
                self._live_assets.popitem(last=False)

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
        for _ in self._workers:
            self._dl_queue.put((99, next(self._dl_seq), "", "", 0))
        if self._sync_thread and self._sync_thread.is_alive():
            self._sync_thread.join(timeout=2.0)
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
            if tier in ("display", "original"):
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

    def _do_auth_resume(self, apple_id: str) -> None:
        try:
            resolved = apple_id or (self._load_apple_id() or "")
            if not resolved:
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
                with self._state_lock:
                    self._api = candidate
                self.db.ensure_icloud_source(redact_email(resolved))
                self._log(f"Resumed cached iCloud session for {resolved}")
                self._emit({"event": "auth_state", "state": "authenticated", "apple_id": resolved, "hint": ""})
                return
        except PyiCloudPCSTimeoutException as exc:
            self._emit({
                "event": "auth_state",
                "state": "adp_blocked",
                "apple_id": self._apple_id,
                "hint": redact_text(f"Advanced Data Protection web access timed out: {exc}"),
            })
            return
        except PyiCloudConnectionException as exc:
            self._log(f"Offline during auth_resume: {exc}")
            self._emit({"event": "auth_state", "state": "offline", "apple_id": self._apple_id, "hint": ""})
            return
        except Exception as exc:
            self._log(f"Cached session check failed: {exc}")

        self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})

    def _do_auth_login(self, apple_id: str, password: str) -> None:
        if not apple_id or not password:
            self._emit({"event": "auth_state", "state": "needs_login", "hint": "Apple ID and password required."})
            return
        self._apple_id = apple_id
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

        with self._state_lock:
            self._api = api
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

        self.db.ensure_icloud_source(redact_email(apple_id))
        self._emit({"event": "auth_state", "state": "authenticated", "apple_id": apple_id, "hint": ""})

    def _do_auth_2fa(self, code: str) -> None:
        with self._state_lock:
            api = self._api
        if api is None:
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

    def _ensure_libraries(self) -> dict[str, Any]:
        with self._state_lock:
            api = self._api
        if api is None:
            return {}
        photos = api.photos
        libs = _discover_libraries(photos)
        cloudkit_libs = {
            k: v for k, v in libs.items()
            if type(v).__name__ != "PhotoStreamLibrary" and hasattr(v, "all")
        }
        with self._state_lock:
            self._libraries = cloudkit_libs
        return cloudkit_libs

    def _run_sync(self, mode: str) -> None:
        try:
            try:
                libs = self._ensure_libraries()
            except PyiCloudPCSTimeoutException:
                self._emit({
                    "event": "auth_state",
                    "state": "adp_blocked",
                    "apple_id": self._apple_id,
                    "hint": "Advanced Data Protection blocked Photos web access.",
                })
                return
            except PyiCloudAuthRequiredException:
                self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})
                return
            except Exception as exc:
                if _is_auth_error(exc):
                    self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})
                else:
                    self._emit({"event": "error", "code": "network", "message": redact_text(f"Sync discovery failed: {exc}")})
                return

            # Crawl Shared Library zones first when present, or in deterministic order so newest
            # photos across all zones appear quickly.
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

                self._crawl_zone_newest_first(zone_name, lib)
        finally:
            self._emit({"event": "sync_progress", "zone": "", "synced": 0, "total": 0, "phase": "idle"})

    def _fetch_asset_by_id(self, lib: Any, asset_id: str) -> Any | None:
        """Fetch one PhotoAsset by recordName using pyicloud 2026.11.2's _get_photo API."""
        all_album = lib.all
        get_photo = getattr(all_album, "_get_photo", None)
        if callable(get_photo):
            try:
                return get_photo(asset_id)
            except Exception as exc:
                self._log(f"_get_photo failed for {asset_id}: {exc}")
                return None
        return None

    def _sync_zone_incremental(self, zone_name: str, lib: Any, sync_token: str, known_total: int) -> bool:
        self._emit({"event": "sync_progress", "zone": zone_name, "synced": 0, "total": known_total, "phase": "changes"})
        iter_changes = getattr(lib, "iter_changes", None)
        if not callable(iter_changes):
            return False

        changed_asset_ids: list[str] = []
        deleted_count = 0

        try:
            # pyicloud 2026.11.2: iter_changes(*, since=...) is keyword-only and yields PhotoChangeEvent.
            for change in iter_changes(since=sync_token):
                if self._stop_event.is_set():
                    return True
                rec_name = str(getattr(change, "record_name", "") or "")
                rec_type = str(getattr(change, "record_type", "") or "")
                is_deleted = bool(getattr(change, "deleted", False))

                if is_deleted:
                    if rec_type == "CPLMaster" and rec_name:
                        deleted_count += self.db.mark_master_deleted(rec_name)
                    elif rec_name:
                        self.db.mark_asset_deleted(rec_name)
                        deleted_count += 1
                    continue

                if rec_name and (rec_type == "CPLAsset" or rec_type == ""):
                    changed_asset_ids.append(rec_name)
        except Exception as exc:
            if _is_auth_error(exc):
                self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})
                return True
            self._log(f"Incremental sync failed for {zone_name}: {exc}")
            return False

        upserted_total = 0
        batch: list[AssetRow] = []
        new_eager: list[str] = []

        for rid in dict.fromkeys(changed_asset_ids):
            if self._stop_event.is_set():
                return True
            asset = self._fetch_asset_by_id(lib, rid)
            if asset is None:
                continue
            try:
                row = _asset_to_row(asset, zone_name)
            except Exception as exc:
                self._log(f"Skipping malformed changed record {rid}: {exc}")
                continue
            self._cache_live_asset(row.asset_id, zone_name, asset)
            batch.append(row)
            if len(new_eager) < EAGER_THUMB_PREFETCH:
                new_eager.append(row.asset_id)
            if len(batch) >= CRAWL_PAGE_SIZE:
                u, d = self.db.upsert_asset_batch(batch)
                upserted_total += u
                deleted_count += d
                self._emit({"event": "catalog_batch", "inserted": u, "updated": 0, "deleted": d})
                batch.clear()

        if batch or deleted_count:
            u, d = self.db.upsert_asset_batch(batch)
            upserted_total += u
            self._emit({"event": "catalog_batch", "inserted": u, "updated": 0, "deleted": d + deleted_count})

        latest_token = getattr(lib, "current_sync_token", None) or sync_token
        self.db.upsert_zone_state(
            zone_name,
            sync_token=str(latest_token),
            total_remote_count=max(0, known_total + upserted_total - deleted_count),
            initial_crawl_done=True,
        )

        if new_eager:
            self._queue_fetches(tier="thumb", asset_ids=new_eager, priority=PRIO_EAGER_NEWEST)
        return True

    def _crawl_zone_newest_first(self, zone_name: str, lib: Any) -> None:
        # Capture zone syncToken BEFORE crawling so changes arriving mid-crawl are caught
        # by the very next incremental changes/zone run.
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
        )

        get_at = getattr(all_album, "_get_photos_at", None)
        synced = 0
        offset = 0
        seen: set[str] = set()
        eager_queued = 0

        while not self._stop_event.is_set():
            self._emit({
                "event": "sync_progress",
                "zone": zone_name,
                "synced": synced,
                "total": total,
                "phase": "crawl",
            })

            try:
                if callable(get_at):
                    # Rank 0 is newest in CloudKit's CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted.
                    page_assets = list(get_at(offset, DirectionEnum.ASCENDING, CRAWL_PAGE_SIZE))
                else:
                    if offset > 0:
                        break
                    page_assets = list(all_album.photos)
            except Exception as exc:
                if _is_auth_error(exc):
                    self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})
                else:
                    code = "rate_limited" if isinstance(exc, PyiCloudAPIResponseException) else "network"
                    self._emit({"event": "error", "code": code, "message": redact_text(f"Crawl error: {exc}")})
                return

            if not page_assets:
                break

            batch: list[AssetRow] = []
            page_eager: list[str] = []
            for asset in page_assets:
                try:
                    row = _asset_to_row(asset, zone_name)
                except Exception as exc:
                    self._log(f"Skipping malformed asset in {zone_name}: {exc}")
                    continue
                if not row.asset_id or row.asset_id in seen:
                    continue
                seen.add(row.asset_id)
                self._cache_live_asset(row.asset_id, zone_name, asset)
                batch.append(row)
                if eager_queued < EAGER_THUMB_PREFETCH:
                    page_eager.append(row.asset_id)
                    eager_queued += 1

            if batch:
                upserted, dels = self.db.upsert_asset_batch(batch)
                synced += len(batch)
                self._emit({"event": "catalog_batch", "inserted": upserted, "updated": 0, "deleted": dels})
                # Immediately kick off thumbnails for the newest items so the top viewport
                # fills within seconds while older pages keep crawling!
                if page_eager:
                    self._queue_fetches(tier="thumb", asset_ids=page_eager, priority=PRIO_EAGER_NEWEST)

            offset += len(page_assets)
            if len(page_assets) < max(1, CRAWL_PAGE_SIZE // 2):
                break
            if total > 0 and offset >= total:
                break

        if not self._stop_event.is_set():
            # Save initial_token (captured pre-crawl) so anything arriving during crawl is replayed.
            saved_token = initial_token or getattr(lib, "current_sync_token", None)
            self.db.upsert_zone_state(
                zone_name,
                sync_token=str(saved_token) if saved_token else None,
                total_remote_count=max(total, synced),
                initial_crawl_done=True,
            )

    def _queue_fetches(self, *, tier: str, asset_ids: list[str], priority: int) -> None:
        with self._state_lock:
            for aid in asset_ids:
                key = (aid, tier)
                gen = self._key_gen.get(key, 0) + 1
                self._key_gen[key] = gen
                self._cancelled_gen.pop(key, None)

                if key in self._queued_or_active:
                    # Already running/queued (possibly under an older cancelled gen): mark to
                    # re-enqueue at this priority once the in-flight worker finishes.
                    prev_p = self._requeue_after_active.get(key)
                    if prev_p is None or priority < prev_p:
                        self._requeue_after_active[key] = priority
                    continue

                self._queued_or_active.add(key)
                self._dl_queue.put((priority, next(self._dl_seq), aid, tier, gen))

    def _cancel_fetches(self, *, tier: str, asset_ids: list[str]) -> None:
        with self._state_lock:
            for aid in asset_ids:
                key = (aid, tier)
                gen = self._key_gen.get(key, 0)
                if gen > 0:
                    self._cancelled_gen[key] = gen
                    self._requeue_after_active.pop(key, None)

    def _is_cancelled(self, asset_id: str, tier: str, gen: int) -> bool:
        with self._state_lock:
            return self._cancelled_gen.get((asset_id, tier), 0) >= gen

    def _download_worker_loop(self) -> None:
        while not self._stop_event.is_set():
            try:
                _prio, _seq, aid, tier, gen = self._dl_queue.get(timeout=0.5)
            except queue.Empty:
                continue
            if not aid or self._stop_event.is_set():
                continue
            self._download_one(aid, tier, gen)

    def _lookup_live_asset(self, asset_id: str, force_refresh: bool = False) -> tuple[str, Any] | None:
        if not force_refresh:
            with self._state_lock:
                found = self._live_assets.get(asset_id)
                if found is not None:
                    self._live_assets.move_to_end(asset_id)
                    return found

        info = self.db.lookup_asset_zone(asset_id)
        if not info:
            return None
        zone_name = info["zone_name"]

        libs = self._libraries or self._ensure_libraries()
        target_lib = None
        for lib in libs.values():
            zid = getattr(lib, "zone_id", None)
            zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
            if zname == zone_name:
                target_lib = lib
                break
        if target_lib is None:
            return None

        fresh = self._fetch_asset_by_id(target_lib, asset_id)
        if fresh is not None:
            self._cache_live_asset(asset_id, zone_name, fresh)
            return (zone_name, fresh)
        return None

    def _download_one(self, asset_id: str, tier: str, gen: int = 0) -> None:
        key = (asset_id, tier)
        try:
            if self._stop_event.is_set() or (gen > 0 and self._is_cancelled(asset_id, tier, gen)):
                return

            info = self.db.lookup_asset_zone(asset_id) or {}
            filename = str(info.get("filename") or "")
            is_video = _normalize_item_type(info.get("item_type")) == "video"

            if tier == "thumb":
                cache_key = str(info.get("thumb_checksum") or f"icloud|{asset_id}")
                ext = "jpg"
                candidate_versions = ("thumb_image", "medium_image") if is_video else ("thumb", "medium", "original")
            elif tier == "display":
                cache_key = str(info.get("edited_checksum") or f"icloud|{asset_id}")
                ext = "jpg"
                candidate_versions = ("medium_image", "thumb_image") if is_video else ("alternative", "medium", "original", "thumb")
            else:
                cache_key = str(info.get("original_checksum") or f"icloud|{asset_id}")
                ext = Path(filename).suffix.lstrip(".") or ("mov" if is_video else "heic")
                candidate_versions = ("original", "alternative", "medium")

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

            data = self._fetch_bytes_with_retry(asset_id, candidate_versions)
            if not data:
                self._emit({
                    "event": "asset_failed",
                    "asset_id": asset_id,
                    "tier": tier,
                    "reason": "Download returned no data",
                })
                return

            if gen > 0 and self._is_cancelled(asset_id, tier, gen):
                return

            _atomic_write_bytes(abs_path, data)
            self.db.record_cache_entry(cache_key, tier, rel_path, len(data))
            self._emit({
                "event": "asset_ready",
                "asset_id": asset_id,
                "tier": tier,
                "cache_key": cache_key,
                "rel_path": rel_path,
            })
        except Exception as exc:
            self._log(f"Download failed ({tier} {asset_id}): {exc}")
            if _is_auth_error(exc):
                self._emit({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})
            self._emit({
                "event": "asset_failed",
                "asset_id": asset_id,
                "tier": tier,
                "reason": redact_text(str(exc)),
            })
        finally:
            with self._state_lock:
                requeue_prio = self._requeue_after_active.pop(key, None)
                if requeue_prio is not None and not self._stop_event.is_set():
                    next_gen = self._key_gen.get(key, 0)
                    self._dl_queue.put((requeue_prio, next(self._dl_seq), asset_id, tier, next_gen))
                else:
                    self._queued_or_active.discard(key)

    def _fetch_bytes_with_retry(self, asset_id: str, candidate_versions: tuple[str, ...]) -> bytes | None:
        for attempt in range(2):
            found = self._lookup_live_asset(asset_id, force_refresh=(attempt == 1))
            if found is None:
                return None
            _, asset = found
            versions = getattr(asset, "versions", {}) or {}
            chosen = next((v for v in candidate_versions if v in versions), None)
            if chosen is None:
                return None
            try:
                resp = asset.download(chosen)
                if resp is None:
                    return None
                return resp.content if hasattr(resp, "content") else bytes(resp)
            except Exception as exc:
                self._log(f"Asset download attempt {attempt + 1} failed ({asset_id}/{chosen}): {exc}")
                if _is_auth_error(exc):
                    raise
                if attempt == 0:
                    continue
                return None
        return None
