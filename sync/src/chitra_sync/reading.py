"""The sidecar's reading of iCloud into the catalog: the crawl, changes/zone, Recently Deleted,
albums, Shared Albums, and the media, details and people passes.

CloudKitReading is part of SyncServer (server.py): a sync run's state, its locks, the catalog
and the session are SyncServer's, and SyncServer starts, stops and answers for each run.
"""

from __future__ import annotations

import collections
import gc
import threading
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from types import SimpleNamespace
from typing import Any, Callable, Iterable, Iterator, TypeVar
from urllib.parse import urlencode

import requests
from pyicloud.common.cloudkit.errors import status_of
from pyicloud.common.cloudkit.models import CKRecord, CKTombstoneRecord, CKZoneChangesZoneReq, CKZoneID, CKZoneIDReq
from pyicloud.exceptions import (
    PyiCloudAPIResponseException,
    PyiCloudAuthRequiredException,
    PyiCloudPCSTimeoutException,
)
from pyicloud.services.photos.constants import AlbumTypeEnum, DirectionEnum, SmartAlbumEnum
from pyicloud.services.photos.exceptions import PhotosAuthError, PhotosRateLimited
from pyicloud.services.photos.service import PhotoLibrary, SmartPhotoAlbum

from .db import (
    ALBUM_RELATIONS_ZONE_KEY,
    CACHE_TIER_DIRS,
    AlbumMemberRow,
    AlbumRow,
    AssetRow,
    ZoneState,
    face_crop_rel_path,
    sharded_rel_path,
)
from .downloader import PRIO_EAGER_NEWEST
from .records import (
    DETAIL_KEYS,
    FACES_KEYS,
    FACE_CROP_FILE_KEY,
    MEDIA_ANIMATED,
    MEDIA_KINDS_NOT_FROM_ASSET,
    MEDIA_KIND_KEYS,
    PEOPLE_KEYS,
    _asset_details,
    _asset_record_kinds,
    _asset_to_row,
    _cache_plan_for_info,
    _coerce_epoch_ms,
    _confirmed_faces,
    _decode_b64_text,
    _extract_master_ref_name,
    _extract_record_download_url,
    _face_crop_row,
    _field_val,
    _master_record_kinds,
    _parse_relation_record_name,
    _person_row,
)
from . import recording
from .redact import redact_text
from .shared_album_writes import caller_id, may_post
from .uploads import PERSONAL_ZONE
from .writes import RETRYABLE_RECORD_ERRORS, busy_code

_T = TypeVar("_T")

# Immediately prefetch thumbnails for the newest items as the first crawl page arrives
# so the initial viewport fills right away while older years backfill in the background.
EAGER_THUMB_PREFETCH = 80
CRAWL_PAGE_SIZE = 100
DB_COMMIT_BATCH_SIZE = 200
LOOKUP_BATCH_ASSETS = 25
PINNED_HEAD_ASSET_LIMIT = 80
SHARED_STREAM_CRAWL_PAGE_SIZE = 50  # _get_photos_at multiplies by 2 -> 100 items/request
USER_ALBUMS_SYNC_SENTINEL = "PrimarySync:AlbumMembers"
# "<zone>:RecentlyDeleted" is done while the catalog agrees with a complete listing of the
# zone's Recently Deleted and nothing has changed in the zone since (#24).
RECENTLY_DELETED_SENTINEL_SUFFIX = ":RecentlyDeleted"
ALBUM_RELATIONS_FLUSH_PAGES = 5
SHARED_STREAM_SYNC_SENTINEL = "SharedStream:v2"
GC_COLLECT_EVERY_PAGES = 20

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

# People (019). They exist only in the Personal Library's zone, and no index lists them.
PEOPLE_RECORD_TYPES = ("CPLPerson", "CPLFaceCrop")
# A people pass that fails to download this many crops stops there; a later sync goes on.
FACE_CROP_MAX_FAILURES = 3
# Bounded CDN reads, with catalog updates still on the sync thread.
FACE_CROP_IN_FLIGHT = 12


class _ExpiredAssetUrlError(RuntimeError):
    """Raised when an asset CDN URL returns 401/403/410 (signed URL expired, retry via lookup)."""


class _AssetHttpError(RuntimeError):
    """Any other HTTP error to an asset GET."""

    def __init__(self, status: int) -> None:
        super().__init__(f"HTTP {status} on asset GET")
        self.http_status = status  # not `status`, which callers read as a CloudKit request's


class _FaceCropSession(requests.Session):
    """A private, non-persisting CDN session. CloudKit/auth stay on pyicloud's session.

    Only the thread-safe transport pools are borrowed; headers and cookies are private.
    Signed CDN URLs do not update the account's session files. The captured sync owns
    these requests, including when the original SessionGuard is closed during a GET.
    """

    def __init__(self, original: requests.Session, stopped: Callable[[], bool]) -> None:
        super().__init__()
        super().close()  # discard our unused default adapters before borrowing the transport
        self.adapters = dict(original.adapters)
        self.headers = original.headers.copy()
        self.cookies = original.cookies.copy()
        self.params = dict(original.params)
        self.proxies = dict(original.proxies)
        for attr in ("auth", "cert", "verify", "trust_env", "max_redirects"):
            setattr(self, attr, getattr(original, attr))
        self._stopped = stopped

    def request_raw(self, method: str, url: str, **kwargs: Any) -> requests.Response:
        if self._stopped():
            raise InterruptedError("face crop reading stopped")
        response = self.request(method, url, **kwargs)
        if self._stopped():
            response.close()
            raise InterruptedError("face crop reading stopped")
        return response

    def close(self) -> None:
        # The owner closes its transport. Closing a worker must not close other downloads.
        self.adapters.clear()


def _all_photos(lib: Any) -> Any:
    """The library's All Photos album, built as pyicloud builds it, without the request.

    pyicloud's ``lib.all`` lists every album of the personal library first, folders
    included, only to find this one (#266). The album listing belongs to the album sync,
    where its failure costs the albums and not the photos.
    """
    if not isinstance(lib, PhotoLibrary):  # a stand-in, whose album costs nothing
        return lib.all
    spec = lib.SMART_ALBUMS[SmartAlbumEnum.ALL_PHOTOS]
    return SmartPhotoAlbum(lib, name=SmartAlbumEnum.ALL_PHOTOS, obj_type=spec.obj_type, list_type=spec.list_type,
                           direction=spec.direction, client=lib._client, zone_id=lib.zone_id,
                           query_filters=list(spec.query_filters) or None)


def _recently_deleted(lib: Any) -> Any:
    """The library's Recently Deleted album (CPLAssetAndMasterDeletedByExpungedDate), built
    like ``_all_photos`` without listing the albums; None for a stand-in without one."""
    if not isinstance(lib, PhotoLibrary):
        return getattr(lib, "recently_deleted", None)
    spec = lib.SMART_ALBUMS[SmartAlbumEnum.RECENTLY_DELETED]
    return SmartPhotoAlbum(lib, name=SmartAlbumEnum.RECENTLY_DELETED, obj_type=spec.obj_type,
                           list_type=spec.list_type, direction=spec.direction, client=lib._client,
                           zone_id=lib.zone_id, query_filters=list(spec.query_filters) or None)


def _make_zone_id_req(zone_id: Any, fallback_zone_name: str = "") -> CKZoneIDReq:
    if isinstance(zone_id, CKZoneIDReq):
        return zone_id
    if isinstance(zone_id, dict):
        return CKZoneIDReq(**zone_id)
    return CKZoneIDReq(zoneName=str(zone_id or fallback_zone_name))


def _records_gone(lib: Any, zone_name: str, names: list[str]) -> dict[str, bool]:
    """Whether iCloud says each record, looked up by name, is deleted or doesn't exist. Raises
    if the library can't look records up; a name without a clear answer (busy, say) is left out."""
    client = _all_photos(lib)._client
    zone_id = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
    gone: dict[str, bool] = {}
    per_request = 2 * LOOKUP_BATCH_ASSETS  # as many names as an asset lookup sends
    for start in range(0, len(names), per_request):
        response = client.lookup(record_names=names[start:start + per_request], zone_id=zone_id)
        for rec in getattr(response, "records", None) or ():
            name, error = str(getattr(rec, "recordName", "")), getattr(rec, "serverErrorCode", None)
            if (getattr(rec, "deleted", False) is True  # a tombstone
                    or error == "NOT_FOUND"
                    or _field_val(rec, "isDeleted", 0) or _field_val(rec, "isExpunged", 0)):
                gone[name] = True
            elif not error:
                gone[name] = False
    return gone


def _zone_changes(lib: Any, since: str) -> Iterator[tuple[str, str, bool, bool, str]]:
    """The zone's changes/zone delta after ``since``, a record at a time: its name, its type
    ("" for a tombstone), whether it is deleted, whether it is the Personal Library's stand-in
    for a Shared Library photo (``isSparsePrivateRecord``, #793), and its page's token.

    pyicloud's ``lib.iter_changes`` reads the same pages but drops the records' fields. Like it,
    this leaves out a page's error entries and sets ``lib.current_sync_token`` to each page's
    token as the page arrives, an empty page's too.
    """
    pages = _all_photos(lib)._client.iter_changes(zone_req=CKZoneChangesZoneReq(
        zoneID=CKZoneID(**lib.zone_id), syncToken=since, reverse=False))
    for page in pages:
        token = page.syncToken
        lib.current_sync_token = token
        for rec in page.records:
            if isinstance(rec, CKTombstoneRecord):
                yield rec.recordName, "", True, False, token
            elif isinstance(rec, CKRecord):
                yield (rec.recordName, rec.recordType, bool(rec.deleted),
                       bool(_field_val(rec, "isSparsePrivateRecord", 0)), token)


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
    # pyicloud wraps every request error, so a bare one comes from reading a download's
    # body. Its text holds byte counts ("IncompleteRead(4014 bytes read...") that look like a 401.
    if isinstance(exc, (_ExpiredAssetUrlError, requests.RequestException)):
        return False
    if isinstance(exc, (PyiCloudAuthRequiredException, PhotosAuthError)):
        return True
    # The HTTP status before pyicloud's text, which says "Authentication required for Account."
    # for a 409, 421 or 500 alike. CloudKit's 409 is a busy zone or a conflicting write (#267),
    # and a 5xx a failure of Apple's servers (#314): neither is the session.
    status = getattr(exc, "status", None)
    if status is None and isinstance(exc, PyiCloudAPIResponseException):
        status = status_of(exc)  # a request outside the Photos client: the session's own error
    if status == 409 or (isinstance(status, int) and status >= 500) or busy_code(exc):
        return False
    msg = str(exc).lower()
    return "401" in msg or "authentication" in msg or "unauthorized" in msg


def _is_refusal(exc: Exception) -> bool:
    """iCloud refused the session a request went out under: expired, or blocked by ADP."""
    return isinstance(exc, PyiCloudPCSTimeoutException) or _is_auth_error(exc)


def _sync_error_text(exc: Exception, *, retried: bool = True) -> str:
    """What a sync error tells the user. pyicloud words a 409 or 5xx as "Authentication required",
    so a server or busy error gets our wording (#337); any other error keeps its own text.
    `retried`: whether the next sync runs the operation again."""
    status = getattr(exc, "status", None)
    if status is None and isinstance(exc, PyiCloudAPIResponseException):
        status = status_of(exc)
    if status == 409 or (isinstance(status, int) and status >= 500):
        again = " Chitra will try again at the next sync." if retried else ""
        return f"iCloud had a server problem ({status}).{again}"
    return str(exc)


