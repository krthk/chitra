"""#254: the sidecar's idle threads sleep until something changes, and every change wakes them.

The resolver and the download workers wait on their conditions with no timeout,
so an idle sidecar (signed in with nothing queued, or signed out) makes no periodic
wakeups. That is only safe if every stop, auth change and queue change notifies those
conditions; these tests drive each transition with real threads and fail by hanging
(caught by a generous guard) if a wakeup is lost. They synchronise on the waits
themselves, observed through a recording Condition, never on sleeps.
"""

from __future__ import annotations

import collections
import io
import tempfile
import threading
import types
import unittest
from pathlib import Path
from unittest.mock import patch

from fake_cloudkit import FakeService, FakeZone
from scale_harness import EventSink

from chitra_sync import downloader as downloader_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.server import SyncServer

APPLE_ID = "idle@example.com"
GUARD_SEC = 10.0  # against a hang (a lost wakeup), not a timing assertion


class _Waits:
    """Which threads are asleep in a recorded Condition.wait, and with what timeout.

    A thread counts as waiting only while blocked and not yet notified: notify() takes
    it out at once, not when it reacquires the lock, so a wake still pending from an
    earlier transition can't pass for one caused by the next.
    """

    def __init__(self) -> None:
        self.cond = threading.Condition()
        self.waiting: dict[threading.Thread, float | None] = {}
        self.entered: collections.Counter[threading.Thread] = collections.Counter()  # waits begun

    def condition_class(self) -> type[threading.Condition]:
        waits = self

        class RecordingCondition(threading.Condition):
            def __init__(self, *args: object) -> None:
                super().__init__(*args)
                self._sleepers: collections.deque[threading.Thread] = collections.deque()  # FIFO, like _waiters

            def wait(self, timeout: float | None = None) -> bool:
                # Called with this condition's lock held, as is notify(): _sleepers and
                # Condition._waiters change together and stay in the same order.
                me = threading.current_thread()
                with waits.cond:
                    waits.waiting[me] = timeout
                    waits.entered[me] += 1
                    waits.cond.notify_all()
                self._sleepers.append(me)
                try:
                    return super().wait(timeout)
                finally:
                    if me in self._sleepers:  # timed out rather than notified
                        self._sleepers.remove(me)
                    with waits.cond:
                        waits.waiting.pop(me, None)
                        waits.cond.notify_all()

            def notify(self, n: int = 1) -> None:
                woken = [self._sleepers.popleft() for _ in range(min(n, len(self._sleepers)))]
                if woken:
                    with waits.cond:
                        for t in woken:
                            waits.waiting.pop(t, None)
                        waits.cond.notify_all()
                super().notify(n)

            def notify_all(self) -> None:
                self.notify(len(self._waiters))  # as threading.Condition does

        return RecordingCondition

    def snapshot(self) -> collections.Counter[threading.Thread]:
        with self.cond:
            return self.entered.copy()

    def until_waiting(self, threads: list[threading.Thread], what: str,
                      since: collections.Counter[threading.Thread] | None = None) -> dict[str, float | None]:
        """Block until every one of ``threads`` waits on a server condition (a new wait,
        begun after ``since``, if given); returns their timeouts."""
        def ready_one(t: threading.Thread) -> bool:
            return t in self.waiting and (since is None or self.entered[t] > since[t])

        def ready() -> bool:
            return all(ready_one(t) for t in threads)
        with self.cond:
            if not self.cond.wait_for(ready, GUARD_SEC):
                missing = sorted(t.name for t in threads if not ready_one(t))
                raise AssertionError(f"{what}: never (again) asleep on the server's conditions: {missing}")
            return {t.name: self.waiting[t] for t in threads}


class WaitTrackingTests(unittest.TestCase):
    def test_a_notified_wait_no_longer_counts_as_asleep(self) -> None:
        # Otherwise a wake still pending from one transition could pass for the next's.
        waits = _Waits()
        cond = waits.condition_class()()
        release = threading.Event()

        def sleeper() -> None:
            with cond:
                while not release.is_set():
                    cond.wait()

        t = threading.Thread(target=sleeper, name="test-sleeper", daemon=True)
        t.start()
        waits.until_waiting([t], "sleeper")
        with cond:  # held: the woken thread can't reacquire the lock and leave wait()
            release.set()
            cond.notify_all()
            with waits.cond:
                self.assertNotIn(t, waits.waiting)
        t.join(timeout=GUARD_SEC)
        self.assertFalse(t.is_alive())


