"""The sidecar's work for Chitra: sign-in, sync, downloads and writes, driven by JSON commands.

hub.py runs one SyncServer for all clients of a library. What a sync reads from iCloud, and
how it goes into the catalog, is in reading.py.
"""

from __future__ import annotations

import collections
import contextlib
import hashlib
import json
import os
import shutil
import sqlite3
import sys
import tempfile
import threading
import time
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable, Hashable, Iterable, Iterator, Protocol, TextIO
from urllib.parse import urljoin

from pyicloud import PyiCloudService
from pyicloud.common.cloudkit.errors import parse_retry_after
from pyicloud.exceptions import (
    PyiCloud2FARequiredException,
    PyiCloudAccountLockedException,
    PyiCloudAPIResponseException,
    PyiCloudConnectionException,
    PyiCloudException,
    PyiCloudFailedLoginException,
    PyiCloudPCSTimeoutException,
    PyiCloudSecurityKeyException,
    PyiCloudSecurityKeyTimeoutException,
    PyiCloudServiceNotActivatedException,
    PyiCloudTrustedDevicePromptException,
    PyiCloudTrustedDeviceVerificationException,
)
from pyicloud.services.photos.constants import DirectionEnum

from .db import (
    CACHE_TIER_DIRS,
    PARTIAL_MARK,
    PARTIAL_PREFIX,
    SyncDatabase,
    sharded_rel_path,
)
from .downloader import (
    PRIO_BACKGROUND,
    PRIO_EAGER_NEWEST,
    PRIO_EXPORT,
    PRIO_VIEWER_OR_EXPORT,
    PRIO_VIEWPORT_THUMB,
    VIEWER_TIERS,
    Downloader,
    ExportsHeldError,
    KeysChangedError,
    OfflineDeferredError,
    _VideoInImageTierError,
)
from .probe import (
    _discover_libraries,
    _ensure_private_dir,
    authenticate_with_password,
    clear_saved_apple_id,
    load_saved_apple_id,
    reuse_cached_session,
    save_apple_id,
)
from .reading import (
    CRAWL_THROTTLE_MAX_WAIT_S,
    CRAWL_THROTTLE_WAIT_S,
    LOOKUP_BATCH_ASSETS,
    PINNED_HEAD_ASSET_LIMIT,
    SHARED_STREAM_CRAWL_PAGE_SIZE,
    TRANSIENT_RETRY_BACKOFF_S,
    CloudKitReading,
    _AssetHttpError,
    _ExpiredAssetUrlError,
    _all_photos,
    _boottime_sec,
    _is_auth_error,
    _is_dns_or_offline_error,
    _is_network_error,
    _is_refusal,
    _is_transient_transport_error,
    _sync_error_text,
    _throttle_wait_s,
    _wait_unless,
)
from .records import (
    _RENDERED_FILES,
    _cache_plan_for_info,
    _edits,
    _extract_record_download_url,
    _extract_shared_asset_urls,
    _files_to_fetch,
    _files_to_post,
    _is_safe_asset_url,
    _normalize_item_type,
    _original_link,
)
from . import recording
from .redact import redact_email, redact_text
from .sessionguard import SessionGuard
from .shared_album_writes import (
    DELETE_BATCH, IN_PROGRESS, PostNotSent, SharedAlbumRefused, delete_assets, may_post, new_guid, post_file,
    wait_for_jobs,
)
from .uploads import PERSONAL_ZONE, Uploader
from .writes import (
    ALBUM_ADD_BATCH, ALBUM_REMOVE_BATCH, ASSET_WRITE_BATCH, ATOMIC_ERROR, NOT_ACKNOWLEDGED, RETRYABLE_RECORD_ERRORS,
    UNAVAILABLE, NotConfirmed, WritesUnavailable, add_batch_to_album, album_title_ok, busy_code, create_album,
    delete_album, remove_batch_from_album, update_assets,
)

MAX_LIVE_ASSET_CACHE = 200
MAX_SHARED_STREAM_URL_CACHE = 12000
SHARED_STREAM_RESOLVE_WINDOW = 50   # 100 items per targeted webgetassets window
SYNC_PROGRESS_MIN_INTERVAL_SEC = 0.8
# Sync Protocol version this sidecar speaks (docs/sync-protocol.md). Versions only add
# events, commands and fields, so a peer on an older version keeps working.
PROTOCOL_VERSION = 32
# All that a guest (a command's connection, docs/sync-protocol.md) may do. No sign-in and no code: what needs the user
# waits for the app. No write to iCloud either, and a sync only when _refuse_sync has nothing against it.
DOWNLOADS_ONLY_COMMANDS = frozenset({"hello", "auth_resume", "fetch_assets", "cancel_fetches", "asset_link",
                                     "sync_start", "shutdown"})
LINK_NO_SESSION = "offline or signed out of iCloud"  # why an asset_link has none
# The iCloud writes the UI can offer, in the order of the `capabilities` event.
ASSET_WRITE_MAX = 500  # photos one set_favorite or delete_asset takes; the UI offers no more
ALBUM_ADD_MAX = 500  # photos one album_add takes; the UI never proposes more
SHARED_ALBUM_ADD_MAX = 500  # photos one shared_album_add takes
ALBUM_REMOVE_MAX = 500  # photos one album_remove or shared_album_remove takes
_UPLOAD_POSTS = object()  # holds the shared_album_add slot for the posts that wait for uploads: no request's id
# How long a post's processing in iCloud is waited for (on a real account: seconds), and how often it is asked about.
SHARED_POST_WAIT_S = 120.0
SHARED_POST_VIDEO_WAIT_S = 900.0
SHARED_POST_POLL_S = 2.0
POSTING_DIR = "posting"  # in the cache's folder: the file being posted
CAPABILITY_KEYS = ("canFavorite", "canHide", "canDelete", "canUpload", "canAlbums", "canSharedAlbums")
# Which writes this sidecar has a command for. A capability is only ever reported true
# for a write it can actually perform (favorite #23, single-asset delete #24, upload #236,
# albums #237, #573, #672, #33, posting to a Shared Album #632 and taking posts back #669; hide
# remains unavailable).
WRITE_SUPPORT: dict[str, bool] = {
    key: key in ("canFavorite", "canDelete", "canUpload", "canAlbums", "canSharedAlbums") for key in CAPABILITY_KEYS}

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


def _asked_to_wait_s(exc: Exception) -> float | None:
    """How long iCloud asked for with a throttled asset GET or lookup, or None when ``exc`` is no throttle.
    A 503 counts when it says how long."""
    if (wait_s := _throttle_wait_s(exc)) is not None:
        return wait_s
    # The Photos client's errors keep iCloud's answer in their cause.
    response = next((r for e in (exc, exc.__cause__) if (r := getattr(e, "response", None)) is not None), None)
    status = getattr(response, "status_code", None)
    if status not in (429, 503):
        return None
    after = parse_retry_after(response.headers.get("Retry-After"))
    if after is None:
        return CRAWL_THROTTLE_WAIT_S if status == 429 else None
    return min(CRAWL_THROTTLE_MAX_WAIT_S, after)


def _request_validated_asset(
    session: Any,
    url: str,
    *,
    headers: dict[str, str] | None = None,
    timeout: tuple[int, int] = (15, 120),
    max_redirects: int = 5,
    before_redirect: Callable[[], None] | None = None,
) -> Any:
    """GET an Apple CDN asset URL while validating scheme, host, and every redirect hop.
    ``before_redirect`` runs before each hop after the first, and may raise to follow it no further."""
    current = url
    for hop in range(max_redirects + 1):
        if hop and before_redirect is not None:
            before_redirect()
        if not _is_safe_asset_url(current):
            raise ValueError("Rejected untrusted asset download URL")
        kwargs: dict[str, Any] = {"stream": True, "timeout": timeout, "allow_redirects": False}
        if headers is not None:
            kwargs["headers"] = headers
        resp = session.request_raw("GET", current, **kwargs)
        status = getattr(resp, "status_code", 200)
        if isinstance(status, int) and status in (301, 302, 303, 307, 308):
            resp_headers = getattr(resp, "headers", None) or {}
            location = resp_headers.get("Location") or resp_headers.get("location")
            close_fn = getattr(resp, "close", None)
            if callable(close_fn):
                close_fn()
            if not location:
                raise ValueError(f"HTTP {status} redirect without Location header")
            current = urljoin(current, str(location))
            continue
        return resp
    raise ValueError("Too many redirects on asset download")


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
    existing = adapters.get("https://")
    if existing is None or type(existing) is HTTPAdapter:
        try:
            session.mount("https://", HTTPAdapter(pool_connections=16, pool_maxsize=24))
        except Exception:
            pass


class _WakingEvent(threading.Event):
    """An Event whose every set() and clear() calls ``wakers``, which wake its waiters.

    The sidecar's idle threads wait on their conditions without a timeout, with this
    event in their predicate, so no stop or auth change can be missed. A waker takes its
    condition's lock: never set or clear the event while holding one of those.
    """

    def __init__(self, *wakers: Callable[[], None]) -> None:
        super().__init__()
        self._wakers = wakers

    def set(self) -> None:
        super().set()
        self._wake()

    def clear(self) -> None:
        super().clear()
        self._wake()

    def _wake(self) -> None:
        for wake in self._wakers:
            wake()


# Who a request goes out as: an open session and the sign-in claim it opened under. Work
# captures it when it starts, so a refusal is held against that session, not a newer one.
Session = tuple[Any, "SessionGuard | None"]


def _account_id(api: Any) -> str:
    """Who is signed in: a digest of Apple's account number (dsid), or "" if it isn't known.

    The dsid never changes, unlike the Apple ID. The digest keeps it out of a catalog that
    someone copies into a bug report; it is an identifier, not a secret.
    """
    dsid = ((getattr(api, "data", None) or {}).get("dsInfo") or {}).get("dsid")
    return hashlib.sha256(f"chitra:{dsid}".encode()).hexdigest() if dsid else ""


class Outlet(Protocol):
    """Where a SyncServer's events go."""

    def send(self, payload: dict[str, Any], clients: Iterable[Hashable] | None) -> None:
        """Send to ``clients`` (None among them is the app), or, with no ``clients`` given, to
        the app and, if it is an auth_state, to every guest. Never blocks on a client."""


class _StreamOutlet:
    """The app alone, on a text stream."""

    def __init__(self, stream: TextIO) -> None:
        self._stream = stream

    def send(self, payload: dict[str, Any], clients: Iterable[Hashable] | None) -> None:
        if clients is None or None in clients:
            self._stream.write(json.dumps(payload, separators=(",", ":")) + "\n")
            self._stream.flush()


