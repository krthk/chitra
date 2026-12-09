"""JSON-lines sidecar daemon (`chitra-sync serve`) for Chitra."""

from __future__ import annotations

import concurrent.futures
import datetime as dt
import json
import os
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

# Eagerly pre-fetch thumbnails for only the newest photos so opening Chitra feels instant
# without burning gigabytes of disk for 60k+ historical thumbnails.
EAGER_THUMB_PREFETCH = 250
CRAWL_PAGE_SIZE = 100


def _field_val(record: Any, field_name: str, default: Any = None) -> Any:
    fields = None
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
    width = int(dims[0]) if len(dims) >= 2 else 0
    height = int(dims[1]) if len(dims) >= 2 else 0

    is_fav = bool(_field_val(asset_rec, "isFavorite", False))
    is_hidden = bool(_field_val(asset_rec, "isHidden", False))
    is_deleted = bool(_field_val(asset_rec, "isDeleted", False))
    has_adj = bool(_field_val(asset_rec, "adjustmentType", None) or _field_val(asset_rec, "resJPEGFullRes", None))

    versions = getattr(asset, "versions", {}) or {}
    # Extract checksums (never store signed expiring download URLs!).
    def _checksum(keys: tuple[str, ...]) -> str:
        for k in keys:
            v = versions.get(k)
            if isinstance(v, dict):
                cs = v.get("checksum") or v.get("fileChecksum") or ""
                if cs:
                    return str(cs)
        return ""

    thumb_cs = _checksum(("thumb",))
    medium_cs = _checksum(("medium",))
    edited_cs = _checksum(("adjusted", "fullsize", "medium"))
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
        item_type=str(getattr(asset, "item_type", "image") or "image"),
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
        self._download_pool = concurrent.futures.ThreadPoolExecutor(max_workers=6)

        self._api: Any = None
        self._apple_id: str = ""
        self._libraries: dict[str, Any] = {}
        # In-memory cache of live PhotoAsset handles keyed by asset_id for fast downloads.
        self._live_assets: dict[str, tuple[str, Any]] = {}
        self._cancelled_ids: set[str] = set()
        self._inflight: set[tuple[str, str]] = set()

    def _emit(self, payload: dict[str, Any]) -> None:
        line = json.dumps(payload, separators=(",", ":"))
        with self._out_lock:
            self._out.write(line + "\n")
            self._out.flush()

    def _log(self, message: str) -> None:
        self._err.write(redact_text(message) + "\n")
        self._err.flush()

    def run_forever(self) -> int:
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
            self.shutdown()
        return 0

    def shutdown(self) -> None:
        self._stop_event.set()
        self._download_pool.shutdown(wait=False, cancel_futures=True)
        if self._sync_thread and self._sync_thread.is_alive():
            self._sync_thread.join(timeout=2.0)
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
            self._queue_fetches(tier=tier, asset_ids=asset_ids, high_priority=(priority == "high"))
            return
        if cmd == "cancel_fetches":
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            with self._state_lock:
                self._cancelled_ids.update(asset_ids)
            return

        self._emit({"event": "error", "id": req_id, "code": "unknown_cmd", "message": f"Unknown command: {cmd}"})

    def _do_auth_resume(self, apple_id: str) -> None:
        resolved = apple_id or (self._load_apple_id() or "")
        if not resolved:
            self._emit({"event": "auth_state", "state": "needs_login", "hint": ""})
            return

        self._apple_id = resolved
        try:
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
                "apple_id": resolved,
                "hint": redact_text(f"Advanced Data Protection web access timed out: {exc}"),
            })
            return
        except PyiCloudConnectionException as exc:
            self._log(f"Offline during auth_resume: {exc}")
            self._emit({"event": "auth_state", "state": "offline", "apple_id": resolved, "hint": ""})
            return
        except Exception as exc:
            self._log(f"Cached session check failed: {exc}")

        self._emit({"event": "auth_state", "state": "session_expired", "apple_id": resolved, "hint": ""})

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
        except PyiCloudException as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"iCloud sign-in error: {exc}")})
            self._emit({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return

        with self._state_lock:
            self._api = api
        self._save_apple_id(apple_id)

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
        ) as exc:
            self._emit({"event": "error", "code": "auth", "message": redact_text(f"2FA failed: {exc}")})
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
            self._emit({"event": "error", "code": "network", "message": redact_text(f"Sync discovery failed: {exc}")})
            self._emit({"event": "sync_progress", "zone": "", "synced": 0, "total": 0, "phase": "idle"})
            return

        eager_ids: list[str] = []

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

            self._crawl_zone_newest_first(zone_name, lib, eager_ids)

        self._emit({"event": "sync_progress", "zone": "", "synced": 0, "total": 0, "phase": "idle"})
        if eager_ids and not self._stop_event.is_set():
            self._queue_fetches(tier="thumb", asset_ids=eager_ids[:EAGER_THUMB_PREFETCH], high_priority=False)

    def _sync_zone_incremental(self, zone_name: str, lib: Any, sync_token: str, known_total: int) -> bool:
        self._emit({"event": "sync_progress", "zone": zone_name, "synced": 0, "total": known_total, "phase": "changes"})
        iter_changes = getattr(lib, "iter_changes", None)
        if not callable(iter_changes):
            return False

        batch: list[AssetRow] = []
        deleted_count = 0
        latest_token: str | None = sync_token

        try:
            for change in iter_changes(sync_token):
                if self._stop_event.is_set():
                    return True
                tok = getattr(change, "sync_token", None) or getattr(lib, "current_sync_token", None)
                if tok:
                    latest_token = str(tok)
                if getattr(change, "deleted", False):
                    rid = str(getattr(change, "asset_id", None) or getattr(change, "record_name", ""))
                    if rid:
                        self.db.mark_asset_deleted(rid)
                        deleted_count += 1
                    continue
                asset = getattr(change, "asset", None)
                if asset is not None:
                    row = _asset_to_row(asset, zone_name)
                    with self._state_lock:
                        self._live_assets[row.asset_id] = (zone_name, asset)
                    batch.append(row)
                    if len(batch) >= CRAWL_PAGE_SIZE:
                        upserted, dels = self.db.upsert_asset_batch(batch)
                        self._emit({"event": "catalog_batch", "inserted": upserted, "updated": 0, "deleted": dels})
                        batch.clear()
        except Exception as exc:
            self._log(f"Incremental sync failed for {zone_name}: {exc}")
            return False

        if batch or deleted_count:
            upserted, dels = self.db.upsert_asset_batch(batch)
            self._emit({"event": "catalog_batch", "inserted": upserted, "updated": 0, "deleted": dels + deleted_count})

        self.db.upsert_zone_state(
            zone_name,
            sync_token=latest_token,
            total_remote_count=known_total,
            initial_crawl_done=True,
        )
        return True

    def _crawl_zone_newest_first(self, zone_name: str, lib: Any, eager_ids: list[str]) -> None:
        # Capture zone syncToken BEFORE crawling so changes arriving mid-crawl aren't missed.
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
            except PyiCloudAPIResponseException as exc:
                self._emit({"event": "error", "code": "rate_limited", "message": redact_text(f"CloudKit error: {exc}")})
                return
            except Exception as exc:
                self._emit({"event": "error", "code": "network", "message": redact_text(f"Crawl error: {exc}")})
                return

            if not page_assets:
                break

            batch: list[AssetRow] = []
            for asset in page_assets:
                row = _asset_to_row(asset, zone_name)
                if not row.asset_id or row.asset_id in seen:
                    continue
                seen.add(row.asset_id)
                with self._state_lock:
                    self._live_assets[row.asset_id] = (zone_name, asset)
                batch.append(row)
                if len(eager_ids) < EAGER_THUMB_PREFETCH:
                    eager_ids.append(row.asset_id)

            if batch:
                upserted, dels = self.db.upsert_asset_batch(batch)
                synced += len(batch)
                self._emit({"event": "catalog_batch", "inserted": upserted, "updated": 0, "deleted": dels})

            offset += len(page_assets)
            if len(page_assets) < max(1, CRAWL_PAGE_SIZE // 2):
                break
            if total > 0 and offset >= total:
                break

        if not self._stop_event.is_set():
            final_token = getattr(lib, "current_sync_token", None) or initial_token
            self.db.upsert_zone_state(
                zone_name,
                sync_token=str(final_token) if final_token else None,
                total_remote_count=max(total, synced),
                initial_crawl_done=True,
            )

    def _queue_fetches(self, *, tier: str, asset_ids: list[str], high_priority: bool) -> None:
        del high_priority
        with self._state_lock:
            for aid in asset_ids:
                self._cancelled_ids.discard(aid)
                key = (aid, tier)
                if key in self._inflight:
                    continue
                self._inflight.add(key)
                self._download_pool.submit(self._download_one, aid, tier)

    def _lookup_live_asset(self, asset_id: str, force_refresh: bool = False) -> tuple[str, Any] | None:
        if not force_refresh:
            with self._state_lock:
                found = self._live_assets.get(asset_id)
            if found is not None:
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

        # Fetch fresh signed URLs via CloudKit lookup when not in memory or after 4xx expiry.
        photo_fn = getattr(target_lib.all, "photo", None)
        if callable(photo_fn):
            try:
                fresh = photo_fn(asset_id)
                if fresh is not None:
                    with self._state_lock:
                        self._live_assets[asset_id] = (zone_name, fresh)
                    return (zone_name, fresh)
            except Exception as exc:
                self._log(f"Fresh record lookup failed for {asset_id}: {exc}")
        return None

    def _download_one(self, asset_id: str, tier: str) -> None:
        try:
            if self._stop_event.is_set():
                return
            with self._state_lock:
                if asset_id in self._cancelled_ids:
                    return

            info = self.db.lookup_asset_zone(asset_id) or {}
            filename = str(info.get("filename") or "")

            if tier == "thumb":
                cache_key = str(info.get("thumb_checksum") or f"icloud|{asset_id}")
                ext = "jpg"
                candidate_versions = ("thumb", "medium", "original")
            elif tier == "display":
                # Prefer Apple's edited JPEG derivative for viewer & clipboard.
                cache_key = str(info.get("edited_checksum") or f"icloud|{asset_id}")
                ext = "jpg"
                candidate_versions = ("adjusted", "fullsize", "medium", "original", "thumb")
            else:
                cache_key = str(info.get("original_checksum") or f"icloud|{asset_id}")
                ext = Path(filename).suffix.lstrip(".") or "heic"
                candidate_versions = ("original", "fullsize", "medium")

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
                return

            with self._state_lock:
                if asset_id in self._cancelled_ids:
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
        finally:
            with self._state_lock:
                self._inflight.discard((asset_id, tier))

    def _fetch_bytes_with_retry(self, asset_id: str, candidate_versions: tuple[str, ...]) -> bytes | None:
        for attempt in range(2):
            found = self._lookup_live_asset(asset_id, force_refresh=(attempt == 1))
            if found is None:
                return None
            _, asset = found
            versions = getattr(asset, "versions", {}) or {}
            chosen = next((v for v in candidate_versions if v in versions), None)
            if chosen is None and versions:
                chosen = next(iter(versions.keys()))
            if chosen is None:
                return None
            try:
                resp = asset.download(chosen)
                if resp is None:
                    return None
                return resp.content if hasattr(resp, "content") else bytes(resp)
            except Exception as exc:
                self._log(f"Asset download attempt {attempt + 1} failed ({asset_id}/{chosen}): {exc}")
                if attempt == 0:
                    continue
                return None
        return None
