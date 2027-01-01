"""The sidecar's reading of iCloud into the catalog: the crawl, changes/zone, Recently Deleted,
albums, Shared Albums, and the media, details and people passes.

CloudKitReading is part of SyncServer (server.py): a sync run's state, its locks, the catalog
and the session are SyncServer's, and SyncServer starts, stops and answers for each run.
"""

from __future__ import annotations

import collections
import errno
import gc
import http.client
import itertools
import socket
import ssl
import threading
import time
from concurrent.futures import FIRST_COMPLETED, Future, ThreadPoolExecutor, wait
from functools import partial
from types import SimpleNamespace
from typing import Any, Callable, Iterable, Iterator, TypeVar
from urllib.parse import urlencode

import requests
import urllib3.exceptions
from pydantic import ValidationError
from pyicloud.common.cloudkit.errors import retry_after_of, status_of
from pyicloud.common.cloudkit.models import (
    CKRecord,
    CKTombstoneRecord,
    CKZoneChangesZone,
    CKZoneChangesZoneReq,
    CKZoneID,
    CKZoneIDReq,
)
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
    BURST_KEYS,
    CONTRIBUTORS_KEYS,
    DETAIL_KEYS,
    EDIT_KEYS,
    FACES_KEYS,
    FACE_CROP_FILE_KEY,
    MEDIA_ANIMATED,
    MEDIA_KINDS_NOT_FROM_ASSET,
    MEDIA_KIND_KEYS,
    PEOPLE_KEYS,
    SHARED_LIBRARY_ZONES,
    SHARE_RECORD,
    UnreadableRecord,
    _asset_details,
    _asset_record_kinds,
    _asset_to_row,
    _burst_frames,
    _cache_plan_for_info,
    _coerce_epoch_ms,
    _confirmed_faces,
    _contributors,
    _decode_b64_text,
    _extract_master_ref_name,
    _extract_record_download_url,
    _face_crop_row,
    _favorite_and_hidden,
    _field_val,
    _has_row_fields,
    _is_deleted_burst_frame,
    _library_members,
    _master_record_kinds,
    _parse_relation_record_name,
    _person_row,
    _rendered_key,
    readable_records,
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
# Shared Albums have no incremental change token on Apple's sharedstreams endpoint, and
# listing them can take ~30 s on slow links. Skip re-listing them on automatic window-focus
# syncs when a clean listing succeeded within this window (manual R and writes still refresh).
SHARED_ALBUMS_FOCUS_COOLDOWN_SEC = 900.0
# CloudKit zones (PrimarySync + SharedSync-*) rarely change within a session. Reuse a clean
# zones/list result on automatic window-focus incremental syncs for this window; manual/full/
# startup/guest syncs, partial-discovery recoveries, waiting writes, and failed/stale deltas
# still refresh immediately.
LIBRARIES_REFRESH_TTL_SEC = 900.0
# Maximum zones synced concurrently for incremental changes/zone and Recently Deleted listings.
ZONE_SYNC_WORKERS = 4
GC_COLLECT_EVERY_PAGES = 20


def _boottime_sec() -> float:
    """Suspend-aware monotonic seconds (CLOCK_BOOTTIME on Linux), so laptop sleep counts."""
    if hasattr(time, "CLOCK_BOOTTIME"):
        return time.clock_gettime(time.CLOCK_BOOTTIME)
    return time.monotonic()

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
# Page queries in flight during a crawl, once a page has been slow enough that the
# link is the wait (CRAWL_PIPELINE_AFTER_MS). Kept low so iCloud sees no burst; the
# first throttle (429) ends the overlap for the rest of the crawl. 1 is the serial crawl.
CRAWL_IN_FLIGHT = 4
CRAWL_PIPELINE_AFTER_MS = 20
# A dropped connection is asked for again, after 0.5 s and then 1 s, up to this many
# tries in all. A throttle or an auth failure is never asked again at once.
CRAWL_PAGE_TRIES = 3
# Brief exponential backoff for transient transport drops (reset, TLS EOF, read timeout)
# on idempotent reads (zones/list, changes/zone first page, records/lookup, CDN GET).
TRANSIENT_RETRY_BACKOFF_S = (0.3, 0.8)
# A throttled crawl waits as long as iCloud asks (capped), or the default when it
# doesn't say, then asks for that page once more. A second throttle stops the crawl.
CRAWL_THROTTLE_WAIT_S = 30.0
CRAWL_THROTTLE_MAX_WAIT_S = 300.0
# changes/zone: changed assets resolved, converted and upserted per step, and
# tombstones per write transaction. Memory and lock hold stay flat for any delta size.
CHANGES_APPLY_CHUNK = 500
TOMBSTONE_APPLY_CHUNK = 2000  # read per step; written TOMBSTONE_TXN_ROWS per transaction

# People (019). They exist only in the Personal Library's zone, and no index lists them.
PEOPLE_RECORD_TYPES = ("CPLPerson", "CPLFaceCrop")
# A people pass that fails to download this many crops stops there; a later sync goes on.
FACE_CROP_MAX_FAILURES = 3
# Crops asked for at once, at most. Kept low so iCloud sees no burst. After a throttle the pass
# asks for nothing more, and none starts for as long as iCloud says (_throttle_wait_s).
FACE_CROP_IN_FLIGHT = 4


class _ExpiredAssetUrlError(RuntimeError):
    """Raised when an asset CDN URL returns 401/403/410 (signed URL expired, retry via lookup)."""


class _CalledOff(Exception):
    """A request its caller no longer wants: not sent, so neither failed nor kept."""


class _AssetHttpError(RuntimeError):
    """Any other HTTP error to an asset GET."""

    def __init__(self, status: int, retry_after: float | None = None) -> None:
        super().__init__(f"HTTP {status} on asset GET")
        self.http_status = status  # not `status`, which callers read as a CloudKit request's
        self.retry_after = retry_after


def _private_service(service: Any) -> Any:
    """``service`` with a copy of its session, for one asset GET on another thread. pyicloud's own
    session takes the cookies of every answer and saves itself; this one does neither to it. They
    share the connections."""
    own = getattr(service, "session", None)
    if not isinstance(own, requests.Session):
        return service
    session = requests.Session()
    session.__setstate__(own.__getstate__())
    session.headers = own.headers.copy()
    with own.cookies._cookies_lock:  # a download may be adding one
        session.cookies = requests.cookies.RequestsCookieJar.copy(own.cookies)  # a jar without a file
    return SimpleNamespace(session=SimpleNamespace(request_raw=session.request))


def _smart_album(lib: PhotoLibrary, which: SmartAlbumEnum) -> SmartPhotoAlbum:
    spec = lib.SMART_ALBUMS[which]
    return SmartPhotoAlbum(lib, name=which, obj_type=spec.obj_type, list_type=spec.list_type,
                           direction=spec.direction, client=lib._client, zone_id=lib.zone_id,
                           query_filters=list(spec.query_filters) or None)


def _all_photos(lib: Any) -> Any:
    """The library's All Photos album, built as pyicloud builds it, without the request.

    pyicloud's ``lib.all`` lists every album of the personal library first, folders
    included, only to find this one (#266). The album listing belongs to the album sync,
    where its failure costs the albums and not the photos.
    """
    if not isinstance(lib, PhotoLibrary):  # a stand-in, whose album costs nothing
        return lib.all
    return _smart_album(lib, SmartAlbumEnum.ALL_PHOTOS)


def _recently_deleted(lib: Any) -> Any:
    """The library's Recently Deleted album (CPLAssetAndMasterDeletedByExpungedDate), built
    like ``_all_photos`` without listing the albums; None for a stand-in without one."""
    if not isinstance(lib, PhotoLibrary):
        return getattr(lib, "recently_deleted", None)
    return _smart_album(lib, SmartAlbumEnum.RECENTLY_DELETED)


def _zone_id_req(lib: Any, zone_name: str) -> CKZoneIDReq:
    return CKZoneIDReq(**(getattr(lib, "zone_id", None) or {"zoneName": zone_name}))


def _refused_answer(exc: Exception) -> dict[str, Any]:
    """The answer that pyicloud refused because it can't parse it; empty if the request failed otherwise."""
    answer = getattr(exc, "payload", None)
    parsing = any(isinstance(err, ValidationError) for err in _exc_chain(exc))
    return answer if parsing and isinstance(answer, dict) else {}


def _lookup_records(client: Any, record_names: list[str], zone_id: CKZoneIDReq, **asks: Any) -> list[Any]:
    """records/lookup, with an UnreadableRecord for each record that pyicloud can't parse (#974)."""
    try:
        return list(getattr(client.lookup(record_names=record_names, zone_id=zone_id, **asks), "records", None) or ())
    except Exception as exc:
        records = _refused_answer(exc).get("records")
        if not isinstance(records, list):
            raise
        return readable_records(records)


def _refused_page(exc: Exception) -> CKZoneChangesZone | None:
    """The page of changes/zone that pyicloud refused for a record; None if that isn't why it failed."""
    try:
        zone = _refused_answer(exc)["zones"][0]
        records = zone["records"]
        page = CKZoneChangesZone.model_validate({**zone, "records": []})
        # Without a list, nobody knows what changed: the position must not move past it.
        return page.model_copy(update={"records": readable_records(records)}) if isinstance(records, list) else None
    except (LookupError, TypeError, ValidationError):
        return None


def _change_pages(lib: Any, since: str | None, **asks: Any) -> Iterator[CKZoneChangesZone]:
    """The pages of changes/zone after ``since``, with an UnreadableRecord for each record that pyicloud
    can't parse (#974). It reads no further after such a page, so the next request is ours."""
    while True:
        try:
            yield from _all_photos(lib)._client.iter_changes(
                zone_req=CKZoneChangesZoneReq(zoneID=CKZoneID(**lib.zone_id), syncToken=since, **asks))
            return
        except Exception as exc:
            if (page := _refused_page(exc)) is None:
                raise
        yield page
        if not page.moreComing:
            return
        since = page.syncToken


def _record_str(rec: Any, name: str) -> str:
    """An attribute of a record, which pyicloud hands over typed or as iCloud sent it."""
    return str((rec.get(name) if isinstance(rec, dict) else getattr(rec, name, None)) or "")


def _int_or(value: Any, default: int) -> int:
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


def _records_gone(lib: Any, zone_name: str, names: list[str]) -> dict[str, bool]:
    """Whether iCloud says each record, looked up by name, is deleted or doesn't exist. Raises
    if the library can't look records up; a name without a clear answer (busy, say) is left out."""
    client = _all_photos(lib)._client
    zone_id = _zone_id_req(lib, zone_name)
    gone: dict[str, bool] = {}
    per_request = 2 * LOOKUP_BATCH_ASSETS  # as many names as an asset lookup sends
    for start in range(0, len(names), per_request):
        for rec in _lookup_records(client, names[start:start + per_request], zone_id):
            name, error = str(getattr(rec, "recordName", "")), getattr(rec, "serverErrorCode", None)
            if (getattr(rec, "deleted", False) is True  # a tombstone
                    or error == "NOT_FOUND"
                    or _field_val(rec, "isDeleted", 0) or _field_val(rec, "isExpunged", 0)):
                gone[name] = True
            elif not error:
                gone[name] = False
    return gone


