"""The sidecar's download queue: priorities, workers, cancellation and writing to the cache.

``SyncServer`` queues and cancels fetches; how an asset is found and requested stays with it
and reaches the workers through the callables given to ``Downloader``.
"""

from __future__ import annotations

import collections
import contextlib
import dataclasses
import heapq
import itertools
import os
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, Hashable, Iterable, Iterator

from . import recording
from .db import PARTIAL_PREFIX, SyncDatabase, sharded_rel_path
from .records import _cache_plan_for_info
from .redact import redact_text

THUMB_DOWNLOAD_WORKERS = 6
VIEWER_DOWNLOAD_WORKERS = 2
DOWNLOAD_WORKERS = THUMB_DOWNLOAD_WORKERS + VIEWER_DOWNLOAD_WORKERS
# Downloads for commands (`chitra export`, the image index) that may run at once, whatever their size
# and however many commands ask. The owner's limit (#826), to stay gentle on iCloud: not to be raised.
EXPORT_DOWNLOADS = 4
STREAM_CHUNK_BYTES = 262144
ASSET_PROGRESS_MIN_INTERVAL_SEC = 0.25

# Rebuild the download heap once this many cancelled/superseded entries pile up.
QUEUE_COMPACT_MIN_STALE = 1024

# Priority tiers (lower integer = higher priority in PriorityQueue).
PRIO_VIEWER_OR_EXPORT = 0
PRIO_VIEWPORT_THUMB = 1
PRIO_EAGER_NEWEST = 2
PRIO_BACKGROUND = 3
PRIO_EXPORT = 4  # `chitra export`: like the read-ahead, but behind it and never dropped
# Tiers served by the viewer's own workers.
VIEWER_TIERS = ("display", "original", "edited", "video")
TIERS = ("thumb", "preview_source", *VIEWER_TIERS)
# Display downloads the viewer's read-ahead may have waiting or running at once. It never
# cancels them, so stepping quickly past photos that aren't on disk can't pile up more.
READ_AHEAD_DOWNLOADS = 2

# Video container brands under ISO BMFF 'ftyp' box (excludes HEIC/HEIF: heic/mif1/heix/msf1).
VIDEO_FTYP_BRANDS = (b"mp42", b"isom", b"iso2", b"mp41", b"qt  ", b"M4V ")
# Brief backoff when DNS/network is unreachable so a short connectivity blip does not
# storm through dozens of queued thumbnails in seconds.
OFFLINE_BACKOFF_INITIAL_S = 3.0
OFFLINE_BACKOFF_MAX_S = 15.0


class _VideoInImageTierError(RuntimeError):
    """Raised when a video container stream is returned for a thumb/display image tier."""


class KeysChangedError(RuntimeError):
    """The photo's edits aren't those that the cache key names: the catalog has its keys as they are now."""


class OfflineDeferredError(RuntimeError):
    """Raised when a download defers to an active offline backoff without spending a request."""


class ExportsHeldError(RuntimeError):
    """A command's download has to wait, because iCloud throttled one: its own request (``own``) or another's."""

    def __init__(self, own: bool) -> None:
        super().__init__("iCloud asked to wait")
        self.own = own


def _is_video_ftyp_header(hdr: bytes) -> bool:
    """Return True if the first 12 bytes identify an MP4/QuickTime video container."""
    return len(hdr) >= 12 and hdr[4:8] == b"ftyp" and hdr[8:12] in VIDEO_FTYP_BRANDS


@dataclasses.dataclass(slots=True)
class _Fetch:
    """Live state of one (asset_id, tier) download; dropped when it finishes or is cancelled."""

    gen: int
    prio: int
    active: bool = False
    cancelled: bool = False
    requeue_prio: int | None = None
    on_thumb_worker: bool = False  # running, on a thumbnail worker
    throttled: bool = False  # iCloud throttled it before
    offline_retried: bool = False  # requeued once after a DNS/network-unreachable backoff
    left_by_app: bool = False  # nobody waits any more, and the last who did was the app
    # Who waits for it, each with the priority and order it asked for. None stands for the app
    # and for what the sync itself queues, whose events are the app's too.
    wanted: dict[Hashable, tuple[int, int]] = dataclasses.field(default_factory=dict)