class SyncServer(CloudKitReading):
    """Line-oriented JSON-RPC daemon bridging C++ SyncBridge to iCloud Photos.

    One instance serves one signed-in session. Sign-out retires it, with all its workers,
    locks and caches, and a new instance takes the next command (``_do_sign_out``), so a
    request that never returns can't hold up or leak into the next sign-in.
    """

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
        load_apple_id_fn: Callable[[], str | None] | None = None,
        save_apple_id_fn: Callable[[str], Any] | None = None,
        clear_apple_id_fn: Callable[[], Any] | None = None,
        previous: SyncServer | None = None,
        outlet: Outlet | None = None,
        app_here: bool = True,
        on_settled: Callable[[], None] = lambda: None,
    ) -> None:
        """``on_settled`` is called when a sync, the uploads or a shared_album_add have ended. ``outlet`` takes the events, by default ``out_stream``. ``app_here`` is False on a
        server that commands may use before the app does (hub.py), until the app says hello."""
        self._app_here = previous._app_here if previous else app_here
        # The `work_after_close` setting: finish the sync, the uploads and a shared_album_add when the app
        # closes. As the app's hello or command says, or a guest's sync_start while the app isn't here.
        self._work_after_close = previous._work_after_close if previous else False
        # The app has left and its sync, uploads and shared_album_add go on without it, by that setting.
        # Set as it leaves; cleared by its next hello, by _rest(), and once that work has ended.
        self._app_work_goes_on = False
        self._on_settled = on_settled
        self.db = SyncDatabase(db_path)
        self.cache_dir = cache_dir
        self.cache_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.session_dir = session_dir
        _ensure_private_dir(self.session_dir)

        self._in = in_stream
        self._outlet = outlet or _StreamOutlet(out_stream)
        self._err = err_stream
        self._factory = service_factory or PyiCloudService
        self._load_apple_id = load_apple_id_fn or (lambda: load_saved_apple_id(session_dir))
        self._save_apple_id = save_apple_id_fn or (lambda apple_id: save_apple_id(apple_id, session_dir))
        self._clear_apple_id = clear_apple_id_fn or (lambda: clear_saved_apple_id(session_dir))

        # Shared with the instance this one replaces: they write to the same streams.
        self._out_lock = previous._out_lock if previous else threading.Lock()
        self._retired = False
        self._session_guard: SessionGuard | None = None
        self._api_guard: SessionGuard | None = None  # the claim the open session (_api) signed in under
        self._state_lock = threading.Lock()
        self._lib_lock = threading.RLock()  # libraries_open holds it around _ensure_libraries
        # The resolver waits on _resolve_cond; download workers and uploads in the downloader.
        # Lock order: _resolve_cond, then _state_lock or the downloader's lock. Those two are
        # never held together: the downloader calls nothing back while it holds its own.
        self._resolve_cond = threading.Condition()
        wakers = (self._notify_resolver, lambda: self._downloader.wake())
        self._stop_event = _WakingEvent(*wakers)
        self._auth_ready = _WakingEvent(*wakers)
        self._video_lock = threading.Lock()
        self._video_generation = 0
        self._video_stream: Any = None
        self._video_pending: tuple[str, Any, int] | None = None
        self._video_resolver: threading.Thread | None = None
        # asset_link requests not answered yet, the one being looked up first.
        self._link_lock = threading.Lock()
        self._link_requests: collections.deque[tuple[Hashable, dict[str, Any]]] = collections.deque()
        self._link_worker: threading.Thread | None = None
        # The UI's `icloud.writes` switch, sent with `hello`. Off until the UI turns it on.
        self._icloud_writes = previous._icloud_writes if previous else False
        self._favorite_lock = threading.Lock()
        self._asset_write_thread: threading.Thread | None = None
        self._album_delete_thread: threading.Thread | None = None
        self._album_remove_thread: threading.Thread | None = None
        self._shared_album_remove_thread: threading.Thread | None = None
        self._discovery_thread: threading.Thread | None = None
        self._discovery_api: Any | None = None  # the session _discovery_thread was started for
        # A session opening and an older session's failure being reported take turns, so the
        # failure can't land after the new session's "authenticated" (see _discover_after_sign_in).
        self._session_lock = threading.Lock()
        # Several clients share one session. Taken after _session_lock, before _out_lock.
        self._auth_lock = threading.Lock()
        self._auth_state: dict[str, Any] | None = None  # the last one every client was told
        self._sign_in: object | None = None  # the sign-in or resume under way; its outcome is told to all
        self._newest_sign_in: object | None = None  # the last one started, under way or not
        self._this_thread = threading.local()  # .sign_in: the one this thread runs
        self._asset_write_busy = False
        self._apply_thread: threading.Thread | None = None
        self._applying = False  # between the user's Apply and its answer
        self._held_announced = previous._held_announced if previous else (0, 0)  # what the UI knows of
        self._delta_read_to_end = False
        self._step_short = False  # the running zone step ended before its work was done (_ended_short)
        self._step_local = threading.local()  # per-thread zone step counters when zones sync in parallel
        self._skips_lock = threading.Lock()
        self._bulk_write_lock = threading.Lock()  # keeps parallel delta bulk writes + pacing gaps serialized
        self._libraries_discovered_at: float | None = None
        self._album_create_busy = False  # under _favorite_lock, like the other writes
        self._album_add_busy = False  # an album_add, an album_remove or _add_waiting runs
        self._album_delete_busy = False
        self._shared_album_remove_busy = False
        # The photos waiting to be added (#686) that the UI knows of, by album. Under _waiting_lock.
        self._waiting_lock = threading.Lock()
        self._waiting_announced: list[dict[str, Any]] | None = None
        # How many times the user cancelled what waits: a pass under way sends nothing more after one.
        self._waiting_cancels = 0  # under _waiting_lock
        # The running shared_album_add, by its request's id, and whether the user stopped it.
        self._shared_album_add: tuple[Any, threading.Event] | None = None
        # The user's id in the Shared Albums, and the session's service that it was asked of.
        self._shared_caller: tuple[Any, str] | None = None
        # A pass of the posts that wait for their uploads (#670) asked for while that slot was taken: it
        # runs once the slot is free, with the time the newest sync that read every library began (or 0).
        self._posts_owed: int | None = None
        self._uploader = Uploader(self)
        # Confirmed writes during this sync override records fetched before the write.
        # Cleared before the next sync, whose fresh server reads are authoritative.
        self._favorite_overrides: dict[tuple[str, str], bool] = {}
        self._deleted_overrides: set[tuple[str, str]] = set()
        self._favorite_sync_active = False
        self._sync_thread: threading.Thread | None = None
        # `sync_stop` (the UI's Pause Sync) ends the running sync at its next checkpoint
        # without touching downloads. A `sync_start` that arrives while it winds down runs
        # once it has stopped (_sync_next_mode), so pause-then-resume is never dropped.
        self._sync_cancel = threading.Event()
        self._sync_running = False
        self._sync_next_mode: str | None = None
        self._sync_next_trigger: str = "manual"
        self._sync_trigger: str = "manual"
        self._shared_albums_synced_at: float | None = None
        self._shared_albums_gen: int = 0
        self._shared_albums_discovered_stamp: tuple[int, float] | None = None
        # The running sync is done with the library and only backfills what older versions
        # didn't store: it gives way to a sync_start, queued the same way.
        self._sync_backfilling = False
        self._failed_face_crops: set[str] = set()  # not downloaded by an earlier people pass
        self._face_crops_held_until = 0.0  # iCloud throttled the last people pass: none starts before this
        # The user paused syncing: as the app's `hello` says, then sync_stop until sync_start. Only these
        # set it. It holds every sync, and turns a guest's away.
        self._user_paused = previous._user_paused if previous else False
        # _rest() stopped what went on without the app: the app left with nothing to go on, or a refused
        # session ended its work. No sync starts by itself (after an upload, or again under a new session)
        # until the app's next hello or sync_start, which clear it. A guest's sync is not held (#707), but
        # for _sync_until_done's rerun under a new session, which reads it as it read the pause before #728.
        self._resting = previous._resting if previous else False
        # The guests that wait for a sync, each with its request's id. Under _state_lock.
        self._sync_askers: list[tuple[Hashable, Any]] = []
        # Guests waiting for the queued discovery-backed sync (e.g. arrived during a cached focus run).
        self._sync_next_askers: list[tuple[Hashable, Any]] = []
        # A sync that a guest or a read asked for is still to read the albums, or waits for the session to be
        # resumed: it is finished whoever leaves. Set by _sync_for_guest. Under _state_lock.
        self._sync_owed = False
        # Without the app, the running sync that a guest asked for goes on to its passes (#707). Only the
        # sync: not _app_work_goes_on, which also lets uploads go on. Cleared by the app's hello and as
        # the sync ends. Under _state_lock.
        self._guest_passes_go_on = False
        self._stopped = False  # by `chitra stop`: this process ends. Under _state_lock.
        self._sync_reading = False  # the running sync has yet to read all the photos' changes: who asks now is answered by it. Under _state_lock.
        self._sync_changes = [0, 0]  # photos that it added or changed, and deleted. Under _batch_lock.
        self._sync_failure = ""  # what went wrong in it
        self._albums_listed = True  # it listed the user albums, or had no need to. Only the sync thread uses it.
        self._sync_told = False  # the app knows how it went
        self._sync_why = "app"  # what asked for the running sync, for the recording
        # The running sync's photo records read, and changed and deleted: the recording's run line.
        self._run_seen = 0
        self._run_changed = 0
        self._run_deleted = 0
        self._run_passes_left = False  # the run left the app's passes: no window, no work after close
        self._run_pages = 0  # pages, batches and face crops the running sync read: its progress for stalls
        self._run_skips: recording.Skips = {}  # the running sync's skipped records, this server's own
        # The running sync for the recording, which may start during it: its mode, when its
        # recorded part began (0: not recorded), and whether that was after it began.
        self._run_lock = threading.Lock()
        self._run_mode: str | None = None
        self._run_began = 0
        self._run_began_ms = 0  # wall clock: posts queued before it are in the catalog once the run read every library
        self._run_partial = False
        # The running sync's session, for _sync_lost_session and _sync_loop. Only the sync thread uses it.
        self._sync_session: Session = (None, None)

        self._api: Any = None  # the open session; set only by _open_session
        self._unverified_api: Any = None  # signed in, waiting for the 2FA code
        self._mismatched_api: Any = None  # signed in, but the library belongs to another account
        self._clearing = False
        self._apple_id: str = ""
        self._libraries: dict[str, Any] = {}
        self._shared_stream_lib: Any = None
        self._scope_unlisted: Exception | None = None  # why the last discovery couldn't list the zones of a database
        self._shared_stream_albums: dict[str, Any] = {}
        self._shared_stream_service: Any = None
        self._shared_stream_urls: collections.OrderedDict[str, dict[str, str]] = collections.OrderedDict()
        self._shared_album_locks: dict[str, threading.Lock] = {}

        # Separate pinned newest-300 asset dict so background crawl never evicts
        # newest viewport items from the bounded LRU _live_assets cache.
        self._pinned_head_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()
        self._live_assets: collections.OrderedDict[str, tuple[str, Any]] = collections.OrderedDict()

        # Batch resolver coordination for fetch_assets: the resolver looks up assets at the
        # head of the download queue (and any a worker is waiting for) in batched RPCs.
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
        self._progress: tuple[str, int, int, str] = ("", 0, 0, "")  # zone, synced, total, phase, told or not
        # What runs after the sync's idle, as background_progress told it last: phase, done, total.
        self._background: tuple[str, int, int] = ("", 0, 0)
        self._background_emit_mono: float = 0.0

        self._swept = previous._swept if previous else False  # the partial files of processes cut short
        if previous is None:
            self._log_schema_upgrade()

        # The lambdas look the method up at each call, as a direct call would.
        self._downloader = Downloader(
            db=self.db,
            cache_dir=self.cache_dir,
            stop_event=self._stop_event,
            auth_ready=self._auth_ready,
            emit=lambda payload, clients: self._emit(payload, clients),
            log=lambda message: self._log(message),
            download=lambda *args, **kwargs: self._download_to_path_with_retry(*args, **kwargs),
            current_session=lambda: self._current_session(),
            is_refusal=_is_refusal,
            report_refused=lambda session, exc: self._report_refused(session, exc),
            error_text=lambda exc: _sync_error_text(exc, retried=False),
            on_queue_moved=lambda: self._wake_resolver(),
            on_cancel=self._notify_resolver,
            app_here=lambda: self._app_here,
            is_offline_error=_is_dns_or_offline_error,
        )

        self._resolve_thread = threading.Thread(
            target=self._resolve_worker_loop, name="chitra-resolver", daemon=True
        )
        self._resolve_thread.start()

        self._downloader.start()

    def _log_schema_upgrade(self) -> None:
        """Schema and data migrations run in SyncDatabase via chitra_sync.schema."""
        mig = self.db.migration
        if mig.migrated:
            self._log(
                f"Catalog schema v{mig.from_version} -> v{mig.to_version} "
                f"(applied {list(mig.applied)}, backup {mig.backup_path})"
            )

    def _sweep_partials(self) -> None:
        """Delete the partial files that processes cut short left in the cache.

        The walk takes seconds in a large cache, so it has its own thread. Files this process
        writes, for a download running meanwhile, have its own prefix and stay.
        """
        try:
            swept = 0
            for root, _dirs, files in os.walk(self.cache_dir):
                if self._stop_event.is_set():
                    return
                for name in files:
                    if name.startswith(PARTIAL_MARK) and not name.startswith(PARTIAL_PREFIX):
                        try:
                            os.unlink(os.path.join(root, name))
                            swept += 1
                        except OSError:
                            pass
            if swept:
                self._log(f"Swept {swept} orphaned temporary cache files")
        except Exception as exc:
            self._log(f"Orphan temp sweep error: {exc}")

    def _emit(self, payload: dict[str, Any], clients: Iterable[Hashable] | None = None) -> None:
        """Send an event to ``clients``, or to whoever gets such events unasked (see Outlet).

        Once retired, only a guest's own answers: it was told that its other requests failed,
        but one that a worker was just answering is known to that worker alone.
        """
        with self._out_lock:
            if self._retired:
                clients = tuple(client for client in clients or () if client is not None)
            if clients is None or clients:
                self._outlet.send(payload, clients)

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
            phase_changed = phase != self._progress[3] or zone != self._progress[0]
            self._progress = (zone, synced, total, phase)
            if not force and not phase_changed and (now - self._last_progress_emit_mono) < SYNC_PROGRESS_MIN_INTERVAL_SEC:
                return
            self._last_progress_emit_mono = now
            self._tell_progress_locked()
        if phase != "idle":  # after it, so that the UI doesn't show nothing running in between
            self._end_background()

    def _tell_progress_locked(self) -> None:
        """Under _progress_lock, or a returning app could hear of a phase after its end."""
        zone, synced, total, phase = self._progress
        self._emit({"event": "sync_progress", "zone": zone, "synced": synced, "total": total, "phase": phase})

    def _tell_what_goes_on(self) -> None:
        """To an app that comes back to a sync under way."""
        with self._progress_lock:
            if self._progress[3] not in ("", "idle"):
                self._tell_progress_locked()
            if self._background[0]:
                self._tell_background_locked()

    def _begin_background(self, phase: str, zones: Iterable[tuple[str, int]] = ()) -> None:
        """Tell the UI that a pass after the sync starts. ``zones``: what it goes through, each
        with the rowid it is at, for the count."""
        # With a sync queued, the pass gives way at once. If it is the first, it is shown until that
        # sync's first phase all the same, or nothing would seem to run until then.
        if self._sync_stopping() or (self._sync_next_mode is not None and self._background[0]):
            return
        counts = [self.db.count_assets_to(zone_name, rowid, edited=phase == "edits") for zone_name, rowid in zones]
        self._emit_background((phase, sum(done for done, _ in counts), sum(total for _, total in counts)))

    def _step_background(self, count: int) -> None:
        with self._progress_lock:
            phase, done, total = self._background
            self._background = (phase, min(done + count, total), total)
        if count and time.monotonic() - self._background_emit_mono >= SYNC_PROGRESS_MIN_INTERVAL_SEC:
            self._emit_background(self._background)

    def _end_background(self) -> None:
        if self._background[0]:
            self._emit_background(("", 0, 0))

    def _emit_background(self, background: tuple[str, int, int]) -> None:
        with self._progress_lock:
            self._background = background
            self._background_emit_mono = time.monotonic()
            self._tell_background_locked()

    def _tell_background_locked(self) -> None:
        phase, done, total = self._background
        self._emit({"event": "background_progress", "phase": phase, "done": done, "total": total})

    def _emit_auth_state(self, payload: dict[str, Any]) -> None:
        """Emits an auth_state transition, then the capabilities it leaves the UI with.

        Nothing from a sign-in or resume that a newer one has replaced: that one's outcome counts.
        """
        with self._auth_lock:  # together, so a client that asks meanwhile gets this one or a later one
            if self._replaced_sign_in():
                return
            if payload["state"] != "authenticated":
                self._auth_ready.clear()
            # Not for another thread, such as a download that the old session refused: a sign-in
            # under way still has its own outcome to tell.
            if getattr(self._this_thread, "sign_in", None) is self._sign_in:
                self._sign_in = None
            self._auth_state = payload
            self._note_sign_in(payload["state"])
            self._emit(payload)
        self._go_on_with_owed_sync(payload["state"])
        self._emit_capabilities()

    @property
    def _sign_in_marker(self) -> Path:
        return self.db.db_path.with_name("sign-in-needed")

    def _note_sign_in(self, state: str) -> None:
        """Leave word for `chitra status` when the user has to sign in: the next one may find no server."""
        if self._retired or state in ("offline", "clearing_library"):
            return
        note = self._sign_in_marker
        try:
            if state == "authenticated":
                note.unlink(missing_ok=True)
            else:
                note.write_text(state)
        except OSError as exc:
            self._log(f"Could not note the sign-in's state: {exc.strerror}")
        if (self._app_work_goes_on or self._guest_passes_go_on) and state != "authenticated":
            self._log(f"The iCloud session has ended ({state}): the rest waits until Chitra is open")

    def capabilities(self) -> dict[str, bool]:
        """What the UI may offer right now: the `icloud.writes` switch, combined with a
        usable session (signed in, not expired, offline or ADP-blocked) and a write
        command this sidecar implements. Albums also need the opened Personal library to
        take a new album, and Shared Albums an account that has them, so the UI never offers
        one that can only fail."""
        usable = self._icloud_writes and self._auth_ready.is_set()
        caps = {key: bool(usable and WRITE_SUPPORT.get(key, False)) for key in CAPABILITY_KEYS}
        caps["canAlbums"] = caps["canAlbums"] and self._albums_creatable()
        caps["canSharedAlbums"] = caps["canSharedAlbums"] and self._shared_stream_lib is not None
        return caps

    def _albums_creatable(self) -> bool:
        """pyicloud's own check on the Personal library, once opened: makes no request."""
        return getattr(self._personal_library(), "correlated_album_creation_available", False) is True

    def _personal_library(self) -> Any | None:
        """The opened Personal library, if any. A failed private listing still opens the shared ones."""
        with self._state_lock:
            libs = list(self._libraries.values())
        return next((lib for lib in libs if (getattr(lib, "zone_id", None) or {}).get("zoneName") == PERSONAL_ZONE),
                    None)

    def _emit_capabilities(self) -> None:
        self._emit({"event": "capabilities", **self.capabilities()})

    def _emit_adp_blocked(self) -> None:
        self._emit_auth_state({"event": "auth_state", "state": "adp_blocked", "apple_id": self._apple_id,
                               "hint": "Advanced Data Protection blocked Photos web access.",
                               "hint_code": "adp_blocked"})

    def _emit_session_expired(self) -> None:
        self._emit_auth_state({"event": "auth_state", "state": "session_expired", "apple_id": self._apple_id, "hint": ""})

    def _log(self, message: str) -> None:
        with self._out_lock:
            if self._retired:
                return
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

    def _forget_live_assets(self, asset_ids: Iterable[str]) -> None:
        """These changed in iCloud: a download now asks for them again. One made from the record as it was
        would store the photo before its edit under the key of the edited one."""
        with self._state_lock:
            for asset_id in asset_ids:
                self._live_assets.pop(asset_id, None)
                self._pinned_head_assets.pop(asset_id, None)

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

    def run_forever(self) -> int:
        server = self

        # Install a redacting thread exception hook so stray tracebacks never leak secrets.
        def _thread_excepthook(args: threading.ExceptHookArgs) -> None:
            server._log(f"Unhandled thread error in {args.thread}: {args.exc_type.__name__}: {args.exc_value}")

        prev_hook = threading.excepthook
        threading.excepthook = _thread_excepthook
        try:
            for raw_line in self._in:
                if server._stop_event.is_set():
                    break
                text = raw_line.strip()
                if not text:
                    continue
                try:
                    msg = json.loads(text)
                except json.JSONDecodeError as exc:
                    server._emit({"event": "error", "code": "protocol", "message": f"Invalid JSON: {exc}"})
                    continue
                if isinstance(msg, dict):
                    server = server.handle_command(msg) or server
        finally:
            threading.excepthook = prev_hook
            server.shutdown()
        return 0

    def shutdown(self) -> None:
        self._stop_event.set()  # wakes every idle wait
        if not self._retired:
            self._downloader.fail_guests("chitra-sync stopped")
        self._fail_links()
        self._close_video()
        if self._sync_thread and self._sync_thread.is_alive():
            self._sync_thread.join(timeout=2.0)
        if self._resolve_thread.is_alive():
            self._resolve_thread.join(timeout=1.0)
        self._downloader.join(timeout=0.5)
        if self._asset_write_thread:
            self._asset_write_thread.join(timeout=2.0)
        for album_write in (self._album_delete_thread, self._album_remove_thread, self._shared_album_remove_thread):
            if album_write:
                album_write.join(timeout=2.0)
        if self._apply_thread:
            self._apply_thread.join(timeout=2.0)
        self._uploader.join(timeout=2.0)
        with self._favorite_lock:
            self.db.close()

    def client_left(self, client: Hashable) -> None:
        """``client`` is gone: end what only it wanted. After the app that is its video, and also
        the sync, the uploads and the posts to a Shared Album unless they are to go on (`hello`, or paused, or no session).
        A sync that a guest asked for goes on."""
        if client is None:
            with self._session_lock:
                self._app_work_goes_on = self._goes_on_without_app()
                self._app_here = False  # before drop_client wakes the worker that was kept for the viewer
        self._downloader.drop_client(client)
        with self._link_lock:
            self._link_requests = collections.deque(r for r in self._link_requests if r[0] is not client)
        with self._state_lock:
            self._sync_askers = [asker for asker in self._sync_askers if asker[0] is not client]
            self._sync_next_askers = [asker for asker in self._sync_next_askers if asker[0] is not client]
        if client is None:
            self._close_video()
            # The writes it asked for finish, so the writes switch stays as it left it; a guest
            # can send none.
            if self._app_work_goes_on:
                self._log("Chitra has closed; its sync, uploads and Shared Album posts go on")
                recording.event("server", what="alone", sync=self._sync_running, uploads=self._uploader.busy())
            else:
                self._rest(stop_sync=not self._sync_owed)

    def _rest(self, *, stop_sync: bool = True) -> None:
        """Stop the sync and the uploads: the next of either waits for the app's next hello, but for
        a sync that a guest asks for. A shared_album_add settles the post that is out, and sends no other."""
        self._app_work_goes_on = False
        self._resting = True
        if stop_sync:
            self._stop_sync()

    def works_alone(self) -> bool:
        """Whether anything is left to do that needs no client: the one place that says so.

        A sync that a guest asked for. After the app a sync with its passes, uploads that can be
        sent, and a shared_album_add. Not what waits for the user (a sign-in, held deletions, an upload in its Undo window),
        nor what only the window needs. Also right before client_left has run for the app.
        """
        return (self._sync_owed or (self._guest_passes_go_on and self._sync_running)
                or (self._goes_on_without_app() if self._app_here else self._app_work_goes_on and self._has_work()))

    def _goes_on_without_app(self) -> bool:
        return self._may_go_on_without_app() and self._has_work()

    def _may_go_on_without_app(self) -> bool:
        # The user's pause. Not _resting: that stops no guest's sync (#707).
        return (self._work_after_close and not self._user_paused and not self._clearing
                and self._auth_ready.is_set())

    def _has_work(self) -> bool:
        # The sync last: the others may leave one to do, which runs before they end.
        return self._uploader.busy() or self._shared_album_add is not None or self._sync_running

    def _work_ended(self) -> None:
        """A sync, the uploads or a shared_album_add have ended. No timer looks for that."""
        if self._app_work_goes_on and not self._has_work():
            self._app_work_goes_on = False
            self._log("Nothing is left to do until Chitra is open")
            recording.event("server", what="work_ended")
        self._on_settled()

    def _photos_to_read(self) -> bool:
        """Whether the photos' changes are being read, or will be: by the sync queued after the running one, or
        once the session is open. A read that sees it in `status` asks for nothing (hub.py, src/syncserver.cpp),
        and a guest's sync_start joins that sync (_refuse_sync), so both go by this."""
        return ((self._sync_reading and not self._sync_cancel.is_set()) or self._sync_next_mode is not None
                or (self._sync_owed and not self._sync_running))

    def report(self) -> dict[str, Any]:
        """What goes on, for `chitra status`. Reads no file, and waits for nothing that takes long."""
        _zone, done, total, phase = self._progress
        return {"sync": {"running": self._sync_running or self._sync_owed, "reading": self._photos_to_read(),
                         "phase": "" if phase == "idle" else phase, "done": done, "total": total},
                "background": dict(zip(("phase", "done", "total"), self._background)),
                "uploading": self._uploader.busy(),
                "posting": self._shared_album_add is not None, "auth": (self._auth_state or {}).get("state", "")}

    def _start_recording(self) -> None:
        """A client's hello asked for the recording (diagnostics.record): on until this process ends.
        A sync that runs already is recorded from now, as partial."""
        if recording.start():
            self._watch_for_stalls()
            with self._run_lock:
                if self._run_mode is not None and not self._run_began:
                    self._run_began = recording.clock()
                    recording.event("run", phase="start", mode=self._run_mode, why=self._sync_why,
                                    window=self._app_here, partial=True)
                    self._run_partial = True

    def _watch_for_stalls(self) -> None:
        """Downloads, and the sync, that wait without moving for a minute are a ``stall``. This
        server's: a successor's replace them."""
        downloader = self._downloader
        recording.watch("downloads", lambda: self._auth_ready.is_set() and downloader.fetches_pending() > 0,
                        lambda: (downloader.ended, downloader.received))
        recording.watch("sync", lambda: self._sync_running and not self._retired,
                        lambda: (self._progress, self._background, self._run_seen, self._run_pages))

    def handle_command(self, msg: dict[str, Any], client: Hashable = None) -> SyncServer | None:
        """Run one command of ``client``: None is the app, anything else a guest.

        Returns the server that takes over, after sign_out and clear_library.
        """
        cmd = str(msg.get("cmd", ""))
        req_id = msg.get("id")

        if client is not None and cmd not in DOWNLOADS_ONLY_COMMANDS:
            self._emit({"event": "error", "id": req_id, "code": "downloads_only",
                        "message": f"Not while only downloading: {cmd}"}, (client,))
            return
        if cmd == "hello" and msg.get("record") is True:
            self._start_recording()
        if cmd == "hello" and client is not None:
            # Nothing the app's start does: no upload is queued again, no removal finished, no
            # deletion asked about.
            self._emit({"event": "hello", "id": req_id, "protocol": PROTOCOL_VERSION, "ok": True, "asset_links": True},
                       (client,))
            return
        if cmd == "sync_start" and client is not None:
            self._sync_for_guest((client, req_id), float(msg.get("unless_within") or 0),
                                 msg.get("work_after_close") is True)
            return
        if cmd == "hello":
            # A session opens either before this or for the app, and a guest's sync hands over to its
            # passes before all of it or after. What reads the pause under _state_lock (a sync after an
            # upload, a rerun) sees both pauses as before or both as the hello says: never neither.
            paused = msg.get("sync_paused") is True
            with self._session_lock, self._state_lock:
                self._app_here = True
                self._app_work_goes_on = self._guest_passes_go_on = False
                self._work_after_close = msg.get("work_after_close") is True
                self._user_paused, self._resting = paused, False
            if paused:
                self._stop_sync()  # one that went on without the app
            # A v1 UI sends no icloud_writes, so writes stay off for it.
            self._icloud_writes = msg.get("icloud_writes") is True
            self._emit({"event": "hello", "id": req_id, "protocol": PROTOCOL_VERSION, "ok": True,
                        "video_streaming": True, "asset_links": True, "upload_posts": True})
            self._emit_capabilities()
            self._tell_what_goes_on()
            if not self._swept:
                self._swept = True
                threading.Thread(target=self._sweep_partials, daemon=True, name="chitra-sweep").start()
            self._uploader.announce()
            self._uploader.kick()
            self._announce_waiting(again=True)
            if self._removal_marker.exists():  # Chitra closed before it was done
                self._start_removing_library(self._delete_session())
            elif self.db.held_deletions()[0]:
                self._announce_held_deletions(notify=True)
            return
        if cmd == "work_after_close":  # the setting was changed
            with self._session_lock:  # not while a guest's sync hands over to its passes
                self._work_after_close = msg.get("on") is True
            return
        if cmd == "shutdown":  # from run_forever's one client; hub.py keeps its clients' own
            self._stop_event.set()
            self._emit({"event": "shutdown", "id": req_id, "ok": True})
            return
        if cmd == "sign_out":
            return self._do_sign_out(remove_library=msg.get("remove_library") is True)
        if cmd == "clear_library":
            return self._do_clear_library()
        if self._clearing and cmd.startswith("auth_"):
            return  # the session that asked for it is waiting for the library
        if cmd == "open_video":
            self._close_video()
            with self._video_lock:
                self._video_pending = (str(msg.get("asset_id") or ""), msg.get("request_id"),
                                       self._video_generation)
                if self._video_resolver is None:
                    self._video_resolver = threading.Thread(target=self._resolve_video_loop,
                                                           daemon=True, name="chitra-video-resolve")
                    self._video_resolver.start()
            return
        if cmd == "close_video":
            self._close_video()
            return
        if cmd == "asset_link":
            self._queue_link(msg, client)
            return
        if cmd == "auth_resume":
            if self._removal_marker.exists():  # a removal that failed: the saved sign-in is to go too
                self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})
                return
            self._resume(str(msg.get("apple_id") or "").strip().lower(), client)
            return
        if cmd == "auth_login":
            apple_id = str(msg.get("apple_id") or "").strip().lower()
            password = str(msg.get("password") or "")
            with self._session_lock, self._auth_lock:
                self._start_sign_in(self._do_auth_login, apple_id, password)
            return
        if cmd == "auth_2fa":
            code = str(msg.get("code") or "").strip()
            with self._session_lock, self._auth_lock:
                self._start_sign_in(self._do_auth_2fa, code)
            return
        if cmd in ("set_favorite", "delete_asset"):
            self._start_asset_write(msg)
            return
        if cmd == "deletions_apply":
            self._apply_deletions(msg.get("revision"))
            return
        if cmd == "album_create":
            self._start_album_create(msg)
            return
        if cmd == "album_add":
            self._start_album_add(msg)
            return
        if cmd == "album_delete":
            self._start_album_delete(msg)
            return
        if cmd == "album_remove":
            self._start_album_remove(msg)
            return
        if cmd == "album_waiting_cancel":
            with self._waiting_lock:  # one change: a pass or an add sees the queue with its count
                self._waiting_cancels += 1  # a pass under way sends nothing more
                self.db.clear_waiting_adds()
            self._announce_waiting(again=True)
            return
        if cmd == "shared_album_add":
            self._start_shared_album_add(msg)
            return
        if cmd == "shared_album_remove":
            self._start_shared_album_remove(msg)
            return
        if cmd == "shared_album_cancel":
            with self._favorite_lock:
                if self._shared_album_add is not None and self._shared_album_add[0] == req_id:
                    self._shared_album_add[1].set()
            return
        if cmd == "upload":
            self._uploader.queue(msg)
            return
        if cmd == "upload_release":
            self._uploader.release(msg)
            return
        if cmd == "upload_retry":
            self._uploader.retry(msg)
            return
        if cmd == "upload_discard":
            self._uploader.discard(msg)
            return
        if cmd == "sync_start":
            mode = str(msg.get("mode") or "incremental")
            trigger = "focus" if msg.get("trigger") == "focus" else "manual"
            if trigger != "focus":
                self._invalidate_shared_albums_freshness()
            self._user_paused = self._resting = False
            if trigger == "focus":
                self._start_sync(mode=mode, why="app", trigger="focus")
            else:
                self._start_sync(mode=mode, why="app")
            self._uploader.kick()  # window focus and R also move a queue that waited
            return
        if cmd == "sync_stop":
            self._user_paused = True  # until the UI starts a sync again (Pause Sync)
            self._stop_sync()
            return
        if cmd == "libraries_open":
            self._open_libraries()
            return
        if cmd == "fetch_assets":
            tier = str(msg.get("tier") or "thumb")
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            if client is not None and self._signed_out():  # sent before it heard: nothing would come of it
                self._downloader.report_failed([(aid, tier, client) for aid in dict.fromkeys(asset_ids)],
                                               LINK_NO_SESSION)
                return
            priority = str(msg.get("priority") or "normal")
            if priority == "high":
                prio = PRIO_VIEWER_OR_EXPORT if tier in VIEWER_TIERS else PRIO_VIEWPORT_THUMB
            elif priority == "export":
                if tier not in VIEWER_TIERS:
                    # Behind the thumbnails on screen, ahead of any backlog that isn't.
                    self._downloader.queue_fetches(tier=tier, asset_ids=asset_ids, priority=PRIO_EAGER_NEWEST,
                                                   order_ms={aid: 1 << 62 for aid in asset_ids}, client=client)
                    return
                prio = PRIO_EXPORT
            else:
                # Background thumbnails, and the viewer's neighbours read ahead (F1.2).
                prio = PRIO_BACKGROUND
            self._downloader.queue_fetches(tier=tier, asset_ids=asset_ids, priority=prio, client=client,
                                           make_way=bool(msg.get("make_way")))
            return
        if cmd == "cancel_fetches":
            tier = str(msg.get("tier") or "thumb")
            asset_ids = [str(x) for x in (msg.get("asset_ids") or []) if x]
            self._downloader.cancel_fetches(tier=tier, asset_ids=asset_ids, client=client)
            return

        self._emit({"event": "error", "id": req_id, "code": "unknown_cmd", "message": f"Unknown command: {cmd}"})

    def _start_sign_in(self, work: Callable[..., None], *args: Any) -> None:
        """Run a sign-in or resume on a thread. The caller holds _session_lock, so an earlier one
        opens its session before this or not at all (_overtaken), and _auth_lock."""
        attempt = self._sign_in = self._newest_sign_in = object()

        def run() -> None:
            self._this_thread.sign_in = attempt
            try:
                work(*args)
            finally:
                with self._auth_lock:
                    if self._sign_in is attempt:  # it told no outcome
                        self._sign_in = None

        threading.Thread(target=run, daemon=True, name="chitra-sign-in").start()

    def _replaced_sign_in(self) -> bool:
        """Whether this thread runs a sign-in or resume that is no longer the newest."""
        mine = getattr(self._this_thread, "sign_in", None)
        return mine is not None and mine is not self._newest_sign_in

    def _overtaken(self, api: Any, guard: SessionGuard | None) -> bool:
        """Whether a newer sign-in or a sign-out has taken over from the one that opens ``api``
        under ``guard``; hold _session_lock. Then it saves nothing and opens nothing."""
        with self._state_lock:
            replaced = self._replaced_sign_in()
            if self._session_guard is guard and not self._retired and not replaced:
                return False
            # A session that waits for its 2FA code stays: a second code may be on its way.
            if replaced and guard is not None and self._unverified_api is not api:
                guard.close()
        return True

    def _save_sign_in(self, api: Any, guard: SessionGuard, apple_id: str) -> bool:
        """Remember the account that signed in; False if this sign-in has been overtaken."""
        with self._session_lock:
            if self._overtaken(api, guard):
                return False
            try:
                guard.persist(lambda: self._save_apple_id(apple_id))
            except Exception as exc:
                self._log(f"Could not save Apple ID: {exc}")
        return True

    def _begin_sign_in(self, apple_id: str) -> bool:
        """Name the account being signed in, with no session usable until it is; False if a newer
        sign-in has named its own."""
        with self._auth_lock:
            if self._replaced_sign_in():
                return False
            self._apple_id = apple_id
            self._auth_ready.clear()
            return True

    def _resume(self, apple_id: str, client: Hashable) -> None:
        """auth_resume: resume the saved session, unless another client has done it already.

        Then the answer is how things stand, and the open session stays as it is. A guest
        makes a new attempt only when iCloud couldn't be reached before: anything else is for
        the user to settle in the app.
        """
        with self._session_lock, self._auth_lock:
            if self._sign_in is not None:
                return  # its outcome goes to every client
            state = (self._auth_state or {}).get("state", "offline")
            settled = state in ("authenticated", "account_mismatch") if client is None else state != "offline"
            if not settled:
                self._start_sign_in(self._do_auth_resume, apple_id)
                return
            opened = client is None and state == "authenticated"
            if opened:  # perhaps by a guest, which leaves recording the owner to the app
                self.db.claim_library(_account_id(self._api), redact_email(self._apple_id))
            self._emit(self._auth_state or {}, (client,))
        if client is None:
            self._emit_capabilities()
        if opened:
            self._uploader.kick()
            self._start_discovery()

    def _signed_out(self) -> bool:
        """No session is open and none is being opened: what is queued now would wait for good."""
        with self._auth_lock:
            state = (self._auth_state or {}).get("state")
            return self._clearing or (self._sign_in is None and state not in (None, "authenticated"))

    def _queue_link(self, msg: dict[str, Any], client: Hashable) -> None:
        """asset_link: every request gets exactly one answer. The link itself is never logged."""
        asset_id = str(msg.get("asset_id") or "")
        info = self.db.lookup_asset_zone(asset_id)
        source_id = str((info or {}).get("source_id") or "icloud")
        request = {"event": "asset_link", "source_id": source_id, "asset_id": asset_id,
                   "request_id": msg.get("request_id")}
        if info is None:
            self._emit({**request, "error": "no such photo"}, (client,))
        elif source_id == "icloud_shared":
            self._emit({**request, "error": "not available for Shared Albums"}, (client,))
        elif self._stop_event.is_set() or not self._auth_ready.is_set():
            self._emit({**request, "error": LINK_NO_SESSION}, (client,))
        else:
            with self._link_lock:
                self._link_requests.append((client, request))
                if self._link_worker is None:
                    self._link_worker = threading.Thread(target=self._answer_links, daemon=True, name="chitra-links")
                    self._link_worker.start()

    def _answer_links(self) -> None:
        while True:
            with self._link_lock:
                if not self._link_requests:
                    self._link_worker = None
                    return
                waiting = self._link_requests[0]
            client, request = waiting
            answer = self._look_up_link(request["asset_id"])
            with self._link_lock:
                # Else _fail_links answered it, or its client has gone.
                if self._link_requests and self._link_requests[0] is waiting:
                    self._link_requests.popleft()
                    self._emit({**request, **answer}, (client,))

    def _look_up_link(self, asset_id: str) -> dict[str, Any]:
        if self._stop_event.is_set() or not self._auth_ready.is_set():
            return {"error": LINK_NO_SESSION}
        session = self._current_session()
        try:
            # Always asked again: a cached link has less time left, or none.
            found = self._lookup_live_asset(asset_id, force_refresh=True)
            if found is None:
                return {"error": "iCloud could not be asked for it"}
            return _original_link(found[1]) or {"error": "iCloud lists no original for it"}
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Link lookup failed ({asset_id}): {type(exc).__name__}")  # its text could quote a link
            return {"error": LINK_NO_SESSION if _is_refusal(exc) else "iCloud could not be asked for it"}

    def _fail_links(self) -> None:
        """The session or the sidecar ends: answer whoever still waits for a link."""
        with self._link_lock:
            while self._link_requests:
                client, request = self._link_requests.popleft()
                self._emit({**request, "error": LINK_NO_SESSION}, (client,))

    def _close_video(self) -> None:
        with self._video_lock:
            self._video_generation += 1
            self._video_pending = None
            stream, self._video_stream = self._video_stream, None
        if stream is not None:
            stream.close()

    def _resolve_video_loop(self) -> None:
        while True:
            with self._video_lock:
                pending, self._video_pending = self._video_pending, None
                if pending is None or self._stop_event.is_set():
                    self._video_resolver = None
                    return
            self._prepare_video_stream(*pending)

    def _prepare_video_stream(self, asset_id: str, request_id: Any, generation: int) -> None:
        from .videostream import PlayableDownload, VideoStream  # Optional: no listener or imports at startup.

        info = self.db.lookup_asset_zone(asset_id) or {}
        source_id = str(info.get("source_id") or "icloud")

        def report(event: str, **extra: Any) -> None:
            with self._video_lock:
                if generation == self._video_generation and not self._stop_event.is_set():
                    self._emit({"event": event, "source_id": source_id, "asset_id": asset_id,
                                "request_id": request_id, **extra})

        try:
            found = self._lookup_live_asset(asset_id, wait_for_batch=False, tier="video")
            with self._video_lock:
                if generation != self._video_generation or self._stop_event.is_set():
                    return
            if found is None:
                raise RuntimeError("Video rendition unavailable")
            source = self._video_stream_source(found[1])
            if source is None:
                raise RuntimeError("Video streaming unavailable")
            cache_key, ext, _ = _cache_plan_for_info(asset_id, "video", info)
            rel_path = sharded_rel_path("video", cache_key, ext)
            target = self.cache_dir / rel_path

            def ready(size: int) -> bool:
                # A finished file is a valid cache entry whoever is watching.
                try:
                    self.db.record_cache_entry(cache_key, "video", rel_path, size)
                    self._emit({"event": "asset_ready", "source_id": source_id, "asset_id": asset_id,
                                "tier": "video", "cache_key": cache_key, "rel_path": rel_path})
                    return True
                except Exception as exc:
                    self._log(f"Video cache entry not recorded ({asset_id}): {exc}")
                    return False

            if target.is_file() and target.stat().st_size > 0:
                if not ready(target.stat().st_size):
                    report("video_stream_failed")  # the app falls back to fetch_assets
                return

            # The lookup cache can hold links that are already refused. Until the first answer
            # is accepted the link may be looked up again, once; after that it is fixed for the
            # life of the stream: bytes from a newly resolved link are never spliced into a
            # file that already has bytes. Called from the main and block download threads.
            source_lock = threading.Lock()
            state = {"source": source, "accepted": False, "refreshed": False}

            def open_range(byte_range: str) -> Any:
                with source_lock:
                    used = state["source"]
                response = self._request_video_range(used, byte_range)
                status = getattr(response, "status_code", 200)
                if status in (200, 206):  # an answer bytes will be taken from fixes the link
                    with source_lock:
                        state["accepted"] = True
                    return response
                if status not in (401, 403, 410):
                    return response  # e.g. a 503 the download retries: the link is still open to refresh
                with source_lock:
                    if state["accepted"]:
                        return response
                    newer = state["source"] if state["source"] is not used else None
                    lookup = newer is None and not state["refreshed"]
                    state["refreshed"] = state["refreshed"] or lookup
                if lookup:
                    try:
                        self._log(redact_text(f"Video link refused, looked up again ({asset_id})"))
                        refreshed = self._lookup_live_asset(asset_id, force_refresh=True, wait_for_batch=False,
                                                            tier="video")
                        newer = self._video_stream_source(refreshed[1]) if refreshed is not None else None
                    except Exception as exc:
                        self._log(redact_text(f"Video link lookup failed ({asset_id}): {exc}"))
                        newer = None
                    if newer is not None:
                        with source_lock:
                            state["source"] = newer
                if newer is None:
                    return response
                response.close()
                response = self._request_video_range(newer, byte_range)
                if getattr(response, "status_code", 200) in (200, 206):
                    with source_lock:
                        state["accepted"] = True
                return response

            def failed(reason: str) -> None:
                self._log(redact_text(f"Video stream failed ({asset_id}): {reason}"))
                report("video_stream_failed")

            with self._video_lock:
                # Under the lock so a download that fails at once reports after "ready".
                if generation == self._video_generation and not self._stop_event.is_set():
                    stream = VideoStream(PlayableDownload(open_range, target, ready, failed))
                    self._video_stream = stream
                    self._emit({"event": "video_stream_ready", "source_id": source_id,
                                "asset_id": asset_id, "request_id": request_id, "url": stream.url})
        except Exception as exc:
            self._log(redact_text(f"Video stream unavailable ({asset_id}): {exc}"))
            report("video_stream_failed")

    def _video_stream_source(self, asset: Any) -> tuple[str, Any] | None:
        """The (url, session) a video stream reads from, or None when the asset has none."""
        # Rendered clips preserve trims/slo-mo. Never silently select small quality.
        rendered = [(field, url) for field, url in self._adjusted_video_urls(asset)
                    if field in ("resVidMedRes", "resVidFullRes")]
        versions = getattr(asset, "versions", {}) or {}
        urls = [url for _, url in rendered if _is_safe_asset_url(url)]
        if not urls:
            urls = [str(versions[v]["url"]) for v in ("medium", "original")
                    if _is_safe_asset_url(versions.get(v, {}).get("url"))]
        session = getattr(getattr(asset, "_service", None), "session", None)
        return (urls[0], session) if urls and session is not None else None

    @staticmethod
    def _request_video_range(source: tuple[str, Any], byte_range: str) -> Any:
        url, session = source
        return _request_validated_asset(
            session, url, headers={"Range": byte_range, "Accept-Encoding": "identity"}, timeout=(15, 30))

    def _claim_session(self, api: Any) -> SessionGuard | None:
        """Make ``api`` the only session that may save itself; None once signed out, or if a
        newer sign-in has started, whose session it is to be."""
        guard = SessionGuard(api)
        # Under the session lock: an older session's discovery reports its failure before
        # anything this sign-in reports (needs_2fa, offline...), never after.
        with self._session_lock, self._state_lock:
            if self._replaced_sign_in():
                guard.close()
                return None
            previous, self._session_guard = self._session_guard, guard
            self._unverified_api = self._mismatched_api = None
        if previous is not None:
            previous.supersede()
        if self._retired:
            guard.close()
            return None
        return guard

    def _retire(self) -> None:
        """Make everything this instance still does harmless, without waiting for requests."""
        # While it can still answer. The app needs no word of its downloads: it asked for this.
        self._downloader.fail_guests(LINK_NO_SESSION)
        self._fail_links()
        with self._state_lock:
            self._sync_owed = False
            askers = self._take_askers_locked(include_next=True)
        self._answer_askers(askers, "removing" if self._removal_marker.exists() else "sign_in")
        with self._out_lock:
            self._retired = True
        # The catalog goes first. A sync whose requests start failing would otherwise store
        # what it has and save a position past changes it never applied.
        self.db.close()
        with self._downloader.commit_lock:  # no download leaves its file after this
            self._stop_event.set()
        self._auth_ready.clear()
        with self._state_lock:
            guard = self._session_guard
            self._api = None
        if guard is not None:
            guard.close()
        self._close_video()

    def _successor(self) -> SyncServer:
        successor = SyncServer(
            db_path=self.db.db_path,
            cache_dir=self.cache_dir,
            session_dir=self.session_dir,
            in_stream=self._in,
            outlet=self._outlet,
            err_stream=self._err,
            service_factory=self._factory,
            load_apple_id_fn=self._load_apple_id,
            save_apple_id_fn=self._save_apple_id,
            clear_apple_id_fn=self._clear_apple_id,
            previous=self,
            on_settled=self._on_settled,
        )
        successor._watch_for_stalls()
        # The retired sync can't report its own end any more.
        successor._emit_sync_progress("", 0, 0, "idle", force=True)
        successor._emit_background(("", 0, 0))
        # Nor what is left of an Apply that retiring cut short.
        if self._held_announced[0]:
            successor._announce_held_deletions(notify=self._applying)
        return successor

    def _open_session(self, api: Any, guard: SessionGuard | None, *, replace_library: bool = False) -> None:
        """Last step of every sign-in: go online, unless this library is someone else's.

        ``guard`` is the claim the sign-in started under. One that has been overtaken opens nothing.
        """
        with self._session_lock:  # a newer sign-in starts, and claims the session, before this or after it
            if self._overtaken(api, guard):
                return
            app_here = self._app_here
            if not app_here:  # recording the owner is the app's
                mine = self.db.library_open_to(_account_id(api))
            else:
                mine = self.db.claim_library(_account_id(api), redact_email(self._apple_id), replace=replace_library)
            if mine:
                try:  # a removal that failed must not resume on the library this sign-in fills
                    self._removal_marker.unlink(missing_ok=True)
                except OSError as exc:
                    self._emit({"event": "error", "code": "auth", "reason": "sign_in_failed",
                                "message": redact_text(f"Could not sign in: {exc}")})
                    self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})
                    return
            with self._state_lock:
                self._api = api if mine else None
                self._api_guard = guard if mine else None
                self._mismatched_api = None if mine else api
                self._unverified_api = None
                self._libraries.clear()
                self._libraries_discovered_at = None
                self._shared_stream_lib = None
                self._shared_stream_albums.clear()
                self._shared_albums_synced_at = None
                self._shared_albums_gen += 1
                self._shared_stream_service = None
                self._shared_stream_urls.clear()
            if mine:
                self._auth_ready.set()
            else:
                self._auth_ready.clear()
            self._emit_auth_state({"event": "auth_state", "state": "authenticated" if mine else "account_mismatch",
                                   "apple_id": self._apple_id, "hint": ""})
        if mine and app_here:  # else a download or link opens the libraries itself
            self._uploader.kick()
            # canAlbums waits for the libraries, which a paused library never syncs to open.
            self._start_discovery()

    def _open_libraries(self) -> None:
        """libraries_open: while paused, focus and R open the Personal library a failed
        discovery left closed (#269). Nothing else: no sync, no progress, and the pause stays."""
        with self._state_lock:
            if self._api is None or not self._auth_ready.is_set():
                return
        if self._personal_library() is None:
            self._start_discovery(reopen=True)

    def _start_discovery(self, *, reopen: bool = False) -> None:
        """Open the libraries on a thread, unless one is already opening this session's."""
        with self._state_lock:
            running = self._discovery_thread
            if running is not None and running.is_alive() and self._discovery_api is self._api:
                return  # its result is this one's: focus twice, or focus just as sign-in opens
            discovery = threading.Thread(target=self._discover_after_sign_in, kwargs={"reopen": reopen},
                                         daemon=True, name="chitra-discovery")
            self._discovery_thread, self._discovery_api = discovery, self._api
            discovery.start()

    def _discover_after_sign_in(self, *, reopen: bool = False) -> None:
        """Open the libraries; a failure that ends the session ends it as a sync's would.

        ``reopen`` (libraries_open) lists them again, past the cached map, unless the Personal
        library is open or a sync, download or write is opening them: its result is this one's.
        """
        session = self._current_session()
        try:
            if not reopen:
                self._ensure_libraries()
            elif self._lib_lock.acquire(blocking=False):
                try:
                    if self._personal_library() is None:
                        self._ensure_libraries(force_refresh=True)
                finally:
                    self._lib_lock.release()
        except Exception as exc:
            if _is_refusal(exc):
                self._report_refused(session, exc)
            else:  # offline or a glitch: the next sync, write or libraries_open tries again
                self._log(f"Library discovery failed: {exc}")

    def _current_session(self) -> Session:
        """The open session, for work to capture before its first request."""
        with self._state_lock:
            return self._api, self._api_guard

    def _report_refused(self, session: Session, exc: Exception) -> bool:
        """End ``session`` because iCloud refused a request made under it; whether it did.

        Every session-ending report goes through here. It ends the session only while that
        session is still the open one and no newer sign-in has started: a newer sign-in has
        its own state to report, and the check and the report take turns with it under
        _session_lock. When this returns False for a refusal, the work that made the request
        holds or runs again under the newer session; it must not report an error of its own.
        If the refused session is still open while a newer sign-in is under way, it stops
        being usable now, so waiting work holds until that sign-in reports.
        """
        if not _is_refusal(exc):
            return False
        # A discovery inside the work names the session it ran under, which may be newer.
        api, guard = getattr(exc, "chitra_session", session)
        with self._session_lock:
            with self._state_lock:
                still_open = self._api is api and self._api_guard is guard and not self._retired
                current = still_open and self._session_guard is guard
            if current:
                if isinstance(exc, PyiCloudPCSTimeoutException):
                    self._emit_adp_blocked()
                else:
                    self._emit_session_expired()
                if self._app_work_goes_on or self._guest_passes_go_on:  # whatever was refused: nothing asks again until the user signs in
                    self._rest()
                    self._on_settled()
            elif still_open and self._auth_ready.is_set():
                self._auth_ready.clear()
                self._emit_capabilities()
        return current

    def _do_clear_library(self) -> SyncServer | None:
        """The user chose to replace the other account's library with the new one's."""
        with self._state_lock:
            api, self._mismatched_api = self._mismatched_api, None
            if api is None:
                return None
            # Keep the new session; everything else this instance runs may be the old account's.
            guard, self._session_guard = self._session_guard, None
        self._retire()
        successor = self._successor()
        successor._apple_id = self._apple_id
        successor._session_guard = guard
        successor._clearing = True
        threading.Thread(target=successor._clear_library, args=(api,), daemon=True, name="chitra-clear").start()
        return successor

    def _clear_library(self, api: Any) -> None:
        self._emit_auth_state({"event": "auth_state", "state": "clearing_library", "apple_id": self._apple_id, "hint": ""})
        try:
            self.db.clear_icloud_library()
            self._delete_cached_files()
            self.db.scrub()
            self._emit({"event": "library_cleared"})
            self._open_session(api, self._session_guard, replace_library=True)
            self._clearing = False
        except Exception as exc:
            if self._stop_event.is_set():
                return  # signed out or quitting: the library keeps its owner, so this is asked again
            with self._state_lock:
                self._mismatched_api = api
                self._clearing = False
            self._emit({"event": "error", "code": "clear_library", "reason": "clear_library",
                        "message": redact_text(f"Could not clear the library: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "account_mismatch", "apple_id": self._apple_id, "hint": ""})

    def _delete_cached_files(self) -> None:
        """Delete every cached photo and video that the catalog no longer lists, and the image index."""
        # Made from those photos by share/index/chitra_index.py. A build still running loses the
        # file it writes to, and the next one reads the catalog afresh.
        for suffix in ("", "-wal", "-shm"):
            self.db.db_path.with_name(f"index.db{suffix}").unlink(missing_ok=True)
        for name in ("chitra-sync.log", "chitra-sync.log.1"):  # they name photos
            self.db.db_path.with_name(name).unlink(missing_ok=True)
        self.db.drop_unused_cache_entries()  # again: the UI may have been saving a preview
        keep = self.db.cached_rel_paths()
        # A tier's files are spread evenly over its folders, so folders done is the progress.
        # clipboard, drag and export hold copies the UI staged for other apps and PDFs. Previews go last: the
        # UI takes back one it saves after the file it was made from is gone (ensurePreview).
        tiers = sorted(CACHE_TIER_DIRS.values(), key=lambda name: name == CACHE_TIER_DIRS["preview"])
        folders = [entry for name in ("clipboard", "drag", "export", POSTING_DIR, *tiers)
                   if (self.cache_dir / name).is_dir() for entry in (self.cache_dir / name).iterdir()]
        percent = -1
        for done, entry in enumerate(folders):
            if done * 100 // len(folders) != percent:
                percent = done * 100 // len(folders)
                self._emit({"event": "library_removal", "percent": percent})
            self._delete_tree(entry, keep)
        # And what the UI saved since the folders were listed.
        self._delete_tree(self.cache_dir / CACHE_TIER_DIRS["preview"], keep)
        self.db.drop_unused_cache_entries()

    def _delete_tree(self, entry: Path, keep: set[str]) -> None:
        """Delete ``entry`` and everything in it, except the cached files named in ``keep``."""
        def unreadable(exc: OSError) -> None:
            raise exc  # os.walk would skip the folder, and its photos would stay

        files = [entry]
        if entry.is_dir() and not entry.is_symlink():
            files = (Path(folder, name) for folder, _dirs, names in os.walk(entry, onerror=unreadable) for name in names)
        for path in files:
            if self._stop_event.is_set():
                raise RuntimeError("interrupted")
            if path.relative_to(self.cache_dir).as_posix() not in keep:
                path.unlink(missing_ok=True)
        if entry.is_dir() and not entry.is_symlink():
            for folder, _dirs, _names in os.walk(entry, topdown=False):
                with contextlib.suppress(OSError):  # still holds a kept file
                    os.rmdir(folder)

    @property
    def _removal_marker(self) -> Path:
        """Exists from the user's choice to remove the library until all of it is gone."""
        return self.db.db_path.with_name("library-removal")

    def _start_removing_library(self, session_left: Exception | None) -> None:
        self._clearing = True
        threading.Thread(target=self._remove_library, args=(session_left,), daemon=True, name="chitra-remove").start()

    def _remove_library(self, session_left: Exception | None) -> None:
        """Signed out, and the user chose to keep nothing here. iCloud is never touched."""
        self._emit_auth_state({"event": "auth_state", "state": "clearing_library", "apple_id": "", "hint": ""})
        try:
            self.db.clear_icloud_library()
            self._emit({"event": "library_cleared"})
            self._delete_cached_files()
            # Images pasted to be uploaded, which is cancelled.
            with contextlib.suppress(FileNotFoundError):
                shutil.rmtree(self.db.db_path.with_name("pasted"))
            self.db.forget_library()
            self.db.scrub()
            if session_left is not None:
                raise session_left
            self._removal_marker.unlink(missing_ok=True)
        except Exception as exc:
            if self._stop_event.is_set():
                return  # quitting: the next start carries on
            self._removal_failed(exc)
            return
        self._removal_ended()

    def _removal_failed(self, exc: Exception) -> None:
        # The reason's text in the UI says that the next start tries again.
        self._emit({"event": "error", "code": "clear_library", "reason": "remove_library",
                    "message": redact_text(f"Could not remove the library: {exc}")})
        self._removal_ended()

    def _removal_ended(self) -> None:
        self._clearing = False
        self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})

    def _delete_session(self) -> Exception | None:
        """Delete the session cookies and the Apple ID. Returns why, if any of it stayed.

        Only from the command loop: no sign-in made since can lose its session to this.
        """
        failed: Exception | None = None
        try:
            children = list(self.session_dir.iterdir())
        except FileNotFoundError:
            children = []
        except OSError as exc:
            children, failed = [], exc
        for child in children:
            try:
                if child.is_dir() and not child.is_symlink():
                    shutil.rmtree(child)
                else:
                    child.unlink(missing_ok=True)
            except OSError as exc:
                failed = exc
        try:
            self._clear_apple_id()
        except Exception as exc:
            failed = exc
        if isinstance(failed, OSError):  # without the path: the files are named after the Apple ID
            failed = OSError(failed.errno, failed.strerror)
        return failed

    def _do_sign_out(self, *, remove_library: bool = False) -> SyncServer:
        # First of all, before waiting for anything: a removal cut short from here on is
        # finished later. Again once retired, as a sign-in ending just then deletes the file.
        # Keeping the library also calls off an earlier removal that failed.
        unmarked: OSError | None = None
        for step in (lambda: None, self._retire):
            step()
            try:
                if remove_library:
                    self._removal_marker.touch(mode=0o600)
                else:
                    self._removal_marker.unlink(missing_ok=True)
                unmarked = None
            except OSError as exc:
                unmarked = exc
        session_left = self._delete_session()

        successor = self._successor()
        if remove_library and unmarked is None:
            successor._start_removing_library(session_left)
            return successor
        if unmarked is not None:  # don't start a removal that, cut short, would never be finished
            what = ("Could not remove the library" if remove_library
                    else "The library may still be removed at the next start, which could not be called off")
            successor._emit({"event": "error", "code": "clear_library", "message": redact_text(f"{what}: {unmarked}")})
        if session_left is not None:  # last, because the UI shows the last error
            successor._emit({"event": "error", "code": "auth", "message": redact_text(
                f"Could not delete the saved sign-in, so Chitra may sign in again: {session_left}")})
        successor._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": "", "hint": ""})
        return successor

    def _do_auth_resume(self, apple_id: str) -> None:
        state, hint, hint_code = "session_expired", "", ""
        guard: SessionGuard | None = None
        try:
            resolved = apple_id or (self._load_apple_id() or "")
            if not resolved:
                self._emit_auth_state({"event": "auth_state", "state": "needs_login", "hint": ""})
                return

            if not self._begin_sign_in(resolved):
                return
            candidate = self._factory(
                resolved,
                password=None,
                cookie_directory=str(self.session_dir),
                authenticate=False,
            )
            guard = self._claim_session(candidate)
            if guard is None:
                return
            if reuse_cached_session(candidate):
                _configure_session_pool(candidate)
                if not self._save_sign_in(candidate, guard, resolved):  # an older version kept it in the keyring only
                    return
                self._log(f"Resumed cached iCloud session for {resolved}")
                self._open_session(candidate, guard)
                return
        except PyiCloudPCSTimeoutException as exc:
            state = "adp_blocked"
            hint = redact_text(f"Advanced Data Protection web access timed out: {exc}")
            hint_code = "adp_blocked"
        except PyiCloudConnectionException as exc:
            state = "offline"
            self._log(f"Offline during auth_resume: {exc}")
        except Exception as exc:
            self._log(f"Cached session check failed: {exc}")

        if guard is not None and self._session_guard is not guard:
            return  # a newer sign-in took over while this one waited for the network
        payload: dict[str, Any] = {"event": "auth_state", "state": state, "apple_id": self._apple_id, "hint": hint}
        if hint_code:
            payload["hint_code"] = hint_code
        self._emit_auth_state(payload)

    def _do_auth_login(self, apple_id: str, password: str) -> None:
        if not apple_id or not password:
            self._emit_auth_state({"event": "auth_state", "state": "needs_login",
                                   "hint": "Apple ID and password required.",
                                   "hint_code": "credentials_required"})
            return
        if not self._begin_sign_in(apple_id):
            return
        try:
            api = self._factory(
                apple_id,
                password=password,
                cookie_directory=str(self.session_dir),
                authenticate=False,
            )
            guard = self._claim_session(api)
            if guard is None:
                return
            authenticate_with_password(api)
        except PyiCloudPCSTimeoutException:
            self._emit_auth_state({
                "event": "auth_state",
                "state": "adp_blocked",
                "apple_id": apple_id,
                "hint": "Advanced Data Protection is blocking Chitra. On your iPhone, turn on Settings → your name → iCloud → Access iCloud Data on the Web, then retry.",
                "hint_code": "adp_web_access",
            })
            return
        except PyiCloudAccountLockedException:
            self._emit({"event": "error", "code": "auth", "reason": "account_locked",
                        "message": "This Apple Account is locked. Unlock it at iforgot.apple.com, then try again."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except (PyiCloudSecurityKeyException, PyiCloudSecurityKeyTimeoutException):
            self._emit({"event": "error", "code": "auth", "reason": "security_keys_unsupported",
                        "message": "Chitra doesn’t support signing in with security keys yet."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except PyiCloudServiceNotActivatedException:
            self._emit({"event": "error", "code": "auth", "reason": "photos_not_enabled",
                        "message": "iCloud Photos is turned off for this Apple Account."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except PyiCloudConnectionException:
            self._emit({"event": "error", "code": "auth", "reason": "icloud_unreachable",
                        "message": "Couldn’t reach iCloud. Check your internet connection and try again."})
            self._emit_auth_state({"event": "auth_state", "state": "offline", "apple_id": apple_id, "hint": ""})
            return
        except PyiCloudFailedLoginException:
            self._emit({"event": "error", "code": "auth", "reason": "invalid_credentials",
                        "message": "Incorrect Apple Account email or password."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return
        except Exception as exc:
            self._emit({"event": "error", "code": "auth", "reason": "sign_in_failed",
                        "message": redact_text(f"iCloud sign-in failed: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return

        _configure_session_pool(api)
        if not self._save_sign_in(api, guard, apple_id):
            return

        if getattr(api, "requires_2sa", False) and not getattr(api, "requires_2fa", False):
            self._emit({"event": "error", "code": "auth", "reason": "legacy_2sa_unsupported",
                        "message": "Chitra needs two-factor authentication. Turn it on for your Apple Account, then sign in again."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_login", "apple_id": apple_id, "hint": ""})
            return

        if getattr(api, "requires_2fa", False):
            with self._session_lock:  # a newer sign-in claims before this, clearing it, or after
                if self._overtaken(api, guard):
                    return
                with self._state_lock:
                    self._api = None
                    self._unverified_api = api
                self._emit_auth_state({
                    "event": "auth_state",
                    "state": "needs_2fa",
                    "apple_id": apple_id,
                    "hint": "Enter the 6-digit code sent to your trusted Apple device.",
                    "hint_code": "enter_2fa_code",
                })
            return

        self._open_session(api, guard)

    def _do_auth_2fa(self, code: str) -> None:
        with self._state_lock:
            api, guard = self._unverified_api, self._session_guard
        if api is None:
            self._emit_auth_state({"event": "auth_state", "state": "needs_login",
                                   "hint": "Sign in first.", "hint_code": "sign_in_first"})
            return
        try:
            ok = bool(api.validate_2fa_code(code))
            if not ok:
                self._emit({"event": "error", "code": "auth", "reason": "invalid_2fa_code",
                            "message": "That code isn’t right. Try again."})
                self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
                return
            if not getattr(api, "is_trusted_session", False):
                api.trust_session()
        except PyiCloudConnectionException:
            self._emit({"event": "error", "code": "auth", "reason": "icloud_unreachable",
                        "message": "Couldn’t reach iCloud. Check your internet connection and try again."})
            self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return
        except (
            PyiCloudTrustedDeviceVerificationException,
            PyiCloudTrustedDevicePromptException,
            PyiCloud2FARequiredException,
            PyiCloudAPIResponseException,
            PyiCloudFailedLoginException,
            PyiCloudException,
        ) as exc:
            self._emit({"event": "error", "code": "auth", "reason": "sign_in_failed",
                        "message": redact_text(f"2FA failed: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return
        except Exception as exc:
            self._emit({"event": "error", "code": "auth", "reason": "sign_in_failed",
                        "message": redact_text(f"2FA error: {exc}")})
            self._emit_auth_state({"event": "auth_state", "state": "needs_2fa", "apple_id": self._apple_id, "hint": ""})
            return

        self._open_session(api, guard)

    def _refuse_sync(self, unless_within: float) -> str:
        """Why there is no sync for a guest now; empty when there may be one, or one reads or is to read what
        there is (_photos_to_read), whatever ``unless_within`` says. The app's own syncs count for it too."""
        if self._clearing or self._removal_marker.exists():
            return "removing"
        if self._stopped:
            return "stopped"
        if self._user_paused:
            return "paused"
        if not self._auth_ready.is_set():
            return "offline" if (self._auth_state or {}).get("state", "offline") == "offline" else "sign_in"
        if self._photos_to_read():
            return ""
        return "recent" if self.db.synced_within(unless_within) else ""

    def _sync_for_guest(self, asker: tuple[Hashable, Any] | None, unless_within: float,
                        work_after_close: bool = False) -> None:
        """One incremental sync, or the one that is running, with its albums whoever leaves meanwhile.

        ``asker`` gets one answer, sync_ended: when the photos' changes are read, or why they aren't.
        None is a read that waits for nothing (hub.py): the saved session is resumed for it.
        ``work_after_close``: the setting as the guest read it, which counts while the app isn't here.
        """
        with self._session_lock, self._auth_lock, self._state_lock:  # or the sync could read everything in between, and leave this one out
            reason = self._refuse_sync(unless_within)
            resume = (asker is None and reason == "offline" and not self._sign_in_marker.exists()
                      and not self.db.synced_within(unless_within))
            defer_to_next = self._sync_running and self._sync_reading and self._sync_trigger == "focus"
            if not reason and not self._start_sync_locked(mode="incremental", for_guest=True,
                                                          why="guest" if asker else "read"):
                reason = "sign_in"  # the session ended just now
            if not reason or resume:
                self._sync_owed = True
                if not self._app_here:  # whose hello says. Not one that was turned away: it has no say in this sync
                    self._work_after_close = work_after_close
            if not reason and asker is not None:
                (self._sync_next_askers if defer_to_next else self._sync_askers).append(asker)
            if resume and self._sign_in is None:  # else the outcome of the one under way counts
                self._start_sign_in(self._do_auth_resume, "")
        if reason and asker is not None:
            self._answer_askers([asker], reason)

    def _go_on_with_owed_sync(self, state: str) -> None:
        """A sign-in or resume has ended, or the session has: with ``state``."""
        with self._state_lock:
            if not self._sync_owed:
                return
            if state == "authenticated" and self._start_sync_locked(mode="incremental", why="owed"):
                return
            if state == "offline" and not self._stopped and not self._stop_event.is_set():
                self._note_attempt(state)
            self._stop_sync_locked()
        self._on_settled()

    def _albums_read(self) -> None:
        """The running sync has done what a guest can ask for. The passes to come go on without the
        app as they would once it has closed (#707): else one asked for by an agent every few minutes
        would keep them from ever ending."""
        with self._session_lock, self._state_lock:  # the app's leaving and a guest's setting come before or after
            goes_on = self._may_go_on_without_app()  # this sync runs: it is work
            handed_over = not self._app_here and not self._app_work_goes_on
            if handed_over:
                # Before _sync_owed: the hub reads works_alone() without the lock, and would see no work between.
                self._guest_passes_go_on = goes_on
                if not goes_on:
                    self._run_passes_left = True  # recorded as read_only, not stopped
                    self._sync_cancel.set()
            if self._sync_next_mode is None:  # else a guest may wait for that one
                self._sync_owed = False
        if handed_over and goes_on:
            self._log("Chitra is closed; the passes after this sync go on")

    def _note_attempt(self, came_to: str) -> None:
        """Leave word for reads, which start no other sync for a while after one that came to nothing.
        Empty: it came to something. Under _state_lock, so that `chitra stop` has the last word."""
        note = self.db.db_path.with_name("sync-attempt")
        try:
            if came_to:
                note.write_text(came_to)
            else:
                note.unlink(missing_ok=True)
        except OSError as exc:
            self._log(f"Could not note how the sync ended: {exc.strerror}")

    def _note_unread_locked(self) -> None:
        """This sync didn't read the photos' changes. One that was cut short, by a pause, say, didn't fail."""
        if not self._stopped and not self._sync_stopping():
            reason = self._refuse_sync(0) or "failed"
            if reason in ("failed", "offline"):  # the others have markers of their own
                self._note_attempt(reason)

    def stop_syncing(self) -> None:
        """`chitra stop`, on the hub's reading thread: this process ends."""
        with self._state_lock:
            self._stopped = True
            if self._sync_running or self._sync_owed:
                self._note_attempt("stopped")
            self._stop_sync_locked()
            askers = self._take_askers_locked(include_next=True)
        self._answer_askers(askers, "stopped")

    def _answer_askers(self, askers: list[tuple[Hashable, Any]], reason: str = "") -> None:
        with self._batch_lock:
            changed, deleted = self._sync_changes
            if not reason:
                self._sync_changes = [0, 0]  # what comes now is for who asks later
        for client, req_id in askers:
            self._emit({"event": "sync_ended", "id": req_id, "ok": not reason, "reason": reason,
                        **({"message": self._sync_failure} if reason == "failed" else {}),
                        **({} if reason else {"changed": changed, "deleted": deleted})}, (client,))

    def _take_askers_locked(self, *, include_next: bool = False) -> list[tuple[Hashable, Any]]:
        askers, self._sync_askers = self._sync_askers, []
        if include_next and self._sync_next_askers:
            askers.extend(self._sync_next_askers)
            self._sync_next_askers = []
        return askers

    def _photos_read(self) -> None:
        """This sync has read every photo library's changes. Whoever waits is answered: the albums and
        the passes after them are not waited for."""
        self.db.note_synced()
        self._tell_outcome(ok=True)
        with self._state_lock:
            self._sync_reading = False
            self._note_attempt("")
            askers = self._take_askers_locked()
        self._answer_askers(askers)

    def _photos_not_read(self) -> None:
        """Whoever waits hears it now, not after the albums and passes to come, which can take hours."""
        with self._state_lock:
            self._sync_reading = False
            self._note_unread_locked()
            askers = self._take_askers_locked()
        reason = self._refuse_sync(0) or "failed"
        if reason == "failed":
            self._tell_outcome(ok=False)
        self._answer_askers(askers, reason)

    def _tell_outcome(self, *, ok: bool) -> None:
        """Once a sync, to the app: whether the library is up to date. One cut short says nothing."""
        if not self._sync_told and not self._sync_stopping():
            self._sync_told = True
            self._emit({"event": "sync_outcome", "ok": ok})

    def _invalidate_shared_albums_freshness(self) -> None:
        with self._state_lock:
            self._shared_albums_synced_at = None
            self._shared_albums_gen += 1

    def _start_sync(self, *, mode: str, unless_paused: bool = False, why: str = "app", trigger: str = "manual") -> None:
        with self._state_lock:
            if not (unless_paused and (self._user_paused or self._resting)):
                if trigger == "focus":
                    self._start_sync_locked(mode=mode, why=why, trigger="focus")
                else:
                    self._start_sync_locked(mode=mode, why=why)

    def _start_sync_locked(self, *, mode: str, for_guest: bool = False, why: str = "app", trigger: str = "manual") -> bool:
        """False when none may run. A guest's reads the photos' changes from now on, also if the
        running one has done so. ``why``: who asked, for the recording."""
        if self._api is None:
            return False
        if self._sync_running:
            # A focus sync may skip zones/list and Shared Albums, so a manual R or guest sync
            # arriving during one always queues a discovery-backed follow-up run.
            manual_override = trigger != "focus" and self._sync_trigger == "focus"
            if self._sync_cancel.is_set() or self._sync_backfilling or (for_guest and not self._sync_reading) or manual_override:
                full = "full" in (mode, self._sync_next_mode)
                was_queued = self._sync_next_mode is not None
                self._sync_next_mode = "full" if full else mode
                self._sync_next_trigger = (
                    "focus" if trigger == "focus" and (not was_queued or self._sync_next_trigger == "focus")
                    else "manual"
                )
            return True
        self._sync_running = self._sync_reading = True
        self._sync_why = why
        self._sync_trigger = trigger
        with self._batch_lock:
            self._sync_changes = [0, 0]
        self._sync_cancel.clear()
        self._sync_thread = threading.Thread(target=self._sync_loop, args=(mode,), daemon=True)
        self._sync_thread.start()
        return True

    def _sync_after_upload(self) -> None:
        """An uploaded photo or the posts in a Shared Album couldn't be read back: fetch them with an
        incremental pass, after the one running if any, unless the user paused syncing."""
        with self._state_lock:
            if self._user_paused or self._resting or self._api is None:
                return
            if self._sync_running and not self._sync_cancel.is_set():
                self._sync_next_mode = self._sync_next_mode or "incremental"
                self._sync_next_trigger = "manual"
                return
        self._start_sync(mode="incremental", unless_paused=True, why="upload")

    def _stop_sync(self) -> None:
        with self._state_lock:
            self._stop_sync_locked()

    def _stop_sync_locked(self) -> None:
        self._sync_next_mode = None
        self._sync_next_trigger = "manual"
        self._sync_owed = False
        if self._sync_running:
            self._sync_cancel.set()

    def _sync_stopping(self) -> bool:
        """True when the running sync should stop at its next checkpoint (pause or shutdown)."""
        return self._stop_event.is_set() or self._sync_cancel.is_set()

    def _sync_lost_session(self, exc: Exception) -> bool:
        """Whether a failure of this sync is its session's: iCloud refused it, or a newer
        sign-in replaced the session. The one place a sync decides that; callers report
        nothing when it says so.

        Either way the sync stops at its next checkpoint, so a refused session is asked
        nothing more (the album pass after the photo zones, say). A refusal ends the session
        if it is still current. Under a session a newer sign-in has replaced, it ends nothing,
        and no failure (offline, say) is an error of the new session: _sync_loop runs the
        sync again under that one.
        """
        refused = _is_refusal(exc)
        session = getattr(exc, "chitra_session", self._sync_session)  # a discovery's own session
        if refused:
            self._report_refused(session, exc)
        else:
            with self._state_lock:
                if not self._replaced_locked(session):
                    return False
        self._sync_cancel.set()
        return True

    def _replaced_locked(self, session: Session) -> bool:
        """Whether a sign-in has opened a newer session than ``session``; hold _state_lock."""
        api, guard = session
        return self._api is not None and (self._api is not api or self._api_guard is not guard)

    def _sync_loop(self, mode: str) -> None:
        try:
            self._sync_until_done(mode)
        finally:
            self._work_ended()

    def _sync_is_over_locked(self) -> list[tuple[Hashable, Any]]:
        """Under _state_lock: a guest asks either before this, or for the next sync. Returns those
        that this one leaves without the answer they waited for."""
        if self._sync_reading:
            self._note_unread_locked()
        self._sync_running = self._sync_reading = self._sync_owed = self._guest_passes_go_on = False
        return self._take_askers_locked(include_next=True)

    def _sync_until_done(self, mode: str) -> None:
        try:
            while True:
                self._run_sync(mode)
                with self._state_lock:
                    # Decide and clear _sync_running under one lock, or a sync_start in
                    # between would queue a run nobody picks up.
                    next_mode, self._sync_next_mode = self._sync_next_mode, None
                    next_trigger, self._sync_next_trigger = self._sync_next_trigger, "manual"
                    self._sync_backfilling = False
                    # A sign-in since sent a sync_start that found this run going and was
                    # dropped: run again under its session, in full if a full run was cut short.
                    # Not while the user has paused, nor after _rest() (_resting). That also keeps a
                    # guest's sync from running again here, which _rest() is meant not to hold (#707):
                    # #728 left it as it was.
                    if (self._replaced_locked(self._sync_session) and not self._user_paused
                            and not self._resting):
                        rerun = mode if self._sync_cancel.is_set() else "incremental"
                        next_mode = "full" if "full" in (rerun, next_mode) else rerun
                        next_trigger = "manual"
                    # A run queued while the session is refused waits for the sign-in's sync.
                    if next_mode is None or self._stop_event.is_set() or not self._auth_ready.is_set():
                        # Not before: with a run to follow, that one's first phase ends it.
                        self._end_background()
                        unanswered = self._sync_is_over_locked()
                        break
                    self._sync_cancel.clear()
                    self._sync_reading = True
                    if self._sync_next_askers:
                        self._sync_askers.extend(self._sync_next_askers)
                        self._sync_next_askers.clear()
                    self._sync_why = "queued"
                    self._sync_trigger = next_trigger
                mode = next_mode
        except BaseException:
            if self._auth_ready.is_set():  # else the session's end is what the app shows
                self._tell_outcome(ok=False)
            with self._state_lock:
                self._end_background()
                unanswered = self._sync_is_over_locked()
                self._sync_backfilling = False
                # Not run now: what failed (the disk, say) would likely fail it too. The next
                # focus or R syncs, and must not find this request still queued.
                self._sync_next_mode = None
            self._answer_askers(unanswered, "failed")
            if not self._retired:  # signed out: the catalog closed under it
                raise
            return
        # Refused, paused or signed out meanwhile, or it couldn't read the photos' changes.
        self._answer_askers(unanswered, self._refuse_sync(0) or "failed")

    def _ensure_libraries(self, *, force_refresh: bool = False) -> dict[str, Any]:
        return self._session_libraries(force_refresh=force_refresh)[0]

    def _session_libraries(
        self, *, force_refresh: bool = False, max_age: float | None = None
    ) -> tuple[dict[str, Any], Any | None, Session]:
        """The CloudKit libraries, the shared stream's library, and the session they belong to,
        which may be newer than one captured before: requests through them are its requests."""
        with self._lib_lock:
            if not force_refresh:
                with self._state_lock:
                    if self._libraries:
                        if max_age is None or (
                            self._scope_unlisted is None
                            and self._libraries_discovered_at is not None
                            and (_boottime_sec() - self._libraries_discovered_at) < max_age
                        ):
                            return dict(self._libraries), self._shared_stream_lib, (self._api, self._api_guard)
            while True:
                opened = self._discover_for_current_session()
                if opened is not None:
                    return opened

    def _discover_for_current_session(self) -> tuple[dict[str, Any], Any | None, Session] | None:
        """Discover and publish the current session's libraries (as _session_libraries returns
        them); None if a sign-in replaced it meanwhile, so the caller discovers again for it."""
        with self._state_lock:
            api, guard = self._api, self._api_guard
            previous = dict(self._libraries)
        if api is None:
            return {}, None, (None, None)
        before = self.capabilities()
        discovered_at = _boottime_sec()
        try:  # every request discovery makes
            photos = api.photos
            unlisted: list[Exception] = []
            libs = _discover_libraries(photos, previous, unlisted)
            shared_stream = getattr(photos, "_shared_library", None)
            if shared_stream is None:
                for candidate in libs.values():
                    if type(candidate).__name__ == "PhotoStreamLibrary":
                        shared_stream = candidate
                        break
            cloudkit_libs = {k: v for k, v in libs.items() if type(v).__name__ != "PhotoStreamLibrary"}
        except Exception as exc:
            with self._state_lock:
                replaced = self._api is not api
                if not replaced:  # under the lock: never after a newer session's "authenticated"
                    self._emit({"event": "libraries_failed"})
            if replaced:  # an old session's failure: discover again, for the session now open
                return None
            exc.chitra_session = (api, guard)  # type: ignore[attr-defined]  # whose failure it is
            raise
        with self._state_lock:
            if self._api is not api:  # signed in again meanwhile: these are the old session's
                return None
            self._libraries = cloudkit_libs
            self._shared_stream_lib = shared_stream
            self._scope_unlisted = unlisted[0] if unlisted else None
            self._libraries_discovered_at = None if unlisted else discovered_at
        caps = self.capabilities()
        if caps != before:  # the libraries decide canAlbums and canSharedAlbums
            self._emit_capabilities()
            if caps["canSharedAlbums"] and not before["canSharedAlbums"]:
                # Posts that waited, across a restart say: nothing else may come to start them (#670).
                self._start_post_waiting()
        if self._icloud_writes and self._auth_ready.is_set() and not caps["canAlbums"]:
            self._emit({"event": "libraries_failed"})  # e.g. only the shared ones opened
        return dict(cloudkit_libs), shared_stream, (api, guard)

    def _get_shared_stream_library(self) -> Any | None:
        with self._state_lock:
            if self._shared_stream_lib is not None:
                return self._shared_stream_lib
        self._ensure_libraries()
        with self._state_lock:
            return self._shared_stream_lib

    def _find_library_for_zone(self, zone_name: str) -> Any | None:
        libs = self._ensure_libraries()
        for lib in libs.values():
            zid = getattr(lib, "zone_id", None)
            zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
            if zname == zone_name:
                return lib
        return None

    def _start_asset_write(self, msg: dict[str, Any]) -> None:
        """``set_favorite`` or ``delete_asset``, for one photo or many."""
        deletion = msg["cmd"] == "delete_asset"
        reply = {"event": "delete_result" if deletion else "favorite_result", "id": msg.get("id"),
                 "source_id": msg.get("source_id"), **({} if deletion else {"favorite": msg.get("favorite")})}
        ids = msg.get("asset_ids")
        code = ""
        if (msg.get("source_id") != "icloud" or not isinstance(ids, list) or not 0 < len(ids) <= ASSET_WRITE_MAX
                or not all(isinstance(i, str) and i for i in ids)
                or not (deletion or type(msg.get("favorite")) is bool)):
            code = "invalid_request"
        elif not self.capabilities()["canDelete" if deletion else "canFavorite"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._asset_write_busy or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._asset_write_busy = True
                    self._asset_write_thread = threading.Thread(
                        target=self._write_assets, args=(reply, list(dict.fromkeys(ids))), daemon=True,
                        name="chitra-asset-write")
                    self._asset_write_thread.start()
        if code:
            self._emit({**reply, "ok": False, "code": code, "done": [], "failed": []})

    def _write_assets(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Favorite, unfavorite or delete photos, a batch of one library at a time.

        Every photo ends in ``done`` (iCloud confirmed it, and the catalog has it) or in
        ``failed``. As with an album add, the first request that fails as a whole, or whose
        answer leaves a photo out, ends the run: nothing iCloud may have taken is sent again.
        """
        deletion = reply["event"] == "delete_result"
        field, value = ("isDeleted", 1) if deletion else ("isFavorite", int(reply["favorite"]))
        capability = "canDelete" if deletion else "canFavorite"
        what = "Delete" if deletion else "Favorite"
        done: list[str] = []
        failed: dict[str, str] = {}
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()

        def record(zone_name: str, confirmed: list[str]) -> None:
            with self._favorite_lock:
                if self._stop_event.is_set():  # shutting down, or this catalog is someone else's now
                    return
                if deletion:
                    self.db.mark_assets_deleted(confirmed)
                else:
                    self.db.set_assets_favorite(confirmed, bool(value))
                if self._favorite_sync_active:
                    keys = [(zone_name, i) for i in confirmed]
                    if deletion:
                        self._deleted_overrides.update(keys)
                    else:
                        self._favorite_overrides.update(dict.fromkeys(keys, bool(value)))
            done.extend(confirmed)

        try:
            zones: dict[str, list[str]] = {}
            for asset_id in ids:
                if info := self.db.lookup_asset_zone(asset_id, "icloud"):
                    zones.setdefault(info["zone_name"], []).append(asset_id)
                else:
                    failed[asset_id] = "unavailable"
            libraries = {lib.zone_id.get("zoneName"): lib for lib in self._ensure_libraries().values()} if zones else {}
            for zone_name in [z for z in zones if z not in libraries]:
                self._log(f"{what} write: iCloud library unavailable")
                failed.update(dict.fromkeys(zones.pop(zone_name), "unavailable"))
            for zone_name, batch in [(z, wanted[at:at + ASSET_WRITE_BATCH]) for z, wanted in zones.items()
                                     for at in range(0, len(wanted), ASSET_WRITE_BATCH)]:
                refused = update_assets(
                    libraries[zone_name], batch, field, value, on_done=lambda got, z=zone_name: record(z, got),
                    authorize=lambda: self._api is api and self.capabilities()[capability]
                    and not self._stop_event.is_set())
                if refused:
                    self._log(f"{what} write: iCloud didn't take {len(refused)} photos: "
                              f"{', '.join(sorted(set(refused.values())))}")
                codes = {NOT_ACKNOWLEDGED: "not_confirmed", UNAVAILABLE: "unavailable"}
                failed.update({i: codes.get(code, "refused") for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            refusal = exc
            self._log(f"{what} write failed: {exc}")
        finally:
            confirmed = set(done)
            for asset_id in ids:
                if asset_id not in confirmed:
                    failed.setdefault(asset_id, "not_confirmed")
            try:
                if done and not self._stop_event.is_set():
                    self._note_catalog_change(0, 0 if deletion else len(done), len(done) if deletion else 0)
                    self._flush_catalog_batch()
                    if deletion and self.db.held_deletions() != self._held_announced:  # some were among them
                        self._announce_held_deletions(notify=False)
            except Exception as exc:  # iCloud and the catalog have them either way: still answer
                self._log(f"{what} write: could not announce the change: {exc}")
            with self._favorite_lock:
                self._asset_write_busy = False
            recording.timed("icloud_write", began, kind="delete" if deletion else "favorite", n=len(ids),
                            done=len(done), failed=len(failed), error=type(refusal).__name__ if refusal else None)
            self._emit({**reply, "ok": not failed,
                        **({"code": "delete_failed" if deletion else "favorite_failed"} if failed else {}),
                        "done": done, "failed": [{"asset_id": i, "code": c} for i, c in failed.items()]})
            if refusal:
                # After the answer: the UI gives a write up when the session ends, and would
                # call photos failed that iCloud took. A replaced session's: the write just failed.
                self._report_refused(session, refusal)

    def _start_album_create(self, msg: dict[str, Any]) -> None:
        reply = {"event": "album_created", "id": msg.get("id"), "title": msg.get("title")}
        if not album_title_ok(msg.get("title")):
            self._emit({**reply, "ok": False, "code": "invalid_request"})
            return
        if not self.capabilities()["canAlbums"]:
            self._emit({**reply, "ok": False, "code": "writes_unavailable"})
            return
        with self._favorite_lock:
            if self._album_create_busy or self._stop_event.is_set():
                self._emit({**reply, "ok": False, "code": "write_busy"})
                return
            self._album_create_busy = True
        try:
            threading.Thread(target=self._write_album_create, args=(reply,), daemon=True,
                             name="chitra-album-create").start()
        except BaseException:
            with self._favorite_lock:
                self._album_create_busy = False  # nothing was sent; the error goes back as command_failed
            raise

    def _write_album_create(self, reply: dict[str, Any]) -> None:
        result = {**reply, "ok": False, "code": "album_create_failed"}
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            album_id = create_album(
                lib, reply["title"],
                authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                and not self._stop_event.is_set(),
                recovered=lambda gaps: self._log("Album create: iCloud's reply lacked or differed in "
                                                 f"{', '.join(gaps)}; found the album stored as sent"))
            if self._retired:  # signed out meanwhile: this catalog is someone else's now
                return
            self.db.add_created_album(album_id, reply["title"])
            self._emit({"event": "albums_updated"})
            result = {**reply, "ok": True, "album_id": album_id}
        except Exception as exc:
            self._report_refused(session, exc)  # never retried: iCloud may have made the album
            self._log(f"Album create failed: {exc}")
        finally:
            with self._favorite_lock:
                self._album_create_busy = False
            recording.timed("icloud_write", began, kind="album_create", n=1, done=int(result["ok"]),
                            failed=int(not result["ok"]))
            self._emit(result)

    def _start_album_add(self, msg: dict[str, Any]) -> None:
        reply = {"event": "album_added", "id": msg.get("id"), "album_id": msg.get("album_id")}
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        code = ""
        if (not isinstance(album_id, str) or not album_id or not isinstance(ids, list)
                or not 0 < len(ids) <= ALBUM_ADD_MAX or not all(isinstance(i, str) and i for i in ids)):
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._album_add_busy or self._album_delete_busy or self._stop_event.is_set():
                    code = "write_busy"
                elif not self.db.upload_album(album_id):  # asked here: a delete may have just ended
                    code = "album_unavailable"
                else:
                    self._album_add_busy = True
        if code:
            self._emit({**reply, "ok": False, "code": code, "added": [], "failed": []})
            return
        try:
            with self._waiting_lock:  # as the add is accepted: a Cancel Adding from now on covers it
                cancels = self._waiting_cancels
            threading.Thread(target=self._write_album_add, args=(reply, list(dict.fromkeys(ids)), cancels), daemon=True,
                             name="chitra-album-add").start()
        except BaseException:
            with self._favorite_lock:
                self._album_add_busy = False  # nothing was sent; the error goes back as command_failed
            raise

    def _write_album_add(self, reply: dict[str, Any], ids: list[str], cancels: int) -> None:
        """Put photos of the Personal or the Shared Library in an album of the Personal library, a
        batch at a time. The relation goes to the Personal zone for both, and only for photos that
        have a record there: a Shared Library photo may have none yet (#684). Such a photo waits,
        and a later sync adds it (#686, ``_add_waiting``).

        Every photo ends in ``added`` (iCloud confirmed it, and it is in the catalog), ``waiting``
        or ``failed``. The first request that fails as a whole, or whose answer leaves a photo out,
        ends the run: nothing that iCloud may have taken is sent again, and the rest is left out.
        """
        album_id = reply["album_id"]
        added: list[str] = []
        waiting: list[str] = []
        failed: dict[str, str] = {}
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()

        def record(confirmed: list[str]) -> None:
            added.extend(confirmed)
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.add_album_members(album_id, confirmed)

        def leave_out(unavailable: list[str]) -> None:
            if not unavailable:
                return
            later = self.db.in_shared_library(unavailable)  # else it was deleted
            with self._waiting_lock:
                if self._waiting_cancels != cancels:  # Cancel Adding came since: nothing waits again
                    later = set()
                elif later and not self._retired:
                    self.db.wait_to_add(album_id, [i for i in unavailable if i in later])
            waiting.extend(i for i in unavailable if i in later)
            failed.update({i: "not_addable" for i in unavailable if i not in later})
            self._log(f"Album add: {len(unavailable)} photos have no live record in the Personal zone; not sent,"
                      f" {len(later)} of them wait for one")

        try:
            mine = self.db.album_candidates(ids)
            failed = {i: "not_addable" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            lib = self._uploader._personal_library() if wanted else None
            if wanted and lib is None:
                raise ValueError("iCloud library unavailable")
            for start in range(0, len(wanted), ALBUM_ADD_BATCH):
                refused = add_batch_to_album(
                    lib, wanted[start:start + ALBUM_ADD_BATCH], album_id, on_added=record,
                    on_unavailable=leave_out,
                    authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                    and not self._stop_event.is_set(),
                    on_busy=lambda code: self._log(f"Album add: iCloud was busy ({code}); sending again shortly"))
                if refused:
                    self._log(f"Album add: iCloud didn't take {len(refused)} photos: {', '.join(sorted(set(refused.values())))}")
                failed.update({i: "not_confirmed" if code == NOT_ACKNOWLEDGED else "refused"
                               for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Album add stopped: {exc}")
        finally:
            for asset_id in ids:
                if asset_id not in failed and asset_id not in added and asset_id not in waiting:
                    failed[asset_id] = "not_confirmed"
            recording.timed("icloud_write", began, kind="album_add", n=len(ids), done=len(added), failed=len(failed))
            try:
                if not self._retired:
                    # This add decides for a photo that waited already: one sent now is never sent again.
                    # Before the slot is free, or a pass of _add_waiting could send it once more.
                    self.db.stop_waiting(album_id, [i for i in ids if i not in waiting])
            except Exception as exc:
                self._log(f"Album add: could not settle the photos that waited: {exc}")
            with self._favorite_lock:
                self._album_add_busy = False
            try:
                if added and not self._retired:
                    self.db.refresh_album_summaries("icloud", [album_id])
                    self._emit({"event": "albums_updated"})
            except Exception as exc:  # the photos are in the album either way: still answer
                self._log(f"Album add: could not refresh the album: {exc}")
            self._announce_waiting()
            self._emit({**reply, "ok": not failed, **({"code": "album_add_failed"} if failed else {}),
                        "added": added, "waiting": waiting,
                        "failed": [{"asset_id": i, "code": c} for i, c in failed.items()]})

    def _add_waiting(self) -> None:
        """Once a sync has read every photo and album: add the photos that wait for a record in the
        Personal zone (#686), through the same requests as ``album_add``. Those still without one go
        on waiting for the next sync, as do those the pass never sent: it stops at Cancel Adding, a
        pause, a session's end, or the app's leaving unless its work goes on (`work_after_close`).
        Those iCloud still turned down as busy after the last try wait too, and the pass ends there.
        Those that can't be added any more (deleted, hidden, the album gone), and those iCloud
        refused or may have taken without saying so, wait no more: nothing is ever sent twice.
        Takes turns with ``album_add``, ``album_remove`` and ``album_delete``; if one runs, the next
        sync tries again. Nothing else starts this: a photo may wait for hours, and that keeps no
        process running."""
        try:
            waiting = self.db.waiting_adds()
        except sqlite3.Error as exc:  # the next sync tries again
            self._log(f"Could not read the photos waiting to be added: {exc}")
            return
        if not waiting or not self.capabilities()["canAlbums"] or not self._may_write_waiting():
            return
        with self._favorite_lock:
            if self._album_add_busy or self._album_delete_busy or self._stop_event.is_set():
                return
            self._album_add_busy = True
        with self._state_lock:
            if self._sync_running:  # work after the photos are read, as the backfills: a sync asked for now runs next
                self._sync_backfilling = True
        session = self._current_session()  # before any request
        api = session[0]
        with self._waiting_lock:
            cancels = self._waiting_cancels

        def authorize() -> bool:
            return (self._api is api and self.capabilities()["canAlbums"] and not self._stop_event.is_set()
                    and not self._sync_stopping() and self._waiting_cancels == cancels and self._may_write_waiting())

        changed: set[str] = set()
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                return
            for album_id, ids in waiting.items():
                for start in range(0, len(ids), ALBUM_ADD_BATCH):
                    if not authorize():
                        return
                    # Asked again before each request: what changed meanwhile counts.
                    chunk = self.db.still_waiting(album_id, ids[start:start + ALBUM_ADD_BATCH])
                    if not chunk:
                        continue
                    if not self.db.upload_album(album_id):
                        self.db.stop_waiting(album_id, ids[start:])
                        self._log("Album add: waiting photos dropped, their album takes none any more")
                        break
                    mine = self.db.album_candidates(chunk)
                    if gone := [i for i in chunk if i not in mine]:
                        self.db.stop_waiting(album_id, gone)
                        self._log(f"Album add: {len(gone)} waiting photos dropped, they can't be added any more")
                    batch = [i for i in chunk if i in mine]
                    if batch and not self._add_waiting_batch(lib, album_id, batch, authorize, changed):
                        return
        except Exception as exc:
            if not hasattr(exc, "chitra_session"):  # else a discovery's own
                exc.chitra_session = session  # type: ignore[attr-defined]  # a refusal ends the session that was asked
            if not self._sync_lost_session(exc):  # a refusal ends the sync: nothing after asks a refused session
                self._log(f"Adding the waiting photos stopped: {exc}")
        finally:
            with self._favorite_lock:
                self._album_add_busy = False
            try:
                if changed and not self._retired:
                    self.db.refresh_album_summaries("icloud", sorted(changed))
                    self._emit({"event": "albums_updated"})
            except Exception as exc:  # the photos are in the albums either way
                self._log(f"Album add: could not refresh the albums: {exc}")
            self._announce_waiting()

    def _may_write_waiting(self) -> bool:
        """Whether the pass may write now: while the app is here, or once it has left only if its work
        is to go on, as the uploads (`work_after_close`), or a guest's sync hands its passes on."""
        return self._app_here or self._app_work_goes_on or self._guest_passes_go_on

    def _add_waiting_batch(self, lib: Any, album_id: str, batch: list[str], authorize: Callable[[], bool],
                           changed: set[str]) -> bool:
        """One request of ``_add_waiting``; False when the pass ends: iCloud may have taken photos
        that its answer left out."""
        settled: set[str] = set()  # added, or still without a record
        looked_up = False

        def record(confirmed: list[str]) -> None:
            settled.update(confirmed)
            changed.add(album_id)
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.add_album_members(album_id, confirmed)
                self.db.stop_waiting(album_id, confirmed)

        def found(unavailable: list[str]) -> None:
            nonlocal looked_up
            looked_up = True  # the others are sent next
            settled.update(unavailable)  # they go on waiting

        try:
            refused = add_batch_to_album(
                lib, batch, album_id, on_added=record, on_unavailable=found, authorize=authorize,
                on_busy=lambda code: self._log(f"Album add: iCloud was busy ({code}); sending again shortly"))
        except WritesUnavailable as exc:  # those never sent wait on; one iCloud refused before doesn't
            if not self._retired:
                self.db.stop_waiting(album_id, [i for i in batch if i not in settled and i not in exc.unsent])
            raise
        except Exception as exc:
            if busy_code(exc) is not None:  # turned down as busy on the last try: nothing was written
                self._log("Album add: iCloud was still busy; the waiting photos wait for the next sync")
                return False
            if looked_up and not self._retired:  # iCloud may have taken them
                self.db.stop_waiting(album_id, [i for i in batch if i not in settled])
            raise
        busy = [i for i, code in refused.items() if code in RETRYABLE_RECORD_ERRORS or code == ATOMIC_ERROR]
        if refused and not self._retired:
            self.db.stop_waiting(album_id, [i for i in refused if i not in busy])  # the busy ones weren't written
            self._log(f"Album add: iCloud didn't take {len(refused)} waiting photos:"
                      f" {', '.join(sorted(set(refused.values())))}")
        return NOT_ACKNOWLEDGED not in refused.values() and not busy  # busy: the next sync tries again

    def _announce_waiting(self, *, again: bool = False) -> None:
        """Tell the UI which photos wait to be added (#686) when that changed, or ``again``."""
        if self._retired:
            return
        with self._waiting_lock:
            try:
                albums = [{"album_id": album_id, "count": len(ids)} for album_id, ids in self.db.waiting_adds().items()]
            except sqlite3.Error as exc:
                self._log(f"Could not read the photos waiting to be added: {exc}")
                return
            if albums == self._waiting_announced and not again:
                return
            self._waiting_announced = albums
            self._emit({"event": "album_waiting", "count": sum(a["count"] for a in albums), "albums": albums})

    def _start_album_delete(self, msg: dict[str, Any]) -> None:
        album_id = msg.get("album_id")
        reply = {"event": "album_deleted", "id": msg.get("id"), "album_id": album_id}
        code = ""
        if not isinstance(album_id, str) or not album_id:
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                # Adds, removals and deletes take turns: photos may be on their way into this very album.
                if self._album_delete_busy or self._album_add_busy or self._stop_event.is_set():
                    code = "write_busy"
                elif not self.db.upload_album(album_id):  # nor a folder or a Shared Album: only what takes photos
                    code = "album_unavailable"
                else:
                    self._album_delete_busy = True
                    worker = threading.Thread(
                        target=self._write_album_delete, args=(reply,), daemon=True, name="chitra-album-delete")
                    try:
                        worker.start()
                        self._album_delete_thread = worker  # shutdown() waits for it
                    except BaseException:
                        self._album_delete_busy = False  # nothing was sent; the error goes back as command_failed
                        raise
        if code:
            self._emit({**reply, "ok": False, "code": code})

    def _write_album_delete(self, reply: dict[str, Any]) -> None:
        """Delete a user album in iCloud, then in the catalog. No photo changes."""
        result = {**reply, "ok": False, "code": "album_delete_failed"}
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()
        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            delete_album(lib, reply["album_id"],
                         authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                         and not self._stop_event.is_set())
            result["code"] = "not_confirmed"  # gone in iCloud, whatever comes of the catalog
            if self._retired:  # signed out meanwhile: this catalog is someone else's now
                return
            self.db.delete_album(reply["album_id"])  # and the photos that waited for it
            self._emit({"event": "albums_updated"})
            self._announce_waiting()
            result = {**reply, "ok": True}
        except NotConfirmed as exc:
            result["code"] = "not_confirmed"
            if isinstance(exc.__cause__, Exception):
                self._report_refused(session, exc.__cause__)
            self._log(f"Album delete not confirmed: {exc}")
        except Exception as exc:
            self._report_refused(session, exc)
            self._log(f"Album delete failed: {exc}")
        finally:
            with self._favorite_lock:
                self._album_delete_busy = False
            recording.timed("icloud_write", began, kind="album_delete", n=1, done=int(result["ok"]),
                            failed=int(not result["ok"]), error=result.get("code"))
            self._emit(result)

    def _start_album_remove(self, msg: dict[str, Any]) -> None:
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        reply = {"event": "album_removed", "id": msg.get("id"), "album_id": album_id}
        code = ""
        if not self._removal_ok(album_id, ids):
            code = "invalid_request"
        elif not self.capabilities()["canAlbums"]:
            code = "writes_unavailable"
        else:
            with self._favorite_lock:
                if self._album_add_busy or self._album_delete_busy or self._stop_event.is_set():
                    code = "write_busy"
                elif not self.db.upload_album(album_id):  # asked here: a delete may have just ended
                    code = "album_unavailable"
                else:
                    self._album_add_busy = True
                    worker = threading.Thread(target=self._write_album_remove, args=(reply, list(dict.fromkeys(ids))),
                                              daemon=True, name="chitra-album-remove")
                    try:
                        worker.start()
                        self._album_remove_thread = worker  # shutdown() waits for it
                    except BaseException:
                        self._album_add_busy = False  # nothing was sent; the error goes back as command_failed
                        raise
        if code:
            self._emit({**reply, "ok": False, "code": code, "removed": [], "failed": []})

    @staticmethod
    def _removal_ok(album_id: Any, ids: Any) -> bool:
        """Whether an album_remove or shared_album_remove is well formed."""
        return (isinstance(album_id, str) and bool(album_id) and isinstance(ids, list)
                and 0 < len(ids) <= ALBUM_REMOVE_MAX and all(isinstance(i, str) and i for i in ids))

    def _write_album_remove(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Take photos out of a user album in iCloud, then in the catalog, a batch at a time. The
        photos stay in the library.

        Every photo ends in ``removed`` (iCloud confirmed it, and the catalog has it) or ``failed``.
        As with an album add, the first request that fails as a whole, or whose answer leaves a photo
        out, ends the run.
        """
        album_id = reply["album_id"]
        removed: list[str] = []
        failed: dict[str, str] = {}
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]
        began = recording.clock()

        def record(confirmed: list[str]) -> None:
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                self.db.remove_album_members("icloud", album_id, confirmed)
            removed.extend(confirmed)

        try:
            lib = self._uploader._personal_library()
            if lib is None:
                raise ValueError("iCloud library unavailable")
            for start in range(0, len(ids), ALBUM_REMOVE_BATCH):
                refused = remove_batch_from_album(
                    lib, ids[start:start + ALBUM_REMOVE_BATCH], album_id, on_removed=record,
                    authorize=lambda: self._api is api and self.capabilities()["canAlbums"]
                    and not self._stop_event.is_set(),
                    on_busy=lambda code: self._log(f"Album remove: iCloud was busy ({code}); sending again shortly"))
                if refused:
                    self._log(f"Album remove: iCloud didn't take {len(refused)} photos:"
                              f" {', '.join(sorted(set(refused.values())))}")
                failed.update({i: "not_confirmed" if code == NOT_ACKNOWLEDGED else "refused"
                               for i, code in refused.items()})
                if NOT_ACKNOWLEDGED in refused.values():
                    break
        except Exception as exc:
            refusal = exc
            self._log(f"Album remove stopped: {exc}")
        finally:
            with self._favorite_lock:
                self._album_add_busy = False
            self._announce_waiting()  # one that waited to be added no longer does
            self._answer_removal(reply, ids, removed, failed, began, session, refusal)

    def _answer_removal(self, reply: dict[str, Any], ids: list[str], removed: list[str], failed: dict[str, str],
                        began: int, session: Session, refusal: Exception | None) -> None:
        """The end of an album_remove or shared_album_remove: every photo that isn't in ``removed`` has
        failed, as ``not_confirmed`` if ``failed`` doesn't say otherwise."""
        done = set(removed)
        failed = {i: failed.get(i, "not_confirmed") for i in ids if i not in done}
        kind = "album_remove" if reply["event"] == "album_removed" else "shared_album_remove"
        recording.timed("icloud_write", began, kind=kind, n=len(ids), done=len(removed), failed=len(failed),
                        error=type(refusal).__name__ if refusal else None)
        if removed:
            self._emit({"event": "albums_updated"})
        self._emit({**reply, "ok": not failed, **({"code": f"{kind}_failed"} if failed else {}), "removed": removed,
                    "failed": [{"asset_id": i, "code": code} for i, code in failed.items()]})
        if refusal:
            # After the answer, as in _write_assets: the UI gives a write up when the session ends.
            self._report_refused(session, refusal)

    def _start_shared_album_add(self, msg: dict[str, Any]) -> None:
        reply = {"event": "shared_album_added", "id": msg.get("id"), "album_id": msg.get("album_id")}
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        cancelled = threading.Event()
        code = ""
        if (not isinstance(album_id, str) or not album_id or not isinstance(ids, list)
                or not 0 < len(ids) <= SHARED_ALBUM_ADD_MAX or not all(isinstance(i, str) and i for i in ids)):
            code = "invalid_request"
        elif not self.capabilities()["canSharedAlbums"]:
            code = "writes_unavailable"
        elif not self.db.takes_posts(album_id):
            code = "album_unavailable"
        else:
            with self._favorite_lock:
                if self._shared_album_add is not None or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._shared_album_add = (msg.get("id"), cancelled)
        if code:
            self._emit({**reply, "ok": False, "code": code, "added": [], "failed": []})
            return
        try:
            threading.Thread(target=self._write_shared_album_add, args=(reply, list(dict.fromkeys(ids)), cancelled),
                             daemon=True, name="chitra-shared-album-add").start()
        except BaseException:
            with self._favorite_lock:
                self._shared_album_add = None  # nothing was sent; the error goes back as command_failed
            raise

    def _write_shared_album_add(self, reply: dict[str, Any], ids: list[str], cancelled: threading.Event) -> None:
        """Post photos and videos of the library to a Shared Album, one at a time (``_post_run``), and
        answer the app's command."""
        session = self._current_session()  # before any request
        added: list[str] = []
        failed: dict[str, str] = {}
        closed = False
        refusal: Exception | None = None
        owed = None
        try:
            added, failed, closed, refusal = self._post_run(reply["album_id"], ids, request_id=reply["id"],
                                                            cancelled=cancelled, session=session)
        finally:
            for asset_id in ids:
                if asset_id not in added:
                    failed.setdefault(asset_id, "not_sent")
            with self._favorite_lock:
                self._shared_album_add = None
                owed, self._posts_owed = self._posts_owed, None
            code = "album_unavailable" if closed else "shared_album_add_failed"
            self._emit({**reply, "ok": not failed, **({"code": code} if failed else {}),
                        "added": added, "failed": [{"asset_id": i, "code": failed[i]} for i in ids if i in failed]})
            try:
                if refusal:
                    # After the answer, as in _write_assets: the UI gives a write up when the session ends.
                    self._report_refused(session, refusal)
            finally:
                if owed is not None:  # the posts that waited for this run
                    self._start_post_waiting(read_since_ms=owed)
                self._work_ended()  # last: with the app gone the server may end now

    def _post_run(self, album_id: str, ids: list[str], *, request_id: Any, cancelled: threading.Event,
                  session: Session, from_upload: bool = False,
                  may_write: Callable[[], bool] | None = None,
                  before_commit: Callable[[str], bool] | None = None) -> tuple[list[str], dict[str, str], bool, Exception | None]:
        """Post photos and videos of the library to a Shared Album, one at a time: of a
        ``shared_album_add``, or of the posts that waited for their uploads (``from_upload``, #670).

        Returns the photos added (iCloud took the post and processed it), the others with their codes,
        whether the album is gone or takes no posts any more, and what ended the run if it failed.
        Other people see a post, so none is ever sent again: after a failure that leaves open whether
        one was taken, the run ends. ``may_write``: whether posts may go out once the app has left.
        ``before_commit(asset_id)`` is asked right before the request that makes a photo's post
        (``post_file``); with False it isn't sent, and the photo fails as ``not_sent``. With it, a
        photo that fails before it is asked is ``not_sent`` too: asking for the upload URL or sending
        the bytes makes no post, so it neither reads the album again nor starts a sync.
        """
        added: list[str] = []
        failed: dict[str, str] = {}
        rest = "not_sent"  # the code of the photos that the run doesn't get to
        closed = False  # the album is gone, or takes no posts any more
        refusal: Exception | None = None
        api = session[0]
        with self._state_lock:
            shared_lib = self._shared_stream_lib if self._api is api else None

        def usable() -> bool:
            return (self._api is api and self.capabilities()["canSharedAlbums"]
                    and not self._stop_event.is_set())

        try:
            mine = self.db.album_candidates(ids)
            failed = {i: "not_addable" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            album = None
            if wanted and usable():
                album = self._album_to_post_to(shared_lib, album_id)
                closed = album is None
            if album is not None:
                progress = {"event": "shared_album_progress", "id": request_id, "album_id": album_id,
                            "total": len(wanted), **({"from_upload": True} if from_upload else {})}
                self._emit({**progress, "done": 0})

                def settle(asset_id: str, code: str) -> None:
                    if code:
                        failed[asset_id] = code
                    else:
                        added.append(asset_id)
                    self._emit({**progress, "done": len(added) + len(failed) - (len(ids) - len(wanted))})

                with self._posting_folder() as folder:
                    rest = self._post_each(album, wanted, folder, settle, usable, cancelled, may_write, before_commit)
                if rest == "album_unavailable":
                    rest, closed = "not_sent", True
        except Exception as exc:
            refusal = exc
            # Not its text, which can quote what iCloud answered.
            status = getattr(exc, "code", None)
            self._log(f"Shared Album post: stopped by {type(exc).__name__}{f' (HTTP {status})' if status else ''}")
        finally:
            taken = set(added)
            for asset_id in ids:
                if asset_id not in taken:
                    failed.setdefault(asset_id, rest)
            if failed:
                counts = collections.Counter(failed.values())
                self._log("Shared Album post: not added: " + ", ".join(f"{n} {code}" for code, n in counts.items()))
            posted = bool(added) or "not_confirmed" in failed.values()  # something is there, or may be
            if closed:
                self._log("Shared Album post: the album is gone or takes no posts any more")
            if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                if closed or posted or refusal is not None:
                    self._invalidate_shared_albums_freshness()
                try:
                    if closed:
                        self.db.stop_posts(album_id)
                        self._emit({"event": "albums_updated"})
                    if posted:
                        self.db.read_shared_album_again(album_id)
                except Exception as exc:  # the next listing says it again: still answer
                    self._log(f"Shared Album post: could not update the catalog: {type(exc).__name__}")
            if posted and refusal is None and usable():
                try:
                    self._show_posts(shared_lib, album_id, lambda: not usable())
                except Exception as exc:  # the posts are there either way: still answer
                    refusal = exc
                    self._log(f"Shared Album post: could not read the album again: {type(exc).__name__}")
            if posted and refusal and not _is_refusal(refusal) and usable():
                try:
                    # Not asked for here, where a dead connection would hold up the answer.
                    self._sync_after_upload()
                except Exception as exc:  # the next sync reads the album anyway: still answer
                    self._log(f"Shared Album post: could not start a sync: {type(exc).__name__}")
        return added, failed, closed, refusal

    def _start_post_waiting(self, *, read_since_ms: int = 0) -> None:
        """Post the photos that were uploaded to be posted to a Shared Album (#670), on a thread of its
        own: when the upload queue has nothing left to send now, and after each sync. ``read_since_ms``:
        when the sync that read every library began, so that a photo queued before it that the catalog
        still lacks won't come. Takes turns with ``shared_album_add``: if one runs, this pass runs once
        it has ended. Nothing else starts it, and waiting posts keep no server running."""
        try:
            if not self.db.waiting_posts():
                return
        except sqlite3.Error as exc:  # the next sync tries again
            self._log(f"Could not read the photos waiting to be posted: {type(exc).__name__}")
            return
        if not self.capabilities()["canSharedAlbums"] or not self._may_write_waiting():
            return
        cancelled = threading.Event()  # nobody stops it but the end of the session or the sidecar
        with self._favorite_lock:
            if self._stop_event.is_set():
                return
            if self._shared_album_add is not None:
                self._posts_owed = max(self._posts_owed or 0, read_since_ms)
                return
            self._shared_album_add = (_UPLOAD_POSTS, cancelled)
        try:
            threading.Thread(target=self._post_waiting, args=(read_since_ms, cancelled), daemon=True,
                             name="chitra-post-waiting").start()
        except Exception as exc:  # nothing was sent: the next sync tries again
            with self._favorite_lock:
                self._shared_album_add = None
            self._log(f"Could not start posting the waiting photos: {type(exc).__name__}")

    def _post_waiting(self, read_since_ms: int, cancelled: threading.Event) -> None:
        """One pass of the posts that wait for their uploads (#670), a Shared Album at a time, in
        batches as ``shared_album_add`` takes them. Each photo leaves the list right before the request
        that makes its post, so none is posted twice, even after a crash. One the run didn't get to
        waits on, and so does one whose post failed before that request, and one the catalog doesn't
        have yet, unless a sync that read every library since its upload didn't bring it. An album
        waits while files dropped on it are still to be uploaded: two copies of one photo, say, are
        then one post. Its answers go to the app as ``from_upload``; an album's last in the pass is
        ``last``, whatever ends its part, so the app knows where its account of the pass ends."""
        session = self._current_session()  # before any request
        api = session[0]
        refusal: Exception | None = None
        owed = None
        # The batch under way, until it is answered: its album, photos, those taken off the list, those
        # added, and the album's photos after it.
        open_batch: tuple[str, list[str], set[str], list[str], list[str]] | None = None
        # An album whose answers so far weren't its last: its id, and the photos it didn't get to, which wait.
        unended: tuple[str, list[str]] | None = None

        def may_go_on() -> bool:
            return (self._api is api and self.capabilities()["canSharedAlbums"] and not self._stop_event.is_set()
                    and self._may_write_waiting())

        def entries(failed: dict[str, str]) -> list[dict[str, str]]:
            # Each with its file's name, which the app says: the user dropped files, not photos.
            try:
                names = self.db.file_names(failed) if failed else {}
            except sqlite3.Error:  # still answer: the app counts them instead
                names = {}
            return [{"asset_id": i, "code": c, **({"filename": names[i]} if i in names else {})}
                    for i, c in failed.items()]

        def answer(album_id: str, added: list[str], failed: dict[str, str], code: str, *,
                   waiting: list[str] | None = None, last: bool = True) -> None:
            self._emit({"event": "shared_album_added", "id": None, "album_id": album_id, "from_upload": True,
                        "ok": not failed, **({"code": code} if failed else {}), "added": added,
                        "failed": entries(failed), "waiting": waiting or [], "last": last})

        def end_album() -> None:  # its answers so far weren't its last: one more says so
            nonlocal unended
            if unended is not None:
                album_id, rest = unended
                unended = None
                answer(album_id, [], {}, "", waiting=rest)

        try:
            for album_id, queued in self.db.waiting_posts().items():
                ids = list(queued)
                for start in range(0, len(ids), SHARED_ALBUM_ADD_MAX):
                    if not may_go_on():
                        return
                    if self.db.uploads_to_post(album_id):
                        break  # the end of the upload queue starts the next pass
                    if not self.db.takes_posts(album_id):
                        if dropped := self.db.drop_waiting_posts(album_id):
                            answer(album_id, [], dict.fromkeys(dropped, "not_sent"), "album_unavailable")
                            unended = None
                            self._log("Shared Album post: waiting photos dropped, their album takes no posts any more")
                        break
                    batch = ids[start:start + SHARED_ALBUM_ADD_MAX]
                    taken: set[str] = set()

                    def take(asset_id: str, album_id: str = album_id, taken: set[str] = taken,
                             queued: dict[str, int] = queued) -> bool:
                        got = self.db.take_waiting_posts(album_id, [asset_id])
                        if got and not may_go_on():  # the app left or the session ended while it waited
                            self.db.wait_again(album_id, asset_id, queued[asset_id])
                            return False
                        taken.update(got)
                        return bool(got)  # else it waits no more (the library was removed)

                    rest = ids[start + SHARED_ALBUM_ADD_MAX:]
                    open_batch = (album_id, batch, taken, [], rest)
                    added, failed, closed, refusal = self._post_run(
                        album_id, batch, request_id=None, cancelled=cancelled, session=session, from_upload=True,
                        may_write=self._may_write_waiting, before_commit=take)
                    open_batch = (album_id, batch, taken, added, rest)
                    full = "album_full" in failed.values()
                    present = self.db.in_catalog(i for i, code in failed.items() if code == "not_addable")
                    # Taken, a photo waits no more: its post may be out. Else it waits if it surely wasn't.
                    later = set() if closed or full else {
                        i for i, code in failed.items() if i not in taken and (
                            code in ("not_sent", "cancelled")
                            or (code == "not_addable" and i not in present and queued[i] >= read_since_ms))}
                    told = {i: failed[i] for i in batch if i in failed and i not in later}
                    if not self._retired:  # signed out meanwhile: this catalog is someone else's now
                        if closed or full:  # and so is every photo after these
                            told |= {i: "not_sent" if closed else "album_full"
                                     for i in self.db.drop_waiting_posts(album_id) if i not in told}
                        else:  # those dropped before their post; a taken one's row now is a later upload's
                            self.db.take_waiting_posts(album_id, [i for i in batch if i not in taken and i not in later])
                        if later:
                            self._log(f"Shared Album post: {len(later)} photos wait to be posted later")
                    # The run ended early, or iCloud's answer was unclear: the next pass goes on.
                    stop = (refusal is not None or "not_confirmed" in failed.values()
                            or any(failed[i] in ("not_sent", "cancelled") for i in later))
                    last = stop or closed or full or not rest
                    # Those that go on waiting, and after the album's last answer, also those it didn't get to.
                    waiting = [i for i in batch if i in later] + (rest if last and not (closed or full) else [])
                    answer(album_id, added, told, "album_unavailable" if closed else "shared_album_add_failed",
                           waiting=waiting, last=last)
                    open_batch = None
                    unended = None if last else (album_id, rest)
                    if stop:
                        return
                    if closed or full:
                        break
                end_album()  # passed over: files dropped on it are still to be uploaded
        except Exception as exc:  # a photo taken off the list and not settled stays off: its post may be out
            self._log(f"Posting the waiting photos stopped: {type(exc).__name__}")
            if open_batch is not None:  # the app shows it posting until it hears the end
                album_id, batch, taken, added, rest = open_batch
                unended = None
                with contextlib.suppress(Exception):
                    self._emit({"event": "shared_album_added", "id": None, "album_id": album_id, "from_upload": True,
                                "ok": False, "code": "shared_album_add_failed", "added": added,
                                "failed": entries({i: "not_confirmed" for i in batch if i in taken and i not in added}),
                                "waiting": [i for i in batch if i not in taken] + rest, "last": True})
        finally:
            with contextlib.suppress(Exception):  # the pass ended in an album that the app was last told of
                end_album()
            with self._favorite_lock:
                self._shared_album_add = None
                owed, self._posts_owed = self._posts_owed, None
            try:
                if refusal is not None:
                    self._report_refused(session, refusal)
            finally:
                if owed is not None:
                    self._start_post_waiting(read_since_ms=owed)
                self._work_ended()

    def _start_shared_album_remove(self, msg: dict[str, Any]) -> None:
        album_id, ids = msg.get("album_id"), msg.get("asset_ids")
        reply = {"event": "shared_album_removed", "id": msg.get("id"), "album_id": album_id}
        code = ""
        if not self._removal_ok(album_id, ids):
            code = "invalid_request"
        elif not self.capabilities()["canSharedAlbums"]:
            code = "writes_unavailable"
        elif not self.db.has_shared_album(album_id):
            code = "album_unavailable"
        else:
            with self._favorite_lock:
                if self._shared_album_remove_busy or self._stop_event.is_set():
                    code = "write_busy"
                else:
                    self._shared_album_remove_busy = True
                    worker = threading.Thread(
                        target=self._write_shared_album_remove, args=(reply, list(dict.fromkeys(ids))), daemon=True,
                        name="chitra-shared-album-remove")
                    try:
                        worker.start()
                        self._shared_album_remove_thread = worker  # shutdown() waits for it
                    except BaseException:
                        self._shared_album_remove_busy = False  # nothing was sent; goes back as command_failed
                        raise
        if code:
            self._emit({**reply, "ok": False, "code": code, "removed": [], "failed": []})

    def _write_shared_album_remove(self, reply: dict[str, Any], ids: list[str]) -> None:
        """Delete posts of a Shared Album, for everyone in it, then take them out of the catalog.

        Only those that the catalog says the user may delete are sent: iCloud's answer doesn't tell
        (``delete_assets``). Every post ends in ``removed`` or ``failed``. A request that iCloud
        clearly refused deleted nothing, and the next batch is still sent; the first one whose
        outcome is unclear ends the run, and the next sync reads the album to see what became of it.
        """
        album_id = reply["album_id"]
        removed: list[str] = []
        failed: dict[str, str] = {}
        gone = sent = False
        refusal: Exception | None = None
        session = self._current_session()  # before any request
        api = session[0]
        with self._state_lock:
            shared_lib = self._shared_stream_lib if self._api is api else None
        began = recording.clock()
        try:
            mine = self.db.removable_posts(album_id, ids)
            failed = {i: "not_yours" for i in ids if i not in mine}
            wanted = [i for i in ids if i in mine]
            album = None
            if wanted and shared_lib is not None:
                album = next((a for a in self._list_shared_albums(shared_lib) or [] if a.id == album_id), None)
                gone = album is None
            for start in range(0, len(wanted), DELETE_BATCH):
                if (album is None or self._api is not api or not self.capabilities()["canSharedAlbums"]
                        or self._stop_event.is_set()):
                    break
                batch = wanted[start:start + DELETE_BATCH]
                sent = True
                try:
                    answers = delete_assets(album.service, album._album_location, album_id, batch)
                except SharedAlbumRefused as exc:
                    self._log(f"Shared Album remove: {exc}")
                    if exc.code == "busy":  # which doesn't say that nothing was deleted
                        break
                    failed.update(dict.fromkeys(batch, "refused"))
                    continue
                confirmed = [i for i in batch if answers.get(i)]
                if confirmed and not self._retired:  # signed out meanwhile: this catalog is someone else's now
                    with self._favorite_lock:  # see _upsert_rows()
                        self.db.remove_album_members("icloud_shared", album_id, confirmed)
                removed.extend(confirmed)
                failed.update({i: "refused" for i in batch if answers.get(i) is False})
                if len(answers) < len(batch):
                    self._log(f"Shared Album remove: iCloud's answer left {len(batch) - len(answers)} posts out")
                    break
        except Exception as exc:
            refusal = exc
            # Not its text, which can quote what iCloud answered.
            self._log(f"Shared Album remove: stopped by {type(exc).__name__}")
        finally:
            if (sent or gone or refusal is not None) and not self._retired:
                self._invalidate_shared_albums_freshness()
            if sent and len(removed) + sum(code == "not_yours" for code in failed.values()) < len(ids):
                try:
                    if not self._retired:
                        self.db.read_shared_album_again(album_id)
                except Exception as exc:  # still answer
                    self._log(f"Shared Album remove: could not have the album read again: {type(exc).__name__}")
            with self._favorite_lock:
                self._shared_album_remove_busy = False
            if gone:  # the next listing takes it out of the catalog
                self._emit({**reply, "ok": False, "code": "album_unavailable", "removed": [], "failed": []})
            else:
                self._answer_removal(reply, ids, removed, failed, began, session, refusal)

    def _album_to_post_to(self, shared_lib: Any, album_id: str) -> Any | None:
        """The Shared Album as iCloud has it now; None if it is gone or takes no posts any more."""
        return next((a for a in self._list_shared_albums(shared_lib) or [] if a.id == album_id and may_post(a)), None)

    def _post_each(self, album: Any, asset_ids: list[str], folder: Path, settle: Callable[[str, str], None],
                   usable: Callable[[], bool], cancelled: threading.Event,
                   may_write: Callable[[], bool] | None = None,
                   before_commit: Callable[[str], bool] | None = None) -> str:
        """Post each photo and wait until iCloud has processed it. ``settle(asset_id, code)`` hears
        what became of it, with no code once it is in the album. Returns the code of the photos it
        didn't settle, for which nothing was posted, or "album_unavailable" once iCloud says that the
        album is gone or takes none. Raises what ends the run otherwise, after settling the photo:
        as ``not_confirmed`` if its post may be out, or as ``not_sent`` if it failed before
        ``before_commit`` let the post go.
        """
        service, location = album.service, album._album_location
        batch_guid = new_guid()
        denied = False  # the last request asked about never left
        committed = False  # before_commit let the photo's post go out

        def unclear() -> str:
            # Without before_commit, a failure may be of the request that makes the post. With it, one
            # before it ran is of the upload URL or the bytes, which make no post: the photo waits.
            return "not_confirmed" if before_commit is None or committed else "not_sent"

        def commit(asset_id: str) -> bool:
            nonlocal committed
            committed = bool(before_commit(asset_id))  # type: ignore[misc]
            return committed

        def allowed() -> bool:
            nonlocal denied
            # Once the app has left, only if its work is to go on, whoever else keeps the server.
            denied = (cancelled.is_set() or not usable()
                      or not (may_write() if may_write else self._app_here or self._app_work_goes_on))
            return not denied

        for asset_id in asset_ids:
            if not allowed():
                break
            path = None
            committed = False
            try:
                path, filename, wait_s = self._file_to_post(asset_id, folder)
                if path is None:
                    if not allowed():  # which may be why there is none
                        break
                    settle(asset_id, "no_file")
                    continue
                try:
                    posted = post_file(service, location, album.id, path, filename=filename, batch_guid=batch_guid,
                                       asset_guid=new_guid(), authorize=allowed,
                                       before_commit=(lambda a=asset_id: commit(a)) if before_commit else None)
                except PostNotSent:
                    settle(asset_id, "not_sent")  # never sent: off the list for good, or back on it
                    continue
                except FileNotFoundError:  # someone emptied the cache's folder; nothing was posted yet
                    settle(asset_id, "no_file")
                    continue
                except SharedAlbumRefused as exc:
                    self._log(f"Shared Album post: {exc}")
                    if exc.code in ("unsupported", "refused"):
                        settle(asset_id, "refused")
                        continue
                    if exc.code == "album_full":
                        return "album_full"
                    if exc.code in ("not_allowed", "album_gone"):
                        return "album_unavailable"
                    settle(asset_id, unclear())  # busy, which doesn't say that nothing was posted
                    return "not_sent"
                except Exception:
                    if denied:
                        break
                    settle(asset_id, unclear())
                    raise
                try:  # also after a stop: the post is out
                    job = wait_for_jobs(service, location, [posted.job_id], timeout_s=wait_s, interval_s=SHARED_POST_POLL_S,
                                        sleep=self._stop_event.wait, authorize=usable)[posted.job_id]
                except Exception:
                    settle(asset_id, "not_confirmed")
                    raise
                if job.status == "ERROR":
                    self._log("Shared Album post: iCloud took a file but could not process it")
                settle(asset_id, {"COMPLETED": "", "ERROR": "refused"}.get(job.status, "not_confirmed"))
                if job.status not in ("COMPLETED", "ERROR", IN_PROGRESS):  # as unclear as no answer
                    return "not_sent"
            finally:
                if path is not None:
                    with contextlib.suppress(OSError):
                        path.unlink()
        return "cancelled" if cancelled.is_set() else "not_sent"

    def _file_to_post(self, asset_id: str, folder: Path) -> tuple[Path | None, str, float]:
        """Download what may be posted of a photo or video into ``folder``. Returns the file, the
        name to post it under, and how long iCloud may take to process it. No file if there is none
        to be had; a refused session raises, and so does a photo whose every lookup failed (#720): iCloud
        couldn't be asked, which says nothing about the photo, and the next photos would fail alike.

        Never one from the cache: that doesn't say which version of the photo it is.
        """
        info = self.db.lookup_asset_zone(asset_id, "icloud") or {}
        video = _normalize_item_type(info.get("item_type")) == "video"
        stem = Path(str(info.get("filename") or "")).stem or ("video" if video else "photo")
        wait_s = SHARED_POST_VIDEO_WAIT_S if video else SHARED_POST_WAIT_S
        tier = "original" if video else "display"  # which refuses a video, and reports no progress
        failures: list[Exception] = []
        for _ in range(2):
            try:
                # Asked anew: the photo may have been edited since the last lookup.
                found = self._lookup_live_asset(asset_id, force_refresh=True, wait_for_batch=False, tier=tier,
                                                strict=True)
            except Exception as exc:
                if _is_refusal(exc):
                    raise
                self._log(f"Shared Album post: lookup failed: {type(exc).__name__}")
                failures.append(exc)
                continue
            for url, ext in _files_to_post(found[1], video) if found else ():
                # Named as a partial file, which the app's start sweeps away after a crash.
                path = folder / f"{PARTIAL_PREFIX}post{ext}"
                try:
                    response = self._open_url_download(found[1], url)
                    if response is not None and self._downloader.stream_to_file(
                            response, target=path, asset_id=asset_id, tier=tier, gen=0):
                        return path, stem + ext, wait_s
                except Exception as exc:
                    if _is_refusal(exc):
                        raise
                    self._log(f"Shared Album post: download failed: {exc}")
        if len(failures) == 2:  # one that answered says that iCloud is there
            raise failures[-1]
        return None, "", wait_s

    @contextlib.contextmanager
    def _posting_folder(self) -> Iterator[Path]:
        """A folder for the files of one shared_album_add, gone with it. Only its own: after a
        sign-out, the run of the instance it retired may still be on its way out beside the next
        one. What a process that was cut short left, the start's sweep of partial files takes."""
        parent = self.cache_dir / POSTING_DIR
        parent.mkdir(mode=0o700, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=parent, ignore_cleanup_errors=True) as folder:
            yield Path(folder)

    def _show_posts(self, shared_lib: Any, album_id: str, stopping: Callable[[], bool]) -> None:
        """Read the album's members again, so that the catalog has the new posts. Stored without the
        album's ctag, so the next sync reads it once more, should iCloud's listing lag the posts."""
        album = next((a for a in self._list_shared_albums(shared_lib) or [] if a.id == album_id), None)
        if album is not None:
            self._read_shared_album(album, album_id, sync_tag="", stopping=stopping)

    def _run_sync(self, mode: str) -> None:
        """One sync run, with its start and end in the recording."""
        self._run_seen = self._run_changed = self._run_deleted = self._run_pages = 0
        self._run_passes_left = False
        self._run_skips.clear()
        with self._run_lock:
            self._run_mode, self._run_partial = mode, False
            self._run_began = recording.clock()
            self._run_began_ms = int(time.time() * 1000)
            recording.event("run", phase="start", mode=mode, why=self._sync_why, window=self._app_here)
        outcome = "error"
        try:
            self._run_sync_steps(mode)
            outcome = ("failed" if self._sync_failure else ("read_only" if self._run_passes_left else "stopped")
                       if self._sync_stopping() else "yielded" if self._yielded() else "done")
        finally:
            with self._run_lock:
                began, partial = self._run_began, self._run_partial or None
                self._run_mode, self._run_began = None, 0
            if began:
                skipped = recording.end_run(self._run_skips, mode=mode)
                recording.timed("run", began, phase="end", mode=mode, why=self._sync_why, window=self._app_here,
                                outcome=outcome, seen=self._run_seen, changed=self._run_changed,
                                deleted=self._run_deleted, skipped=skipped, partial=partial)
                recording.flush()

    def _settle_deletions(self) -> None:
        """Follow the deletions this sync reported, or hold them and tell the UI (F2.14)."""
        applied, newly_held = self.db.settle_deletions()
        if applied:
            self._note_catalog_change(0, 0, applied)
        self._drop_faces_of_gone_photos()
        if newly_held:
            self._log(f"Mass-delete guard: holding {newly_held} deletions")
        # Photos iCloud reports live again leave the held set on their own.
        if newly_held or self.db.held_deletions() != self._held_announced:
            self._announce_held_deletions(notify=newly_held > 0)

    def _announce_held_deletions(self, *, notify: bool) -> None:
        self._held_announced = count, revision = self.db.held_deletions()
        self._emit({"event": "deletions_held", "count": count, "revision": revision, "notify": notify and count > 0})

    def _apply_deletions(self, revision: Any) -> None:
        """The user chose Apply. Changes only this catalog, so it needs no session."""
        if type(revision) is not int:
            return
        self._applying = True
        self._apply_thread = threading.Thread(target=self._write_apply_deletions, args=(revision,), daemon=True,
                                              name="chitra-apply-deletions")
        self._apply_thread.start()

    def _write_apply_deletions(self, revision: int) -> None:
        try:
            self.db.apply_held_deletions(revision, lambda n: self._note_catalog_change(0, 0, n))
        except Exception as exc:  # the steps before it are committed, the rest stays held
            self._log(f"Could not apply the held deletions: {exc}")
        self._drop_faces_of_gone_photos()  # no sync need follow
        self._flush_catalog_batch()
        self._emit({"event": "albums_updated"})  # their counts
        if self._retired or self._stop_event.is_set():  # the successor announces what is left
            return
        # Something is left if it failed, or if the set changed since the UI showed it: ask again.
        self._announce_held_deletions(notify=True)
        self._applying = False

    # ------------------------------------------------------------------
    # catalog_batch coalescing
    # ------------------------------------------------------------------
    def _drop_faces_of_gone_photos(self) -> None:
        """Drop the faces of photos deleted for good. The photos' deletion is what changed: the
        app hears of the rows, and whoever waits for the sync's answer doesn't count them."""
        try:
            dropped = self.db.drop_faces_of_gone_photos()
        except sqlite3.Error as exc:  # the next settling tries again
            self._log(f"Could not drop the faces of deleted photos: {exc}")
            return
        self._note_catalog_change(0, dropped, counted=False)

    def _note_catalog_change(self, inserted: int, updated: int = 0, deleted: int = 0, *, counted: bool = True) -> None:
        """Record committed catalog changes and emit a coalesced ``catalog_batch``.

        The first change after a quiet period is emitted at once (the UI shows the
        first crawl page immediately); further changes are summed and emitted at most
        every CATALOG_BATCH_MIN_INTERVAL_SEC. Counts in an event are totals since the
        previous event, so consumers that sum them see the same totals as before.
        Called after every crawl page and delta step, with zeros when nothing changed,
        so held-back changes go out within about a second even if no more arrive.
        ``counted``: whether these are photos a sync added, changed or deleted (sync_ended).
        """
        with self._batch_lock:
            if counted:  # as for sync_ended: a face dropped with its photo is no photo changed
                self._run_changed += max(0, inserted) + max(0, updated)
                self._run_deleted += max(0, deleted)
            self._batch_pending[0] += max(0, inserted)
            self._batch_pending[1] += max(0, updated)
            self._batch_pending[2] += max(0, deleted)
            if self._sync_reading and counted:  # for the answer to whoever waits; the albums and passes come after it
                self._sync_changes[0] += max(0, inserted) + max(0, updated)
                self._sync_changes[1] += max(0, deleted)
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

    def _notify_resolver(self) -> None:
        """Have whoever waits on _resolve_cond look again."""
        with self._resolve_cond:
            self._resolve_cond.notify_all()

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
        while True:
            with self._resolve_cond:
                # No timeout: work, sign-in and stop all notify _resolve_cond.
                while not self._stop_event.is_set() and not (
                        self._auth_ready.is_set() and (self._resolve_wakeup or self._awaiting)):
                    self._resolve_cond.wait()
                if self._stop_event.is_set():
                    break
                offline_wait = self._downloader.offline_hold_left()
                if offline_wait is not None:
                    self._resolve_cond.wait(timeout=min(0.5, offline_wait))
                    continue
                self._resolve_wakeup = False
                awaiting = list(self._awaiting)
            head = self._downloader.queue_head_ids(RESOLVE_AHEAD)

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
                    if self._get_cached_live_asset(aid) is not None or self._has_cached_shared_url(aid):
                        continue
                    self._resolving_assets.add(aid)
                    batch_ids.append(aid)
            if not batch_ids:
                continue

            try:
                self._resolve_batch(batch_ids, awaited)
            except Exception:
                if not self._retired:  # signed out: the catalog closed under it
                    raise
            finally:
                with self._resolve_cond:
                    for aid in batch_ids:
                        self._resolving_assets.discard(aid)
                    self._resolve_cond.notify_all()

    def _resolve_batch(self, batch_ids: list[str], awaited: set[str]) -> None:
        session = self._current_session()  # before any request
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
                tiers = self._downloader.queued_tiers(aid)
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
            try:
                libs = self._ensure_libraries()
            except Exception as exc:  # the workers waiting look the assets up themselves
                if _is_refusal(exc):
                    self._report_refused(session, exc)
                elif _is_dns_or_offline_error(exc):
                    self._downloader.hold_offline()
                    self._log(f"Batch resolve deferred while offline: {exc}")
                else:
                    self._log(f"Batch resolve could not open the libraries: {exc}")
                return
            lib_by_zone: dict[str, Any] = {}
            for lib in libs.values():
                zid = getattr(lib, "zone_id", None)
                zname = str(zid["zoneName"]) if isinstance(zid, dict) and "zoneName" in zid else ""
                if zname:
                    lib_by_zone[zname] = lib
            for zone_name, pairs in by_zone.items():
                resolved: dict[str, Any] = {}
                if zone_name.startswith("SharedStream:"):
                    album_id = zone_name[len("SharedStream:") :]
                    resolved = self._lookup_shared_stream_assets(album_id, zone_name, [aid for aid, _ in pairs])
                else:
                    target_lib = lib_by_zone.get(zone_name)
                    if target_lib is not None:
                        try:
                            resolved = self._batch_lookup_assets(target_lib, zone_name, pairs)
                        except Exception as exc:
                            if _is_refusal(exc):  # a replaced session's: the workers look again
                                self._report_refused(session, exc)
                                return
                            if _is_dns_or_offline_error(exc):
                                self._downloader.hold_offline()
                                self._log(f"Batch resolve deferred while offline for {zone_name}: {exc}")
                                return
                            if _is_network_error(exc):
                                # Do not poison _batch_resolved_miss on transient transport errors;
                                # workers either retry or surface the real network error.
                                self._log(f"Batch resolve network error for {zone_name}: {exc}")
                                continue
                            self._log(f"Batch resolve failed for {zone_name}: {exc}")
                with self._state_lock:
                    for aid, _ in pairs:
                        if (
                            aid not in resolved
                            and aid not in self._live_assets
                            and aid not in self._pinned_head_assets
                            and aid not in self._shared_stream_urls
                        ):
                            self._batch_resolved_miss[aid] = now
        if unresolvable:
            with self._state_lock:
                for aid in unresolvable:
                    self._batch_resolved_miss[aid] = now

    def _cache_shared_stream_asset(self, asset_id: str, zone_name: str, asset: Any) -> None:
        """Cache lightweight CDN URLs for a Shared Stream asset (never evicted at 200 items)."""
        urls = _extract_shared_asset_urls(asset)
        service = getattr(asset, "_service", None)
        if urls and service is not None and callable(getattr(getattr(service, "session", None), "get", None)):
            with self._state_lock:
                self._shared_stream_service = service
                self._shared_stream_urls[asset_id] = urls
                self._shared_stream_urls.move_to_end(asset_id)
                while len(self._shared_stream_urls) > MAX_SHARED_STREAM_URL_CACHE:
                    self._shared_stream_urls.popitem(last=False)
                self._batch_resolved_miss.pop(asset_id, None)
        else:
            # Fallback for mocks / assets without direct HTTP download URLs.
            self._cache_live_asset(asset_id, zone_name, asset, pin=False)

    def _has_cached_shared_url(self, asset_id: str) -> bool:
        with self._state_lock:
            return asset_id in self._shared_stream_urls and self._shared_stream_service is not None

    def _get_cached_shared_urls(self, asset_id: str) -> tuple[Any, dict[str, str]] | None:
        with self._state_lock:
            urls = self._shared_stream_urls.get(asset_id)
            service = self._shared_stream_service
            if urls is None or service is None:
                return None
            self._shared_stream_urls.move_to_end(asset_id)
            return service, dict(urls)

    def _evict_shared_url(self, asset_id: str) -> None:
        with self._state_lock:
            self._shared_stream_urls.pop(asset_id, None)

    def _get_shared_album_lock(self, album_id: str) -> threading.Lock:
        with self._state_lock:
            lock = self._shared_album_locks.get(album_id)
            if lock is None:
                lock = threading.Lock()
                self._shared_album_locks[album_id] = lock
            return lock

    def _lookup_shared_stream_assets(
        self,
        album_id: str,
        zone_name: str,
        asset_ids: list[str],
        *,
        force_refresh: bool = False,
        ask: Callable[[Callable[[], Any]], Any] = lambda send: send(),
    ) -> dict[str, Any]:
        """The photos of one Shared Album; a failure is logged. ``ask`` sends each request."""
        wanted = set(asset_ids)
        if not wanted:
            return {}

        # Coalesce concurrent worker resolutions for the same Shared Album so multiple
        # download threads never crawl the same webgetassets stream simultaneously.
        album_lock = self._get_shared_album_lock(album_id)
        with album_lock:
            found: dict[str, Any] = {}
            if not force_refresh:
                for aid in list(wanted):
                    cached = self._get_cached_live_asset(aid)
                    if cached is not None:
                        found[aid] = cached[1]
                        wanted.discard(aid)
                    elif self._has_cached_shared_url(aid):
                        wanted.discard(aid)
                if not wanted:
                    return found

            with self._state_lock:
                alb = self._shared_stream_albums.get(album_id)
            if alb is None:
                shared_lib = ask(self._get_shared_stream_library)
                if shared_lib is not None:
                    try:
                        albums_container = ask(lambda: getattr(shared_lib, "albums", None))
                        if albums_container is not None:
                            items = albums_container.values() if isinstance(albums_container, dict) else albums_container
                            with self._state_lock:
                                for candidate in items:
                                    cid = str(getattr(candidate, "id", "") or "")
                                    if cid:
                                        self._shared_stream_albums[cid] = candidate
                                alb = self._shared_stream_albums.get(album_id)
                    except Exception as exc:
                        self._log(f"Shared album lookup failed for {album_id}: {exc}")
            if alb is None:
                return found

            def _ingest_page(page_items: list[Any]) -> set[str]:
                page_unique: set[str] = set()
                for asset in page_items:
                    aid = str(getattr(asset, "asset_id", None) or getattr(asset, "id", "") or "")
                    if not aid:
                        continue
                    page_unique.add(aid)
                    self._cache_shared_stream_asset(aid, zone_name, asset)
                    if aid in wanted:
                        self._cache_live_asset(aid, zone_name, asset, pin=False)
                        found[aid] = asset
                        wanted.discard(aid)
                return page_unique

            try:
                get_at = getattr(alb, "_get_photos_at", None)
                if not callable(get_at):
                    _ingest_page(ask(lambda: list(alb)))
                    return found

                # Position-targeted windowing: query the tight webgetassets slices around
                # the requested album_assets positions (e.g. newest tail offset ~950..1022)
                # instead of crawling from offset=0 every time.
                positions = self.db.lookup_shared_album_positions(album_id, wanted)
                window_span = SHARED_STREAM_RESOLVE_WINDOW * 2
                if positions:
                    sorted_pos = sorted(set(positions.values()))
                    windows: list[int] = []
                    for pos in sorted_pos:
                        if not windows or pos >= windows[-1] + window_span:
                            windows.append(max(0, pos - 10))
                    for start_offset in windows:
                        if not wanted or self._stop_event.is_set():
                            break
                        page = ask(lambda: list(
                            get_at(start_offset, DirectionEnum.ASCENDING, SHARED_STREAM_RESOLVE_WINDOW)))
                        if page:
                            _ingest_page(page)

                # Fallback scan only if some wanted assets shifted out of their stored positions.
                if wanted and not self._stop_event.is_set():
                    offset = 0
                    seen_scan: set[str] = set()
                    while wanted and not self._stop_event.is_set():
                        page = ask(lambda: list(get_at(offset, DirectionEnum.ASCENDING, SHARED_STREAM_CRAWL_PAGE_SIZE)))
                        if not page:
                            break
                        page_unique = _ingest_page(page)
                        new_in_scan = len(page_unique - seen_scan)
                        seen_scan.update(page_unique)
                        if new_in_scan == 0:
                            break
                        offset += len(page_unique)
            except Exception as exc:
                self._log(f"Shared stream asset resolution failed ({album_id}): {exc}")
            return found

    def _lookup_live_asset(
        self,
        asset_id: str,
        force_refresh: bool = False,
        *,
        wait_for_batch: bool = True,
        tier: str = "thumb",
        gen: int = 0,
        strict: bool = False,
    ) -> tuple[str, Any] | None:
        """The photo's zone and its record as iCloud has it, or None if it has none. With ``strict``
        a lookup that fails raises, as in _batch_lookup_assets, instead of answering None."""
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
                            and not (gen > 0 and self._downloader.is_cancelled(asset_id, tier, gen))
                        ):
                            if self._get_cached_live_asset(asset_id) is not None or self._has_cached_shared_url(asset_id):
                                break
                            with self._state_lock:
                                if self._batch_resolved_miss.get(asset_id, 0.0) >= asked:
                                    return None
                            if self._downloader.offline_hold_left() is not None:
                                raise OfflineDeferredError()
                            self._resolve_cond.wait(timeout=0.2)
                    finally:
                        self._awaiting.discard(asset_id)
                if gen > 0 and self._downloader.is_cancelled(asset_id, tier, gen):
                    return None
                found = self._get_cached_live_asset(asset_id)
                if found is not None:
                    return found
                if self._downloader.offline_hold_left() is not None:
                    raise OfflineDeferredError()

        info = self.db.lookup_asset_zone(asset_id)
        if not info:
            return None
        zone_name = str(info.get("zone_name") or "")
        master_id = str(info.get("master_id") or "") or None
        if not zone_name:
            return None

        if zone_name.startswith("SharedStream:"):
            album_id = zone_name[len("SharedStream:") :]
            resolved = self._lookup_shared_stream_assets(
                album_id, zone_name, [asset_id], force_refresh=force_refresh
            )
            fresh = resolved.get(asset_id)
            if fresh is not None:
                return (zone_name, fresh)
            return None

        target_lib = self._find_library_for_zone(zone_name)
        if target_lib is None:
            return None

        resolved = self._batch_lookup_assets(target_lib, zone_name, [(asset_id, master_id)], strict=strict)
        fresh = resolved.get(asset_id)
        if fresh is not None:
            return (zone_name, fresh)
        return None

    def _ask_for_download(
        self, asset_id: str, tier: str, send: Callable[[], Any], busy: list[Any] | None = None) -> Any:
        """Send one request to iCloud for a running download: the only way out for a command's.

        Raises ExportsHeldError without sending while exports wait, and when iCloud throttles this
        very request, which makes them wait. The window's requests just go out. ``busy`` gets the
        records that iCloud throttled inside an export's answer: they make exports wait too, from
        then on, so not even the lookup that asks for what that answer left out goes out.
        """
        export = self._downloader.admit_request(asset_id, tier)
        try:
            answer = send()
            if export and busy is not None:
                throttled = [rec for rec in getattr(answer, "records", None) or ()
                             if getattr(rec, "serverErrorCode", None) in RETRYABLE_RECORD_ERRORS]
                if throttled:
                    busy.extend(throttled)
                    self._downloader.hold_exports(CRAWL_THROTTLE_WAIT_S)
            return answer
        except Exception as exc:
            if not export or (wait_s := _asked_to_wait_s(exc)) is None:
                raise
            self._downloader.hold_exports(wait_s)
            raise ExportsHeldError(own=True) from exc

    def _lookup_for_export(self, asset_id: str, *, force_refresh: bool, tier: str, gen: int) -> tuple[str, Any] | None:
        """What _lookup_live_asset answers, for a command's download. One request asks for it and for the
        next exports that wait, and there is one such request at a time."""
        held: list[ExportsHeldError] = []
        busy: list[Any] = []

        def ask(send: Callable[[], Any]) -> Any:
            try:
                return self._ask_for_download(asset_id, tier, send, busy)
            except ExportsHeldError as exc:
                held.append(exc)  # the lookups below only log it
                raise

        with self._downloader.export_lookup(asset_id, tier) as my_turn:
            if self._stop_event.is_set() or (gen > 0 and self._downloader.is_cancelled(asset_id, tier, gen)):
                return None
            if not my_turn:
                return self._lookup_live_asset(asset_id, force_refresh, wait_for_batch=tier == "thumb", tier=tier, gen=gen)
            ids = [asset_id]
            if not force_refresh:
                found = self._get_cached_live_asset(asset_id)
                if found is not None or self._has_cached_shared_url(asset_id):
                    return found
                ids += [aid for aid in self._downloader.next_exports(LOOKUP_BATCH_ASSETS * 2)
                        if aid != asset_id and self._get_cached_live_asset(aid) is None]
            infos = self.db.lookup_assets_zone_batch(ids)
            zone_name = str((infos.get(asset_id) or {}).get("zone_name") or "")
            if not zone_name:
                return None
            pairs = [(aid, infos[aid].get("master_id") or None) for aid in ids
                     if aid in infos and infos[aid].get("zone_name") == zone_name][:LOOKUP_BATCH_ASSETS]
            if zone_name.startswith("SharedStream:"):
                # This photo alone: its page brings its neighbours, and one that moved has the whole
                # album read under the album's lock, which the window may wait for.
                resolved = self._lookup_shared_stream_assets(
                    zone_name[len("SharedStream:") :], zone_name, [asset_id], force_refresh=force_refresh, ask=ask)
            else:
                library = ask(lambda: self._find_library_for_zone(zone_name))
                if library is None:
                    return None
                album = _all_photos(library)
                # The library as _batch_lookup_assets reads it, but its lookups go through ask().
                asking = SimpleNamespace(zone_id=getattr(library, "zone_id", None), all=SimpleNamespace(
                    _client=SimpleNamespace(lookup=lambda **names: ask(lambda: album._client.lookup(**names))),
                    _process_photo_list_response=album._process_photo_list_response))
                resolved = self._batch_lookup_assets(asking, zone_name, pairs)
        if asset_id in resolved:
            return zone_name, resolved[asset_id]
        # Its own record throttled (the asset's, or its master's) counts, even when what came after it had to wait.
        mine = {asset_id, infos[asset_id].get("master_id")}
        if held and not any(getattr(rec, "recordName", None) in mine for rec in busy):
            raise held[0]
        if busy:
            raise ExportsHeldError(own=True)
        return None

    def _open_url_download_service(self, service: Any, url: str, *,
                                   before_redirect: Callable[[], None] | None = None) -> Any:
        session = getattr(service, "session", None)
        if session is not None and callable(getattr(session, "request_raw", None)):
            # Not get(): it raises on 401/403/410 as if iCloud had rejected the session.
            resp = _request_validated_asset(session, url, timeout=(15, 120), before_redirect=before_redirect)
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
                resp_headers = getattr(resp, "headers", None) or {}
                raise _AssetHttpError(status, parse_retry_after(resp_headers.get("Retry-After")))
            return resp
        return None

    def _open_url_download(self, asset: Any, url: str) -> Any:
        return self._open_url_download_service(getattr(asset, "_service", None), url)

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

    def _try_download_cached_shared_url(
        self,
        asset_id: str,
        candidate_versions: tuple[str, ...],
        *,
        target: Path,
        tier: str,
        gen: int,
    ) -> tuple[int, bool]:
        """Attempt streaming directly from cached Shared Stream CDN URLs.

        Returns ``(bytes_written, should_retry)``. If ``bytes_written > 0`` the download
        succeeded. If ``should_retry`` is True, the cached URL expired or failed transiently
        and was evicted so the caller should retry via a fresh lookup.
        """
        cached_shared = self._get_cached_shared_urls(asset_id)
        if cached_shared is None:
            return 0, False
        svc, url_map = cached_shared
        avail_urls = [v for v in candidate_versions if v in url_map]
        if not avail_urls:
            return 0, False
        chosen = avail_urls[0]
        try:
            resp = self._ask_for_download(
                asset_id, tier, lambda: self._open_url_download_service(svc, url_map[chosen]))
            if resp is not None:
                written = self._downloader.stream_to_file(
                    resp,
                    target=target,
                    asset_id=asset_id,
                    tier=tier,
                    gen=gen,
                )
                if written > 0:
                    return written, False
        except (_VideoInImageTierError, ExportsHeldError):
            raise
        except _ExpiredAssetUrlError as exc:
            self._log(f"Shared URL expired on attempt 1 ({asset_id}/{chosen}): {exc}")
            self._evict_shared_url(asset_id)
            return 0, True
        except Exception as exc:
            self._log(f"Shared URL download failed ({asset_id}/{chosen}): {exc}")
            if _is_auth_error(exc) or _is_dns_or_offline_error(exc):
                raise
            self._evict_shared_url(asset_id)
            return 0, True
        return 0, False

    def _download_to_path_with_retry(
        self,
        asset_id: str,
        candidate_versions: tuple[str, ...],
        *,
        cache_key: str,
        target: Path,
        tier: str,
        gen: int,
    ) -> int:
        last_error: Exception | None = None
        retry_backoff_ms = 0.0

        def _cancelled() -> bool:
            return self._stop_event.is_set() or (gen > 0 and self._downloader.is_cancelled(asset_id, tier, gen))

        for attempt in range(2):
            recording.download_attempt(attempt + 1)
            # Fast path for Shared Album assets whose CDN URLs are already cached in memory
            # (populated during sync or a previous position-window resolution): stream directly
            # without touching _live_assets or webgetassets. On 401/403/410 expiry, evict and
            # fall through to attempt 1 (force_refresh=True).
            if attempt == 0:
                written, should_retry = self._try_download_cached_shared_url(
                    asset_id, candidate_versions, target=target, tier=tier, gen=gen
                )
                if written > 0:
                    return written
                if _cancelled():
                    return 0
                if should_retry:
                    continue

            stored = None
            info = self.db.lookup_asset_zone(asset_id) if tier in _RENDERED_FILES else None  # before the lookup
            if info is not None and info["source_id"] == "icloud":
                if _cache_plan_for_info(asset_id, tier, info)[0] != cache_key:
                    raise KeysChangedError("A sync changed the photo's keys")
                stored = (info["edited_checksum"], info["edited_thumb_checksum"], bool(info["has_adjustments"]))
            if self._downloader.admit_request(asset_id, tier):
                found = self._lookup_for_export(asset_id, force_refresh=(attempt == 1), tier=tier, gen=gen)
            else:
                found = self._lookup_live_asset(
                    asset_id,
                    force_refresh=(attempt == 1),
                    wait_for_batch=(tier == "thumb"),
                    tier=tier,
                    gen=gen,
                )
            if found is None:
                # A batch resolver call may have populated _shared_stream_urls while we waited.
                if attempt == 0:
                    written, should_retry = self._try_download_cached_shared_url(
                        asset_id, candidate_versions, target=target, tier=tier, gen=gen
                    )
                    if written > 0:
                        return written
                    if should_retry:
                        continue
                if last_error is not None and not _cancelled():
                    raise last_error
                return 0
            _, asset = found

            # The photo's edits may have changed since the keys were stored, or the record in memory is
            # older than they are. Another copy can have the same key: no file goes under one that isn't its own.
            if stored is not None and (edits := _edits(asset)) != stored:
                if attempt == 0:
                    continue
                if self.db.replace_edits(asset_id, stored, edits):
                    self._note_catalog_change(0, 1, 0, counted=False)
                    self._flush_catalog_batch()  # no sync may follow that would
                raise KeysChangedError("The photo was edited meanwhile")

            # For rendered/adjusted videos (including slo-mo and trimmed clips), prefer
            # CPLAsset's rendered video derivatives before falling back to CPLMaster.
            if tier == "video":
                expired_adj = False
                for field_name, url in self._adjusted_video_urls(asset):
                    try:
                        ctx = recording.attempt(attempt + 1, retry_backoff_ms) if retry_backoff_ms > 0 else contextlib.nullcontext()
                        with ctx:
                            resp = self._ask_for_download(asset_id, tier, lambda: self._open_url_download(asset, url))
                        if resp is None:
                            continue
                        written = self._downloader.stream_to_file(
                            resp,
                            target=target,
                            asset_id=asset_id,
                            tier=tier,
                            gen=gen,
                        )
                        if written > 0:
                            return written
                        if _cancelled():
                            return 0
                    except _ExpiredAssetUrlError as exc:
                        self._log(
                            f"Adjusted video URL expired on attempt {attempt + 1} ({asset_id}/{field_name}): {exc}"
                        )
                        expired_adj = True
                        if attempt == 0:
                            break
                    except ExportsHeldError:
                        raise
                    except Exception as exc:
                        self._log(
                            f"Adjusted video download attempt {attempt + 1} failed ({asset_id}/{field_name}): {exc}"
                        )
                        if _is_auth_error(exc) or _is_dns_or_offline_error(exc):
                            raise
                        last_error = exc
                if expired_adj and attempt == 0:
                    continue

            available = _files_to_fetch(asset, tier, candidate_versions)
            if not available:
                if last_error is not None and not _cancelled():
                    raise last_error
                return 0
            # On attempt 0 try only the preferred version so an expired signed URL
            # triggers a fresh CloudKit records/lookup instead of falling back to a
            # secondary/larger version. On attempt 1 (fresh URLs), try fallbacks too.
            to_try = available[:1] if attempt == 0 else available
            for chosen, url in to_try:
                try:
                    ctx = recording.attempt(attempt + 1, retry_backoff_ms) if retry_backoff_ms > 0 else contextlib.nullcontext()
                    with ctx:
                        resp = self._ask_for_download(
                            asset_id, tier, lambda: self._open_url_download(asset, url) if url
                            else self._open_asset_download(asset, chosen))
                    if resp is None:
                        continue
                    written = self._downloader.stream_to_file(
                        resp,
                        target=target,
                        asset_id=asset_id,
                        tier=tier,
                        gen=gen,
                    )
                    if written > 0:
                        return written
                    if _cancelled():
                        return 0
                except (_VideoInImageTierError, ExportsHeldError):
                    raise
                except _ExpiredAssetUrlError as exc:
                    self._log(f"Asset URL expired on attempt {attempt + 1} ({asset_id}/{chosen}): {exc}")
                except Exception as exc:
                    self._log(f"Asset download attempt {attempt + 1} failed ({asset_id}/{chosen}): {exc}")
                    if _is_auth_error(exc) or _is_dns_or_offline_error(exc):
                        raise
                    last_error = exc
            if attempt == 0:
                if last_error is not None and _is_transient_transport_error(last_error) and TRANSIENT_RETRY_BACKOFF_S:
                    delay = TRANSIENT_RETRY_BACKOFF_S[0]
                    if delay > 0 and not _wait_unless(_cancelled, delay):
                        return 0
                    retry_backoff_ms = delay * 1000.0
                else:
                    retry_backoff_ms = 0.0
                continue
            if last_error is not None and not _cancelled():
                raise last_error
            return 0
        return 0