def _zone_changes(lib: Any, since: str) -> Iterator[tuple[str, str, bool, bool, str, dict[str, CKRecord | None]]]:
    """The zone's changes/zone delta after ``since``, a record at a time: its name, its type
    ("" for a tombstone), whether it is deleted, whether it is the Personal Library's stand-in
    for a Shared Library photo (``isSparsePrivateRecord``, #793), its page's token, and what it
    brings to store a photo from without a lookup (#825), by name: the record itself if it is an
    asset or a master with every field that takes, and with an asset its master, which is None if
    neither this page nor the one before has it (a page can end between the two), or if the last
    they say of it isn't a whole record.

    An error entry in a record's place has no type either, and brings nothing: the record changed,
    and only a lookup can tell how. So it is for a record that pyicloud can't parse, but that one has its
    type. One without a name is left out.

    pyicloud's ``lib.iter_changes`` reads the same pages but drops the records' fields, and every
    error entry. Like it, this sets ``lib.current_sync_token`` to each page's token as the page
    arrives, an empty page's too.
    """
    last: dict[str | None, CKRecord | None] = {}  # by name, what the page says last; None if not whole
    for page in _change_pages(lib, since, reverse=False):
        token = page.syncToken
        lib.current_sync_token = token
        before, last = last, {rec.recordName: rec if _has_row_fields(rec) else None for rec in page.records}
        for rec in page.records:
            if isinstance(rec, CKRecord):
                newest = last[rec.recordName]  # if the page names it twice, not an older one meanwhile
                brought: dict[str, CKRecord | None] = {rec.recordName: newest} if newest else {}
                if name := _extract_master_ref_name(newest):
                    brought[name] = last[name] if name in last else before.get(name)
                yield (rec.recordName, rec.recordType, bool(rec.deleted),
                       bool(_field_val(rec, "isSparsePrivateRecord", 0)), token, brought)
            elif rec.recordName:
                kind = rec.kind if isinstance(rec, UnreadableRecord) else ""
                yield rec.recordName, kind, isinstance(rec, CKTombstoneRecord), False, token, {}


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


def _exc_chain(exc: BaseException) -> list[BaseException]:
    """Walk an exception's cause/context/urllib3-reason chain (cycle-safe, bounded)."""
    out: list[BaseException] = []
    seen: set[int] = set()
    stack: list[BaseException] = [exc]
    while stack and len(out) < 16:
        cur = stack.pop()
        if id(cur) in seen:
            continue
        seen.add(id(cur))
        out.append(cur)
        for nxt in (getattr(cur, "__cause__", None), getattr(cur, "__context__", None), getattr(cur, "reason", None)):
            if isinstance(nxt, BaseException):
                stack.append(nxt)
        for arg in getattr(cur, "args", ()) or ():
            if isinstance(arg, BaseException):
                stack.append(arg)
    return out


_DNS_OFFLINE_MARKERS = (
    "nameresolutionerror",
    "failed to resolve",
    "temporary failure in name resolution",
    "name or service not known",
    "nodename nor servname",
    "network is unreachable",
    "no route to host",
)


def _is_dns_or_offline_error(exc: Exception) -> bool:
    """True when the host cannot be resolved or the local network is unreachable."""
    if _is_refusal(exc) or isinstance(exc, (_ExpiredAssetUrlError, _AssetHttpError)):
        return False
    for err in _exc_chain(exc):
        if isinstance(err, (socket.gaierror, urllib3.exceptions.NameResolutionError)):
            return True
        if isinstance(err, OSError) and getattr(err, "errno", None) in (
            errno.ENETUNREACH, errno.EHOSTUNREACH, errno.ENETDOWN
        ):
            return True
    msg = str(exc).lower()
    return any(marker in msg for marker in _DNS_OFFLINE_MARKERS)


def _is_network_error(exc: Exception) -> bool:
    """True for transport, DNS, TLS, connection or timeout errors (never auth or HTTP status errors)."""
    if _is_refusal(exc) or isinstance(exc, (_ExpiredAssetUrlError, _AssetHttpError)):
        return False
    if _is_dns_or_offline_error(exc):
        return True
    for err in _exc_chain(exc):
        if isinstance(err, (
            requests.ConnectionError, requests.Timeout, ConnectionError, TimeoutError,
            ssl.SSLError, http.client.HTTPException, urllib3.exceptions.HTTPError,
        )):
            return True
    return False


def _is_transient_transport_error(exc: Exception) -> bool:
    """True for per-request transport blips (reset, TLS EOF, read timeout) worth a brief retry.

    Excludes DNS/network-unreachable (handled via download-queue backoff), auth refusals,
    and HTTP status responses.
    """
    if _is_refusal(exc) or _is_dns_or_offline_error(exc) or isinstance(exc, (_ExpiredAssetUrlError, _AssetHttpError)):
        return False
    for err in _exc_chain(exc):
        if isinstance(err, (
            ConnectionResetError, BrokenPipeError, ConnectionAbortedError, TimeoutError,
            requests.Timeout, requests.exceptions.SSLError, requests.exceptions.ChunkedEncodingError,
            ssl.SSLError, http.client.RemoteDisconnected, http.client.IncompleteRead,
            urllib3.exceptions.ReadTimeoutError, urllib3.exceptions.ProtocolError,
        )):
            return True
    return False


def _retry_transient(op: Callable[[], _T], *, stopping: Callable[[], bool] = lambda: False) -> _T:
    """Run an idempotent read ``op`` with brief exponential backoff on transient transport blips."""
    backoff_ms = 0.0
    for attempt_num in range(1, len(TRANSIENT_RETRY_BACKOFF_S) + 2):
        try:
            if attempt_num == 1:
                return op()
            with recording.attempt(attempt_num, backoff_ms):
                return op()
        except Exception as exc:
            if (attempt_num > len(TRANSIENT_RETRY_BACKOFF_S)
                    or not _is_transient_transport_error(exc) or stopping()):
                raise
            delay = TRANSIENT_RETRY_BACKOFF_S[attempt_num - 1]
            if delay > 0 and not _wait_unless(stopping, delay):
                raise
            backoff_ms = delay * 1000.0
    raise AssertionError("unreachable")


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
        or _is_network_error(exc)
    )


def _page_retryable(exc: Exception) -> bool:
    """A crawl page the connection dropped. A throttle waits (_throttle_wait_s), and a
    409 or 500 is the server's answer and stops the crawl, the same as before: the
    user is told, and the next sync asks again."""
    if _is_refusal(exc):
        return False
    return isinstance(
        exc, (requests.ConnectionError, requests.Timeout, TimeoutError, ConnectionError)
    ) or isinstance(getattr(exc, "__cause__", None), (requests.ConnectionError, requests.Timeout))


def _throttle_wait_s(exc: Exception) -> float | None:
    """How long iCloud asked a throttled request to wait, or None when ``exc`` is no throttle: a 429,
    or a 503 to an asset GET that says how long."""
    if isinstance(exc, PhotosRateLimited):
        after = exc.retry_after
    elif isinstance(exc, PyiCloudAPIResponseException) and status_of(exc) == 429:
        after = retry_after_of(exc)
    elif isinstance(exc, _AssetHttpError) and (
            exc.http_status == 429 or (exc.http_status == 503 and exc.retry_after is not None)):
        after = exc.retry_after
    else:
        return None
    return CRAWL_THROTTLE_WAIT_S if after is None else min(CRAWL_THROTTLE_MAX_WAIT_S, max(0.0, after))


def _wait_unless(stopping: Callable[[], bool], seconds: float) -> bool:
    """Sleep ``seconds`` in short slices. False, at once, when ``stopping()`` says the sync is stopping."""
    end = time.monotonic() + seconds
    while not stopping():
        left = end - time.monotonic()
        if left <= 0:
            return True
        time.sleep(min(0.25, left))
    return False


class _PageAhead:
    """Fetch later pages of one index while the crawl parses and stores the current one.

    A page is only ever returned for the offset it was fetched at. Each page is asked
    for once; the crawl decides what a failed page means. Once a page is throttled or
    its session refused, no worker asks iCloud for another.
    """

    def __init__(self, fetch: Callable[[int], list], *, stop: Callable[[], bool], limit: int) -> None:
        self._fetch = fetch
        self._stop = stop
        self._limit = max(1, limit)
        self._pool = ThreadPoolExecutor(max_workers=self._limit, thread_name_prefix="chitra-crawl")
        self._lock = threading.Lock()
        self._futs: dict[int, Future[list]] = {}
        self._closed = False
        self._halt: Exception | None = None

    def take(self, offset: int) -> Future[list] | None:
        """The fetch started for ``offset``. None when there is none: the walk left the
        scheduled offsets, so the other pages in flight are dropped too. Raises the
        throttle or refusal a dropped page met, so the crawl still waits for or reports it."""
        with self._lock:
            fut = self._futs.pop(offset, None)
            halt = self._halt
        if fut is None:
            self.drop()
            if halt is not None:
                raise halt
        return fut

    def schedule_from(self, start: int, step: int, total: int) -> None:
        """Keep up to ``limit`` pages in flight along ``start, start+step, ...``, never at or past ``total``.

        A total of 0 is unknown: don't guess a run of offsets that the crawl may never ask for.
        """
        if self._limit <= 1 or step <= 0 or total <= 0 or self._stop():
            return
        with self._lock:
            if self._closed or self._halt is not None:
                return
            if self._futs and start not in self._futs:
                # The walk left the offsets fetched ahead (a page of odd size): they would
                # never be taken, and would hold the places in flight.
                for fut in self._futs.values():
                    fut.cancel()
                self._futs.clear()
            off = start
            while len(self._futs) < self._limit and off < total:
                if off not in self._futs:
                    self._futs[off] = self._pool.submit(self._fetch_once, off)
                off += step

    def drop(self) -> None:
        """Forget pages in flight. Queued ones never start; running ones finish unread."""
        with self._lock:
            futs = list(self._futs.values())
            self._futs.clear()
        for fut in futs:
            fut.cancel()

    def close(self) -> None:
        """Cancel queued pages and wait for running ones (at most ``limit`` queries)."""
        with self._lock:
            if self._closed:
                return
            self._closed = True
            self._futs.clear()
        self._pool.shutdown(wait=True, cancel_futures=True)

    def halt(self) -> Exception | None:
        """The first throttle or refusal a page met, if any: no page may be asked for after it."""
        with self._lock:
            return self._halt

    def _fetch_once(self, offset: int) -> list:
        with self._lock:
            if self._halt is not None:
                raise self._halt
            if self._closed:
                raise InterruptedError("crawl pipeline closed")
        if self._stop():
            raise InterruptedError("crawl stopping")
        try:
            return self._fetch(offset)
        except Exception as exc:
            if _throttle_wait_s(exc) is not None or _is_refusal(exc):
                with self._lock:
                    self._halt = self._halt or exc
            raise


class _StepState(threading.local):
    """What the zone step running on this thread says of itself; zones sync in parallel."""

    short = failed = delta_read_to_end = False  # short: _ended_short()
    seen = 0


def _for_each_zone(name: str, step: Callable[..., _T], zones: list[tuple[Any, ...]]) -> list[_T]:
    """Run ``step`` for each zone, at the same time if there are several (on threads named ``name``)."""
    if len(zones) < 2:
        return [step(*zone) for zone in zones]
    with ThreadPoolExecutor(min(len(zones), ZONE_SYNC_WORKERS), thread_name_prefix=name) as pool:
        return [done.result() for done in [pool.submit(step, *zone) for zone in zones]]