class Downloader:
    """Priority download heaps of (prio, order_key, seq, asset_id, tier, gen).

    Each (asset_id, tier) has at most one live _Fetch; heap entries whose gen no longer
    matches it (cancelled, or superseded by a higher-priority request) are stale and
    skipped, and the heaps are compacted when they pile up. Viewer/export tiers use
    a dedicated heap and worker pool so thumbnail bursts never starve viewer loads.

    Clients that want the same (asset_id, tier) share one _Fetch: it is as urgent as the
    most urgent of them, answered to each, and cancelled when the last one gives up.

    What only commands want is an export, from the moment the window no longer wants it too. None
    starts while EXPORT_DOWNLOADS of those run, and thumbnail workers with no thumbnail to fetch
    help with the display images among them.

    All of that is guarded by the downloader's own lock (_lock / _cond), which is the last
    one taken: callers may hold theirs (the resolver holds its condition while asking
    is_cancelled()), but nothing is called back while it is held, except reading the two
    events. Callbacks may therefore take any of the server's locks.

    The server's ``stop_event`` and ``auth_ready`` are in the workers' wait predicate, and
    the workers wait with no timeout: whoever sets or clears either must call wake().
    """

    _offline_until: float = 0.0
    _offline_backoff_s: float = 0.0

    def __init__(
        self,
        *,
        db: SyncDatabase,
        cache_dir: Path,
        stop_event: threading.Event,
        auth_ready: threading.Event,
        emit: Callable[[dict[str, Any], Iterable[Hashable] | None], None],
        log: Callable[[str], None],
        download: Callable[..., int],
        current_session: Callable[[], Any],
        is_refusal: Callable[[Exception], bool],
        report_refused: Callable[[Any, Exception], bool],
        error_text: Callable[[Exception], str],
        on_queue_moved: Callable[[], None],
        on_cancel: Callable[[], None],
        app_here: Callable[[], bool] = lambda: True,
        is_offline_error: Callable[[Exception], bool] = lambda _exc: False,
    ) -> None:
        """``emit(event, clients)``: None for whoever gets unsolicited events. ``download(asset_id, candidate_versions, *, cache_key, target, tier, gen)`` writes the file
        and returns its size, 0 if there was nothing to write. ``report_refused(session, exc)``
        is False when the refused session was already replaced, so the fetch is queued again.
        ``on_queue_moved`` says the head of the thumbnail queue may have changed, ``on_cancel``
        that fetches were cancelled. ``app_here`` only reads whether the app is a client."""
        self._db = db
        self._cache_dir = cache_dir
        self._stop_event = stop_event
        self._auth_ready = auth_ready
        self._emit = emit
        self._log = log
        self._download = download
        self._current_session = current_session
        self._is_refusal = is_refusal
        self._report_refused = report_refused
        self._error_text = error_text
        self._on_queue_moved = on_queue_moved
        self._on_cancel = on_cancel
        self._app_here = app_here
        self._is_offline_error = is_offline_error

        self.commit_lock = threading.Lock()  # held to give a file its name, and to end that (_retire)
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)  # download workers and uploads wait here
        self._dl_heap: list[tuple[int, int, int, str, str, int]] = []
        self._viewer_heap: list[tuple[int, int, int, str, str, int]] = []
        self._dl_seq = itertools.count()
        self._dl_gen = itertools.count(1)
        self._fetch_state: dict[tuple[str, str], _Fetch] = {}
        self._dl_active: collections.Counter[str] = collections.Counter()  # asset ids being downloaded
        self._looking_up = False  # an export's lookup is under way
        self._commands: set[Hashable] = set()  # clients but the app that have asked for downloads
        self._exports_from = 0.0  # no export starts before this time.monotonic(): iCloud asked to wait
        self._exports_slow = False  # throttled: one at a time, until the commands that ran have left
        self._offline_until = 0.0  # no download starts before this time.monotonic(): DNS/network unreachable
        self._offline_backoff_s = 0.0
        self._dl_stale = 0
        self._display_wanted: set[str] = set()  # asset ids anyone asked for without make_way, ever
        self.workers: list[threading.Thread] = []
        self.ended = 0  # downloads that have ended, however: the recording's sign that the queue moves
        self.received = 0  # bytes downloaded so far: a long download moves too

    def start(self) -> None:
        thumb_workers = max(1, min(THUMB_DOWNLOAD_WORKERS, DOWNLOAD_WORKERS))
        for idx in range(thumb_workers):
            t = threading.Thread(
                target=self._download_worker_loop,
                kwargs={"viewer_only": False},
                name=f"chitra-dl-{idx}",
                daemon=True,
            )
            t.start()
            self.workers.append(t)
        for idx in range(VIEWER_DOWNLOAD_WORKERS):
            t = threading.Thread(
                target=self._download_worker_loop,
                kwargs={"viewer_only": True},
                name=f"chitra-viewer-dl-{idx}",
                daemon=True,
            )
            t.start()
            self.workers.append(t)

    def wake(self) -> None:
        with self._cond:
            self._cond.notify_all()

    def join(self, timeout: float) -> None:
        for t in self.workers:
            t.join(timeout=timeout)

    def _heap_for_tier(self, tier: str) -> list[tuple[int, int, int, str, str, int]]:
        return self._dl_heap if tier in ("thumb", "preview_source") else self._viewer_heap

    def queue_fetches(
        self,
        *,
        tier: str,
        asset_ids: list[str],
        priority: int,
        order_ms: dict[str, int] | None = None,
        client: Hashable = None,
        make_way: bool = False,
    ) -> None:
        """Queue downloads for ``client``; a re-request at a higher priority moves the item up at once.

        ``make_way``: the image index reads these display images once. One that nobody else
        ever asks for is recorded as used long ago, so a full cache drops it first.

        Viewer/export and on-screen requests are served first-come first-served;
        eager and background thumbnails newest capture first.

        Those of no client are for the window: without one, a sync asks for none.
        """
        if client is None and not self._app_here():
            return
        ids = list(dict.fromkeys(a for a in asset_ids if a))
        if not ids:
            return
        if priority >= PRIO_EAGER_NEWEST and order_ms is None:
            infos = self._db.lookup_assets_zone_batch(ids)
            order_ms = {aid: int((infos.get(aid) or {}).get("capture_epoch_ms") or 0) for aid in ids}
        with self._cond:
            if client is None and not self._app_here():
                return  # it left meanwhile, and drop_client() has been here
            if client is not None:
                self._commands.add(client)
            if tier == "display" and not make_way:
                self._display_wanted.update(ids)
            target_heap = self._heap_for_tier(tier)
            for aid in ids:
                key = (aid, tier)
                order = -int((order_ms or {}).get(aid, 0)) if priority >= PRIO_EAGER_NEWEST else 0
                st = self._fetch_state.get(key)
                if st is None:
                    if (
                        tier == "display"
                        and priority == PRIO_BACKGROUND
                        and self._read_ahead_downloads_locked() >= READ_AHEAD_DOWNLOADS
                    ):
                        continue
                    st = _Fetch(gen=next(self._dl_gen), prio=priority, wanted={client: (priority, order)})
                    self._fetch_state[key] = st
                    heapq.heappush(target_heap, (priority, order, next(self._dl_seq), aid, tier, st.gen))
                elif st.active:
                    if st.cancelled and PRIO_EAGER_NEWEST <= priority < PRIO_EXPORT and tier in VIEWER_TIERS:
                        # The viewer read ahead a photo it just left: let the worker abandon
                        # it rather than hold it for a guess, so the next step finds it free.
                        continue
                    if st.cancelled:
                        # Cancelled mid-download and wanted again: the worker may already be
                        # abandoning it, so queue it once more when it finishes. Whoever
                        # wanted it before is gone: it is as urgent as this request.
                        st.cancelled = False
                        st.wanted = {client: (priority, order)}
                        st.prio = priority
                        st.requeue_prio = priority
                    else:
                        # Already running, so nothing moves up; but if the user now waits
                        # for it (stepped onto a neighbour read ahead), uploads wait for it
                        # too, and so does a queuing again after a refused session.
                        self._want_locked(st, client, priority, order)
                        st.prio = min(st.prio, priority)
                        if st.requeue_prio is not None:
                            st.requeue_prio = min(st.requeue_prio, priority)
                else:
                    self._want_locked(st, client, priority, order)
                    if priority < st.prio:
                        self._move_locked(key, st)
            self._compact_heap_locked()
            self._cond.notify_all()
            depth = len(self._fetch_state)
        recording.event("download_queue", tier=tier, n=len(ids), depth=depth, priority=priority)
        if tier in ("thumb", "preview_source"):
            self._on_queue_moved()

    def _read_ahead_downloads_locked(self) -> int:
        """Display downloads waiting or running at background priority: the viewer's read-ahead."""
        return sum(
            1
            for (_, tier), st in self._fetch_state.items()
            if tier == "display" and st.prio == PRIO_BACKGROUND and not st.cancelled
        )

    @staticmethod
    def _want_locked(st: _Fetch, client: Hashable, priority: int, order: int) -> None:
        if client not in st.wanted or priority < st.wanted[client][0]:
            st.wanted[client] = (priority, order)

    def _move_locked(self, key: tuple[str, str], st: _Fetch) -> None:
        """Queue the waiting ``st`` again as its most urgent client asked; the old heap entry becomes stale."""
        st.gen = next(self._dl_gen)
        st.prio, order = min(st.wanted.values())
        heapq.heappush(self._heap_for_tier(key[1]), (st.prio, order, next(self._dl_seq), *key, st.gen))
        self._dl_stale += 1

    def cancel_fetches(self, *, tier: str, asset_ids: list[str], client: Hashable = None) -> None:
        with self._cond:
            self._unwant_locked([(aid, tier) for aid in asset_ids], client)
        self._on_cancel()

    def drop_client(self, client: Hashable) -> None:
        """``client`` has gone: cancel whatever nobody else wants."""
        with self._cond:
            self._unwant_locked(list(self._fetch_state), client)
            self._commands.discard(client)
            if not self._commands:
                self._exports_slow = False
        self._on_cancel()

    def _unwant_locked(self, keys: list[tuple[str, str]], client: Hashable) -> None:
        for key in keys:
            st = self._fetch_state.get(key)
            if st is None or st.wanted.pop(client, None) is None:
                continue
            if st.wanted:  # only as urgent as whoever is left
                prio = min(st.wanted.values())[0]
                if st.active:
                    st.prio = prio
                    if st.requeue_prio is not None:
                        st.requeue_prio = prio
                elif prio != st.prio:
                    self._move_locked(key, st)
            elif st.active:
                st.cancelled = True
                st.left_by_app = client is None
                st.requeue_prio = None
            else:
                del self._fetch_state[key]
                self._dl_stale += 1
        self._compact_heap_locked()
        self._cond.notify_all()  # an upload may wait for these (wait_for_onscreen_fetches)

    def fail_guests(self, reason: str) -> None:
        """Answer every client but the app, whose requests end here."""
        failed: list[tuple[str, str, Hashable]] = []
        with self._cond:
            for key, st in list(self._fetch_state.items()):
                for client in [c for c in st.wanted if c is not None]:
                    failed.append((*key, client))
                    self._unwant_locked([key], client)
        self.report_failed(failed, reason)

    def report_failed(self, failed: list[tuple[str, str, Hashable]], reason: str) -> None:
        """Answer (asset, tier, client) requests that no download will."""
        infos = self._db.lookup_assets_zone_batch(aid for aid, _, _ in failed) if failed else {}
        for aid, tier, client in failed:
            source_id = str((infos.get(aid) or {}).get("source_id") or "icloud")
            self._emit({"event": "asset_failed", "source_id": source_id, "asset_id": aid, "tier": tier,
                        "reason": reason}, (client,))

    def _waiting(self, key: tuple[str, str], gen: int, *, answered: bool = False) -> tuple[Hashable, ...] | None:
        """Who waits for the running download ``key``; None when it isn't one from the queue.

        With ``answered`` they no longer do: a request that comes after this, before the
        worker is done, is a new one and gets its own answer (see download_one). Nobody is
        answered by a download that runs again, because it was cancelled and then wanted
        after all: the next run answers.
        """
        with self._cond:
            st = self._fetch_state.get(key)
            if st is None or not st.active or st.gen != gen:
                return None
            if not answered:
                return tuple(st.wanted)
            if st.requeue_prio is not None:
                return ()
            clients, st.wanted, st.left_by_app = tuple(st.wanted), {}, None in st.wanted
            return clients

    def _makes_way(self, key: tuple[str, str]) -> bool:
        with self._cond:
            return key[1] == "display" and key in self._fetch_state and key[0] not in self._display_wanted

    def _compact_heap_locked(self) -> None:
        if self._dl_stale < QUEUE_COMPACT_MIN_STALE or self._dl_stale < len(self._fetch_state):
            return
        for heap in (self._dl_heap, self._viewer_heap):
            live = []
            for entry in heap:
                st = self._fetch_state.get((entry[3], entry[4]))
                if st is not None and not st.active and st.gen == entry[5]:
                    live.append(entry)
            heapq.heapify(live)
            heap[:] = live  # in place: a caller may still hold the list
        self._dl_stale = 0

    @staticmethod
    def _is_export(st: _Fetch) -> bool:
        return bool(st.wanted) and None not in st.wanted

    def _waits_as_export_locked(self, entry: tuple[int, int, int, str, str, int]) -> bool:
        st = self._fetch_state.get((entry[3], entry[4]))
        return st is not None and not st.active and st.gen == entry[5] and self._is_export(st)

    def _runs_as_export(self, st: _Fetch) -> bool:
        """Whether ``st`` runs for commands only, or did until it was cancelled or answered."""
        return st.active and (self._is_export(st) if st.wanted else not st.left_by_app)

    def _running_locked(self) -> Iterator[tuple[str, _Fetch]]:
        """The tier and state of each running download: a few, however many wait."""
        for aid in self._dl_active:
            for tier in TIERS:
                if (st := self._fetch_state.get((aid, tier))) is not None and st.active:
                    yield tier, st

    def _running_exports_locked(self) -> list[tuple[str, str]]:
        return [(aid, tier) for aid in self._dl_active for tier in TIERS
                if (st := self._fetch_state.get((aid, tier))) is not None and self._runs_as_export(st)]

    def _thumb_workers_full_locked(self) -> bool:
        """Whether one more preview source or export would take the last thumbnail worker."""
        return sum(tier == "preview_source" or (st.on_thumb_worker and self._runs_as_export(st))
                   for tier, st in self._running_locked()) >= max(1, THUMB_DOWNLOAD_WORKERS - 1)

    def _exports_blocked_locked(self, running: int) -> bool:
        """Whether an export has to wait: iCloud asked for that, or ``running`` others leave it no room."""
        return running >= (1 if self._exports_slow else EXPORT_DOWNLOADS) or time.monotonic() < self._exports_from

    def _export_may_start_locked(self, *, viewer_only: bool) -> bool:
        running = len(self._running_exports_locked())
        if self._exports_blocked_locked(running):
            return False
        # While the user waits, thumbnail workers add none to one that runs: they would share the link. One
        # goes on, as the window's own export of originals counts as waiting and can take hours.
        return viewer_only or not ((running and self._onscreen_fetches_locked()) or self._thumb_workers_full_locked())

    def _start_locked(self, aid: str, tier: str, st: _Fetch, *, viewer_only: bool) -> tuple[str, str, int]:
        st.active = True
        st.on_thumb_worker = not viewer_only
        self._dl_active[aid] += 1
        return aid, tier, st.gen

    def _pop_fetch_locked(self, *, viewer_only: bool = False) -> tuple[str, str, int] | None:
        if time.monotonic() < self._offline_until:
            return None
        heap = self._viewer_heap if viewer_only else self._dl_heap
        export_may_start: bool | None = None  # asked once, and only when an export waits
        held: list[tuple[int, int, int, str, str, int]] = []
        try:
            while heap:
                head = heap[0]
                head_state = self._fetch_state.get((head[3], head[4]))
                if (head[4] == "preview_source" and head_state is not None and not head_state.active
                        and head_state.gen == head[5] and self._thumb_workers_full_locked()):
                    # One existing thumbnail worker remains available for a newly
                    # visible photo even when preparation CDN reads are stalled.
                    return None
                if (viewer_only and self._app_here() and head[0] >= PRIO_EAGER_NEWEST and head_state is not None
                        and not head_state.active and head_state.gen == head[5]
                        and sum(tier in VIEWER_TIERS and not st.on_thumb_worker for tier, st in self._running_locked())
                        >= max(1, VIEWER_DOWNLOAD_WORKERS - 1)):
                    # Read-ahead and `chitra export` never take the last free viewer worker: the
                    # photo the user steps to always finds one. (Without the app nobody steps.)
                    return None
                _prio, _order, _seq, aid, tier, gen = heapq.heappop(heap)
                st = self._fetch_state.get((aid, tier))
                if st is None or st.active or st.gen != gen:
                    self._dl_stale = max(0, self._dl_stale - 1)
                    continue
                if self._is_export(st):
                    if export_may_start is None:
                        export_may_start = self._export_may_start_locked(viewer_only=viewer_only)
                    if not export_may_start:
                        held.append(head)  # it waits, and what comes after it doesn't
                        continue
                return self._start_locked(aid, tier, st, viewer_only=viewer_only)
        finally:
            for entry in held:
                heapq.heappush(heap, entry)
        if viewer_only or held or not self._commands or not self._export_may_start_locked(viewer_only=False):
            return None
        # No thumbnail to fetch: help with the commands' display images, unless the user waits for a
        # photo, which would share the link with them. Never with an original or a video, which could
        # keep this worker from the thumbnails on screen for minutes.
        if self._onscreen_fetches_locked():
            return None
        entry = min((e for e in self._viewer_heap if e[4] == "display" and self._waits_as_export_locked(e)), default=None)
        if entry is None:
            return None
        self._dl_stale += 1  # its entry stays in the viewer's heap
        aid, tier = entry[3:5]
        return self._start_locked(aid, tier, self._fetch_state[aid, tier], viewer_only=False)

    def queue_head_ids(self, limit: int) -> list[str]:
        """Assets being downloaded, then the next ``limit`` queued thumbnails, in the order served. No exports."""
        with self._cond:
            exports = {aid for aid, _ in self._running_exports_locked()}
            running = [aid for aid in self._dl_active if aid not in exports]
            look = limit + min(self._dl_stale, limit)
            while True:
                queued = [e[3] for e in heapq.nsmallest(look, self._dl_heap)
                          if (st := self._fetch_state.get((e[3], e[4]))) is not None
                          and not st.active and st.gen == e[5] and not self._is_export(st)]
                if len(queued) >= limit or look >= len(self._dl_heap):
                    return running + queued[:limit]
                look *= 4  # exports took their places

    def next_exports(self, limit: int) -> list[str]:
        """Assets of the running exports, then of the next ``limit`` that wait, in the order served."""
        with self._cond:
            waiting = heapq.nsmallest(limit, (entry for heap in (self._dl_heap, self._viewer_heap) for entry in heap
                                              if self._waits_as_export_locked(entry)))
            return list(dict.fromkeys([aid for aid, _ in self._running_exports_locked()] + [entry[3] for entry in waiting]))

    def admit_request(self, asset_id: str, tier: str) -> bool:
        """Whether the running download is an export, before each request it sends. Raises when that
        export has to wait, also since it started: for a throttle, or because the window left it too."""
        with self._cond:
            running = self._running_exports_locked()
            if (asset_id, tier) not in running:
                return False
            if self._exports_blocked_locked(len(running) - 1):
                raise ExportsHeldError(own=False)
            return True

    @contextlib.contextmanager
    def export_lookup(self, asset_id: str, tier: str) -> Iterator[bool]:
        """The turn to look exports up, one at a time. False once the window wants the photo too: it doesn't wait."""
        key = (asset_id, tier)
        with self._cond:
            while (busy := self._looking_up) and key in self._running_exports_locked() and not self._stop_event.is_set():
                self._cond.wait()
            self._looking_up = True
        try:
            yield not busy
        finally:
            if not busy:
                with self._cond:
                    self._looking_up = False
                    self._cond.notify_all()

    def hold_exports(self, wait_s: float) -> None:
        """iCloud throttled an export: none starts for ``wait_s``, then one at a time."""
        with self._cond:
            self._exports_from = max(self._exports_from, time.monotonic() + wait_s)
            self._exports_slow = bool(self._commands)
            self._cond.notify_all()  # the workers wait no longer than that
        self._log(f"iCloud throttled a download; those for commands wait {wait_s:g} s, then go one at a time")

    def hold_offline(self) -> float:
        """DNS or network unreachable: pause new downloads briefly with capped exponential backoff."""
        logged: float | None = None
        with self._cond:
            now = time.monotonic()
            if now >= self._offline_until:
                if self._offline_backoff_s <= 0.0:
                    self._offline_backoff_s = OFFLINE_BACKOFF_INITIAL_S
                else:
                    self._offline_backoff_s = min(OFFLINE_BACKOFF_MAX_S, self._offline_backoff_s * 2.0)
                self._offline_until = now + self._offline_backoff_s
                logged = self._offline_backoff_s
                self._cond.notify_all()
            wait_s = max(0.0, self._offline_until - now)
        if logged is not None:
            self._log(f"Network unreachable during download; pausing download queue for {logged:g} s")
        return wait_s

    def clear_offline_hold(self) -> None:
        """Connectivity recovered: drop any offline backoff."""
        with self._cond:
            if self._offline_until > 0.0 or self._offline_backoff_s > 0.0:
                self._offline_until = 0.0
                self._offline_backoff_s = 0.0
                self._cond.notify_all()

    def offline_hold_left(self) -> float | None:
        with self._cond:
            left = self._offline_until - time.monotonic()
            return left if left > 0 else None

    def _hold_left_locked(self) -> float | None:
        """How long a worker may wait before exports or offline backoff ends; None when only a notify wakes it."""
        now = time.monotonic()
        waits = [w for w in (self._exports_from - now, self._offline_until - now) if w > 0]
        return min(waits) if waits else None

    def queued_tiers(self, asset_id: str) -> list[str]:
        """The tiers ``asset_id`` is queued or downloading for."""
        with self._cond:
            return [t for t in TIERS if (asset_id, t) in self._fetch_state]

    def fetches_pending(self) -> int:
        """Queued or active downloads (bounded by what the UI asked for and didn't cancel)."""
        with self._cond:
            return len(self._fetch_state)

    def _onscreen_fetches_locked(self) -> bool:
        return any(st.prio < PRIO_EAGER_NEWEST for st in self._fetch_state.values())

    def onscreen_fetches_pending(self) -> bool:
        """True while the user waits for a download: the viewer, an export, or thumbnails on screen."""
        with self._cond:
            return self._onscreen_fetches_locked()

    def wait_for_onscreen_fetches(self) -> None:
        """Block until no download the user waits for is queued or running, or the server stops.

        For background transfers that share the connection (uploads), so they never slow
        browsing. The download queue wakes it whenever it changes; there is no timer.
        """
        with self._cond:
            while not self._stop_event.is_set() and self._onscreen_fetches_locked():
                self._cond.wait()

    def is_cancelled(self, asset_id: str, tier: str, gen: int) -> bool:
        with self._cond:
            st = self._fetch_state.get((asset_id, tier))
            return st is not None and (st.gen != gen or st.cancelled)

    def _download_worker_loop(self, *, viewer_only: bool = False) -> None:
        while True:
            item: tuple[str, str, int] | None = None
            with self._cond:
                # No timeout, but for the end of a throttle: a queued fetch, a finished
                # download, sign-in and stop all notify _cond.
                while not self._stop_event.is_set():
                    if self._auth_ready.is_set():
                        item = self._pop_fetch_locked(viewer_only=viewer_only)
                        if item is not None:
                            break
                    self._cond.wait(self._hold_left_locked())
            if item is None:
                return  # stopped
            aid, tier, gen = item
            if not viewer_only:
                self._on_queue_moved()  # the queue head moved
            self.download_one(aid, tier, gen)

    def download_one(self, asset_id: str, tier: str, gen: int = 0) -> None:
        key = (asset_id, tier)
        source_id = "icloud"

        def answer(event: str, clients: tuple[Hashable, ...] | None, **fields: Any) -> None:
            self._emit({"event": event, "source_id": source_id, "asset_id": asset_id, "tier": tier, **fields}, clients)

        began = recording.clock()
        outcome: dict[str, Any] = {"outcome": "cancelled"}

        def failed(reason: str) -> None:
            outcome.update(outcome="failed", error=reason)
            answer("asset_failed", self._waiting(key, gen, answered=True), reason=reason)

        def ready(size: int) -> None:
            self.clear_offline_hold()
            outcome.update(outcome="ok", bytes=size)
            makes_way = self._makes_way(key)
            self._db.record_cache_entry(cache_key, tier, rel_path, size, make_way=makes_way)
            clients = self._waiting(key, gen, answered=True)
            # Whoever asks from here on has it recorded again, but one may have come just before.
            if makes_way and not self._makes_way(key):
                self._db.record_cache_entry(cache_key, tier, rel_path, size)
            if clients is not None and None not in clients:  # also when whoever asked has just given up
                clients += (None,)  # the app shows it, and keeps the cache under its limit
            answer("asset_ready", clients, cache_key=cache_key, rel_path=rel_path)

        session = self._current_session()  # before any request
        try:
            if self._stop_event.is_set() or (gen > 0 and self.is_cancelled(asset_id, tier, gen)):
                return

            for last_try in (False, True):
                info = self._db.lookup_asset_zone(asset_id) or {}
                source_id = str(info.get("source_id") or "icloud")
                cache_key, ext, candidate_versions = _cache_plan_for_info(asset_id, tier, info)

                rel_path = sharded_rel_path(tier, cache_key, ext)
                abs_path = self._cache_dir / rel_path
                if abs_path.is_file() and abs_path.stat().st_size > 0:
                    ready(abs_path.stat().st_size)
                    outcome["outcome"] = "on_disk"
                    return
                try:
                    written_bytes = self._download(
                        asset_id,
                        candidate_versions,
                        cache_key=cache_key,
                        target=abs_path,
                        tier=tier,
                        gen=gen,
                    )
                    break
                except KeysChangedError:
                    if last_try:  # edited again meanwhile
                        raise
            if self._stop_event.is_set() or (gen > 0 and self.is_cancelled(asset_id, tier, gen)):
                return
            if not written_bytes:
                failed("Download returned no data")
                return

            ready(written_bytes)
        except _VideoInImageTierError as exc:
            self._log(f"Blocked video payload in image tier ({tier} {asset_id}): {exc}")
            failed(str(exc))
        except OfflineDeferredError:
            if self._requeue_offline(key, gen, own=False):
                outcome["outcome"] = "requeued"
        except ExportsHeldError as exc:
            if self._requeue_held(key, gen, own=exc.own):
                outcome["outcome"] = "requeued"
            elif not self.is_cancelled(asset_id, tier, gen):
                self._log(f"Download failed ({tier} {asset_id}): throttled twice")
                failed(redact_text(self._error_text(exc.__cause__ or exc)))
        except Exception as exc:
            self._log(f"Download failed ({tier} {asset_id}): {exc}")
            if self._is_refusal(exc) and not self._report_refused(session, exc) and self.requeue_fetch(key, gen):
                outcome["outcome"] = "requeued"
                return  # a replaced session's refusal: download it again under the newer one
            if self._is_offline_error(exc):
                self.hold_offline()
                if self._requeue_offline(key, gen, own=True):
                    outcome["outcome"] = "requeued"
                    return
            failed(redact_text(self._error_text(exc)))
        finally:
            if recording.on:  # also for one begun before recording: its try mustn't pass to the next
                attempt = recording.take_download_attempt()
                recording.timed("download", began, tier=tier, attempt=attempt, refetched=attempt > 1, **outcome)
            with self._cond:
                self.ended += 1
                st = self._fetch_state.get(key)
                if st is not None and st.active and st.gen == gen:
                    if st.wanted and not st.cancelled and st.requeue_prio is None:
                        st.requeue_prio = min(st.wanted.values())[0]  # asked for since the answer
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
                        self._cond.notify_all()
                    else:
                        del self._fetch_state[key]
                    self._cond.notify_all()

    def _requeue_held(self, key: tuple[str, str], gen: int, *, own: bool) -> bool:
        """Have a throttled export queued again; False if that was its second throttle, or it was cancelled."""
        with self._cond:
            st = self._fetch_state.get(key)
            if st is not None and own:
                if st.throttled:
                    return False
                st.throttled = True
        return self.requeue_fetch(key, gen)

    def _requeue_offline(self, key: tuple[str, str], gen: int, *, own: bool) -> bool:
        """Requeue a download after a DNS/network-unreachable backoff (once per item when ``own``)."""
        with self._cond:
            st = self._fetch_state.get(key)
            if st is not None and own:
                if st.offline_retried:
                    return False
                st.offline_retried = True
        return self.requeue_fetch(key, gen)

    def requeue_fetch(self, key: tuple[str, str], gen: int) -> bool:
        """Have the running download ``key`` queued again once it ends; False if it was cancelled.

        The workers take it when a session is usable: at once under a newer open session, or
        after the sign-in under way opens one.
        """
        with self._cond:
            st = self._fetch_state.get(key)
            if st is None or not st.active or st.gen != gen or (st.cancelled and st.requeue_prio is None):
                return False
            if st.requeue_prio is None:
                st.requeue_prio = st.prio
            return True

    def stream_to_file(
        self,
        resp: Any,
        *,
        target: Path,
        asset_id: str,
        tier: str,
        gen: int,
    ) -> int:
        """Stream response chunks into a temp file and atomically replace target."""
        guard_video = tier in ("thumb", "preview_source", "display", "edited")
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
        fd, tmp_name = tempfile.mkstemp(prefix=PARTIAL_PREFIX, dir=str(target.parent))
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
                        if self._stop_event.is_set() or (gen > 0 and self.is_cancelled(asset_id, tier, gen)):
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
                        self.received += len(chunk)  # progress, for the recording's stalls: may miss a few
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
                                }, self._waiting((asset_id, tier), gen))
                else:
                    raw = resp.content if hasattr(resp, "content") else bytes(resp)
                    if not raw:
                        return 0
                    if guard_video and _is_video_ftyp_header(raw[:12]):
                        raise _VideoInImageTierError("Refused to cache video container in image tier")
                    handle.write(raw)
                    total_bytes = len(raw)

                if total_bytes <= 0 or self._stop_event.is_set() or (gen > 0 and self.is_cancelled(asset_id, tier, gen)):
                    return 0
                handle.flush()
                os.fsync(handle.fileno())

            with self.commit_lock:
                if self._stop_event.is_set():
                    return 0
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