class IdleWaitTests(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.addCleanup(self._td.cleanup)
        self.tmp = Path(self._td.name)
        self.waits = _Waits()
        # Only the resolver's and the downloader's conditions come from here.
        fake_threading = types.SimpleNamespace(**vars(threading))
        fake_threading.Condition = self.waits.condition_class()
        for p in (patch.object(server_mod, "threading", fake_threading),
                  patch.object(downloader_mod, "threading", fake_threading),
                  patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0)):
            p.start()
            self.addCleanup(p.stop)
        self.zone = FakeZone(count=40)
        self.service = FakeService([self.zone])
        self.sink = EventSink()
        self.servers: list[SyncServer] = []
        self.addCleanup(self._shutdown_all)
        # A synced catalog, so fetches can look up their zone.
        first = self.server(signed_in=True)
        first._run_sync("incremental")
        first.shutdown()
        self.sink = EventSink()

    def _shutdown_all(self) -> None:
        for srv in self.servers:
            srv.shutdown()

    def server(self, *, signed_in: bool) -> SyncServer:
        srv = SyncServer(
            db_path=self.tmp / "catalog.db",
            cache_dir=self.tmp / "cache",
            session_dir=self.tmp / "session",
            out_stream=self.sink,
            err_stream=io.StringIO(),
            service_factory=lambda *a, **kw: self.service,
            load_apple_id_fn=lambda: "",
            save_apple_id_fn=lambda _: True,
            clear_apple_id_fn=lambda: None,
        )
        self.servers.append(srv)
        srv._do_auth_resume(APPLE_ID if signed_in else "")
        self.assertEqual(srv._auth_ready.is_set(), signed_in)
        return srv

    @staticmethod
    def threads(srv: SyncServer) -> list[threading.Thread]:
        return [srv._resolve_thread, *srv._downloader.workers]

    def assert_idle(self, srv: SyncServer, what: str,
                    since: collections.Counter[threading.Thread] | None = None) -> None:
        timeouts = self.waits.until_waiting(self.threads(srv), what, since)
        self.assertEqual({n: t for n, t in timeouts.items() if t is not None}, {},
                         f"{what}: idle threads must wait without a timeout (no polling)")

    def assert_ended(self, srv: SyncServer, what: str) -> None:
        for t in self.threads(srv):
            t.join(timeout=GUARD_SEC)
        self.assertEqual([t.name for t in self.threads(srv) if t.is_alive()], [], f"{what}: threads still waiting")

    def ids(self, n: int) -> list[str]:
        return [self.zone.asset_name(k) for k in range(n)]

    def fetch(self, srv: SyncServer, ids: list[str], priority: str = "high") -> None:
        srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": priority, "asset_ids": ids})

    def assert_downloaded(self, ids: list[str]) -> None:
        self.assertIsNotNone(self.sink.wait_ready(set(ids), GUARD_SEC), "the queued fetches were never downloaded")

    def waiter(self, srv: SyncServer) -> threading.Thread:
        """An upload's wait for on-screen downloads (#252), blocked once this returns."""
        t = threading.Thread(target=srv._downloader.wait_for_onscreen_fetches, name="test-upload-wait", daemon=True)
        t.start()
        self.assertIsNone(self.waits.until_waiting([t], "upload wait")["test-upload-wait"])
        return t

    def assert_returned(self, t: threading.Thread, what: str) -> None:
        t.join(timeout=GUARD_SEC)
        self.assertFalse(t.is_alive(), f"{what} did not wake the upload's wait")

    # --- No polling while idle ------------------------------------------------------------

    def test_signed_in_idle_threads_wait_without_a_timeout(self) -> None:
        self.assert_idle(self.server(signed_in=True), "signed in, nothing queued")

    def test_signed_out_idle_threads_wait_without_a_timeout(self) -> None:
        self.assert_idle(self.server(signed_in=False), "signed out")

    # --- Every transition still wakes them ------------------------------------------------

    def test_shutdown_ends_every_wait(self) -> None:
        for signed_in in (True, False):
            with self.subTest(signed_in=signed_in):
                srv = self.server(signed_in=signed_in)
                upload = None
                if not signed_in:  # a fetch stays queued, so an upload waits for it
                    self.fetch(srv, self.ids(2))
                    upload = self.waiter(srv)
                self.assert_idle(srv, "before shutdown")
                # The command only sets the stop event; nothing else notifies.
                srv.handle_command({"cmd": "shutdown", "id": 1})
                self.assert_ended(srv, "shutdown command")
                if upload is not None:
                    self.assert_returned(upload, "shutdown")

    def test_sign_in_wakes_workers_for_fetches_queued_while_signed_out(self) -> None:
        srv = self.server(signed_in=False)
        self.assert_idle(srv, "signed out")
        before = self.waits.snapshot()
        ids = self.ids(3)
        self.fetch(srv, ids)
        self.assert_idle(srv, "queued while signed out", since=before)  # woken, and back asleep
        self.assertEqual(srv._downloader.fetches_pending(), len(ids))
        upload = self.waiter(srv)
        srv._do_auth_resume(APPLE_ID)
        self.assert_downloaded(ids)
        self.assert_returned(upload, "the downloads finishing")
        self.assert_idle(srv, "after the downloads")

    def test_sign_out_ends_every_wait_and_the_successor_idles(self) -> None:
        srv = self.server(signed_in=True)
        self.assert_idle(srv, "before sign-out")
        successor = srv.handle_command({"cmd": "sign_out", "id": 1})
        self.assertIsNotNone(successor)
        self.servers.append(successor)
        self.assert_ended(srv, "sign-out")
        self.assert_idle(successor, "signed out after sign-out")

    def test_session_expiry_holds_fetches_until_the_next_sign_in(self) -> None:
        srv = self.server(signed_in=True)
        self.assert_idle(srv, "signed in")
        before = self.waits.snapshot()
        srv._emit_session_expired()
        self.assert_idle(srv, "expired", since=before)  # the expiry woke them; back asleep
        before = self.waits.snapshot()
        ids = self.ids(3)
        self.fetch(srv, ids)
        self.assert_idle(srv, "expired, with fetches queued", since=before)
        self.assertEqual(srv._downloader.fetches_pending(), len(ids))
        self.assertEqual(self.sink.ready, [])
        srv._do_auth_resume(APPLE_ID)
        self.assert_downloaded(ids)

    def test_new_fetch_wakes_idle_workers_and_the_resolver(self) -> None:
        srv = self.server(signed_in=True)
        self.assert_idle(srv, "signed in")
        ids = self.ids(5)
        self.fetch(srv, ids, priority="normal")
        self.assert_downloaded(ids)
        self.assert_idle(srv, "after the downloads")

    def test_cancel_wakes_the_upload_wait(self) -> None:
        srv = self.server(signed_in=False)  # keeps the fetch queued
        ids = self.ids(2)
        self.fetch(srv, ids)
        upload = self.waiter(srv)
        srv.handle_command({"cmd": "cancel_fetches", "tier": "thumb", "asset_ids": ids})
        self.assert_returned(upload, "cancel_fetches")

    def test_sync_stop_and_start_leave_the_workers_idle_and_serving(self) -> None:
        # Nothing waits on sync state: sync_stop sets _sync_cancel, which the sync thread
        # reads at its checkpoints. The workers keep serving and go back to sleep.
        srv = self.server(signed_in=True)
        srv.handle_command({"cmd": "sync_stop", "id": 1})
        ids = self.ids(2)
        self.fetch(srv, ids)
        self.assert_downloaded(ids)
        srv.handle_command({"cmd": "sync_start", "id": 2, "mode": "incremental"})
        sync = srv._sync_thread
        self.assertIsNotNone(sync)
        sync.join(timeout=GUARD_SEC)
        self.assertFalse(sync.is_alive())
        self.assert_idle(srv, "after a sync")


if __name__ == "__main__":
    unittest.main()