def _is_transient_error(exc: Exception) -> bool:
    """iCloud was unreachable, overloaded or throttling: says nothing about our sync token."""
    status = getattr(exc, "status", None)
    return (
        isinstance(exc, PhotosRateLimited)
        or busy_code(exc) is not None
        # CloudKit's 409 is a busy or conflicting zone, never a stale token (that is a 400).
        or status == 409
        or (isinstance(status, int) and status >= 500)
        # pyicloud reports "no answer at all" as a PhotosApiError without a status.
        or isinstance(exc.__cause__, (requests.ConnectionError, requests.Timeout))
    )


class CloudKitReading:
    """SyncServer's reading of iCloud: what a sync run reads, and how it goes into the catalog."""

    def _batch_lookup_assets(
        self,
        lib: Any,
        zone_name: str,
        items: list[tuple[str, str | None]],
        *,
        pin: bool = False,
        cache: bool = True,
        strict: bool = False,
    ) -> dict[str, Any]:
        """O(1) batched CloudKit records/lookup replacing slow lib.all._get_photo() scans.

        For each ``(asset_id, master_id)`` pair:
        - When ``master_id`` is known, look up ``[asset_id, master_id]`` together in chunks of
          25 assets (50 recordNames per RPC).
        - When ``master_id`` is unknown, batch-lookup ``[asset_id]`` first, extract
          ``fields.get_value("masterRef").recordName``, then batch-lookup the ``CPLMaster``
          records in chunks of 25 assets.

        A failed lookup is logged and its assets are missing from the result, except an
        auth error, which is raised. With ``strict`` every failure is raised: the caller
        needs to tell "not in iCloud any more" from "could not ask".
        """
        if not items:
            return {}

        all_album = _all_photos(lib)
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

        def _lookup(names: list[str]) -> list[Any]:
            resp = client.lookup(record_names=names, zone_id=zone_id_req)
            records = list(getattr(resp, "records", None) or [])
            if strict:
                # CloudKit can throttle single records inside a successful response.
                for rec in records:
                    code = getattr(rec, "serverErrorCode", None)
                    if code in RETRYABLE_RECORD_ERRORS:
                        raise PhotosRateLimited(f"records/lookup: {code}")
            return records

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
                records = _lookup(rec_names)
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
                    _store_processed(records + _lookup(extra_masters))
            except Exception as exc:
                if strict or _is_auth_error(exc):
                    raise
                self._log(f"Batched records/lookup failed in {zone_name}: {exc}")

        # 2. Unknown master_id (e.g. incremental changes/zone): lookup assets, read masterRef, lookup masters.
        for start in range(0, len(unknown_ids), LOOKUP_BATCH_ASSETS):
            if self._stop_event.is_set():
                break
            chunk_ids = unknown_ids[start : start + LOOKUP_BATCH_ASSETS]
            try:
                asset_records = _lookup(chunk_ids)
                master_names: list[str] = []
                seen_m: set[str] = set()
                for rec in asset_records:
                    mname = _extract_master_ref_name(rec)
                    if mname and mname not in seen_m:
                        seen_m.add(mname)
                        master_names.append(mname)
                if not master_names:
                    continue
                _store_processed(asset_records + _lookup(master_names))
            except Exception as exc:
                if strict or _is_auth_error(exc):
                    raise
                self._log(f"Two-step records/lookup failed in {zone_name}: {exc}")

        return found

    def _upsert_asset_batch(self, rows: list[AssetRow], **kwargs: Any) -> tuple[int, int]:
        began = recording.clock()
        if began:
            self.db.take_wait_ms()  # this batch's own: none left from an earlier transaction of this thread
        try:
            return self._upsert_rows(rows, **kwargs)
        finally:
            if began:
                recording.timed("write", began, rows=len(rows), wait_ms=self.db.take_wait_ms())

    def _upsert_rows(self, rows: list[AssetRow], **kwargs: Any) -> tuple[int, int]:
        # Serialize only the short catalog transaction, never a network request.
        with self._favorite_lock:
            if posts := [(r.zone_name.removeprefix("SharedStream:"), r.asset_id) for r in rows
                         if r.source_id == "icloud_shared"]:
                gone = set(self.db.removed_here(posts, "icloud_shared"))  # a stale listing still has these
                rows = [r for r in rows if r.source_id != "icloud_shared"
                        or (r.zone_name.removeprefix("SharedStream:"), r.asset_id) not in gone]
            for row in rows:
                if row.source_id == "icloud":
                    key = (row.zone_name, row.asset_id)
                    value = self._favorite_overrides.get(key)
                    if value is not None:
                        row.is_favorite = value
                    if key in self._deleted_overrides:
                        row.is_deleted = True
                        row.in_recently_deleted = True  # a delete iCloud just confirmed (#24)
            return self.db.upsert_asset_batch(rows, **kwargs)

    def _yielded(self) -> bool:
        """Whether the run's passes give way to a sync queued meanwhile, so end short."""
        return self._sync_backfilling and self._sync_next_mode is not None

    def _ended_short(self) -> None:
        """The running zone step gives up before its work is done, with no stop or failure of the
        sync to say so (a failed lookup it leaves to the next sync, say): its time is no step's."""
        self._step_short = True

    def _zone_step(self, how: str, zone_name: str, step: Callable[..., _T], *args: Any, **kwargs: Any) -> _T:
        """One step of a run for one zone, timed in the recording. One that raised, ended short
        (_ended_short, or a delta not read to its end), or that the run's stop or failure cut short,
        or a pass that gave way to a queued sync, is marked ``complete: false``: its time isn't the
        step's."""
        began = recording.clock()
        seen, failure, complete = self._run_seen, self._sync_failure, False
        self._step_short = False
        try:
            result = step(*args, **kwargs)
            short = self._step_short or (how == "changes" and not self._delta_read_to_end)
            complete = (not short and not self._sync_stopping() and self._sync_failure == failure
                        and not self._yielded())
            return result
        finally:
            recording.timed("zone", began, zone=zone_name, how=how, seen=self._run_seen - seen,
                            complete=None if complete else False)

    def _run_sync_steps(self, mode: str) -> None:
        with self._favorite_lock:
            self._favorite_sync_active = True
            self._favorite_overrides.clear()
            self._deleted_overrides.clear()
        self._sync_failure = ""
        self._albums_listed = True
        self._sync_told = False
        try:
            # Before the first request: a sign-in during this sync opens a newer session.
            self._sync_session = self._current_session()
            try:
                # The libraries may be a sign-in's since: this sync's requests are their session's.
                libs, shared_lib, self._sync_session = self._session_libraries(force_refresh=True)
            except Exception as exc:
                # A failed discovery names its session too: the sync failed under that one.
                self._sync_session = getattr(exc, "chitra_session", self._sync_session)
                if not self._sync_lost_session(exc):
                    self._sync_failed("network", f"Sync discovery failed: {_sync_error_text(exc)}")
                    self._tell_outcome(ok=False)
                return
            if self._scope_unlisted is not None and ("root" not in libs or (
                    not any(key.startswith("shared:") for key in libs) and self.db.has_shared_library())):
                self._sync_failure = redact_text(f"Sync discovery failed: {_sync_error_text(self._scope_unlisted)}")

            albums_need_sync = mode == "full"
            has_shared_library = False
            primary_zone_lib: tuple[str, Any] | None = None
            crawled_zones: list[tuple[str, Any, ZoneState]] = []

            zones: list[tuple[str, Any, ZoneState | None]] = []
            for lib_key, lib in libs.items():
                if self._sync_stopping():
                    return
                zone_id = getattr(lib, "zone_id", None)
                zone_name = str(zone_id["zoneName"]) if isinstance(zone_id, dict) and "zoneName" in zone_id else str(lib_key)
                is_shared = zone_name.startswith("SharedSync") or getattr(lib, "scope", "") == "shared-library"
                has_shared_library = has_shared_library or is_shared
                if primary_zone_lib is None and not is_shared:
                    primary_zone_lib = (zone_name, lib)
                zones.append((zone_name, lib, self.db.get_zone_state(zone_name)))

            # On first/full/interrupted sync, publish navigation before the first
            # photo request. Reuse the listing unless a zone delta invalidates it.
            # Members owed on a crawled catalog wait until after the photos (#640).
            initial_sync = mode == "full" or any(
                state is None or not state.initial_crawl_done for _, _, state in zones
            )
            discover_user_first = initial_sync or self.db.count_active_albums("icloud") == 0
            user_albums = None
            if discover_user_first and primary_zone_lib is not None:
                user_albums = self._zone_step("albums_listed", primary_zone_lib[0], self._discover_user_albums,
                                              *primary_zone_lib)
            if self._sync_stopping() or not self._auth_ready.is_set():
                return
            shared_state = self.db.get_zone_state(SHARED_STREAM_SYNC_SENTINEL, source_id="icloud_shared")
            discover_shared_first = initial_sync or shared_state is None or not shared_state.initial_crawl_done
            shared_albums = None
            if discover_shared_first and shared_lib is not None:
                shared_albums = self._zone_step("albums_listed", "shared_albums", self._discover_shared_albums,
                                                shared_lib)
            if self._sync_stopping() or not self._auth_ready.is_set():
                return

            every_zone_read = bool(zones)
            for zone_name, lib, state in zones:
                if self._sync_stopping():
                    return
                if mode != "full" and state and state.initial_crawl_done and state.sync_token:
                    ok, inc_albums_dirty = self._zone_step(
                        "changes", zone_name, self._sync_zone_incremental,
                        zone_name, lib, state.sync_token, state.total_remote_count
                    )
                    if ok:
                        every_zone_read = every_zone_read and self._delta_read_to_end
                        if inc_albums_dirty:
                            albums_need_sync = True
                            # Album records can change after early discovery. Do
                            # not complete membership using that older snapshot.
                            # A listing that failed is not sent again before the next sync.
                            if user_albums is not None:
                                discover_user_first = False
                                user_albums = None
                        refreshed = self.db.get_zone_state(zone_name)
                        if refreshed and refreshed.initial_crawl_done:
                            crawled_zones.append((zone_name, lib, refreshed))
                        continue
                    self._log(f"Sync token stale for {zone_name}; falling back to newest-first crawl")

                self.db.upsert_zone_state(
                    USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                    initial_crawl_done=False,
                )
                self._recently_deleted_stale(zone_name)
                self.db.owe_people(zone_name)  # a crawl doesn't see what changed since the last token
                self.db.owe_faces(zone_name)
                self._zone_step("crawl", zone_name, self._crawl_zone_newest_first,
                                zone_name, lib, mode=mode, existing_state=state)
                refreshed = self.db.get_zone_state(zone_name)
                if refreshed and refreshed.initial_crawl_done:
                    crawled_zones.append((zone_name, lib, refreshed))
                every_zone_read = every_zone_read and bool(refreshed and refreshed.initial_crawl_done)
                albums_need_sync = True

            # Recently Deleted, for each zone that changed since its last complete listing.
            # Before the decision below, so the deletions a listing finds count with the
            # deltas' in one decision. A listing that fails records nothing and doesn't hold
            # the decision up: iCloud's index failing must not stop deletions for good.
            for zone_name, lib, _state in zones:
                if self._sync_stopping():
                    return
                self._zone_step("recently_deleted", zone_name, self._sync_recently_deleted, zone_name, lib)
            if self._sync_stopping():
                return

            # Deletions wait until here: only the whole run shows how many there are (F2.14).
            # Before the albums, whose counts and covers leave deleted photos out.
            if every_zone_read:
                self._settle_deletions()

            # What follows is not waited for, and its failures don't fail the sync: the next one reads that again.
            if not self._sync_stopping():
                if every_zone_read and not self._sync_failure:
                    self._photos_read()
                else:
                    self._photos_not_read()

            # Sync user iCloud Albums & folders (PrimarySync) when initial crawl ran,
            # album/container records changed, full sync was requested, no albums exist yet,
            # or a Shared Library account hasn't finished its cross-zone relation backfill.
            if not self._sync_stopping() and primary_zone_lib is not None:
                p_zone, p_lib = primary_zone_lib
                rel_state = self.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY) if has_shared_library else None
                relations_pending = has_shared_library and (
                    mode == "full" or rel_state is None or not rel_state.initial_crawl_done
                )
                members_state = self.db.get_zone_state(USER_ALBUMS_SYNC_SENTINEL)
                members_pending = members_state is None or not members_state.initial_crawl_done
                if discover_user_first:
                    if user_albums is not None:
                        self._zone_step(
                            "albums", p_zone, self._sync_user_albums,
                            p_zone, p_lib, has_shared_library=has_shared_library, mode=mode,
                            discovered=user_albums,
                        )
                elif albums_need_sync or relations_pending or members_pending:
                    self._zone_step(
                        "albums", p_zone, self._sync_user_albums,
                        p_zone, p_lib, has_shared_library=has_shared_library, mode=mode
                    )

            if not self._sync_stopping() and shared_lib is not None:
                if not discover_shared_first:
                    self._zone_step("albums", "shared_albums", self._sync_shared_albums, shared_lib, mode=mode)
                elif shared_albums is not None:
                    self._zone_step("albums", "shared_albums", self._sync_shared_albums, shared_lib, mode=mode,
                                    discovered=shared_albums)

            # Recover any missing album cover thumbnails (user + shared) not yet on disk.
            if not self._sync_stopping():
                self._queue_missing_album_covers()
            self._albums_read()
            # Shared Library photos whose add waits for iCloud (#686): the photos and albums are current,
            # and the discovery listed every library (one it left out may be where a photo went).
            if (every_zone_read and not self._sync_failure and self._albums_listed and self._scope_unlisted is None
                    and not self._sync_stopping()):
                self._add_waiting()

            # Media types, then details, for zones crawled before they were stored
            # (migrations 008 and 017). Media types first: the sidebar counts them.
            # Then the people (019), for a new library and whenever some changed. Last the faces
            # confirmed in photos (020), for a new library and whenever photos changed.
            owe_kinds = [zone for zone in crawled_zones if not zone[2].media_kinds_backfilled]
            owe_details = [zone for zone in crawled_zones if not zone[2].details_backfilled]
            owe_people = [zone for zone in crawled_zones if zone[0] == PERSONAL_ZONE
                          and (self._face_crops_lost(zone[0]) or not zone[2].people_backfilled)]
            owe_faces = [zone for zone in crawled_zones if zone[0] == PERSONAL_ZONE and not zone[2].faces_backfilled]
            if (owe_kinds or owe_details or owe_people or owe_faces) and not self._sync_stopping():
                with self._state_lock:
                    self._sync_backfilling = True
                # The library is up to date: the UI must not show it syncing for this. It hears
                # first what goes on, so that it doesn't show nothing running in between.
                self._flush_catalog_batch()
                passes = [
                    ("media_types", self._backfill_zone_media_kinds, owe_kinds,
                     [(name, state.media_kinds_backfill_rowid) for name, _, state in owe_kinds]),
                    ("details", self._backfill_zone_details, owe_details,
                     [(name, state.details_backfill_rowid) for name, _, state in owe_details]),
                    ("people", self._backfill_people, owe_people, []),
                    ("faces", self._backfill_faces, owe_faces, []),
                ]
                idle = False
                for phase, backfill, owed, counted in passes:
                    if not owed:
                        continue
                    self._begin_background(phase, counted)
                    if not idle:
                        self._emit_sync_progress("", 0, 0, "idle", force=True)
                        idle = True
                    for zone in owed:
                        self._zone_step(phase, zone[0], backfill, *zone)
                    self._flush_catalog_batch()  # the details pass sends none and can take hours
        finally:
            with self._favorite_lock:
                self._favorite_sync_active = False
                self._favorite_overrides.clear()
                self._deleted_overrides.clear()
            # The UI reloads on the idle transition; never leave coalesced changes behind it.
            self._flush_catalog_batch()
            self.db.checkpoint()
            self._emit_sync_progress("", 0, 0, "idle", force=True)

    def _sync_failed(self, code: str, message: str) -> None:
        self._sync_failure = redact_text(message)
        self._emit({"event": "error", "code": code, "reason": "sync_failed", "message": self._sync_failure})

    # ------------------------------------------------------------------
    # changes/zone
    # ------------------------------------------------------------------
    def _sync_zone_incremental(
        self, zone_name: str, lib: Any, sync_token: str, known_total: int
    ) -> tuple[bool, bool]:
        """Apply one changes/zone delta in bounded steps.

        Changes are applied as they stream in, CHANGES_APPLY_CHUNK changed assets
        (looked up, converted, upserted, released) and TOMBSTONE_APPLY_CHUNK
        tombstones at a time, so memory and write-lock hold times don't grow with
        the delta. Whenever every change up to the end of a changes/zone page has
        been applied, that page's sync token is saved, so a delta interrupted after
        hours resumes there instead of starting over.

        Returns ``(ok, albums_dirty)``. ``ok`` is False only when the sync token is
        unusable and the zone must be crawled again. A delta that could not be read or
        applied is reported to the UI, keeps its token and is retried by the next sync.

        Deletions are only recorded, before the token moves past them; _run_sync settles them
        once every zone is read. ``_delta_read_to_end`` says whether this one was.

        A live stand-in of a Shared Library photo in the Personal Library's zone is not looked
        up: it holds no photo. Apple's devices keep changing them, so in a library of mostly
        Shared Library photos they are most of the delta (#793). Their tombstones are applied.
        """
        self._delta_read_to_end = False
        self._emit_sync_progress(zone_name, 0, known_total, "changes", force=True)

        changed: dict[str, None] = {}  # insertion-ordered set of changed asset ids
        # Live stand-ins of Shared Library photos (#793) read since the last flush: no lookup
        # would find a photo in them, but the zone changed all the same.
        stand_ins = 0
        dead_assets: list[str] = []
        dead_masters: list[str] = []
        stats = {"upserted": 0, "deleted": 0, "applied": 0}
        eager: list[tuple[int, str]] = []
        safe_token: str | None = None  # every change up to this token has been read
        records_read = 0
        albums_dirty = False
        album_ids = self.db.get_album_sync_tags("icloud")
        # Albums whose members to read again. Stored with each flush, so before the token
        # moves past the changes that named them. None: every album.
        reread: set[str] | None = set()
        people_changed = False

        def _flush() -> None:
            nonlocal reread, people_changed, stand_ins
            if people_changed:  # stored before the token moves past them; read after the sync
                self.db.owe_people(zone_name)
                people_changed = False
            if reread is None or reread:
                self.db.mark_album_members_pending(reread)
                reread = set()
            if changed or stand_ins or dead_assets or dead_masters:
                self._recently_deleted_stale(zone_name)
            if zone_name == PERSONAL_ZONE and (changed or stand_ins or dead_assets):
                # Before the token moves past them, like the people. A stand-in holds the faces
                # of its Shared Library photo.
                self.db.owe_faces(zone_name)
            stats["applied"] += stand_ins
            stand_ins = 0
            if changed:
                ids = list(changed)
                known = self.db.lookup_assets_zone_batch(ids)
                items = [(rid, (known.get(rid) or {}).get("master_id") or None) for rid in ids]
                resolved = self._batch_lookup_assets(lib, zone_name, items, cache=False, strict=True)
                rows: list[AssetRow] = []
                for rid in ids:
                    asset = resolved.pop(rid, None)
                    if asset is None:
                        recording.skipped(self._run_skips, "CPLAsset", "not_found", rid)
                        continue
                    try:
                        rows.append(_asset_to_row(asset, zone_name))
                    except Exception as exc:
                        self._log(f"Skipping malformed changed record {rid}: {exc}")
                        recording.skipped(self._run_skips, "CPLAsset", type(exc).__name__, rid, str(exc))
                resolved.clear()
                # An album's listing leaves deleted and hidden photos out, so an album read
                # meanwhile lost this one, and no album change comes with its return.
                if self.db.any_photo_not_live(r.asset_id for r in rows if not r.is_deleted and not r.is_hidden):
                    self.db.mark_album_members_pending()
                for start in range(0, len(rows), DB_COMMIT_BATCH_SIZE):
                    u, d = self._upsert_asset_batch(rows[start : start + DB_COMMIT_BATCH_SIZE])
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
                # Only now: a failure above must leave the changes pending.
                changed.clear()
            if dead_assets or dead_masters:
                # After the upserts: a record changed and then deleted in one delta ends deleted.
                self.db.record_deletions(zone_name, dead_assets, dead_masters)
                # A deletion doesn't say what it was. People go when their own reading gets to
                # it: by then it knows of any crop that moved to someone else before.
                if zone_name == PERSONAL_ZONE and any(self.db.people_named(dead_assets)):
                    self.db.owe_people(zone_name)
                stats["applied"] += len(dead_assets) + len(dead_masters)
                dead_assets.clear()
                dead_masters.clear()
            self._emit_sync_progress(zone_name, stats["applied"], known_total, "changes")

        def _checkpoint(token: str | None) -> None:
            # A shutdown cuts lookups short, so the last flush may not have applied everything.
            if token and token != sync_token and not self._stop_event.is_set():
                self.db.save_sync_token(zone_name, token)

        try:
            # Only a token seen during this iteration can become safe: before the first record
            # lib.current_sync_token may hold one from an unrelated query.
            page_token: str | None = None
            for rec_name, rec_type, deleted, sparse, tok in _zone_changes(lib, sync_token):
                if self._sync_stopping():
                    return (True, albums_dirty)
                if tok != page_token:
                    # A new page started: every record of page_token's page has been read.
                    if page_token is not None:
                        safe_token = page_token
                    page_token = tok
                records_read += 1
                self._run_seen += 1
                if not rec_name:
                    continue
                # A deletion carries no record type: recognise album records by their name.
                if rec_type in ("CPLAlbum", "CPLContainerRelation") or (
                    deleted and not rec_type and (rec_name in album_ids or _parse_relation_record_name(rec_name))
                ):
                    if not albums_dirty:
                        self.db.upsert_zone_state(
                            USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                            initial_crawl_done=False,
                        )
                        self._recently_deleted_stale(zone_name)  # any change in the zone
                    albums_dirty = True
                    # A photo joining or leaving an album changes only their relation, not the
                    # album's record or its change tag. The relation's name has the album's id.
                    relation = _parse_relation_record_name(rec_name)
                    if rec_type == "CPLContainerRelation" and relation is None:
                        reread = None
                    elif reread is not None:
                        reread.add(relation[1] if relation else rec_name)
                    continue
                if deleted:
                    if rec_type == "CPLMaster":
                        dead_masters.append(rec_name)
                    else:
                        dead_assets.append(rec_name)
                elif sparse and rec_type == "CPLAsset":
                    stand_ins += 1  # it has no master: a lookup would find no photo (#793)
                elif rec_type in ("CPLAsset", ""):
                    changed[rec_name] = None
                elif rec_type in PEOPLE_RECORD_TYPES:
                    people_changed = True
                if (len(changed) + stand_ins >= CHANGES_APPLY_CHUNK
                        or len(dead_assets) + len(dead_masters) >= TOMBSTONE_APPLY_CHUNK):
                    # Flushes always run before the current record joins a new page,
                    # but the records collected so far may span the page boundary, so
                    # only safe_token (the previous page) can be checkpointed.
                    _flush()
                    _checkpoint(safe_token)
            _flush()
            if self._stop_event.is_set():
                return (True, albums_dirty)
        except Exception as exc:
            refused: Exception | None = exc if _is_refusal(exc) else None
            if refused is None:
                self._log(f"Incremental sync failed for {zone_name} after {records_read} change(s): {exc}")
            if records_read:
                # The token was good. Keep what was read, checkpoint the last page read in
                # full, and let the next sync continue from there.
                try:
                    _flush()
                    _checkpoint(safe_token)
                except Exception as flush_exc:
                    if _is_refusal(flush_exc):
                        refused = refused or flush_exc
                    else:
                        self._log(f"Could not apply partial delta for {zone_name}: {flush_exc}")
            self._flush_catalog_batch()
            if self._sync_lost_session(refused or exc):
                return (True, albums_dirty)
            # Failing before the first record may mean a stale token: fall back to the
            # newest-first crawl. It adds to the rows already here and
            # removes none, so what was deleted since that token stays visible.
            if not records_read and not _is_transient_error(exc):
                return (False, albums_dirty)
            self._sync_failed("network", f"Sync error: {_sync_error_text(exc)}")
            return (True, albums_dirty)

        latest_token = getattr(lib, "current_sync_token", None) or sync_token
        self.db.upsert_zone_state(
            zone_name,
            sync_token=str(latest_token),
            total_remote_count=self.db.count_zone_assets(zone_name),
            initial_crawl_done=True,
        )
        self._delta_read_to_end = True
        self._flush_catalog_batch()

        if eager:
            eager.sort(reverse=True)
            self._downloader.queue_fetches(
                tier="thumb",
                asset_ids=[aid for _, aid in eager],
                priority=PRIO_EAGER_NEWEST,
                order_ms={aid: ms for ms, aid in eager},
            )
        return (True, albums_dirty)

    # ------------------------------------------------------------------
    # Recently Deleted (#24)
    # ------------------------------------------------------------------
    def _recently_deleted_stale(self, zone_name: str) -> None:
        """The zone changed: its Recently Deleted is listed again by this or a later sync."""
        key = zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX
        state = self.db.get_zone_state(key)
        if state is None or state.initial_crawl_done:
            self.db.upsert_zone_state(key, sync_token=None, total_remote_count=0, initial_crawl_done=False)

    def _sync_recently_deleted(self, zone_name: str, lib: Any) -> None:
        """List the zone's Recently Deleted and make the catalog agree, if the zone changed.

        The crawl reads an index without deleted photos, and a delta only reports what
        changed since its token, so photos deleted before the first crawl, or during a
        stale token, reach the catalog only through this listing. It also settles which
        deleted rows iCloud still holds: the rest leave the view (never the catalog).

        All or nothing: the listing is read to its end (an empty page) before anything is
        written. A failed, refused, interrupted or odd listing (a record that isn't
        deleted, or can't be parsed) changes nothing and is read again by the next sync.
        """
        key = zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX
        state = self.db.get_zone_state(key)
        if state is not None and state.initial_crawl_done:
            return
        # An unfinished crawl resumes from the oldest row it stored (zone_crawl_frontier_ms):
        # until it is done, every row of the zone must be the crawl's.
        crawl = self.db.get_zone_state(zone_name)
        if crawl is None or not crawl.initial_crawl_done:
            return
        album = _recently_deleted(lib)
        get_at = getattr(album, "_get_photos_at", None)
        if not callable(get_at):
            return
        rows: dict[str, AssetRow] = {}
        token = getattr(lib, "current_sync_token", None)
        try:
            offset = 0
            while True:
                if self._sync_stopping():
                    return
                page = 0
                known = len(rows)
                for asset in get_at(offset, DirectionEnum.ASCENDING, CRAWL_PAGE_SIZE):
                    page += 1
                    row = _asset_to_row(asset, zone_name)
                    if not row.asset_id or not row.is_deleted:
                        raise ValueError("a listed record is not a deleted asset")
                    rows[row.asset_id] = row
                if not page:
                    break
                if len(rows) == known:  # the index ignored the rank: this would never end
                    raise ValueError("a page repeated records already listed")
                offset += page
            # An index can be behind its records: a photo restored a moment ago may still be
            # listed. Before a listed photo that is live here is reported deleted, its record
            # is read by name, as a delta reads it, and that record decides. Usually none is.
            live = self.db.live_assets_without_recorded_deletion(rows)
            if live:
                fresh = self._batch_lookup_assets(lib, zone_name, list(live.items()), cache=False, strict=True)
                for asset_id in live:
                    if asset_id not in fresh:
                        raise ValueError("a listed photo's record could not be read")
                    row = _asset_to_row(fresh[asset_id], zone_name)
                    if row.is_deleted:
                        rows[asset_id] = row
                    else:
                        del rows[asset_id]  # live in iCloud: the index has yet to catch up
        except Exception as exc:
            if not self._sync_lost_session(exc):
                self._log(f"Recently Deleted listing failed for {zone_name}; nothing changed: {exc}")
            self._ended_short()
            return
        finally:
            # A query moves the library's token; the zone's saved position is the delta's.
            try:
                lib.current_sync_token = token
            except Exception:
                pass
        if self._sync_stopping():  # paused during the last request: an interrupted listing
            return
        with self._favorite_lock:
            keep = [aid for zone, aid in self._deleted_overrides if zone == zone_name]
            changed = self.db.apply_recently_deleted_listing(zone_name, rows.values(), keep=keep)
        self.db.upsert_zone_state(key, sync_token=None, total_remote_count=len(rows), initial_crawl_done=True)
        self._note_catalog_change(0, changed, 0)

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
            # What changed in the albums before this token is unknown. A resumed crawl keeps its
            # token, so the deltas after it name every album changed since one was read.
            self.db.mark_album_members_pending()

        all_album = _all_photos(lib)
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
            upserted, dels = self._upsert_asset_batch(
                pending_rows,
                zone_name=zone_name,
                crawl_offset=commit_offset,
            )
            pending_rows.clear()
            self._note_catalog_change(upserted, 0, dels)
            if pending_eager:
                self._downloader.queue_fetches(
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
                if not self._sync_lost_session(exc):
                    code = "rate_limited" if isinstance(exc, PyiCloudAPIResponseException) else "network"
                    self._sync_failed(code, f"Crawl error: {_sync_error_text(exc)}")
                return None
            self._run_seen += len(raw)
            page: list[tuple[AssetRow, Any]] = []
            for asset in raw:
                try:
                    page.append((_asset_to_row(asset, zone_name), asset))
                except Exception as exc:
                    self._log(f"Skipping malformed asset in {zone_name}: {exc}")
                    recording.skipped(self._run_skips, "CPLAsset", type(exc).__name__,
                                      str(getattr(asset, "id", "") or ""), str(exc))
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

        while not skip_backfill and not self._sync_stopping():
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

        if not self._sync_stopping():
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
                # A resumed pre-upgrade crawl holds rows the old parser stored without
                # kinds or details. Finishing later pages must not discard their repair.
                media_kinds_backfilled=not (existing_state and not existing_state.media_kinds_backfilled),
                details_backfilled=not (existing_state and not existing_state.details_backfilled),
            )
            if rewinds:
                self._log(f"Crawl of {zone_name} rewound {rewinds} time(s) over remote deletions")

    # ------------------------------------------------------------------
    # iCloud User Albums & Folders (CPLAlbum + CPLContainerRelation)
    # ------------------------------------------------------------------
    def _discover_user_albums(
        self, zone_name: str, lib: Any,
    ) -> tuple[set[str], list[tuple[str, Any]], bool] | None:
        """Publish album/folder titles without waiting for photos or memberships.

        Also says whether the listing showed every album the catalog keeps."""
        if self._sync_stopping():
            return None
        # Discovery is not a completed membership sync. Keep interrupted/failed
        # work retryable even when the library's changes token has advanced.
        self.db.upsert_zone_state(
            USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
            initial_crawl_done=False,
        )
        self._emit_sync_progress(zone_name, 0, 0, "albums", force=True)
        root_sentinel = "----Root-Folder----"
        album_rows: list[AlbumRow] = []
        albums_to_populate: list[tuple[str, Any]] = []

        try:
            fetch_records = getattr(lib, "_fetch_album_records", None)
            convert_rec = getattr(lib, "_convert_record_to_album", None)
            if callable(fetch_records):
                raw_records = list(fetch_records() or [])
                seen_ids: set[str] = set()
                for idx, rec in enumerate(raw_records):
                    if self._sync_stopping():
                        return None
                    rec_id = str(
                        getattr(rec, "recordName", None)
                        or (rec.get("recordName") if isinstance(rec, dict) else "")
                        or ""
                    )
                    if not rec_id or rec_id == root_sentinel or rec_id in seen_ids:
                        continue
                    if bool(_field_val(rec, "isDeleted", False)):
                        continue
                    raw_type = _field_val(rec, "albumType", AlbumTypeEnum.ALBUM.value)
                    try:
                        atype = int(raw_type)
                    except (TypeError, ValueError):
                        atype = AlbumTypeEnum.ALBUM.value
                    if atype == AlbumTypeEnum.SMART_ALBUM.value:
                        continue
                    title = _decode_b64_text(_field_val(rec, "albumNameEnc", None))
                    if title is None:
                        continue
                    seen_ids.add(rec_id)
                    parent_raw = str(_field_val(rec, "parentId", "") or "")
                    parent_id = "" if parent_raw == root_sentinel else parent_raw
                    pos_raw = _field_val(rec, "position", idx)
                    try:
                        position = int(pos_raw)
                    except (TypeError, ValueError):
                        position = idx
                    sort_asc_raw = _field_val(rec, "sortAscending", 1)
                    sort_asc = int(sort_asc_raw) == 1 if sort_asc_raw is not None else True
                    change_tag = str(
                        getattr(rec, "recordChangeTag", None)
                        or (rec.get("recordChangeTag") if isinstance(rec, dict) else "")
                        or ""
                    )
                    mod_ms = (
                        _coerce_epoch_ms(_field_val(rec, "userModificationDate", None))
                        or _coerce_epoch_ms(_field_val(rec, "recordModificationDate", None))
                        or _coerce_epoch_ms(getattr(getattr(rec, "modified", None), "timestamp", None))
                    )
                    kind = "folder" if atype == AlbumTypeEnum.FOLDER.value else "album"
                    album_rows.append(
                        AlbumRow(
                            source_id="icloud",
                            album_id=rec_id,
                            zone_name=zone_name,
                            kind=kind,
                            title=title,
                            parent_id=parent_id,
                            position=position,
                            sort_ascending=sort_asc,
                            sync_tag=change_tag,
                            updated_epoch_ms=mod_ms,
                        )
                    )
                    if kind == "album" and callable(convert_rec):
                        converted = convert_rec(rec)
                        if converted is not None:
                            albums_to_populate.append((rec_id, converted))
            else:
                # Fallback for simplified libraries/mocks exposing lib.albums directly.
                raw_albums = getattr(lib, "albums", None)
                if raw_albums is None:
                    return None
                iter_vals = raw_albums.values() if isinstance(raw_albums, dict) else raw_albums
                for idx, alb in enumerate(iter_vals):
                    if self._sync_stopping():
                        return None
                    cls_name = type(alb).__name__
                    if cls_name == "SmartPhotoAlbum":
                        continue
                    aid = str(getattr(alb, "id", "") or "")
                    title = str(getattr(alb, "name", "") or "")
                    if not aid or aid == root_sentinel or not title:
                        continue
                    parent_raw = str(getattr(alb, "parent_id", "") or "")
                    parent_id = "" if parent_raw == root_sentinel else parent_raw
                    kind = "folder" if cls_name == "PhotoAlbumFolder" or bool(getattr(alb, "is_folder", False)) else "album"
                    mod_ms = _coerce_epoch_ms(getattr(alb, "_record_modification_date", None))
                    album_rows.append(
                        AlbumRow(
                            source_id="icloud",
                            album_id=aid,
                            zone_name=zone_name,
                            kind=kind,
                            title=title,
                            parent_id=parent_id,
                            position=int(getattr(alb, "position", idx) or idx),
                            sync_tag=str(getattr(alb, "record_change_tag", "") or ""),
                            updated_epoch_ms=mod_ms,
                        )
                    )
                    if kind == "album":
                        albums_to_populate.append((aid, alb))
        except Exception as exc:
            self._albums_listed = False  # this sync's albums aren't current
            if self._sync_lost_session(exc):
                return None
            # The albums wait for the next sync, which lists them again; the photos still sync.
            self._log(f"Album listing failed in {zone_name}: {exc}")
            self._ended_short()
            self._emit({"event": "error", "code": "network", "reason": "sync_failed",
                        "message": redact_text(f"Album sync error: {_sync_error_text(exc)}")})
            return None

        if self._sync_stopping():
            return None
        # The listing's index can lag an album by seconds, as it does one Chitra just created
        # (#272). An album it leaves out goes only once a lookup by name says it is gone.
        listed = {a.album_id for a in album_rows}
        unlisted = [aid for aid in self.db.get_album_sync_tags("icloud") if aid not in listed]
        gone: set[str] = set()
        if unlisted:
            try:
                answers = _records_gone(lib, zone_name, unlisted)
                gone = {aid for aid in unlisted if answers.get(aid)}
            except Exception as exc:
                if self._sync_lost_session(exc):
                    return None
                self._log(f"Album lookup failed in {zone_name}: {exc}")
                self._ended_short()
        if self._sync_stopping():
            return None
        changed = self.db.sync_albums_metadata("icloud", album_rows, gone=gone)
        if changed > 0:
            self._emit({"event": "albums_updated"})
        # Every album kept takes relations, the unlisted too: once listed, an album already
        # known gets no rewind. Ids of folders among them match no relation.
        active_album_ids = set(self.db.get_album_sync_tags("icloud"))
        # A listing can still show an album Chitra has deleted: the catalog didn't take it back.
        albums_to_populate = [(aid, album) for aid, album in albums_to_populate if aid in active_album_ids]
        return active_album_ids, albums_to_populate, set(unlisted) <= gone

    def _drop_added_members_gone(self, zone_name: str, lib: Any) -> bool | None:
        """Take the photos Chitra added out of the albums iCloud says they have left.

        An album's listing can leave out a photo whose relation iCloud stored (#303), so for a
        photo no listing has shown yet, the relation itself is looked up, as for an album (#272).
        Asked before the crawl, for every album at once: a photo added meanwhile is kept, and one
        removed meanwhile comes with another album change. Returns whether iCloud answered for
        all of them, or None if the session was lost.
        """
        awaiting = {f"{asset_id}-IN-{album_id}": (album_id, asset_id)
                    for album_id, asset_id in self.db.members_awaiting_listing()}
        if not awaiting:
            return True
        try:
            answers = _records_gone(lib, zone_name, list(awaiting))
        except Exception as exc:
            if self._sync_lost_session(exc):
                return None
            self._log(f"Album member lookup failed in {zone_name}: {exc}")
            self._ended_short()
            return False
        gone = [member for name, member in awaiting.items() if answers.get(name)]
        if self.db.merge_album_relations("icloud", [], gone)[0] > 0:
            self._emit({"event": "albums_updated"})
        return awaiting.keys() <= answers.keys()

    def _let_back_in(self, lib: Any, zone_name: str, members: Iterable[tuple[str, str]]) -> None:
        """Of the photos (album, asset) that iCloud just showed in the user's albums, let those that
        Chitra took out come back if they were added again on another device.

        What showed them may be older than the removal, or lag it, so their relations are looked up by
        name, which is never behind. Raises unless iCloud answers for each: what showed them then
        isn't stored, and the next sync reads it again.
        """
        removed = {f"{asset_id}-IN-{album_id}": (album_id, asset_id)
                   for album_id, asset_id in self.db.removed_here(members)}
        if not removed:
            return
        gone = _records_gone(lib, zone_name, list(removed))
        self.db.let_back_in([member for name, member in removed.items() if gone.get(name) is False])
        if len(gone) < len(removed):
            raise ValueError("iCloud didn't say whether photos taken out of an album were added again")

    def _sync_user_albums(
        self,
        zone_name: str,
        lib: Any,
        *,
        has_shared_library: bool = False,
        mode: str = "incremental",
        discovered: tuple[set[str], list[tuple[str, Any]], bool] | None = None,
    ) -> None:
        """Populate memberships after the top-level album structure is visible."""
        if self._sync_stopping():
            return
        if discovered is None:
            discovered = self._discover_user_albums(zone_name, lib)
        if discovered is None or self._sync_stopping():
            return
        active_album_ids, listed_albums, settled = discovered
        # Only the albums that changed since their members were read, so an interrupted pass goes
        # on where it stopped and one that keeps failing doesn't bring the others back.
        pending = self.db.albums_with_members_pending()
        albums_to_populate = [(aid, album) for aid, album in listed_albums if aid in pending]
        unchanged = [aid for aid, _album in listed_albums if aid not in pending]
        changed = 0
        cover_ids: list[str] = []

        if albums_to_populate:
            self._emit_sync_progress(zone_name, 0, len(albums_to_populate), "albums", force=True)

        # Until the listing shows every album kept, the next sync runs album sync again: the
        # change that brought this one (a deletion, photos added to an album the listing lags)
        # won't come again, and an album only a lookup kept had no members crawled. The same goes
        # for a photo Chitra added that iCloud gave no clear answer about.
        added_settled = self._drop_added_members_gone(zone_name, lib)
        if added_settled is None:
            return
        all_members_ok = settled and added_settled
        for idx, (album_id, album_obj) in enumerate(albums_to_populate):
            if self._sync_stopping():
                all_members_ok = False
                break
            try:
                members, extra_rows = self._crawl_album_members(album_obj, zone_name, source_id="icloud")
                self._let_back_in(lib, zone_name, ((album_id, m.asset_id) for m in members))
                if extra_rows:
                    for start in range(0, len(extra_rows), DB_COMMIT_BATCH_SIZE):
                        u, d = self._upsert_asset_batch(extra_rows[start : start + DB_COMMIT_BATCH_SIZE])
                        self._note_catalog_change(u, 0, d)
                n_chg, cover_id = self.db.replace_album_members(
                    "icloud",
                    album_id,
                    members,
                    only_replace_zone=zone_name if has_shared_library else None,
                )
                changed += n_chg
                if cover_id:
                    cover_ids.append(cover_id)
            except Exception as exc:
                all_members_ok = False
                if self._sync_lost_session(exc):
                    return
                self._log(f"Album member sync failed for {album_id}: {exc}")
                self._ended_short()
            self._emit_sync_progress(zone_name, idx + 1, len(albums_to_populate), "albums")

        if unchanged and not self._sync_stopping():  # a cover may have been deleted since
            changed += self.db.refresh_album_summaries("icloud", unchanged, self._sync_stopping)[0]
        if changed > 0:
            self._emit({"event": "albums_updated"})
        if cover_ids:
            self._downloader.queue_fetches(tier="thumb", asset_ids=cover_ids, priority=PRIO_EAGER_NEWEST)

        # For iCloud Shared Library accounts, PrimarySync's CPLContainerRelationLiveByAssetDate
        # index omits relations whose CPLAsset lives in SharedSync-*. Scan PrimarySync's
        # changes/zone with minimal desiredKeys (resumable & token-checkpointed) so all
        # Shared Library album memberships sync completely and update incrementally thereafter.
        if has_shared_library and active_album_ids and not self._sync_stopping():
            all_members_ok = self._sync_primary_album_relations(
                zone_name, lib, active_album_ids=active_album_ids, mode=mode
            ) and all_members_ok

        if all_members_ok and not self._sync_stopping():
            self.db.upsert_zone_state(
                USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                initial_crawl_done=True,
            )

    def _sync_primary_album_relations(
        self,
        zone_name: str,
        lib: Any,
        *,
        active_album_ids: set[str],
        mode: str = "incremental",
    ) -> bool:
        """Backfill or incrementally sync CPLContainerRelation records from PrimarySync changes/zone.

        False when that failed: the next sync then goes on from the saved token."""
        service = getattr(lib, "service", None)
        session = getattr(service, "session", None)
        endpoint = getattr(service, "service_endpoint", None)
        if session is None or not callable(getattr(session, "post", None)) or not endpoint:
            return True
        zone_id = getattr(lib, "zone_id", None)
        if not isinstance(zone_id, dict):
            return True

        state = self.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
        sync_token: str | None = None
        if mode != "full" and state is not None and state.sync_token:
            sync_token = state.sync_token

        params_dict = getattr(service, "params", None) or {}
        url = f"{endpoint}/changes/zone?{urlencode(params_dict)}" if params_dict else f"{endpoint}/changes/zone"

        pending_ops: dict[tuple[str, str], AlbumMemberRow | None] = {}
        pages_since_flush = 0
        pages_total = 0
        last_token = sync_token

        def _flush_relations(done: bool) -> None:
            nonlocal pages_since_flush
            upserts = [(cid, row) for (cid, _iid), row in pending_ops.items() if row is not None]
            deletes = [(cid, iid) for (cid, iid), row in pending_ops.items() if row is None]
            chg, covers = self.db.merge_album_relations("icloud", upserts, deletes)
            pending_ops.clear()
            self.db.upsert_zone_state(
                ALBUM_RELATIONS_ZONE_KEY,
                sync_token=last_token,
                total_remote_count=pages_total,
                initial_crawl_done=done,
            )
            pages_since_flush = 0
            if chg > 0:
                self._emit({"event": "albums_updated"})
            if covers:
                self._downloader.queue_fetches(
                    tier="thumb", asset_ids=list(covers.values()), priority=PRIO_EAGER_NEWEST
                )

        self._emit_sync_progress(zone_name, 0, 0, "albums", force=True)
        try:
            while not self._sync_stopping():
                zone_req: dict[str, Any] = {
                    "zoneID": zone_id,
                    "resultsLimit": 500,
                    "desiredKeys": [
                        "containerId",
                        "itemId",
                        "position",
                        "isKeyAsset",
                        "isDeleted",
                        "addedDate",
                    ],
                }
                if last_token:
                    zone_req["syncToken"] = last_token

                resp = session.post(
                    url,
                    json={"zones": [zone_req]},
                    headers={"Content-Type": "text/plain"},
                    timeout=(15, 60),
                )
                payload = resp.json() if hasattr(resp, "json") else resp
                zones = payload.get("zones") if isinstance(payload, dict) else None
                z = zones[0] if isinstance(zones, list) and zones else None
                if not isinstance(z, dict):
                    raise ValueError("a reply without a zone")  # not read: the next sync asks again
                if z.get("serverErrorCode"):
                    # Stale token on changes/zone -> restart cleanly from beginning once.
                    if last_token is not None:
                        self._log(
                            f"Album relation token stale ({z.get('serverErrorCode')}); resetting cursor"
                        )
                        last_token = None
                        pending_ops.clear()
                        continue
                    self._log(f"Album relation changes/zone error: {z.get('serverErrorCode')}")
                    self._ended_short()
                    return False

                for rec in z.get("records") or ():
                    if not isinstance(rec, dict):
                        continue
                    rname = str(rec.get("recordName") or "")
                    is_deleted = bool(rec.get("deleted", False))
                    rt = str(rec.get("recordType") or "")
                    if is_deleted:
                        parsed = _parse_relation_record_name(rname)
                        if parsed is not None:
                            item_id, container_id = parsed
                            if container_id in active_album_ids:
                                pending_ops[(container_id, item_id)] = None
                        continue
                    if rt != "CPLContainerRelation":
                        continue
                    cid = str(_field_val(rec, "containerId", "") or "")
                    iid = str(_field_val(rec, "itemId", "") or "")
                    if not cid or not iid:
                        parsed = _parse_relation_record_name(rname)
                        if parsed is not None:
                            iid = iid or parsed[0]
                            cid = cid or parsed[1]
                    if not cid or not iid or cid not in active_album_ids:
                        continue
                    if bool(_field_val(rec, "isDeleted", False)):
                        pending_ops[(cid, iid)] = None
                        continue
                    pos_raw = _field_val(rec, "position", 0)
                    try:
                        pos = int(pos_raw)
                    except (TypeError, ValueError):
                        pos = 0
                    added_ms = _coerce_epoch_ms(_field_val(rec, "addedDate", None))
                    is_key = bool(_field_val(rec, "isKeyAsset", False))
                    pending_ops[(cid, iid)] = AlbumMemberRow(
                        asset_id=iid,
                        position=pos,
                        added_epoch_ms=added_ms,
                        is_key_asset=is_key,
                    )

                # Before the token moves past this page, the only one that shows them.
                self._let_back_in(lib, zone_name, (key for key, row in pending_ops.items() if row is not None))
                new_token = z.get("syncToken")
                more_coming = bool(z.get("moreComing", False))
                if new_token:
                    last_token = str(new_token)
                pages_total += 1
                pages_since_flush += 1

                if not more_coming:
                    _flush_relations(done=True)
                    chg_all, covers_all = self.db.refresh_album_summaries("icloud", stopping=self._sync_stopping)
                    if chg_all > 0:
                        self._emit({"event": "albums_updated"})
                    if covers_all:
                        self._downloader.queue_fetches(
                            tier="thumb",
                            asset_ids=list(covers_all.values()),
                            priority=PRIO_EAGER_NEWEST,
                        )
                    break

                if pages_since_flush >= ALBUM_RELATIONS_FLUSH_PAGES:
                    _flush_relations(done=False)
                    self.db.pace_bulk_write()
                    self._emit_sync_progress(zone_name, pages_total, 0, "albums")
        except Exception as exc:
            if pending_ops:
                try:
                    _flush_relations(done=False)
                except Exception:
                    pass
            if not self._sync_lost_session(exc):
                self._log(f"Album relation backfill failed in {zone_name}: {exc}")
            self._ended_short()
            return False
        return True

    def _crawl_album_members(
        self,
        album_obj: Any,
        zone_name: str,
        *,
        source_id: str,
        cache_live: bool = False,
        cache_shared_urls: bool = False,
        page_size: int = CRAWL_PAGE_SIZE,
        expected_total: int | None = None,
        stopping: Callable[[], bool] | None = None,
        can_remove: Callable[[Any], bool] = lambda asset_record: False,
    ) -> tuple[list[AlbumMemberRow], list[AssetRow]]:
        """``stopping`` ends it early, by raising; by default, when the running sync is to stop.
        ``can_remove`` says by its record whether the user may take a post out of a Shared Album."""
        stopping = stopping or self._sync_stopping
        members: list[AlbumMemberRow] = []
        extra_rows: list[AssetRow] = []
        seen: set[str] = set()
        get_at = getattr(album_obj, "_get_photos_at", None)
        direction = getattr(album_obj, "direction", DirectionEnum.ASCENDING)
        offset = 0
        pos = 0

        while not stopping():
            if callable(get_at):
                page = list(get_at(offset, direction, page_size))
            elif offset == 0:
                page = list(getattr(album_obj, "photos", None) or album_obj)
            else:
                page = []
            if not page:
                break
            self._run_pages += 1  # an album's pages are a run's progress too, for stalls

            page_unique_ids: set[str] = set()
            new_in_page = 0
            for asset in page:
                aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", "") or "")
                if not aid:
                    continue
                page_unique_ids.add(aid)
                if aid in seen:
                    continue
                seen.add(aid)
                new_in_page += 1
                asset_rec = getattr(asset, "asset_record", None) or {}
                is_key = bool(_field_val(asset_rec, "isKeyAsset", False))
                added_ms = 0
                try:
                    row = _asset_to_row(asset, zone_name, source_id=source_id)
                    added_ms = row.added_epoch_ms
                    extra_rows.append(row)
                    if cache_shared_urls:
                        self._cache_shared_stream_asset(row.asset_id, zone_name, asset)
                    elif cache_live:
                        self._cache_live_asset(row.asset_id, zone_name, asset, pin=False)
                except Exception as exc:
                    self._log(f"Skipping malformed album asset {aid}: {exc}")
                    recording.skipped(self._run_skips, "CPLAsset", type(exc).__name__, aid, str(exc))
                members.append(
                    AlbumMemberRow(
                        asset_id=aid,
                        position=pos,
                        added_epoch_ms=added_ms,
                        is_key_asset=is_key,
                        can_remove=can_remove(asset_rec),
                    )
                )
                pos += 1

            if not callable(get_at) or new_in_page == 0:
                break
            # Advance by unique assets in this page (handles SharedStream duplicate-master
            # Cartesian yields without skipping records, and PrimarySync's 3-record-per-item
            # CPLContainerRelation pages that return 66 assets for results_limit=200).
            offset += len(page_unique_ids)
            if expected_total is not None and offset >= expected_total:
                break

        # Callers replace membership atomically and may checkpoint the current ctag.
        # Never let cancellation turn a partial crawl into a completed album.
        if stopping():
            raise InterruptedError("Album crawl interrupted")
        return members, extra_rows

    # ------------------------------------------------------------------
    # iCloud Shared Albums (PhotoStreamLibrary)
    # ------------------------------------------------------------------
    @staticmethod
    def _list_shared_albums(shared_lib: Any) -> list[Any] | None:
        """The Shared Albums as iCloud lists them now, with one request."""
        refresh_fn = getattr(shared_lib, "refresh_albums", None)
        albums = refresh_fn() if callable(refresh_fn) else getattr(shared_lib, "albums", None)
        return None if albums is None else list(albums.values() if isinstance(albums, dict) else albums)

    def _discover_shared_albums(self, shared_lib: Any) -> dict[str, Any] | None:
        if self._sync_stopping():
            return None
        self._emit_sync_progress("SharedStream", 0, 0, "albums", force=True)
        try:
            shared_albums = self._list_shared_albums(shared_lib)
            if shared_albums is None:
                return None
        except Exception as exc:
            if self._sync_lost_session(exc):
                return None
            self._log(f"Shared Albums listing failed: {exc}")
            self._ended_short()
            return None

        album_rows: list[AlbumRow] = []
        album_map: dict[str, Any] = {}
        for idx, alb in enumerate(shared_albums):
            aid = str(getattr(alb, "id", "") or "")
            title = str(getattr(alb, "name", "") or "")
            if not aid or not title:
                continue
            album_map[aid] = alb
            album_rows.append(
                AlbumRow(
                    source_id="icloud_shared",
                    album_id=aid,
                    zone_name=f"SharedStream:{aid}",
                    kind="shared",
                    title=title,
                    parent_id="",
                    position=idx,
                    sync_tag="",
                    updated_epoch_ms=_coerce_epoch_ms(getattr(alb, "creation_date", None)),
                    can_post=may_post(alb),
                )
            )

        if self._sync_stopping():
            return None
        self.db.ensure_shared_albums_source()
        with self._state_lock:
            self._shared_stream_albums = album_map

        # Chitra makes no shared album, and their listing is never behind.
        listed = {a.album_id for a in album_rows}
        meta_changed = self.db.sync_albums_metadata(
            "icloud_shared", album_rows,
            gone=[aid for aid in self.db.get_album_sync_tags("icloud_shared") if aid not in listed])
        if meta_changed > 0:
            self._emit({"event": "albums_updated"})

        return album_map

    def _shared_albums_caller(self, album: Any) -> str:
        """The user's id in the Shared Albums ("" if iCloud doesn't say), asked once per session.
        pyicloud reads the same answer for its listing, and drops it."""
        service = album.service
        if self._shared_caller is None or self._shared_caller[0] is not service:
            url = album._library.shared_streams_url
            self._shared_caller = (service, caller_id(service, url[:url.rindex("/") + 1]))
        return self._shared_caller[1]

    def _read_shared_album(self, album: Any, album_id: str, *, sync_tag: str, expected_total: int | None = None,
                           stopping: Callable[[], bool] | None = None) -> None:
        """Read a Shared Album's members and store them as its membership, with ``sync_tag``.

        As on icloud.com, the user may take out every post of an album of their own, else those they
        posted. If iCloud can't be asked who they are, none for now, and the next sync reads the
        album again.
        """
        owned = getattr(album, "sharing_type", None) == "owned"
        caller = ""
        if not owned:
            try:
                caller = self._shared_albums_caller(album)
            except Exception as exc:
                if _is_refusal(exc):
                    raise
                self._log(f"Shared Albums: could not ask who the user is in them: {type(exc).__name__}")
                sync_tag = ""
        members, asset_rows = self._crawl_album_members(
            album,
            f"SharedStream:{album_id}",
            source_id="icloud_shared",
            cache_live=True,
            cache_shared_urls=True,
            page_size=SHARED_STREAM_CRAWL_PAGE_SIZE,
            expected_total=expected_total,
            stopping=stopping,
            can_remove=lambda record: owned or (caller != "" and str(_field_val(record, "contributedBy")) == caller),
        )
        for start in range(0, len(asset_rows), DB_COMMIT_BATCH_SIZE):
            self._upsert_asset_batch(asset_rows[start : start + DB_COMMIT_BATCH_SIZE])
        n_chg, cover_id = self.db.replace_album_members("icloud_shared", album_id, members, sync_tag=sync_tag)
        if n_chg > 0:
            self._emit({"event": "albums_updated"})
        if cover_id:
            self._downloader.queue_fetches(tier="thumb", asset_ids=[cover_id], priority=PRIO_EAGER_NEWEST)

    def _sync_shared_albums(
        self, shared_lib: Any, *, mode: str = "incremental",
        discovered: dict[str, Any] | None = None,
    ) -> None:
        if self._sync_stopping():
            return
        if discovered is None:
            discovered = self._discover_shared_albums(shared_lib)
        if discovered is None or self._sync_stopping():
            return
        album_map = discovered
        existing_tags = self.db.get_album_sync_tags("icloud_shared")
        v2_state = self.db.get_zone_state(SHARED_STREAM_SYNC_SENTINEL, source_id="icloud_shared")
        need_count_verify = mode == "full" or v2_state is None or not v2_state.initial_crawl_done
        existing_counts = self.db.get_album_counts("icloud_shared") if need_count_verify else {}

        all_ok = True
        for aid, alb in album_map.items():
            if self._sync_stopping():
                all_ok = False
                break
            ctag = str(getattr(alb, "_album_ctag", "") or "")
            remote_len: int | None = None
            if mode != "full" and ctag and existing_tags.get(aid) == ctag:
                if need_count_verify and callable(getattr(alb, "_get_len", None)):
                    try:
                        remote_len = int(alb._get_len())
                    except Exception:
                        remote_len = None
                    if remote_len is None or remote_len == existing_counts.get(aid, 0):
                        continue
                else:
                    continue
            elif callable(getattr(alb, "_get_len", None)):
                try:
                    remote_len = int(alb._get_len())
                except Exception:
                    remote_len = None

            try:
                self._read_shared_album(alb, aid, sync_tag=ctag, expected_total=remote_len)
            except Exception as exc:
                all_ok = False
                if self._sync_lost_session(exc):
                    return
                self._log(f"Shared Album sync failed for {aid}: {exc}")
                self._ended_short()

        if all_ok and not self._sync_stopping() and need_count_verify:
            self.db.upsert_zone_state(
                SHARED_STREAM_SYNC_SENTINEL,
                sync_token=None,
                total_remote_count=len(album_map),
                initial_crawl_done=True,
                source_id="icloud_shared",
            )

    def _queue_missing_album_covers(self) -> None:
        """Queue thumbnail fetches for any active album covers not yet cached on disk."""
        covers = self.db.list_album_cover_assets()
        missing: list[str] = []
        order_ms: dict[str, int] = {}
        for info in covers:
            aid = str(info.get("asset_id") or "")
            if not aid:
                continue
            cache_key, ext, _ = _cache_plan_for_info(aid, "thumb", info)
            abs_path = self.cache_dir / sharded_rel_path("thumb", cache_key, ext)
            if abs_path.is_file() and abs_path.stat().st_size > 0:
                continue
            missing.append(aid)
            order_ms[aid] = int(info.get("capture_epoch_ms") or 0)
        if missing:
            self._downloader.queue_fetches(
                tier="thumb",
                asset_ids=missing,
                priority=PRIO_EAGER_NEWEST,
                order_ms=order_ms,
            )

    # ------------------------------------------------------------------
    # Resumable media types backfill for pre-v8 synced zones
    # ------------------------------------------------------------------
    def _backfill_zone_media_kinds(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone once, LOOKUP_BATCH_ASSETS at a time, for its media types.

        A rowid cursor is saved with every batch, so an interrupted pass resumes where it
        stopped. It gives way to a queued sync between batches; that sync, or a later one,
        goes on from the saved cursor.

        Bits the asset record can't carry (video, Live Photo) were set by migration 008 or by
        sync and are kept. GIFs are the one kind only the master record shows, so the masters
        of ``.gif`` files are looked up in the same request and their itemType decides.
        """
        client = getattr(_all_photos(lib), "_client", None)
        if client is None or not hasattr(client, "lookup"):
            self.db.update_asset_media_kinds(
                [], zone_name=zone_name,
                last_rowid=state.media_kinds_backfill_rowid, done=True,
            )
            return

        zone_id_req = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
        cursor_rowid = state.media_kinds_backfill_rowid
        total_updated = 0

        while not self._sync_stopping() and self._sync_next_mode is None:
            self._run_pages += 1
            batch = self.db.list_assets_for_media_kinds(zone_name, cursor_rowid, LOOKUP_BATCH_ASSETS)
            if not batch:
                self.db.update_asset_media_kinds(
                    [], zone_name=zone_name,
                    last_rowid=cursor_rowid, done=True,
                )
                break
            last_rowid = batch[-1][0]
            # Several assets can share a master, so map each asset to its own.
            gif_master_of = {aid: mid for _, aid, mid, name in batch if mid and name.lower().endswith(".gif")}
            try:
                resp = client.lookup(
                    record_names=[aid for _, aid, _, _ in batch] + sorted(set(gif_master_of.values())),
                    zone_id=zone_id_req,
                    desired_keys=MEDIA_KIND_KEYS,
                )
                records = list(getattr(resp, "records", None) or [])
            except Exception as exc:
                if self._sync_lost_session(exc):
                    return
                self._log(f"Media type backfill lookup failed in {zone_name}: {exc}")
                self._ended_short()
                return

            by_name: dict[str, Any] = {}
            for rec in records:
                code = getattr(rec, "serverErrorCode", None) or (
                    rec.get("serverErrorCode") if isinstance(rec, dict) else None
                )
                if code in RETRYABLE_RECORD_ERRORS:
                    # Throttled inside a successful response: stop before the cursor
                    # moves, so the next sync looks this batch up again.
                    self._log(f"Media type backfill paused in {zone_name}: records/lookup {code}")
                    self._ended_short()
                    return
                if code or getattr(rec, "deleted", None):
                    continue  # e.g. deleted since: nothing to classify
                rname = str(
                    getattr(rec, "recordName", None)
                    or (rec.get("recordName") if isinstance(rec, dict) else "")
                    or ""
                )
                if rname:
                    by_name[rname] = rec
            updates: list[tuple[int, int, str, str]] = []
            for _, aid, _, _ in batch:
                rec = by_name.get(aid)
                if rec is None:
                    continue
                keep = MEDIA_KINDS_NOT_FROM_ASSET
                kinds = _asset_record_kinds(rec)
                master = by_name.get(gif_master_of.get(aid, ""))
                if master is not None:
                    keep &= ~MEDIA_ANIMATED
                    kinds |= _master_record_kinds(master)
                updates.append((kinds, keep, "icloud", aid))

            done = len(batch) < LOOKUP_BATCH_ASSETS
            updated = self.db.update_asset_media_kinds(
                updates, zone_name=zone_name, last_rowid=last_rowid, done=done
            )
            # Per batch, so the UI hears about committed rows even if a later batch fails. Also
            # with none, which sends changes held back earlier once they are due.
            self._note_catalog_change(0, updated, 0)
            total_updated += updated
            self._step_background(len(batch))
            self.db.pace_bulk_write()
            cursor_rowid = last_rowid
            if done:
                break

        if total_updated > 0:
            self._log(f"Backfilled media types of {total_updated} item(s) in {zone_name}")

    # ------------------------------------------------------------------
    # Resumable asset details backfill for zones synced before migration 017
    # ------------------------------------------------------------------
    def _backfill_zone_details(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone and its master once, LOOKUP_BATCH_ASSETS assets at
        a time, for asset_details. Resumes and gives way like the media types pass above.

        An asset whose record or master didn't come back is passed over:
        its details aren't known, and a delta may have stored them already.

        Nothing on screen depends on the rows, so the UI isn't told about them.
        """
        client = getattr(_all_photos(lib), "_client", None)
        cursor_rowid = state.details_backfill_rowid
        if client is None or not hasattr(client, "lookup"):
            self.db.store_backfilled_details([], zone_name=zone_name, last_rowid=cursor_rowid, done=True)
            return

        zone_id_req = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
        stored = 0
        done = False
        while not done and not self._sync_stopping() and self._sync_next_mode is None:
            self._run_pages += 1
            batch = self.db.list_assets_for_details(zone_name, cursor_rowid, LOOKUP_BATCH_ASSETS)
            by_name: dict[str, Any] = {}
            if batch:
                # Several assets can share a master, so each name is asked for once.
                names = dict.fromkeys(name for _, aid, mid in batch for name in (aid, mid) if name)
                try:
                    resp = client.lookup(record_names=list(names), zone_id=zone_id_req, desired_keys=DETAIL_KEYS)
                except Exception as exc:
                    if not self._sync_lost_session(exc):
                        self._log(f"Details backfill lookup failed in {zone_name}: {exc}")
                    self._ended_short()
                    return
                for rec in getattr(resp, "records", None) or []:
                    code = getattr(rec, "serverErrorCode", None)
                    if code in RETRYABLE_RECORD_ERRORS:
                        # Before the cursor moves, so the next sync looks this batch up again.
                        self._log(f"Details backfill paused in {zone_name}: records/lookup {code}")
                        self._ended_short()
                        return
                    if not code and not getattr(rec, "deleted", None):  # a tombstone has no fields
                        by_name[str(getattr(rec, "recordName", ""))] = rec
                cursor_rowid = batch[-1][0]

            updates = [(aid, _asset_details(by_name[aid], by_name.get(mid))) for _, aid, mid in batch
                       if aid in by_name and (not mid or mid in by_name)]
            done = len(batch) < LOOKUP_BATCH_ASSETS
            self.db.store_backfilled_details(updates, zone_name=zone_name, last_rowid=cursor_rowid, done=done)
            self._step_background(len(batch))
            self.db.pace_bulk_write()
            stored += len(updates)

        if stored:
            self._log(f"Backfilled details of {stored} item(s) in {zone_name}")

    # ------------------------------------------------------------------
    # People and their face crops (019, #446)
    # ------------------------------------------------------------------
    def _changed_pages(self, zone_name: str, lib: Any, token: str | None, record_types: Iterable[str],
                       keys: list[str], *, what: str, stop: Callable[[], bool],
                       start_over: Callable[[], None]) -> Iterator[Any]:
        """The pages of changes/zone after ``token``, with only these record types (and every
        deletion) and these fields. Ends early when ``stop`` says so, at a failure and before a
        page with throttled records: the caller stores the position with each page, and a later
        sync goes on from there. The last page is the one without ``moreComing``."""
        pages = _all_photos(lib)._client.iter_changes(zone_req=CKZoneChangesZoneReq(
            zoneID=CKZoneID(**lib.zone_id), syncToken=token,
            desiredRecordTypes=list(record_types), desiredKeys=keys))
        read = False
        while not stop():
            try:
                page = next(pages, None)
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    self._log(f"Reading {what} failed in {zone_name}: {exc}")
                    if token and not read and not _is_transient_error(exc):
                        # Maybe the position is too old. Reading again from the start updates
                        # and adds, and deletes nothing that it isn't told of.
                        start_over()
                self._ended_short()
                return
            if page is None:  # an answer without the zone
                self._ended_short()
                return
            for rec in page.records:
                if getattr(rec, "serverErrorCode", None) in RETRYABLE_RECORD_ERRORS:
                    self._log(f"Reading {what} paused in {zone_name}: {rec.serverErrorCode}")
                    self._ended_short()
                    return
            self._run_pages += 1
            yield page
            read = True
            if not page.moreComing:
                return

    def _backfill_people(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Read the zone's people and face crops from the stored position to the end, then
        download the crops that aren't on disk.

        Both the first reading and every later change come this way: a delta names the
        records that changed but not their fields, so it only marks the zone. Each page is
        stored with its position. Resumes and gives way like the passes above.

        Crops are downloaded here, several at a time, rather than through the download queue:
        they are tiny, and nothing waits for them, but each one is still a round trip.
        """
        client = getattr(_all_photos(lib), "_client", None)
        if not callable(getattr(client, "iter_changes", None)):
            self.db.people_done(zone_name)
            return
        failed: set[str] = set()  # crops to try again at a later sync
        more = True
        for page in self._changed_pages(zone_name, lib, state.people_sync_token, PEOPLE_RECORD_TYPES, PEOPLE_KEYS,
                                        what="people", stop=lambda: self._people_interrupted(failed),
                                        start_over=lambda: self.db.owe_people(zone_name, from_start=True)):
            people, crops, gone = [], [], []
            urls: dict[str, str | None] = {}
            for rec in page.records:
                rtype = getattr(rec, "recordType", None)
                if getattr(rec, "deleted", None):
                    gone.append(rec.recordName)
                elif rtype == "CPLPerson":
                    people.append(_person_row(rec))
                elif rtype == "CPLFaceCrop":
                    crops.append(_face_crop_row(rec))
                    urls[rec.recordName] = _extract_record_download_url(rec, FACE_CROP_FILE_KEY)
            # In this order: a deleted person takes the crops they still have, not one the page
            # gives to someone else, and an interruption before the last step repeats the page.
            # The app is told of a page only if it shows someone in it (#466), before or after: each
            # time it reads all its counts, and most people in a library have no name.
            names = [p.person_id for p in people] + [c.crop_id for c in crops] + gone
            shown = self.db.shows_people(names)
            if people or crops:
                self.db.store_people(people, crops)
                shown = shown or self.db.shows_people(names)
            self._delete_people(gone)
            self._note_catalog_change(0, len(names) if shown else 0)
            missing = self.db.people_page_stored(zone_name, page.syncToken, urls)
            self.db.pace_bulk_write()
            more = bool(page.moreComing)
            self._download_face_crops(lib, zone_name, {c: urls[c] for c in missing}, failed)
        if more:
            if failed:  # crops left for a later sync
                self._ended_short()
            return

        # What an earlier pass stored but didn't get to download. Those that failed before come
        # last, or a few that always fail would use up every pass.
        put_off = set(self._failed_face_crops)
        for retry in (False, True):
            after = ""
            while batch := self.db.uncached_face_crops(after, LOOKUP_BATCH_ASSETS):
                if self._people_interrupted(failed):
                    if failed:
                        self._ended_short()
                    return
                after = batch[-1]
                wanted = [c for c in batch if (c in put_off) == retry]
                self._download_face_crops(lib, zone_name, dict.fromkeys(wanted), failed)
        if failed:
            self._ended_short()
        elif not self._people_interrupted(failed):
            self.db.people_done(zone_name)

    def _people_interrupted(self, failed: set[str]) -> bool:
        return self._sync_stopping() or self._sync_next_mode is not None or len(failed) >= FACE_CROP_MAX_FAILURES

    def _download_face_crops(self, lib: Any, zone_name: str, urls: dict[str, str | None], failed: set[str]) -> None:
        """Download each crop from its URL, or from a fresh one if it has none or it expired.

        A crop iCloud has no file for is passed over: asking at every sync wouldn't help. One
        that may work later joins ``failed``. The app is told once, of those of people it shows.
        """
        cached: list[str] = []
        try:
            self._download_each_face_crop(lib, zone_name, urls, failed, cached)
        finally:
            self._note_catalog_change(0, len(cached) if cached and self.db.shows_people(cached) else 0)

    def _download_each_face_crop(self, lib: Any, zone_name: str, urls: dict[str, str | None], failed: set[str],
                                 cached: list[str]) -> None:
        def fail(*crop_ids: str) -> None:
            failed.update(crop_ids)
            self._failed_face_crops.update(crop_ids)

        expired: list[str] = []
        for fresh in (False, True):
            if fresh:
                if not expired or self._people_interrupted(failed):
                    return
                urls = self._fresh_face_crop_urls(lib, zone_name, expired, fail)
            missing = [(crop_id, url) for crop_id, url in urls.items() if url]
            expired.extend(crop_id for crop_id, url in urls.items() if not url)
            self._fetch_face_crops(lib, missing, failed, cached, expired, fail)
            if self._people_interrupted(failed):
                return

    def _fetch_face_crops(self, lib: Any, items: list[tuple[str, str]], failed: set[str], cached: list[str],
                          expired: list[str], fail: Callable[..., None]) -> None:
        """Download these crops, up to FACE_CROP_IN_FLIGHT at once. The catalog is updated here."""
        if not items:
            return
        pending = iter(items)
        inflight: dict[Any, str] = {}
        session = self._current_session()
        service = getattr(lib, "service", None)
        original = getattr(service, "session", None)
        stopped = lambda: self._sync_stopping() or self._current_session() != session
        # Snapshot on the sync thread, not while workers mutate their own cookie jars.
        snapshot = _FaceCropSession(original, stopped) if isinstance(original, requests.Session) else None
        local = threading.local()
        workers: list[_FaceCropSession] = []
        limit = max(1, FACE_CROP_IN_FLIGHT)
        pool = ThreadPoolExecutor(max_workers=limit, thread_name_prefix="chitra-faces")

        def download(crop_id: str, url: str) -> tuple[str, int, Exception | None]:
            if stopped():
                return crop_id, 0, InterruptedError("face crop reading stopped")
            worker_service = service
            if snapshot is not None:
                if not hasattr(local, "session"):
                    local.session = _FaceCropSession(snapshot, stopped)
                    workers.append(local.session)
                worker_service = SimpleNamespace(session=local.session)
            return self._download_face_crop_once(worker_service, crop_id, url, stopped)

        def submit() -> None:
            while len(inflight) < limit and not self._people_interrupted(failed) and not stopped():
                try:
                    crop_id, url = next(pending)
                except StopIteration:
                    return
                inflight[pool.submit(download, crop_id, url)] = crop_id

        try:
            submit()
            while inflight:
                done, _ = wait(tuple(inflight), return_when=FIRST_COMPLETED)
                for fut in done:
                    inflight.pop(fut, None)
                    self._note_face_crop(fut.result(), failed, cached, expired, fail)
                if self._current_session() != session:
                    self._sync_cancel.set()
                submit()
        finally:
            # No worker may outlive this pass, even if a catalog update raised. Otherwise a
            # subsequent delta could delete a crop before an old worker recreates its file.
            pool.shutdown(wait=True, cancel_futures=True)
            for worker in workers:
                worker.close()
            if snapshot is not None:
                snapshot.close()

    def _download_face_crop_once(self, service: Any, crop_id: str, url: str,
                                 stopped: Callable[[], bool]) -> tuple[str, int, Exception | None]:
        try:
            resp = self._open_url_download_service(service, url)
            written = self._downloader.stream_to_file(
                resp, target=self.cache_dir / face_crop_rel_path(crop_id), asset_id=crop_id, tier="face", gen=0,
                cancelled=stopped)
            return crop_id, written, None
        except Exception as exc:
            return crop_id, 0, exc

    def _note_face_crop(self, result: tuple[str, int, Exception | None], failed: set[str], cached: list[str],
                        expired: list[str], fail: Callable[..., None]) -> None:
        crop_id, written, err = result
        self._run_pages += 1
        if isinstance(err, _ExpiredAssetUrlError):
            expired.append(crop_id)
            return
        if isinstance(err, InterruptedError):
            return
        if err is not None:
            self._log(f"Face crop download failed ({crop_id}): {err}")
            # Not for good: no answer, a server error, a timeout or throttling.
            status = err.http_status if isinstance(err, _AssetHttpError) else 0
            if not 400 <= status < 500 or status in (408, 429):
                fail(crop_id)
            return
        if written:
            self.db.face_crop_cached(crop_id)
            cached.append(crop_id)
            failed.discard(crop_id)
            self._failed_face_crops.discard(crop_id)
        elif not self._stop_event.is_set():
            fail(crop_id)

    def _fresh_face_crop_urls(self, lib: Any, zone_name: str, crop_ids: list[str],
                              fail: Callable[..., None]) -> dict[str, str]:
        """New download URLs, by crop; without the crops that have none."""
        client = _all_photos(lib)._client
        zone_id = _make_zone_id_req(getattr(lib, "zone_id", None), fallback_zone_name=zone_name)
        urls: dict[str, str] = {}
        per_request = 2 * LOOKUP_BATCH_ASSETS  # as many names as an asset lookup sends
        for start in range(0, len(crop_ids), per_request):
            names = crop_ids[start : start + per_request]
            try:
                resp = client.lookup(record_names=names, zone_id=zone_id, desired_keys=[FACE_CROP_FILE_KEY])
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    self._log(f"Face crop lookup failed in {zone_name}: {exc}")
                fail(*names)
                break
            for rec in getattr(resp, "records", None) or ():
                if getattr(rec, "serverErrorCode", None) in RETRYABLE_RECORD_ERRORS:
                    fail(str(rec.recordName))
                elif url := _extract_record_download_url(rec, FACE_CROP_FILE_KEY):
                    urls[rec.recordName] = url
        return urls

    def _delete_people(self, record_names: list[str]) -> None:
        """iCloud deleted these records: drop the people and face crops among them, a person's
        crops included. The files go first, so an interruption leaves none without its row."""
        people, crops = self.db.people_named(record_names) if record_names else ([], [])
        if not people and not crops:
            return
        for crop_id in crops:
            try:
                (self.cache_dir / face_crop_rel_path(crop_id)).unlink(missing_ok=True)
            except OSError as exc:  # it must not hold up the sync; removing the library takes it
                self._log(f"Could not delete a face crop's file: {exc.strerror}")
        self.db.delete_people(people, crops)

    def _face_crops_lost(self, zone_name: str) -> bool:
        """Whether the user emptied the cache, so that the crops must be downloaded again."""
        return not (self.cache_dir / CACHE_TIER_DIRS["face"]).is_dir() and self.db.face_crops_lost(zone_name)

    # ------------------------------------------------------------------
    # The faces confirmed in Apple Photos (020, #695)
    # ------------------------------------------------------------------
    def _backfill_faces(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Read which faces the zone's photos have, from the stored position to the end.

        Works like the people pass: the first reading and every later change come this way, each
        page is stored with its position, and it resumes and gives way. The first reading of a
        large library takes many minutes, since iCloud goes through every photo for it.

        The app is told once, at the end: it reads all its counts each time.
        """
        if not callable(getattr(getattr(_all_photos(lib), "_client", None), "iter_changes", None)):
            self.db.faces_done(zone_name)
            return
        changed = 0
        try:
            for page in self._changed_pages(zone_name, lib, state.faces_sync_token, ["CPLAsset"], FACES_KEYS,
                                            what="faces",
                                            stop=lambda: self._sync_stopping() or self._sync_next_mode is not None,
                                            start_over=lambda: self.db.owe_faces(zone_name, from_start=True)):
                # A live photo's deletion waits for the mass-delete guard, and then its faces go.
                faces = {rec.recordName: _confirmed_faces(rec) for rec in page.records
                         if getattr(rec, "recordType", None) == "CPLAsset" and not getattr(rec, "deleted", None)
                         and not getattr(rec, "serverErrorCode", None)}
                deleted = [rec.recordName for rec in page.records if getattr(rec, "deleted", None)]
                changed += self.db.store_faces_page(zone_name, page.syncToken, faces, deleted)
                self.db.pace_bulk_write()
                if not page.moreComing:
                    self.db.faces_done(zone_name)
        finally:
            self._note_catalog_change(0, changed)