class CloudKitReading:
    """SyncServer's reading of iCloud: what a sync run reads, and how it goes into the catalog."""

    def _batch_lookup_assets(
        self,
        lib: Any,
        zone_name: str,
        items: list[tuple[str, str | None]],
        *,
        cache: bool = True,
        strict: bool = False,
        have: dict[str, Any] | None = None,
        unreadable: dict[str, str] | None = None,
        stopping: Callable[[], bool] | None = None,
    ) -> dict[str, Any]:
        """Look up each ``(asset_id, master_id)`` and its master, LOOKUP_BATCH_ASSETS assets a request.
        A master that isn't known, or isn't the one the asset names, takes a second request.

        ``have``: records at hand, by name. They are not asked for, so a photo with both of its
        records there costs no request, and one with only its asset there asks for its master.

        A failed lookup is logged and its assets are missing from the result, except an
        auth or network error, which is raised. With ``strict`` every failure is raised: the caller
        needs to tell "not in iCloud any more" from "could not ask".

        ``unreadable`` gets the assets missing from the result because pyicloud can't parse their record
        or their master's, with what is wrong with it. That is no failure: asking again brings no more.
        """
        if not items:
            return {}

        all_album = _all_photos(lib)
        client = getattr(all_album, "_client", None)
        if not hasattr(client, "lookup"):
            return {}

        have = have or {}
        at_hand: dict[str, Any] = {}  # the records of the photos that need no request
        known: list[tuple[str, ...]] = []  # with the name of the master
        unknown: list[tuple[str, ...]] = []
        for aid, mid in dict(items).items():
            own = _extract_master_ref_name(have[aid]) if aid in have else None
            if own in have:
                at_hand |= {aid: have[aid], own: have[own]}
            elif mid:
                known.append((aid, own or mid))
            else:
                unknown.append((aid,))

        found: dict[str, Any] = {}
        master_of = {aid: mid for aid, *mids in known for mid in mids}
        bad: dict[str, str] = {}  # the records that can't be parsed, by name

        def _lookup(names: list[str]) -> list[Any]:
            asked = [n for n in names if n not in have]
            if not asked:
                return [have[n] for n in names]
            records = _retry_transient(
                lambda: _lookup_records(client, asked, _zone_id_req(lib, zone_name)), stopping=is_stopping)
            bad.update((rec.recordName, rec.reason) for rec in records
                       if isinstance(rec, UnreadableRecord) and rec.recordName)
            if strict:
                # CloudKit can throttle single records inside a successful response.
                for rec in records:
                    code = getattr(rec, "serverErrorCode", None)
                    if code in RETRYABLE_RECORD_ERRORS:
                        raise PhotosRateLimited(f"records/lookup: {code}")
            return records + [have[n] for n in names if n in have]

        def _store_processed(records: list[Any]) -> None:
            for asset in all_album._process_photo_list_response(records):
                aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", ""))
                if cache:
                    self._cache_live_asset(aid, zone_name, asset)
                found[aid] = asset

        _store_processed(list(at_hand.values()))

        is_stopping = stopping or self._stop_event.is_set

        for group in (known, unknown):
            for start in range(0, len(group), LOOKUP_BATCH_ASSETS):
                if is_stopping():
                    break
                names = list(dict.fromkeys(itertools.chain(*group[start : start + LOOKUP_BATCH_ASSETS])))
                try:
                    records = _lookup(names)
                    _store_processed(records)
                    masters = {rec.recordName: name for rec in records
                               if getattr(rec, "recordType", None) == "CPLAsset" and rec.recordName not in found
                               and (name := _extract_master_ref_name(rec))}
                    master_of |= masters
                    if missing := [name for name in dict.fromkeys(masters.values()) if name not in names]:
                        _store_processed(records + _lookup(missing))
                except Exception as exc:
                    if strict or _is_auth_error(exc) or _is_network_error(exc):
                        raise
                    self._log(f"Batched records/lookup failed in {zone_name}: {exc}")

        if unreadable is not None and bad:
            unreadable |= {aid: bad[name] for aid in dict(items) if aid not in found
                           for name in (master_of.get(aid), aid) if name in bad}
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

    def _sync_again(self) -> None:
        """Queue a sync that asks iCloud for the libraries, for what this one left."""
        with self._state_lock:
            self._sync_next_mode = self._sync_next_mode or "incremental"
            self._sync_next_trigger = "manual"

    def _yielded(self) -> bool:
        """Whether the run's passes give way to a sync queued meanwhile, so end short."""
        return self._sync_backfilling and self._sync_next_mode is not None

    def _ended_short(self) -> None:
        """The running zone step gives up before its work is done, with no stop or failure of the
        sync to say so (a failed lookup it leaves to the next sync, say): its time is no step's."""
        self._step_local.short = True

    def _note_seen(self, count: int) -> None:
        if count <= 0:
            return
        self._step_local.seen = self._step_local.seen + count
        with self._batch_lock:
            self._run_seen += count

    def _record_skip(self, record_type: str, reason: str, record_id: str, detail: str = "") -> None:
        with self._skips_lock:
            recording.skipped(self._run_skips, record_type, reason, record_id, detail)

    def _record_unreadable(self, records: Iterable[Any]) -> None:
        for rec in records:
            if isinstance(rec, UnreadableRecord):
                self._record_skip(rec.kind, "ValidationError", rec.recordName or "", rec.reason or "")

    def _record_missing(self, asset_id: str, unreadable: dict[str, str]) -> None:
        """Record as skipped a photo that _batch_lookup_assets() didn't bring."""
        if asset_id in unreadable:
            self._log(f"Skipping photo {asset_id}: its record can't be read: {unreadable[asset_id]}")
            self._record_skip("CPLAsset", "ValidationError", asset_id, unreadable[asset_id])
        else:
            self._record_skip("CPLAsset", "not_found", asset_id)

    def _zone_step(self, how: str, zone_name: str, step: Callable[..., _T], *args: Any, **kwargs: Any) -> _T:
        """One step of a run for one zone, timed in the recording. One that raised, ended short
        (_ended_short, or a delta not read to its end), or that the run's stop or failure cut short,
        or a pass that gave way to a queued sync, is marked ``complete: false``: its time isn't the
        step's."""
        began = recording.clock()
        complete = False
        self._step_local.short = False
        self._step_local.seen = 0
        self._step_local.failed = False
        self._step_local.delta_read_to_end = False
        try:
            result = step(*args, **kwargs)
            step_state = self._step_local
            short = step_state.short or (how == "changes" and not step_state.delta_read_to_end)
            complete = not short and not self._sync_stopping() and not step_state.failed and not self._yielded()
            return result
        finally:
            recording.timed("zone", began, zone=zone_name, how=how,
                            seen=self._step_local.seen,
                            complete=None if complete else False)

    def _shared_albums_skip_on_focus(self, mode: str, discover_shared_first: bool) -> bool:
        with self._state_lock:
            trigger = self._sync_trigger
            synced_at = self._shared_albums_synced_at
        if trigger != "focus" or mode == "full" or discover_shared_first:
            return False
        if synced_at is None or (_boottime_sec() - synced_at) >= SHARED_ALBUMS_FOCUS_COOLDOWN_SEC:
            return False
        if any(not tag for tag in self.db.get_album_sync_tags("icloud_shared").values()):
            return False
        return not self.db.waiting_posts()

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
            with self._state_lock:
                sync_trigger = self._sync_trigger
            reuse_libraries = (
                sync_trigger == "focus"
                and mode != "full"
                and not self.db.waiting_adds()
                and not self.db.waiting_posts()
            )
            try:
                # The libraries may be a sign-in's since: this sync's requests are their session's.
                libs, shared_lib, self._sync_session = self._session_libraries(
                    force_refresh=not reuse_libraries, max_age=LIBRARIES_REFRESH_TTL_SEC)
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
                zone_name = _zone_id_req(lib, lib_key).zoneName
                is_shared = zone_name.startswith(SHARED_LIBRARY_ZONES) or getattr(lib, "scope", "") == "shared-library"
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
            discover_user_first = initial_sync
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
            incremental_zones: list[tuple[str, Any, ZoneState]] = []
            crawl_zones: list[tuple[str, Any, ZoneState | None]] = []
            for zone_name, lib, state in zones:
                if mode != "full" and state and state.initial_crawl_done and state.sync_token:
                    incremental_zones.append((zone_name, lib, state))
                else:
                    crawl_zones.append((zone_name, lib, state))

            inc_progress_lock = threading.Lock()
            inc_progress: dict[str, tuple[int, int]] = {
                zn: (0, st.total_remote_count) for zn, _, st in incremental_zones
            }
            inc_report_zone = incremental_zones[0][0] if incremental_zones else ""

            def _report_inc_progress(zn: str, applied: int, total: int, force: bool) -> None:
                with inc_progress_lock:
                    inc_progress[zn] = (applied, total)
                    sum_applied = sum(a for a, _ in inc_progress.values())
                    sum_total = sum(t for _, t in inc_progress.values())
                    self._emit_sync_progress(inc_report_zone, sum_applied, sum_total, "changes", force=force)

            def _run_inc(zone_name: str, lib: Any, state: ZoneState) -> tuple[bool, bool, bool]:
                if self._sync_stopping():
                    return (True, False, False)
                ok, inc_albums_dirty = self._zone_step(
                    "changes", zone_name, self._sync_zone_incremental,
                    zone_name, lib, state.sync_token, state.total_remote_count, _report_inc_progress,
                )
                read_to_end = self._step_local.delta_read_to_end
                # Invalidate cached discovery immediately on a stale token or incomplete delta,
                # before a concurrent cancellation/pause can return early and skip result processing.
                if not ok or not read_to_end:
                    with self._state_lock:
                        self._libraries_discovered_at = None
                return ok, inc_albums_dirty, read_to_end

            inc_results = _for_each_zone("chitra-changes", _run_inc, incremental_zones)
            if self._sync_stopping():
                return

            stale_zones: list[tuple[str, Any, ZoneState | None]] = []
            for (zone_name, lib, state), (ok, inc_albums_dirty, read_to_end) in zip(incremental_zones, inc_results):
                if ok:
                    every_zone_read = every_zone_read and read_to_end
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
                else:
                    self._log(f"Sync token stale for {zone_name}; falling back to newest-first crawl")
                    stale_zones.append((zone_name, lib, state))

            if stale_zones:
                if reuse_libraries:
                    # Cached libraries may hold the rejected syncToken or a removed zone.
                    # Rather than patching the zone plan mid-run, queue a clean discovery-backed
                    # incremental sync and return before settling deletions or reporting read.
                    with self._state_lock:
                        self._libraries_discovered_at = None
                    self._sync_again()
                    return
                crawl_zones.extend(stale_zones)

            for zone_name, lib, state in crawl_zones:
                if self._sync_stopping():
                    return
                self.db.upsert_zone_state(USER_ALBUMS_SYNC_SENTINEL, initial_crawl_done=False)
                self._recently_deleted_stale(zone_name)
                self.db.owe_people(zone_name)  # a crawl doesn't see what changed since the last token
                self.db.owe_faces(zone_name)
                self.db.owe_members(zone_name)
                self.db.owe_bursts(zone_name)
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
            _for_each_zone("chitra-rd", lambda zone_name, lib, _: self._zone_step(
                "recently_deleted", zone_name, self._sync_recently_deleted, zone_name, lib), zones)
            if self._sync_stopping():
                return

            # Deletions wait until here: only the whole run shows how many there are (F2.14).
            # Before the albums, whose counts and covers leave deleted photos out.
            deleted = self._settle_deletions() if every_zone_read else 0

            # What follows is not waited for, and its failures don't fail the sync: the next one reads that again.
            if not self._sync_stopping():
                if every_zone_read and not self._sync_failure:
                    self._photos_read()
                else:
                    self._photos_not_read()
                # If a guest is waiting on the queued discovery-backed follow-up run (arrived during
                # a cached focus sync), yield before the album phase so the follow-up starts at once.
                with self._state_lock:
                    if self._sync_next_askers and self._sync_next_mode is not None:
                        return

            # Sync user iCloud Albums & folders (PrimarySync) when initial crawl ran,
            # album/container records changed, full sync was requested,
            # or a Shared Library account hasn't finished its cross-zone relation backfill.
            if not self._sync_stopping() and primary_zone_lib is not None:
                p_zone, p_lib = primary_zone_lib
                rel_state = self.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY) if has_shared_library else None
                # Without albums there are none to read, and the first one comes as a change.
                relations_pending = has_shared_library and (
                    mode == "full" or rel_state is None or not rel_state.initial_crawl_done
                ) and self.db.count_active_albums() > 0
                members_state = self.db.get_zone_state(USER_ALBUMS_SYNC_SENTINEL)
                members_pending = members_state is None or not members_state.initial_crawl_done
                # A listing asked for first and None failed.
                if (user_albums is not None if discover_user_first
                        else albums_need_sync or relations_pending or members_pending):
                    self._zone_step(
                        "albums", p_zone, self._sync_user_albums,
                        p_zone, p_lib, has_shared_library=has_shared_library, mode=mode, discovered=user_albums,
                    )

            if (not self._sync_stopping() and shared_lib is not None
                    and not self._shared_albums_skip_on_focus(mode, discover_shared_first)
                    and (shared_albums is not None or not discover_shared_first)):
                self._zone_step("albums", "shared_albums", self._sync_shared_albums, shared_lib, mode=mode,
                                discovered=shared_albums)

            # Recover any missing album cover thumbnails (user + shared) not yet on disk.
            if not self._sync_stopping():
                self._queue_missing_album_covers()
            self._albums_read()
            # Shared Library photos whose add waits for iCloud (#686): the photos and albums are current,
            # and the discovery listed every library (one it left out may be where a photo went).
            # A focus run that reused cached discovery defers newly queued waiting writes to a
            # discovery-backed follow-up run rather than settling them against a cached zone map.
            if (every_zone_read and not self._sync_failure and self._albums_listed and self._scope_unlisted is None
                    and not self._sync_stopping()):
                if reuse_libraries:
                    if self.db.waiting_adds():
                        self._sync_again()
                else:
                    self._add_waiting()
            # Photos uploaded to be posted to a Shared Album (#670): those the read-back missed are in the
            # catalog now, if this run read every library.
            if not self._sync_stopping():
                if reuse_libraries:
                    if self.db.waiting_posts():
                        self._sync_again()
                    self._start_post_waiting(read_since_ms=0)
                else:
                    self._start_post_waiting(
                        read_since_ms=self._run_began_ms if (every_zone_read and not self._sync_failure
                                                             and self._scope_unlisted is None) else 0)

            shared_zones = [zone for zone in crawled_zones if zone[0].startswith(SHARED_LIBRARY_ZONES)]
            for zone in shared_zones:
                if not zone[2].members_read and not self._sync_stopping():
                    self._zone_step("members", zone[0], self._read_library_members, *zone[:2])

            # Edits, media types, then details, for zones crawled before they were stored
            # (migrations 027, 008 and 017). Edits first: those photos show without them until then
            # (#678). Media types next: the sidebar counts them.
            # Then the people (019), for a new library and whenever some changed. Last the faces
            # confirmed in photos (020), for a new library and whenever photos changed. After
            # them, who added the photos of a Shared Library crawled before that was stored (028), and
            # the frames of bursts that no crawl sees (029), for a new library too.
            personal = [zone for zone in crawled_zones if zone[0] == PERSONAL_ZONE]
            burst_deletions: dict[str, tuple[list[AssetRow], set[str], str]] = {}
            # Each with the zones that owe it, and the state's field with how far it is: None if that isn't
            # stored, so it counts from 0, and "" if it can't tell.
            passes = [
                ("edits", self._backfill_zone_edits,
                 [zone for zone in crawled_zones if not zone[2].edits_backfilled], "edits_backfill_rowid"),
                ("media_types", self._backfill_zone_media_kinds,
                 [zone for zone in crawled_zones if not zone[2].media_kinds_backfilled], "media_kinds_backfill_rowid"),
                ("details", self._backfill_zone_details,
                 [zone for zone in crawled_zones if not zone[2].details_backfilled], "details_backfill_rowid"),
                ("people", self._backfill_people,
                 [zone for zone in personal if self._face_crops_lost(zone[0]) or not zone[2].people_backfilled], ""),
                ("faces", self._backfill_faces, [zone for zone in personal if not zone[2].faces_backfilled], ""),
                ("contributors", self._backfill_zone_contributors,
                 [zone for zone in shared_zones if not zone[2].contributors_backfilled], "contributors_backfill_rowid"),
                ("bursts", partial(self._backfill_bursts, burst_deletions),
                 [zone for zone in crawled_zones if not zone[2].bursts_backfilled], None),
            ]
            if any(owed for _, _, owed, _ in passes) and not self._sync_stopping():
                with self._state_lock:
                    self._sync_backfilling = True
                # The library is up to date: the UI must not show it syncing for this. It hears
                # first what goes on, so that it doesn't show nothing running in between.
                self._flush_catalog_batch()
                idle = False
                for phase, backfill, owed, rowid in passes:
                    if not owed:
                        continue
                    # To the user, who added a photo is one of its details, and so is the rest of its burst.
                    self._begin_background("details" if phase in ("contributors", "bursts") else phase,
                                           [(name, getattr(state, rowid) if rowid else 0) for name, _, state in owed
                                            if rowid != ""])
                    if not idle:
                        self._emit_sync_progress("", 0, 0, "idle", force=True)
                        idle = True
                    for zone in owed:
                        self._zone_step(phase, zone[0], backfill, *zone)
                    if phase == "bursts" and every_zone_read and not self._sync_stopping():
                        self._record_burst_deletions(burst_deletions, [zone[0] for zone in owed])
                        self._settle_deletions(deleted)  # also if the pass only found held ones live again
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
        self._step_local.failed = True
        redacted = redact_text(message)
        with self._state_lock:
            self._sync_failure = redacted
        self._emit({"event": "error", "code": code, "reason": "sync_failed", "message": redacted})

    # ------------------------------------------------------------------
    # changes/zone
    # ------------------------------------------------------------------
    def _sync_zone_incremental(
        self,
        zone_name: str,
        lib: Any,
        sync_token: str,
        known_total: int,
        progress: Callable[[str, int, int, bool], None],
    ) -> tuple[bool, bool]:
        """Apply one changes/zone delta in bounded steps.

        Changes are applied as they stream in, CHANGES_APPLY_CHUNK changed assets
        (converted, upserted, released) and TOMBSTONE_APPLY_CHUNK tombstones at a
        time, so memory and write-lock hold times don't grow with the delta. A photo is
        stored from the records the delta brought, and only what is missing of them is
        looked up: an edited photo's master, or a record without all its fields (#825).
        Whenever every change up to the end of a changes/zone page has
        been applied, that page's sync token is saved, so a delta interrupted after
        hours resumes there instead of starting over.

        Returns ``(ok, albums_dirty)``. ``ok`` is False only when the sync token is
        unusable and the zone must be crawled again. A delta that could not be read or
        applied is reported to the UI, keeps its token and is retried by the next sync.

        Deletions are only recorded, before the token moves past them; _run_sync settles them
        once every zone is read. ``_step_local.delta_read_to_end`` says whether this one was.

        A live stand-in of a Shared Library photo in the Personal Library's zone is not looked
        up: it holds no photo. Apple's devices keep changing them, so in a library of mostly
        Shared Library photos they are most of the delta (#793). Their tombstones are applied.
        """
        self._step_local.delta_read_to_end = False
        progress(zone_name, 0, known_total, True)

        changed: dict[str, str] = {}  # the changed assets' ids, in order, with their type: "" for an error entry
        # Their records and masters, the last the delta held of each; None for a master that is yet to
        # come, or to be looked up.
        brought: dict[str, CKRecord | None] = {}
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
        share_changed = False

        def _forget(name: str) -> None:
            """The photo no longer waits, and its records are not held: memory must not grow with the delta."""
            changed.pop(name, None)
            brought.pop(_extract_master_ref_name(brought.pop(name, None)) or "", None)

        def _albums_changed() -> None:
            nonlocal albums_dirty
            if not albums_dirty:
                self.db.upsert_zone_state(USER_ALBUMS_SYNC_SENTINEL, initial_crawl_done=False)
                self._recently_deleted_stale(zone_name)  # any change in the zone
            albums_dirty = True

        def _flush() -> None:
            nonlocal reread, people_changed, share_changed, stand_ins
            if people_changed:  # stored before the token moves past them; read after the sync
                self.db.owe_people(zone_name)
                people_changed = False
            if share_changed:  # likewise
                self.db.owe_members(zone_name)
                share_changed = False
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
                unreadable: dict[str, str] = {}
                resolved = self._batch_lookup_assets(
                    lib, zone_name, items, cache=False, strict=True,
                    have={n: rec for n, rec in brought.items() if rec},
                    unreadable=unreadable, stopping=self._sync_stopping,
                )
                if self._sync_stopping():
                    return
                self._forget_live_assets(ids)  # before their new keys are stored
                rows: list[AssetRow] = []
                for rid in ids:
                    asset = resolved.pop(rid, None)
                    if asset is None:
                        self._record_missing(rid, unreadable)
                        if not changed[rid]:
                            _albums_changed()  # an error entry, and no photo: it could be a new album's
                        continue
                    try:
                        rows.append(_asset_to_row(asset, zone_name))
                    except Exception as exc:
                        self._log(f"Skipping malformed changed record {rid}: {exc}")
                        self._record_skip("CPLAsset", type(exc).__name__, rid, str(exc))
                resolved.clear()
                # An album's listing leaves deleted and hidden photos out, so an album read
                # meanwhile lost this one, and no album change comes with its return.
                if self.db.any_photo_not_live(r.asset_id for r in rows if not r.is_deleted and not r.is_hidden):
                    self.db.mark_album_members_pending()
                for start in range(0, len(rows), DB_COMMIT_BATCH_SIZE):
                    with self._bulk_write_lock:
                        u, d = self._upsert_asset_batch(rows[start : start + DB_COMMIT_BATCH_SIZE])
                        self.db.pace_bulk_write()
                    stats["upserted"] += u
                    stats["deleted"] += d
                    self._note_catalog_change(u, 0, d)
                folded = self.db.folded(r.asset_id for r in rows if r.burst_id)
                for row in rows:
                    if not row.is_deleted and not row.is_hidden and row.asset_id not in folded:
                        eager.append((row.capture_epoch_ms, row.asset_id))
                if len(eager) > EAGER_THUMB_PREFETCH:
                    eager.sort(reverse=True)
                    del eager[EAGER_THUMB_PREFETCH:]
                stats["applied"] += len(ids)
                # Only now: a failure above must leave the changes pending.
                changed.clear()
            brought.clear()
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
            progress(zone_name, stats["applied"], known_total, False)

        def _checkpoint(token: str | None) -> None:
            # A pause or shutdown cuts lookups short, so the last flush may not have applied everything.
            if token and token != sync_token and not self._sync_stopping():
                self.db.save_sync_token(zone_name, token)

        try:
            # Only a token seen during this iteration can become safe: before the first record
            # lib.current_sync_token may hold one from an unrelated query.
            page_token: str | None = None

            def _open_changes() -> Iterator[tuple[str, str, bool, bool, str, dict[str, CKRecord | None]]]:
                it = iter(_zone_changes(lib, sync_token))
                try:
                    first = next(it)
                except StopIteration:
                    return iter(())
                return itertools.chain((first,), it)

            for rec_name, rec_type, deleted, sparse, tok, records in _retry_transient(
                _open_changes, stopping=self._sync_stopping
            ):
                if self._sync_stopping():
                    return (True, albums_dirty)
                if tok != page_token:
                    # A new page started: every record of page_token's page has been read.
                    if page_token is not None:
                        safe_token = page_token
                    page_token = tok
                records_read += 1
                self._note_seen(1)
                if not rec_name:
                    continue
                if rec_name == SHARE_RECORD:
                    share_changed = True
                    continue
                # A deletion or an error carries no record type: recognise album records by their name.
                if rec_type in ("CPLAlbum", "CPLContainerRelation") or (
                    not rec_type and (rec_name in album_ids or _parse_relation_record_name(rec_name))
                ):
                    _albums_changed()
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
                    _forget(rec_name)  # iCloud no longer has what changed before
                elif sparse and rec_type == "CPLAsset":
                    stand_ins += 1  # it has no master: a lookup would find no photo (#793)
                    _forget(rec_name)  # nor in one that was a photo when it changed before
                elif rec_name in brought and rec_name not in changed:  # the master of a photo that waits
                    brought[rec_name] = records.get(rec_name)
                elif rec_type in ("CPLAsset", ""):
                    _forget(rec_name)  # an older version of it
                    for name in records:  # its master, if an error entry for that came before
                        changed.pop(name, None)
                    changed[rec_name] = rec_type
                    brought |= records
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
            if self._sync_stopping():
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
        self._step_local.delta_read_to_end = True
        self._flush_catalog_batch()

        if eager:
            self._queue_thumbs({aid: ms for ms, aid in sorted(eager, reverse=True)})
        return (True, albums_dirty)

    # ------------------------------------------------------------------
    # Recently Deleted (#24)
    # ------------------------------------------------------------------
    def _recently_deleted_due(self, zone_name: str) -> bool:
        key = zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX
        state = self.db.get_zone_state(key)
        if state is not None and state.initial_crawl_done:
            return False
        # An unfinished crawl resumes from the oldest row it stored (zone_crawl_frontier_ms):
        # until it is done, every row of the zone must be the crawl's.
        crawl = self.db.get_zone_state(zone_name)
        return crawl is not None and crawl.initial_crawl_done

    def _recently_deleted_stale(self, zone_name: str) -> None:
        """The zone changed: its Recently Deleted is listed again by this or a later sync."""
        key = zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX
        state = self.db.get_zone_state(key)
        if state is None or state.initial_crawl_done:
            self.db.upsert_zone_state(key, initial_crawl_done=False)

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
        if self._sync_stopping() or not self._recently_deleted_due(zone_name):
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
                fresh = self._batch_lookup_assets(
                    lib, zone_name, list(live.items()), cache=False, strict=True,
                    stopping=self._sync_stopping,
                )
                if self._sync_stopping():
                    return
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
        self.db.upsert_zone_state(zone_name + RECENTLY_DELETED_SENTINEL_SUFFIX, total_remote_count=len(rows),
                                  initial_crawl_done=True)
        self._note_catalog_change(0, changed, 0)

    # ------------------------------------------------------------------
    # Initial newest-first crawl
    # ------------------------------------------------------------------
    def _session_replaced(self) -> bool:
        """Whether a newer sign-in owns this sync's session. Does not report or end anything."""
        with self._state_lock:
            return self._replaced_locked(self._sync_session)

    def _session_gone(self) -> bool:
        """Whether this sync's session is no longer usable: a newer sign-in replaced it or has begun, a
        sign-in to another account closed it (account_mismatch), iCloud refused it, or signing out has
        begun."""
        api, guard = self._sync_session
        with self._state_lock:
            return (self._retired or self._api is not api or self._api_guard is not guard
                    or not self._auth_ready.is_set())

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

        # Created after the first slow page, so a fast link stays the serial crawl.
        ahead: _PageAhead | None = None
        # After a 429 the rest of this crawl asks one page at a time.
        throttled = False

        def waits_end() -> bool:
            # A sign-in doesn't stop the sync, but the old session's crawl must not hold up the next.
            return self._sync_stopping() or self._session_replaced()

        # Every page query, the pipeline's and the crawl's own: never more than CRAWL_IN_FLIGHT at once.
        slots = threading.BoundedSemaphore(max(1, CRAWL_IN_FLIGHT))
        # The last asset of the page stored last. A page fetched ahead must start with it
        # (CRAWL_OVERLAP), or it came from an older snapshot than the page before it.
        last_id: str | None = None

        def _close_ahead() -> None:
            # Waits for running pages: each moves lib.current_sync_token, as a serial
            # crawl's pages do, and none may move it after the crawl reads it.
            nonlocal ahead
            if ahead is not None:
                ahead.close()
                ahead = None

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
                self._queue_thumbs(dict(pending_eager))
                pending_eager.clear()

        def _query(page_offset: int) -> list:
            with slots:
                # Checked just before sending: a sibling's 429 or refusal, a newer sign-in or a
                # stop may have come while this query waited for its slot or between tries.
                halt = ahead.halt() if ahead is not None else None
                if halt is not None:
                    raise halt
                if self._session_replaced() or self._sync_stopping():
                    raise InterruptedError("crawl stopping")
                return list(all_album._get_photos_at(page_offset, DirectionEnum.ASCENDING, CRAWL_PAGE_SIZE))

        def _read_page(page_offset: int, tries: int = 0) -> list:
            """One page, asked for again when the connection drops. Not a throttle or an auth failure.
            ``tries`` counts the attempts already made at it (a page fetched ahead)."""
            while True:
                try:
                    return _query(page_offset)
                except Exception as exc:
                    tries += 1
                    # A replaced session is not asked again. Reporting stays with _fetch_page,
                    # so a refusal is told once.
                    if (tries >= CRAWL_PAGE_TRIES or not _page_retryable(exc)
                            or self._session_replaced() or self._sync_stopping()):
                        raise
                if not _wait_unless(waits_end, 0.5 * tries):
                    raise InterruptedError("crawl stopping")

        def _enable_ahead() -> None:
            nonlocal ahead
            if ahead is not None or throttled or CRAWL_IN_FLIGHT <= 1 or total <= 0:
                return
            ahead = _PageAhead(_query, stop=self._sync_stopping, limit=CRAWL_IN_FLIGHT)

        def _fetch_raw(page_offset: int, fresh: bool) -> tuple[list, bool]:
            """The page's assets, and whether they were fetched ahead rather than just now."""
            fut, tries = None, 0
            if ahead is not None:
                if fresh:
                    ahead.drop()
                else:
                    fut = ahead.take(page_offset)  # a miss drops every other page in flight
            if fut is not None:
                try:
                    return fut.result(), True
                except Exception as exc:
                    if not _page_retryable(exc):
                        raise
                    # A dropped connection: the crawl reads the page again itself, and the
                    # worker's attempt was the first of its tries.
                    if not _wait_unless(waits_end, 0.5):
                        raise InterruptedError("crawl stopping") from exc
                    tries = 1
            started = time.perf_counter()
            raw = _read_page(page_offset, tries)
            if (time.perf_counter() - started) * 1000 >= CRAWL_PIPELINE_AFTER_MS:
                _enable_ahead()
            return raw, False

        def _fetch_or_wait(page_offset: int, fresh: bool) -> tuple[list, bool]:
            """The first throttle waits as long as iCloud asks, ends the pipeline and asks for
            the page once more. Any later throttle stops the crawl; the next sync continues."""
            nonlocal throttled
            try:
                return _fetch_raw(page_offset, fresh)
            except Exception as exc:
                wait_s = _throttle_wait_s(exc)
                if wait_s is None or throttled or self._session_replaced():
                    raise
                throttled = True
                _close_ahead()
                self._log(f"iCloud throttled the crawl of {zone_name}; waiting {wait_s:g} s, then one page at a time")
                if not _wait_unless(waits_end, wait_s):
                    raise InterruptedError("crawl stopping") from exc
                return _read_page(page_offset), False

        def _schedule_ahead(start: int, page_len: int) -> None:
            """Later pages of a stable walk, so their round trips overlap this page's write."""
            if ahead is None or page_len < CRAWL_PAGE_SIZE:
                return
            step = CRAWL_PAGE_SIZE - CRAWL_OVERLAP
            # A full page has set the frontier, so the next fetch starts CRAWL_OVERLAP ranks early.
            ahead.schedule_from(start + page_len - CRAWL_OVERLAP, step, total)

        def _fetch_page(page_offset: int, fresh: bool = False) -> list[tuple[AssetRow, Any]] | None:
            ahead_page = False
            try:
                # Rank 0 is newest in CloudKit's CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted.
                raw, ahead_page = _fetch_or_wait(page_offset, fresh)
            except InterruptedError:
                return None  # stopping between retries: not a failed sync
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    throttle = isinstance(exc, PyiCloudAPIResponseException) or _throttle_wait_s(exc) is not None
                    code = "rate_limited" if throttle else "network"
                    self._sync_failed(code, f"Crawl error: {_sync_error_text(exc)}")
                return None
            self._note_seen(len(raw))
            page: list[tuple[AssetRow, Any]] = []
            for asset in raw:
                try:
                    page.append((_asset_to_row(asset, zone_name), asset))
                except Exception as exc:
                    self._log(f"Skipping malformed asset in {zone_name}: {exc}")
                    self._record_skip("CPLAsset", type(exc).__name__,
                                      str(getattr(asset, "id", "") or ""), str(exc))
            if ahead_page and last_id is not None and (not page or page[0][0].asset_id != last_id):
                # Fetched before the page it follows was: an older snapshot. Ask for it now.
                self._log(f"Crawl page of {zone_name} at rank {page_offset} is out of date; fetching it again")
                return _fetch_page(page_offset, fresh=True)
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
                if page and (first_ms == 0 or first_ms >= frontier):
                    return page, start
                # The page starts below the frontier (or past the end): rows moved up.
                # Pages already in flight were fetched at offsets that shift has invalidated.
                if ahead is not None:
                    ahead.drop()
                rewinds += 1
                self._log(f"Crawl gap in {zone_name} at rank {start}; rewinding {back}")
                start = max(0, start - back)
                back *= 2

        def _ingest_page(page: list[tuple[AssetRow, Any]], *, pin_head: bool) -> None:
            nonlocal eager_queued, pinned_count, frontier
            for row, asset in page:
                if row.capture_epoch_ms != 0 and (frontier is None or row.capture_epoch_ms < frontier):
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
                else:
                    self._forget_live_assets((row.asset_id,))  # it may have changed since
                if should_pin:
                    pinned_count += 1
                pending_rows.append(row)
                if is_eager:
                    pending_eager.append((row.asset_id, row.capture_epoch_ms))
                    eager_queued += 1

        offset = 0
        skip_backfill = False

        try:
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
                if len(page0) < max(1, CRAWL_PAGE_SIZE // 2):
                    offset = len(page0)
                    skip_backfill = True
                else:
                    # Page 0 already fetched [0, len(page0)); never re-fetch page 0 twice.
                    offset = max(len(page0), resume_base_offset)
                    if ahead is not None:
                        # Followers of page 0 are not where a resumed crawl continues.
                        ahead.drop()
                        resume_start = max(0, offset - CRAWL_OVERLAP) if frontier is not None else offset
                        ahead.schedule_from(resume_start, CRAWL_PAGE_SIZE - CRAWL_OVERLAP, total)

            while not skip_backfill and not self._sync_stopping():
                synced = max(offset, existing_zone_count)
                self._emit_sync_progress(zone_name, min(synced, total) if total > 0 else synced, total, "crawl")

                page, start = _fetch_aligned(offset)
                if page is None:
                    _flush_pending(commit_offset=pending_commit_offset)
                    return

                if not page:
                    break

                pages_fetched += 1
                is_first_page = start == 0
                _ingest_page(page, pin_head=start < PINNED_HEAD_ASSET_LIMIT)
                page_len = len(page)
                last_id = page[-1][0].asset_id
                _schedule_ahead(start, page_len)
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

                # A short page is the end unless the album still reports more assets; then
                # one more (empty or not) page decides.
                if page_len < max(1, CRAWL_PAGE_SIZE // 2) and (total <= 0 or offset >= total):
                    break
        finally:
            # No page query runs past here.
            _close_ahead()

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
                # kinds, details, edits or contributors. Finishing later pages must not discard their repair.
                **{field: existing_state is None or getattr(existing_state, field) for field in (
                    "media_kinds_backfilled", "details_backfilled", "edits_backfilled", "contributors_backfilled")},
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
        self.db.upsert_zone_state(USER_ALBUMS_SYNC_SENTINEL, initial_crawl_done=False)
        self._emit_sync_progress(zone_name, 0, 0, "albums", force=True)
        root_sentinel = "----Root-Folder----"
        album_rows: list[AlbumRow] = []
        albums_to_populate: list[tuple[str, Any]] = []

        try:
            seen_ids: set[str] = set()
            for idx, rec in enumerate(lib._fetch_album_records()):
                if self._sync_stopping():
                    return None
                rec_id = _record_str(rec, "recordName")
                if not rec_id or rec_id == root_sentinel or rec_id in seen_ids:
                    continue
                if bool(_field_val(rec, "isDeleted", False)):
                    continue
                atype = _int_or(_field_val(rec, "albumType"), AlbumTypeEnum.ALBUM.value)
                if atype == AlbumTypeEnum.SMART_ALBUM.value:
                    continue
                title = _decode_b64_text(_field_val(rec, "albumNameEnc", None))
                if title is None:
                    continue
                seen_ids.add(rec_id)
                parent_raw = str(_field_val(rec, "parentId", "") or "")
                parent_id = "" if parent_raw == root_sentinel else parent_raw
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
                        position=_int_or(_field_val(rec, "position"), idx),
                        sort_ascending=_int_or(_field_val(rec, "sortAscending"), 1) == 1,
                        sync_tag=_record_str(rec, "recordChangeTag"),
                        updated_epoch_ms=mod_ms,
                    )
                )
                if kind == "album":
                    converted = lib._convert_record_to_album(rec)
                    if converted is not None:
                        albums_to_populate.append((rec_id, converted))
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
        self._albums_updated(changed)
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
        self._albums_updated(self.db.merge_album_relations("icloud", [], gone)[0])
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
        self._albums_updated(changed, cover_ids)

        # For iCloud Shared Library accounts, PrimarySync's CPLContainerRelationLiveByAssetDate
        # index omits relations whose CPLAsset lives in SharedSync-*. Scan PrimarySync's
        # changes/zone with minimal desiredKeys (resumable & token-checkpointed) so all
        # Shared Library album memberships sync completely and update incrementally thereafter.
        if has_shared_library and active_album_ids and not self._sync_stopping():
            all_members_ok = self._sync_primary_album_relations(
                zone_name, lib, active_album_ids=active_album_ids, mode=mode
            ) and all_members_ok

        if all_members_ok and not self._sync_stopping():
            self.db.upsert_zone_state(USER_ALBUMS_SYNC_SENTINEL, initial_crawl_done=True)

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
        if not hasattr(service, "service_endpoint"):  # a stand-in
            return True
        state = self.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
        sync_token: str | None = None
        if mode != "full" and state is not None and state.sync_token:
            sync_token = state.sync_token

        url = f"{service.service_endpoint}/changes/zone?{urlencode(service.params)}"

        pending_ops: dict[tuple[str, str], AlbumMemberRow | None] = {}
        pages_since_flush = 0
        pages_total = 0
        last_token = sync_token
        # Every album with a relation from the feed's start to last_token: one found later that isn't
        # here has nothing to go back for (sync_albums_metadata). None once that isn't sure.
        seen = self.db.album_relations_seen() if last_token else set()
        # An album made in Chitra while the read runs is in no listing (add_created_album). Each album
        # the read doesn't keep is looked up once: if the catalog takes it later, the relations
        # passed over since the last save make that save drop the position instead.
        kept = set(active_album_ids)
        not_kept: set[str] = set()
        passed: set[str] = set()
        stored_token = state.sync_token if state is not None else None

        def _kept(album_id: str) -> bool:
            if album_id not in kept and album_id not in not_kept:
                (kept if self.db.album_kept(album_id) else not_kept).add(album_id)
            return album_id in kept

        def _flush_relations(done: bool) -> bool:
            nonlocal pages_since_flush, stored_token
            upserts = [(cid, row) for (cid, _iid), row in pending_ops.items() if row is not None]
            deletes = [(cid, iid) for (cid, iid), row in pending_ops.items() if row is None]
            chg, covers = self.db.merge_album_relations("icloud", upserts, deletes)
            pending_ops.clear()
            moved = self.db.save_album_relations_position(last_token, pages_total, done=done, seen=seen,
                                                          since=stored_token, passed=passed)
            passed.clear()
            if moved:
                stored_token = last_token or stored_token
            else:  # the next sync reads them from the start
                self._log("Album relations: an album made here may have some behind the position; reading them again")
                self._ended_short()
            pages_since_flush = 0
            self._albums_updated(chg, covers.values())
            return moved

        self._emit_sync_progress(zone_name, 0, 0, "albums", force=True)
        try:
            while not self._sync_stopping():
                zone_req: dict[str, Any] = {
                    "zoneID": lib.zone_id,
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

                resp = service.session.post(
                    url,
                    json={"zones": [zone_req]},
                    headers={"Content-Type": "text/plain"},
                    timeout=(15, 60),
                )
                payload = resp.json()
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
                        seen = set()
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
                            if _kept(container_id):
                                pending_ops[(container_id, item_id)] = None
                        continue
                    if rec.get("serverErrorCode"):
                        seen = None  # it could be any album's relation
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
                    if not cid:
                        seen = None
                    elif seen is not None:
                        seen.add(cid)
                    if not cid or not iid:
                        continue
                    if not _kept(cid):
                        passed.add(cid)
                        continue
                    if bool(_field_val(rec, "isDeleted", False)):
                        pending_ops[(cid, iid)] = None
                        continue
                    pending_ops[(cid, iid)] = AlbumMemberRow(
                        asset_id=iid,
                        position=_int_or(_field_val(rec, "position"), 0),
                        added_epoch_ms=_coerce_epoch_ms(_field_val(rec, "addedDate", None)),
                        is_key_asset=bool(_field_val(rec, "isKeyAsset", False)),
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
                    if not _flush_relations(done=True):
                        break
                    chg, covers = self.db.refresh_album_summaries("icloud", stopping=self._sync_stopping)
                    self._albums_updated(chg, covers.values())
                    break

                if pages_since_flush >= ALBUM_RELATIONS_FLUSH_PAGES:
                    if not _flush_relations(done=False):
                        break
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
        direction = getattr(album_obj, "direction", DirectionEnum.ASCENDING)
        offset = 0
        pos = 0

        while not stopping():
            page = list(album_obj._get_photos_at(offset, direction, page_size))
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
                added_ms = 0
                try:
                    row = _asset_to_row(asset, zone_name, source_id=source_id)
                    added_ms = row.added_epoch_ms
                    extra_rows.append(row)
                    if source_id == "icloud_shared":
                        self._cache_shared_stream_asset(row.asset_id, zone_name, asset)
                except Exception as exc:
                    self._log(f"Skipping malformed album asset {aid}: {exc}")
                    self._record_skip("CPLAsset", type(exc).__name__, aid, str(exc))
                members.append(
                    AlbumMemberRow(
                        asset_id=aid,
                        position=pos,
                        added_epoch_ms=added_ms,
                        is_key_asset=bool(_field_val(asset_rec, "isKeyAsset", False)),
                        can_remove=can_remove(asset_rec),
                    )
                )
                pos += 1

            if new_in_page == 0:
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
    def _list_shared_albums(shared_lib: Any) -> list[Any]:
        """The Shared Albums as iCloud lists them now, with one request."""
        return list(shared_lib.refresh_albums())

    def _discover_shared_albums(self, shared_lib: Any) -> dict[str, Any] | None:
        if self._sync_stopping():
            return None
        self._emit_sync_progress("SharedStream", 0, 0, "albums", force=True)
        with self._state_lock:
            gen = self._shared_albums_gen
        listed_at = _boottime_sec()
        try:
            shared_albums = self._list_shared_albums(shared_lib)
        except Exception as exc:
            self._invalidate_shared_albums_freshness()
            if self._sync_lost_session(exc):
                return None
            self._log(f"Shared Albums listing failed: {exc}")
            self._ended_short()
            return None
        self._shared_albums_discovered_stamp = (gen, listed_at)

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
        self._albums_updated(self.db.sync_albums_metadata(
            "icloud_shared", album_rows,
            gone=[aid for aid in self.db.get_album_sync_tags("icloud_shared") if aid not in listed]))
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
            page_size=SHARED_STREAM_CRAWL_PAGE_SIZE,
            expected_total=expected_total,
            stopping=stopping,
            can_remove=lambda record: owned or (caller != "" and str(_field_val(record, "contributedBy")) == caller),
        )
        for start in range(0, len(asset_rows), DB_COMMIT_BATCH_SIZE):
            self._upsert_asset_batch(asset_rows[start : start + DB_COMMIT_BATCH_SIZE])
        n_chg, cover_id = self.db.replace_album_members("icloud_shared", album_id, members, sync_tag=sync_tag)
        self._albums_updated(n_chg, [cover_id] if cover_id else [])

    def _sync_shared_albums(
        self, shared_lib: Any, *, mode: str = "incremental",
        discovered: dict[str, Any] | None = None,
    ) -> None:
        if self._sync_stopping():
            return
        if discovered is None:
            discovered = self._discover_shared_albums(shared_lib)
        if discovered is None:
            self._invalidate_shared_albums_freshness()
            return
        if self._sync_stopping():
            return
        stamp = self._shared_albums_discovered_stamp
        existing_tags = self.db.get_album_sync_tags("icloud_shared")
        v2_state = self.db.get_zone_state(SHARED_STREAM_SYNC_SENTINEL, source_id="icloud_shared")
        need_count_verify = mode == "full" or v2_state is None or not v2_state.initial_crawl_done
        existing_counts = self.db.get_album_counts("icloud_shared") if need_count_verify else {}

        all_ok = True
        for aid, alb in discovered.items():
            if self._sync_stopping():
                all_ok = False
                break
            ctag = str(getattr(alb, "_album_ctag", "") or "")
            unchanged = mode != "full" and ctag and existing_tags.get(aid) == ctag
            if unchanged and not need_count_verify:
                continue
            try:
                remote_len = int(alb._get_len())
            except Exception:
                remote_len = None
            if unchanged and remote_len in (None, existing_counts.get(aid, 0)):
                continue
            try:
                self._read_shared_album(alb, aid, sync_tag=ctag, expected_total=remote_len)
            except Exception as exc:
                all_ok = False
                if self._sync_lost_session(exc):
                    return
                self._log(f"Shared Album sync failed for {aid}: {exc}")
                self._ended_short()

        if all_ok and not self._sync_stopping():
            with self._state_lock:
                if stamp is not None and self._shared_albums_gen == stamp[0]:
                    self._shared_albums_synced_at = stamp[1]
            if need_count_verify:
                self.db.upsert_zone_state(
                    SHARED_STREAM_SYNC_SENTINEL,
                    sync_token=None,
                    total_remote_count=len(discovered),
                    initial_crawl_done=True,
                    source_id="icloud_shared",
                )
        elif not all_ok:
            self._invalidate_shared_albums_freshness()

    def _queue_thumbs(self, taken: dict[str, int]) -> None:
        """Have the thumbnails of these photos downloaded, given when each was taken."""
        self._downloader.queue_fetches(tier="thumb", asset_ids=list(taken), priority=PRIO_EAGER_NEWEST, order_ms=taken)

    def _albums_updated(self, changed: int, covers: Iterable[str] = ()) -> None:
        """Tell the app if albums changed, and have the thumbnails of their new covers downloaded."""
        if changed > 0:
            self._emit({"event": "albums_updated"})
        if covers := list(covers):
            self._downloader.queue_fetches(tier="thumb", asset_ids=covers, priority=PRIO_EAGER_NEWEST)

    def _queue_missing_album_covers(self) -> None:
        """Queue thumbnail fetches for any active album covers not yet cached on disk."""
        covers = self.db.list_album_cover_assets()
        missing: dict[str, int] = {}
        for info in covers:
            aid = str(info["asset_id"])
            cache_key, ext, _ = _cache_plan_for_info(aid, "thumb", info)
            abs_path = self.cache_dir / sharded_rel_path("thumb", cache_key, ext)
            if abs_path.is_file() and abs_path.stat().st_size > 0:
                continue
            missing[aid] = int(info.get("capture_epoch_ms") or 0)
        if missing:
            self._queue_thumbs(missing)

    # ------------------------------------------------------------------
    # Backfills of zones synced before a migration stored more of each photo
    # ------------------------------------------------------------------
    def _backfill_zone(self, zone_name: str, lib: Any, what: str, keys: list[str], cursor_rowid: int, limit: int, *,
                       read: Callable[[str, int, int], list[Any]], ask: Callable[[list[Any]], Iterable[str]],
                       store: Callable[..., int], private_errors: bool = False) -> None:
        """Look up the zone's assets that ``read`` lists once, ``limit`` at a time: the records ``ask``
        names of each batch, which ``store`` gets by name. One that didn't come back isn't among them.
        ``private_errors``: an error may quote people's ids, so only its type is logged.

        A rowid cursor is saved with every batch, so an interrupted pass resumes where it
        stopped. It gives way to a queued sync between batches; that sync, or a later one,
        goes on from the saved cursor.
        """
        client = getattr(_all_photos(lib), "_client", None)
        done = not hasattr(client, "lookup")
        if done:
            store([], {}, zone_name=zone_name, last_rowid=cursor_rowid, done=True)
        stored = 0
        while not done and not self._sync_stopping() and self._sync_next_mode is None:
            self._run_pages += 1
            batch = read(zone_name, cursor_rowid, limit)
            by_name: dict[str, Any] = {}
            if batch:
                try:
                    records = _lookup_records(client, list(ask(batch)), _zone_id_req(lib, zone_name), desired_keys=keys)
                except Exception as exc:
                    if not self._sync_lost_session(exc):
                        reason = type(exc).__name__ if private_errors else exc
                        self._log(f"{what} backfill lookup failed in {zone_name}: {reason}")
                    self._ended_short()
                    return
                for rec in records:
                    code = getattr(rec, "serverErrorCode", None)
                    if code in RETRYABLE_RECORD_ERRORS:
                        # Before the cursor moves, so the next sync looks this batch up again.
                        self._log(f"{what} backfill paused in {zone_name}: records/lookup {code}")
                        self._ended_short()
                        return
                    if not code and not getattr(rec, "deleted", None):  # a tombstone has no fields
                        by_name[str(getattr(rec, "recordName", ""))] = rec
                self._record_unreadable(records)
                cursor_rowid = batch[-1][0]
            done = len(batch) < limit
            stored += store(batch, by_name, zone_name=zone_name, last_rowid=cursor_rowid, done=done)
            self._step_background(len(batch))
            self.db.pace_bulk_write()
        if stored:
            self._log(f"{what} backfill stored {stored} item(s) in {zone_name}")

    def _backfill_zone_edits(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up the zone's edited photos once, for the keys of their files as edited (027, #678): few of a
        library's photos, and only their own records.

        One whose record didn't come back, or has no such file, keeps the keys it has.
        """
        def store(batch: list[Any], by_name: dict[str, Any], **at: Any) -> int:
            updated = self.db.store_backfilled_edits(
                [(aid, key, _rendered_key(by_name[aid], "thumb"), *before) for _, aid, *before in batch
                 if aid in by_name and (key := _rendered_key(by_name[aid], "display"))], **at)
            # Per batch, so the UI hears about committed rows even if a later batch fails. Also
            # with none, which sends changes held back earlier once they are due.
            self._note_catalog_change(0, updated, 0)
            return updated

        self._backfill_zone(zone_name, lib, "Edits", EDIT_KEYS, state.edits_backfill_rowid,
                            LOOKUP_BATCH_ASSETS * 2,  # as many records as the passes that ask for masters too
                            read=self.db.list_assets_for_edits, ask=lambda batch: [aid for _, aid, *_ in batch], store=store)

    def _backfill_zone_media_kinds(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone once for its media types (008).

        Bits the asset record can't carry (video, Live Photo) were set by migration 008 or by
        sync and are kept. GIFs are the one kind only the master record shows, so the masters
        of ``.gif`` files are looked up in the same request and their itemType decides.
        """
        def gif_masters(batch: list[Any]) -> dict[str, str]:  # several assets can share one
            return {aid: mid for _, aid, mid, name in batch if mid and name.lower().endswith(".gif")}

        def store(batch: list[Any], by_name: dict[str, Any], **at: Any) -> int:
            gif_master_of = gif_masters(batch)
            updates: list[tuple[int, int, str]] = []
            for _, aid, _, _ in batch:
                if (rec := by_name.get(aid)) is None:
                    continue
                keep = MEDIA_KINDS_NOT_FROM_ASSET
                kinds = _asset_record_kinds(rec)
                if (master := by_name.get(gif_master_of.get(aid, ""))) is not None:
                    keep &= ~MEDIA_ANIMATED
                    kinds |= _master_record_kinds(master)
                updates.append((kinds, keep, aid))
            updated = self.db.update_asset_media_kinds(updates, **at)
            self._note_catalog_change(0, updated, 0)  # per batch, as for the edits
            return updated

        self._backfill_zone(zone_name, lib, "Media type", MEDIA_KIND_KEYS, state.media_kinds_backfill_rowid,
                            LOOKUP_BATCH_ASSETS, read=self.db.list_assets_for_media_kinds, store=store,
                            ask=lambda batch: [row[1] for row in batch] + sorted(set(gif_masters(batch).values())))

    def _backfill_zone_details(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone and its master once, for asset_details (017).

        An asset whose record or master didn't come back is passed over:
        its details aren't known, and a delta may have stored them already.

        Nothing on screen depends on the rows, so the UI isn't told about them.
        """
        def store(batch: list[Any], by_name: dict[str, Any], **at: Any) -> int:
            updates = [(aid, _asset_details(by_name[aid], by_name.get(mid))) for _, aid, mid in batch
                       if aid in by_name and (not mid or mid in by_name)]
            self.db.store_backfilled_details(updates, **at)
            return len(updates)

        self._backfill_zone(zone_name, lib, "Details", DETAIL_KEYS, state.details_backfill_rowid, LOOKUP_BATCH_ASSETS,
                            read=self.db.list_assets_for_details, store=store,
                            # Several assets can share a master, so each name is asked for once.
                            ask=lambda batch: dict.fromkeys(name for _, *names in batch for name in names if name))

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
        pages = _change_pages(lib, token, desiredRecordTypes=list(record_types), desiredKeys=keys)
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
            self._record_unreadable(page.records)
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

        Crops are downloaded here, a few at a time, rather than through the download queue:
        they are tiny, and nothing waits for them.
        """
        if time.monotonic() < self._face_crops_held_until:
            self._ended_short()
            return
        self._face_crops_held_until = 0.0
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
            self._ended_short()
            return

        # What an earlier pass stored but didn't get to download. Those that failed before come
        # last, or a few that always fail would use up every pass.
        put_off = set(self._failed_face_crops)
        for retry in (False, True):
            after = ""
            while batch := self.db.uncached_face_crops(after, LOOKUP_BATCH_ASSETS):
                if self._people_interrupted(failed):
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
        """Whether the people pass asks iCloud for nothing more. Asked before each page, before a crop
        is handed to a worker, and by the worker before each request it sends: any of these can come
        in between."""
        return (self._sync_stopping() or self._session_gone() or self._sync_next_mode is not None
                or self._face_crops_held_until > 0 or len(failed) >= FACE_CROP_MAX_FAILURES)

    def _hold_face_crops(self, wait_s: float | None) -> None:
        """After a throttle, end the people pass and start none for ``wait_s``. None: it was no throttle."""
        if wait_s is not None:
            with self._state_lock:  # the workers note theirs too, and the longest counts
                self._face_crops_held_until = max(self._face_crops_held_until, time.monotonic() + wait_s)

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

        def called_off() -> None:
            if self._people_interrupted(failed):
                raise _CalledOff

        def get(url: str) -> bytes | None:
            """On a worker, which only asks: this thread writes the files and the catalog. None: the
            pass stopped before this crop was asked for, or before a redirect was followed."""
            try:
                called_off()
                return self._open_url_download_service(
                    _private_service(getattr(lib, "service", None)), url, before_redirect=called_off).content
            except _CalledOff:
                return None
            except Exception as exc:
                self._hold_face_crops(_throttle_wait_s(exc))  # now, while this thread may be busy with a file
                raise

        def store(crop_id: str, got: Future[bytes | None]) -> None:
            self._run_pages += 1
            if self._stop_event.is_set() or self._session_gone():
                return  # a pause keeps the crops under way: they would be asked for twice
            try:
                if (data := got.result()) is None:
                    return  # not asked for: neither failed nor kept
                written = self._downloader.stream_to_file(
                    data, target=self.cache_dir / face_crop_rel_path(crop_id), asset_id=crop_id, tier="face", gen=0)
            except _ExpiredAssetUrlError:
                expired.append(crop_id)
                return
            except Exception as exc:
                self._log(f"Face crop download failed ({crop_id}): {exc}")
                # Not for good: no answer, a server error, a timeout or throttling.
                status = exc.http_status if isinstance(exc, _AssetHttpError) else 0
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

        expired: list[str] = []
        for fresh in (False, True):
            if fresh:
                if not expired or self._people_interrupted(failed):
                    return
                urls = self._fresh_face_crop_urls(lib, zone_name, expired, fail)
            expired.extend(crop_id for crop_id, url in urls.items() if not url)
            todo = ((crop_id, url) for crop_id, url in urls.items() if url)
            running: dict[Future[bytes | None], str] = {}
            with ThreadPoolExecutor(FACE_CROP_IN_FLIGHT, thread_name_prefix="chitra-faces") as pool:
                while True:
                    while (len(running) < FACE_CROP_IN_FLIGHT and not self._people_interrupted(failed)
                           and (item := next(todo, None))):
                        running[pool.submit(get, item[1])] = item[0]
                    if not running:
                        break
                    for got in wait(running, return_when=FIRST_COMPLETED).done:
                        store(running.pop(got), got)

    def _fresh_face_crop_urls(self, lib: Any, zone_name: str, crop_ids: list[str],
                              fail: Callable[..., None]) -> dict[str, str]:
        """New download URLs, by crop; without the crops that have none."""
        client = _all_photos(lib)._client
        zone_id = _zone_id_req(lib, zone_name)
        urls: dict[str, str] = {}
        per_request = 2 * LOOKUP_BATCH_ASSETS  # as many names as an asset lookup sends
        for start in range(0, len(crop_ids), per_request):
            names = crop_ids[start : start + per_request]
            try:
                records = _lookup_records(client, names, zone_id, desired_keys=[FACE_CROP_FILE_KEY])
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    self._log(f"Face crop lookup failed in {zone_name}: {exc}")
                self._hold_face_crops(_throttle_wait_s(exc))
                fail(*names)
                break
            for rec in records:
                if (code := getattr(rec, "serverErrorCode", None)) in RETRYABLE_RECORD_ERRORS:
                    fail(str(rec.recordName))
                    self._hold_face_crops(CRAWL_THROTTLE_WAIT_S if code == "THROTTLED" else None)
                elif url := _extract_record_download_url(rec, FACE_CROP_FILE_KEY):
                    urls[rec.recordName] = url
            if self._face_crops_held_until > 0:
                break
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

    # ------------------------------------------------------------------
    # Who added the photos of a Shared Library (028, #43)
    # ------------------------------------------------------------------
    def _read_library_members(self, zone_name: str, lib: Any) -> None:
        """Look up the zone's share record, for the names of its members: one request, and the next
        sync asks again if it fails.

        No failure is taken for the session's, not even a refusal: the photos were just read under
        it, so iCloud may refuse this record alone, which must not sign the user out. Nor is one
        logged in full, as the record holds personal data.
        """
        client = getattr(_all_photos(lib), "_client", None)
        if not hasattr(client, "lookup"):
            return
        self._run_pages += 1
        try:
            resp = client.lookup(record_names=[SHARE_RECORD],
                                 zone_id=_zone_id_req(lib, zone_name))
            share = next(iter(getattr(resp, "records", None) or ()), None)
        except Exception as exc:
            if _is_refusal(exc) or not self._sync_lost_session(exc):  # a newer sign-in's sync asks again
                self._log(f"Reading the members of {zone_name} failed: {type(exc).__name__}")
            self._ended_short()
            return
        code = getattr(share, "serverErrorCode", None)
        if share is None or (code and code != "NOT_FOUND"):
            self._log(f"Reading the members of {zone_name} failed: {code or 'no answer'}")
            self._ended_short()
            return
        self.db.store_members(zone_name, *_library_members(share))  # none of a record that isn't there

    def _backfill_zone_contributors(self, zone_name: str, lib: Any, state: ZoneState) -> None:
        """Look up every asset of the zone once for who added it. The UI isn't told, as for the details."""
        def store(_batch: list[Any], by_name: dict[str, Any], **at: Any) -> int:
            self.db.store_backfilled_contributors({aid: _contributors(rec) for aid, rec in by_name.items()}, **at)
            return len(by_name)

        self._backfill_zone(zone_name, lib, "Contributors", CONTRIBUTORS_KEYS, state.contributors_backfill_rowid,
                            LOOKUP_BATCH_ASSETS * 2, read=self.db.list_assets_for_details,
                            ask=lambda batch: [aid for _, aid, _ in batch], store=store, private_errors=True)

    # ------------------------------------------------------------------
    # The rest of each burst (029, #29)
    # ------------------------------------------------------------------
    def _backfill_bursts(self, deletions: dict[str, tuple[list[AssetRow], set[str], str]],
                         zone_name: str, lib: Any, state: ZoneState) -> None:
        """Read the frames of bursts that iCloud's photo list leaves out: all but the top photo and the picked ones.

        Only changes/zone has them, so the zone is read from the stored position to the end, one request at
        a time. Resumes and gives way like the faces pass. A frame that the catalog lacks is looked up in
        full and stored before the position moves past it. Later bursts come whole, with the photos' deltas.
        A deleted or restored frame does too, unless the deltas' position expired: the crawl that follows
        doesn't see frames, so this pass also reads what became of those. ``deletions`` gets the deleted ones of
        a zone read to its end, for _record_burst_deletions(), and the position then. Until that has stored them, the
        position stays before the first one, so a pass cut short finds them all again.

        A zone without a burst asks for nothing: the list has the top photo of each.
        """
        now = self.db.get_zone_state(zone_name)
        if now is None or not now.media_kinds_backfilled:
            self._ended_short()  # that pass gave way, and until it is done nobody knows if there are bursts
            return
        client = getattr(_all_photos(lib), "_client", None)
        if not self.db.has_bursts(zone_name) or not callable(getattr(client, "iter_changes", None)):
            self.db.bursts_done(zone_name)
            return

        def interrupted() -> bool:
            return self._sync_stopping() or self._sync_next_mode is not None

        # First, which burst each photo synced before 029 is of: a few lookups. Otherwise a frame would show
        # as its burst's top photo until the reading below gets to the real one, which can take minutes.
        # Done by the time there is a position: what is stored from then on names its burst.
        named = bool(state.bursts_sync_token)

        def store(_batch: list[Any], by_name: dict[str, Any], *, done: bool, **_: Any) -> int:
            nonlocal named
            named = done
            changed = self.db.store_bursts(zone_name, _burst_frames(by_name.values()))
            self._note_catalog_change(0, changed)
            return changed

        if not named:
            self._backfill_zone(zone_name, lib, "Bursts", BURST_KEYS, 0, LOOKUP_BATCH_ASSETS * 2,
                                read=self.db.list_assets_without_burst, ask=lambda batch: [aid for _, aid, _ in batch],
                                store=store)
        if not named:
            return

        gone_rows: list[AssetRow] = []
        gone: set[str] = set()

        for page in self._changed_pages(zone_name, lib, state.bursts_sync_token, ["CPLAsset"], BURST_KEYS,
                                        what="bursts", stop=interrupted,
                                        start_over=lambda: self.db.owe_bursts(zone_name, from_start=True)):
            frames = _burst_frames(page.records)
            binned = {rec.recordName for rec in page.records if _is_deleted_burst_frame(rec)}
            removed = {rec.recordName for rec in page.records if getattr(rec, "deleted", None)}
            live = self.db.live_in_zone(zone_name, [*frames, *binned, *removed])
            # What the catalog has wrong: a frame it lacks, has as deleted (or about to be, once the user says so),
            # in the other library or not as hidden or favorite as it is, and a deleted one that it shows.
            wrong = (binned & live.keys()) | {rec.recordName for rec in page.records if rec.recordName in frames
                                              and live.get(rec.recordName) != _favorite_and_hidden(rec)}
            unreadable: dict[str, str] = {}
            try:
                found = self._batch_lookup_assets(
                    lib, zone_name, [(rec.recordName, _extract_master_ref_name(rec)) for rec in page.records
                                     if rec.recordName in wrong],
                    cache=False, strict=True, unreadable=unreadable, stopping=interrupted)
            except Exception as exc:
                if not self._sync_lost_session(exc):
                    self._log(f"Reading bursts paused in {zone_name}: {exc}")
                self._ended_short()
                return
            if interrupted():  # maybe before the last lookup
                return
            for asset_id in wrong - found.keys():  # passed over, as by the photos' delta: asking again brings no more
                self._record_missing(asset_id, unreadable)
            rows: list[AssetRow] = []
            for asset_id, asset in found.items():
                try:
                    rows.append(_asset_to_row(asset, zone_name))
                except Exception as exc:
                    self._log(f"Skipping malformed burst frame {asset_id}: {exc}")
                    self._record_skip("CPLAsset", type(exc).__name__, asset_id, str(exc))
            # A later page has the last word, if one was restored meanwhile.
            gone_rows = [row for row in gone_rows if row.asset_id not in frames] + [row for row in rows if row.is_deleted]
            gone -= frames.keys()
            gone |= self.db.of_a_burst(removed & live.keys())
            rows = [row for row in rows if not row.is_deleted]
            inserted, deleted = self._upsert_asset_batch(rows) if rows else (0, 0)
            changed = self.db.store_bursts(zone_name, frames, None if gone_rows or gone else page.syncToken)
            self._step_background(sum(
                getattr(rec, "recordType", None) == "CPLAsset" and not getattr(rec, "deleted", None)
                and not _field_val(rec, "isDeleted") and not _field_val(rec, "isSparsePrivateRecord") for rec in page.records))
            self._note_catalog_change(inserted, changed, deleted)
            self.db.pace_bulk_write()
            if not page.moreComing:
                if gone_rows or gone:
                    deletions[zone_name] = (gone_rows, gone, page.syncToken)
                else:
                    self.db.bursts_done(zone_name)

    def _record_burst_deletions(self, deletions: dict[str, tuple[list[AssetRow], set[str], str]], owed: list[str]) -> None:
        """Record the deletions that _backfill_bursts() found, for one decision of the mass-delete guard.

        Not before every zone that owed its bursts is read: until then nobody knows how many there are, nor
        which of them only moved to the other library."""
        if any(zone not in deletions and not ((state := self.db.get_zone_state(zone)) and state.bursts_backfilled)
               for zone in owed):
            return
        for zone_name, (rows, gone, _) in deletions.items():
            # Only those still of this zone: the other library's reading may have taken some over.
            still = self.db.live_in_zone(zone_name, (row.asset_id for row in rows))
            if rows := [row for row in rows if row.asset_id in still]:
                self._upsert_asset_batch(rows)
            self.db.record_deletions(zone_name, gone)
        for zone_name, (_, _, position) in deletions.items():
            self.db.store_bursts(zone_name, {}, position)
            self.db.bursts_done(zone_name)
