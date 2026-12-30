"""Truth tables for SyncServer's lifecycle flags, as they answer today (#728).

#728 replaced the overlapping flags (_sync_paused, _user_paused, _working_on, _sync_owed,
_guest_passes, _work_after_close, _app_here, _clearing) with fields of one meaning each. These tables
were written before it, so that the refactor could show it changes no decision; their rows keep the
old names, which given() and flags() map to the new fields. Each drives one server's
state directly, with no network or other process, and none of the server's threads: the resolver
and the download workers are never started (NoThreads), the uploader's ``busy()`` and the sync's
``_stop_sync`` are stand-ins, and _sync_running or _shared_album_add are only set, never started.

A table that is too big to write out lists its expected answers as a small function of the row,
written from the code's rules but sharing nothing with it, next to a few named rows written out by
hand. A row that pins an answer that looks wrong says so with ``# #728: looks wrong``.
"""

from __future__ import annotations

import contextlib
import io
import itertools
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable, Iterator
from unittest.mock import patch

from pyicloud.exceptions import PyiCloudPCSTimeoutException

from chitra_sync import server as server_mod
from chitra_sync import writing as writing_mod
from chitra_sync.server import SyncServer

BOTH = (False, True)
# The state works_alone() reads, as the keywords of LifecycleTables.given().
STATE = ("app_here", "work_after_close", "user_paused", "clearing", "auth", "sync_owed", "guest_passes",
         "sync_running", "working_on", "uploading", "posting", "changing", "applying")


def table(**axes: Any) -> Iterator[dict[str, Any]]:
    """Every combination of the axes' values, one dict of keywords per row."""
    for values in itertools.product(*axes.values()):
        yield dict(zip(axes, values))


def every(*names: str) -> dict[str, tuple[bool, bool]]:
    return {name: BOTH for name in names}


# --- The rules, as the code has them today -------------------------------------------------------

def may_go_on_today(*, work_after_close: bool, user_paused: bool, clearing: bool, auth: bool, **_: Any) -> bool:
    """The app's work may go on once it has left: the setting is on, the user hasn't paused syncing,
    no library is being cleared and the session is usable. Not _resting: _rest() sets that."""
    return work_after_close and not user_paused and not clearing and auth


def has_work_today(*, uploading: bool, posting: bool, sync_running: bool, **_: Any) -> bool:
    return uploading or posting or sync_running


def works_alone_today(**row: Any) -> bool:
    if row["changing"] and (row["auth"] or row["applying"]):  # a change the user made, whatever else is so (#784)
        return True
    if row["sync_owed"]:  # a guest's or a read's sync, still to read the albums
        return True
    if row["guest_passes"] and row["sync_running"]:  # a guest's sync, on to its passes
        return True
    if row["app_here"]:  # what would go on if it left now; _app_work_goes_on is not read
        return may_go_on_today(**row) and has_work_today(**row)
    return row["working_on"] and has_work_today(**row)  # the session, the pause and clearing are not read


class NoThreads:
    """Stands in for server.py's ``threading`` while it is patched in: a Thread it makes is kept in
    ``made`` and never runs; everything else is the real module's."""

    def __init__(self) -> None:
        self.made: list[SimpleNamespace] = []

    def __getattr__(self, name: str) -> Any:
        return getattr(threading, name)

    def Thread(self, *, target: Callable[..., Any], args: tuple[Any, ...] = (), **kwargs: Any) -> SimpleNamespace:
        thread = SimpleNamespace(target=target, args=args, started=False, is_alive=lambda: False,
                                 join=lambda timeout=None: None)
        thread.start = lambda: setattr(thread, "started", True)
        self.made.append(thread)
        return thread


class LifecycleTables(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.settled: list[bool] = []
        self.threads = NoThreads()
        with self.no_threads(), patch.object(server_mod.Downloader, "start", lambda _self: None):
            self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                                  session_dir=self.root / "session", out_stream=io.StringIO(),
                                  err_stream=io.StringIO(), load_apple_id_fn=lambda: None,
                                  save_apple_id_fn=lambda _: True, clear_apple_id_fn=lambda: None,
                                  on_settled=lambda: self.settled.append(True))
        self.addCleanup(self.srv.shutdown)  # with no thread to join
        self.assertEqual([t.target for t in self.threads.made], [self.srv._resolve_worker_loop])
        self.assertEqual(self.srv._downloader.workers, [])
        self.threads.made.clear()
        self.uploading = False
        self.stops: list[bool] = []
        self.replace(self.srv._uploader, "busy", lambda: self.uploading)
        self.replace(self.srv, "_stop_sync", lambda: self.stops.append(True))

    def no_threads(self) -> Any:
        """While it lasts, a thread server.py or writing.py makes is kept in self.threads.made and never runs."""
        stack = contextlib.ExitStack()
        stack.enter_context(patch.object(server_mod, "threading", self.threads))
        stack.enter_context(patch.object(writing_mod, "threading", self.threads))
        return stack

    def replace(self, target: Any, name: str, new: Any) -> None:
        patcher = patch.object(target, name, new)
        patcher.start()
        self.addCleanup(patcher.stop)

    def given(self, *, app_here: bool = False, work_after_close: bool = False, user_paused: bool = False,
              sync_paused: bool | None = None, clearing: bool = False, auth: bool = False, sync_owed: bool = False,
              guest_passes: bool = False, sync_running: bool = False, working_on: bool = False,
              uploading: bool = False, posting: bool = False, changing: bool = False,
              applying: bool = False) -> None:
        """Set every flag of the row. ``working_on`` is _app_work_goes_on and ``guest_passes``
        _guest_passes_go_on. ``sync_paused``, the pause before #728, is the user's or _rest()'s: it is
        ``user_paused`` unless given, and given True without ``user_paused`` it sets _resting."""
        srv = self.srv
        srv._app_here, srv._work_after_close, srv._app_work_goes_on = app_here, work_after_close, working_on
        srv._user_paused = user_paused
        srv._resting = bool(sync_paused) and not user_paused
        srv._clearing, srv._sync_owed, srv._guest_passes_go_on = clearing, sync_owed, guest_passes
        srv._sync_running = sync_running
        srv._shared_album_add = ("post-1", threading.Event()) if posting else None
        srv._writes_running, srv._applying = int(changing), applying
        (srv._auth_ready.set if auth else srv._auth_ready.clear)()
        self.uploading = uploading
        self.stops.clear()
        self.settled.clear()

    def flags(self) -> dict[str, Any]:
        """The lifecycle flags as they are now, by the names given() takes."""
        srv = self.srv
        return {"app_here": srv._app_here, "work_after_close": srv._work_after_close,
                "working_on": srv._app_work_goes_on, "user_paused": srv._user_paused,
                "sync_paused": srv._user_paused or srv._resting, "clearing": srv._clearing,
                "sync_owed": srv._sync_owed, "guest_passes": srv._guest_passes_go_on, "sync_running": srv._sync_running}

    # --- works_alone() and what it is made of ---------------------------------------------------

    def test_may_go_on_without_app(self) -> None:
        """_may_go_on_without_app(): whether the app's sync, uploads and posts may go on once it has left.
        #728 is to give this one meaning per work kind; today it is one answer for all three."""
        for row in table(**every("work_after_close", "user_paused", "clearing", "auth"), sync_paused=BOTH):
            with self.subTest(**row):
                self.given(**row)
                expected = row["work_after_close"] and not row["user_paused"] and not row["clearing"] and row["auth"]
                self.assertIs(self.srv._may_go_on_without_app(), expected)

    def test_has_work(self) -> None:
        """_has_work(): the uploads, a Shared Album post or a sync; any of them is work."""
        for row in table(**every("uploading", "posting", "sync_running")):
            with self.subTest(**row):
                self.given(**row)
                self.assertIs(self.srv._has_work(), row["uploading"] or row["posting"] or row["sync_running"])

    def test_works_alone_named_cases(self) -> None:
        """works_alone(), the hub's one question on whether the server stays without a client, in cases
        with names. Every other flag is off; ``auth`` means the session is usable."""
        cases = [
            ("app open and idle", {"app_here": True, "work_after_close": True, "auth": True}, False),
            ("app open, its sync would go on", {"app_here": True, "work_after_close": True, "auth": True,
                                                "sync_running": True}, True),
            ("app open, setting off", {"app_here": True, "auth": True, "sync_running": True}, False),
            ("app open, paused by the user", {"app_here": True, "work_after_close": True, "auth": True,
                                              "user_paused": True, "uploading": True}, False),
            ("app open, rested only", {"app_here": True, "work_after_close": True, "auth": True,
                                       "sync_paused": True, "uploading": True}, True),
            ("app open, signed out", {"app_here": True, "work_after_close": True, "sync_running": True}, False),
            ("app open, clearing", {"app_here": True, "work_after_close": True, "auth": True, "clearing": True,
                                    "posting": True}, False),
            ("app open, working_on is not read", {"app_here": True, "working_on": True, "uploading": True}, False),
            ("app gone, its uploads go on", {"working_on": True, "uploading": True}, True),
            ("app gone, its post goes on", {"working_on": True, "posting": True}, True),
            ("app gone, its work has ended", {"working_on": True, "work_after_close": True, "auth": True}, False),
            ("app gone, not working on", {"work_after_close": True, "auth": True, "sync_running": True}, False),
            ("app gone, working on though signed out", {"working_on": True, "sync_running": True}, True),
            ("a guest's sync is owed", {"sync_owed": True}, True),
            ("owed, though paused and clearing", {"sync_owed": True, "user_paused": True, "clearing": True}, True),
            ("a guest's sync on to its passes", {"guest_passes": True, "sync_running": True}, True),
            ("guest passes over", {"guest_passes": True, "uploading": True}, False),
            ("app gone, its change is finished", {"auth": True, "changing": True}, True),
            ("a change, though paused", {"user_paused": True, "auth": True, "changing": True}, True),
            ("a change, its session refused", {"changing": True}, False),
            ("held deletions applied, signed out", {"changing": True, "applying": True}, True),
        ]
        for name, state, expected in cases:
            with self.subTest(name):
                self.given(**state)
                self.assertIs(self.srv.works_alone(), expected)

    def test_works_alone_every_combination(self) -> None:
        """works_alone() for each of the 8192 combinations of the state it reads. Rows with the app
        here and _app_work_goes_on or _guest_passes_go_on set can't happen today (hello clears both, and neither
        is set while the app is here): they are pinned all the same, as what the code answers."""
        for row in table(**every(*STATE)):
            with self.subTest(**row):
                self.given(**row)
                self.assertIs(self.srv.works_alone(), works_alone_today(**row))

    def test_a_change_counts_from_its_command_to_its_end(self) -> None:
        """Of the user's: before its thread runs, and until that has ended, however it does."""
        def fails(_revision: int) -> None:
            raise RuntimeError("out of order")

        for name, does in (("done", lambda _revision: None), ("failed", fails)):
            with self.subTest(name), self.no_threads(), patch.object(self.srv, "_write_apply_deletions", does):
                self.given()
                self.threads.made.clear()
                for _ in range(2):
                    self.srv.handle_command({"cmd": "deletions_apply", "id": 1, "revision": 1})
                self.srv.client_left(None)
                for thread, left in zip(self.threads.made, (True, False)):
                    self.assertTrue(self.srv.works_alone())
                    with contextlib.suppress(RuntimeError):
                        thread.target(*thread.args)
                    self.assertIs(self.srv.works_alone(), left)
                self.assertEqual(self.settled, [True, True])

    def test_a_change_whose_thread_cannot_start_does_not_count(self) -> None:
        self.given()
        with patch.object(threading.Thread, "start", side_effect=RuntimeError("can't start new thread")):
            with self.assertRaises(RuntimeError):
                self.srv.handle_command({"cmd": "deletions_apply", "id": 1, "revision": 1})
        self.assertFalse(self.srv.works_alone())

    # --- The app leaving, and the rest -----------------------------------------------------------

    def test_the_app_leaving(self) -> None:
        """client_left(None): whether the app's work goes on (_app_work_goes_on), or rests: _resting, and
        the sync stopped unless a guest's is owed. _guest_passes_go_on is not read by it, so not an axis."""
        axes = every("app_here", "working_on", "work_after_close", "user_paused", "clearing", "auth", "sync_owed",
                     "uploading", "posting", "sync_running")
        for row in table(**axes):
            with self.subTest(**row):
                self.given(**row)
                before = self.flags()
                self.srv.client_left(None)
                goes_on = may_go_on_today(**row) and has_work_today(**row)
                expected = {**before, "app_here": False, "working_on": goes_on,
                            "sync_paused": before["sync_paused"] or not goes_on}
                self.assertEqual(self.flags(), expected)
                self.assertEqual(self.stops, [True] if not goes_on and not row["sync_owed"] else [])

    def test_the_app_leaving_named_cases(self) -> None:
        cases = [
            ("idle, setting on: rests", {"app_here": True, "work_after_close": True, "auth": True},
             {"working_on": False, "sync_paused": True, "stopped": True}),
            ("uploading, setting on: goes on", {"app_here": True, "work_after_close": True, "auth": True,
                                                "uploading": True},
             {"working_on": True, "sync_paused": False, "stopped": False}),
            ("syncing, setting off: stops", {"app_here": True, "auth": True, "sync_running": True},
             {"working_on": False, "sync_paused": True, "stopped": True}),
            ("a guest's sync owed: rests, the sync goes on", {"app_here": True, "auth": True, "sync_owed": True,
                                                              "sync_running": True},
             {"working_on": False, "sync_paused": True, "stopped": False}),
            ("paused by the user: rests", {"app_here": True, "work_after_close": True, "auth": True,
                                           "user_paused": True, "sync_running": True},
             {"working_on": False, "sync_paused": True, "stopped": True}),
        ]
        for name, state, expected in cases:
            with self.subTest(name):
                self.given(**state)
                self.srv.client_left(None)
                self.assertEqual({"working_on": self.srv._app_work_goes_on,
                                  "sync_paused": self.srv._user_paused or self.srv._resting,
                                  "stopped": bool(self.stops)}, expected)

    def test_a_guest_leaving_changes_no_flag(self) -> None:
        """client_left(<guest>): only that guest's wait for a sync goes; no lifecycle flag changes."""
        axes = every("app_here", "working_on", "work_after_close", "user_paused", "auth", "sync_owed",
                     "guest_passes", "uploading", "sync_running")
        for row in table(**axes):
            with self.subTest(**row):
                self.given(**row)
                self.srv._sync_askers = [("guest", 1), ("other", 2)]
                before = self.flags()
                self.srv.client_left("guest")
                self.assertEqual(self.flags(), before)
                self.assertEqual(self.stops, [])
                self.assertEqual(self.srv._sync_askers, [("other", 2)])

    def test_rest(self) -> None:
        """_rest(): _app_work_goes_on off and _resting on, never _user_paused (#707); the sync stopped
        unless stop_sync=False. #728 wants _user_paused never overloaded by it: these rows say so today."""
        for row in table(**every("working_on", "sync_paused", "user_paused", "sync_owed", "guest_passes",
                                 "work_after_close"), stop_sync=(None, True, False)):
            with self.subTest(**row):
                stop_sync = row.pop("stop_sync")
                self.given(**row)
                before = self.flags()
                if stop_sync is None:
                    self.srv._rest()
                else:
                    self.srv._rest(stop_sync=stop_sync)
                self.assertEqual(self.flags(), {**before, "working_on": False, "sync_paused": True})
                self.assertEqual(self.stops, [] if stop_sync is False else [True])

    def test_work_ended(self) -> None:
        """_work_ended(): _app_work_goes_on goes off once nothing is left, and the hub always hears of it."""
        for row in table(**every("working_on", "uploading", "posting", "sync_running", "app_here")):
            with self.subTest(**row):
                self.given(**row)
                self.srv._work_ended()
                self.assertIs(self.srv._app_work_goes_on, row["working_on"] and has_work_today(**row))
                self.assertEqual(self.settled, [True])

    # --- The app arriving, and its commands -----------------------------------------------------

    def app_says(self, cmd: str, client: Any = None, **fields: Any) -> None:
        self.srv.handle_command({"cmd": cmd, "id": 1, **fields}, client)

    def test_the_app_arriving(self) -> None:
        """The app's hello: it is here, nothing goes on as without it, and its setting and pause are
        what the hello says (only a literal true counts). A pause stops the sync; _sync_owed is
        left to that stop. The uploads look again."""
        kicks: list[bool] = []
        self.replace(self.srv._uploader, "announce", lambda: None)
        self.replace(self.srv._uploader, "kick", lambda: kicks.append(True))
        self.srv._swept = True  # no sweep thread
        axes = every("app_here", "working_on", "guest_passes", "work_after_close", "user_paused", "sync_owed")
        for row in table(**axes, sync_paused=BOTH, says_work_after_close=(True, False, None, "true"),
                         says_sync_paused=(True, False, None, 1)):
            with self.subTest(**row):
                says = {key: row.pop(f"says_{key}") for key in ("work_after_close", "sync_paused")}
                self.given(**row)
                before = self.flags()
                kicks.clear()
                self.app_says("hello", protocol=15, **{k: v for k, v in says.items() if v is not None})
                paused = says["sync_paused"] is True
                self.assertEqual(self.flags(), {**before, "app_here": True, "working_on": False, "guest_passes": False,
                                                "work_after_close": says["work_after_close"] is True,
                                                "sync_paused": paused, "user_paused": paused})
                self.assertEqual(self.stops, [True] if paused else [])
                self.assertEqual(kicks, [True])

    def test_a_guests_hello_changes_no_flag(self) -> None:
        for row in table(**every("app_here", "working_on", "guest_passes", "work_after_close", "user_paused",
                                 "sync_owed")):
            with self.subTest(**row):
                self.given(**row)
                before = self.flags()
                self.app_says("hello", "guest", protocol=15, work_after_close=not row["work_after_close"],
                              sync_paused=not row["user_paused"])
                self.assertEqual(self.flags(), before)
                self.assertEqual(self.stops, [])

    def test_the_setting_changed(self) -> None:
        """`work_after_close` from the app sets the setting, a literal true or not; a guest may not send it."""
        for row in table(app=BOTH, work_after_close=BOTH, on=(True, False, None, "true")):
            with self.subTest(**row):
                self.given(work_after_close=row["work_after_close"], app_here=row["app"])
                before = self.flags()
                self.app_says("work_after_close", None if row["app"] else "guest",
                              **({} if row["on"] is None else {"on": row["on"]}))
                expected = (row["on"] is True) if row["app"] else row["work_after_close"]
                self.assertEqual(self.flags(), {**before, "work_after_close": expected})

    def test_pause_and_resume(self) -> None:
        """The app's sync_stop (Pause Sync) sets both pauses and stops the sync; its sync_start clears
        both, from whichever set them, and starts one. No other flag moves."""
        starts: list[dict[str, Any]] = []
        self.replace(self.srv, "_start_sync", lambda **kwargs: starts.append(kwargs))
        self.replace(self.srv._uploader, "kick", lambda: None)
        for row in table(cmd=("sync_start", "sync_stop"), app_here=BOTH, working_on=BOTH, user_paused=BOTH,
                         sync_paused=BOTH):
            with self.subTest(**row):
                cmd = row.pop("cmd")
                self.given(**row)
                starts.clear()
                before = self.flags()
                self.app_says(cmd)
                paused = cmd == "sync_stop"
                self.assertEqual(self.flags(), {**before, "sync_paused": paused, "user_paused": paused})
                self.assertEqual(self.stops, [True] if paused else [])
                self.assertEqual(starts, [] if paused else [{"mode": "incremental", "why": "app", "trigger": "manual"}])

    # --- What may start or go on without the app ------------------------------------------------

    def test_an_upload_may_start(self) -> None:
        """Uploader._may_start(): another file is sent while the app is here, or its work goes on,
        with writes on and a usable session. Neither pause is read: Pause Sync doesn't hold uploads."""
        for row in table(**every("app_here", "working_on", "auth", "user_paused"), writes=BOTH):
            with self.subTest(**row):
                writes = row.pop("writes")
                self.given(**row)
                self.srv._icloud_writes = writes
                expected = (row["app_here"] or row["working_on"]) and writes and row["auth"]
                self.assertIs(self.srv._uploader._may_start(), expected)

    def test_a_shared_album_post_may_go_on(self) -> None:
        """_post_each's allowed(): the next photo is posted unless the user stopped the post, the
        session isn't usable, or the app has left and its work doesn't go on."""
        asked: list[str] = []
        settled: list[tuple[str, str]] = []
        self.replace(self.srv, "_file_to_post", lambda asset_id, folder: (asked.append(asset_id), (None, "", 0.0))[1])
        album = SimpleNamespace(service=None, _album_location="", id="album-1")
        for row in table(**every("app_here", "working_on"), cancelled=BOTH, usable=BOTH):
            with self.subTest(**row):
                cancelled, usable = threading.Event(), row.pop("usable")
                if row.pop("cancelled"):
                    cancelled.set()
                self.given(**row)
                asked.clear()
                settled.clear()
                code = self.srv._post_each(album, ["photo-1"], self.root, lambda *a: settled.append(a),
                                           lambda: usable, cancelled)
                allowed = not cancelled.is_set() and usable and (row["app_here"] or row["working_on"])
                self.assertEqual(asked, ["photo-1"] if allowed else [])
                self.assertEqual(settled, [("photo-1", "no_file")] if allowed else [])
                self.assertEqual(code, "cancelled" if cancelled.is_set() else "not_sent")

    def test_the_handover_to_a_guests_passes(self) -> None:
        """_albums_read(): once a guest's sync has read the albums, with the app gone and none of its
        work going on, the passes go on as a guest's (_guest_passes_go_on) if the app's may, else the sync
        is cut short. With the app here, or its work going on, the passes are the app's own."""
        for row in table(**every("app_here", "working_on", "work_after_close", "user_paused", "clearing", "auth"),
                         sync_paused=BOTH, next_mode=(None, "incremental")):
            with self.subTest(**row):
                next_mode = row.pop("next_mode")
                self.given(**row, sync_owed=True, sync_running=True)
                self.srv._sync_next_mode = next_mode
                self.srv._sync_cancel.clear()
                self.srv._run_passes_left = False
                self.srv._albums_read()
                handed_over = not row["app_here"] and not row["working_on"]
                goes_on = may_go_on_today(**row)
                self.assertIs(self.srv._guest_passes_go_on, handed_over and goes_on)
                self.assertIs(self.srv._run_passes_left, handed_over and not goes_on)
                self.assertIs(self.srv._sync_cancel.is_set(), handed_over and not goes_on)
                self.assertIs(self.srv._sync_owed, next_mode is not None)

    def photos_to_read(self, *, reading: bool, cancelling: bool, queued: bool) -> None:
        """Sets what _photos_to_read() reads, but for given()'s sync_owed and sync_running."""
        self.srv._sync_reading, self.srv._sync_next_mode = reading, "incremental" if queued else None
        (self.srv._sync_cancel.set if cancelling else self.srv._sync_cancel.clear)()

    def test_whether_the_photos_are_to_be_read(self) -> None:
        """_photos_to_read(): by the running sync unless it is being cut short, by the one queued after it, or
        by the sync owed once the session opens. `status` says it as reading (#759)."""
        for row in table(**every("reading", "cancelling", "queued", "sync_owed", "sync_running")):
            with self.subTest(**row):
                self.given(sync_owed=row["sync_owed"], sync_running=row["sync_running"], auth=True)
                self.photos_to_read(reading=row["reading"], cancelling=row["cancelling"], queued=row["queued"])
                expected = ((row["reading"] and not row["cancelling"]) or row["queued"]
                            or (row["sync_owed"] and not row["sync_running"]))
                self.assertIs(self.srv._photos_to_read(), expected)
                self.assertIs(self.srv.report()["sync"]["reading"], expected)
        self.srv._sync_next_mode = None

    def test_why_a_guest_gets_no_sync(self) -> None:
        """_refuse_sync(): why a guest's sync_start (or a read) is turned away, in this order. The
        user's pause refuses; _resting, as _rest() leaves it, doesn't (#707). A sync that reads the photos'
        changes, or is to, is joined however recent the last (#759): one queued behind a pass, or owed."""
        for row in table(**every("clearing", "stopped", "user_paused", "auth", "reading", "cancelling", "queued",
                                 "sync_owed", "recent"),
                         sync_paused=BOTH, auth_state=("offline", "session_expired", None)):
            with self.subTest(**row):
                stopped, reading, cancelling, queued, recent, state = (row.pop(k) for k in (
                    "stopped", "reading", "cancelling", "queued", "recent", "auth_state"))
                self.given(**row, sync_running=not row["sync_owed"])  # owed and running: as reading says
                self.srv._stopped = stopped
                self.photos_to_read(reading=reading, cancelling=cancelling, queued=queued)
                self.srv._auth_state = None if state is None else {"state": state}
                with patch.object(self.srv.db, "synced_within", lambda _seconds: recent):
                    reason = self.srv._refuse_sync(300)
                if row["clearing"]:
                    expected = "removing"
                elif stopped:
                    expected = "stopped"
                elif row["user_paused"]:
                    expected = "paused"
                elif not row["auth"]:
                    expected = "offline" if state in ("offline", None) else "sign_in"
                elif (reading and not cancelling) or queued or row["sync_owed"]:
                    expected = ""
                else:
                    expected = "recent" if recent else ""
                self.assertEqual(reason, expected)
        self.srv._sync_next_mode = None

    def test_a_library_being_removed_turns_guests_away(self) -> None:
        self.given(auth=True)
        self.srv._removal_marker.write_text("")
        self.assertEqual(self.srv._refuse_sync(0), "removing")

    def test_a_guest_asks_for_a_sync(self) -> None:
        """_sync_for_guest(): what a guest's sync_start (asker) or a read (None) leaves set. The sync is
        owed if it starts, or the read resumes the session for it; then, with the app gone, the
        guest's setting becomes _work_after_close."""
        starts: list[str] = []
        sign_ins: list[bool] = []
        answers: list[tuple[list[Any], str]] = []
        self.replace(self.srv, "_start_sign_in", lambda *args: sign_ins.append(True))
        self.replace(self.srv, "_answer_askers", lambda askers, reason="": answers.append((askers, reason)))
        self.replace(self.srv.db, "synced_within", lambda _seconds: False)
        for row in table(asker=(("guest", 7), None), reason=("", "paused", "offline"), starts=BOTH,
                         app_here=BOTH, work_after_close=BOTH):
            with self.subTest(**row):
                asker, reason, start_ok, says = row["asker"], row["reason"], row["starts"], row["work_after_close"]
                self.given(app_here=row["app_here"], work_after_close=not says, auth=True)
                self.srv._sync_askers = []
                starts.clear(), sign_ins.clear(), answers.clear()
                with patch.object(self.srv, "_refuse_sync", lambda _u: reason), \
                        patch.object(self.srv, "_start_sync_locked",
                                     lambda **kwargs: (starts.append(kwargs["why"]), start_ok)[1]):
                    self.srv._sync_for_guest(asker, 300, says)
                refused = reason or ("" if start_ok else "sign_in")
                resume = asker is None and refused == "offline"
                owed = not refused or resume
                self.assertEqual(starts, [] if reason else ["guest" if asker else "read"])
                self.assertIs(self.srv._sync_owed, owed)
                self.assertIs(self.srv._work_after_close, says if owed and not row["app_here"] else not says)
                self.assertEqual(self.srv._sync_askers, [asker] if asker and not refused else [])
                self.assertEqual(answers, [([asker], refused)] if asker and refused else [])
                self.assertEqual(sign_ins, [True] if resume else [])

    def test_a_sync_after_an_upload(self) -> None:
        """_sync_after_upload(): a sync to read back an upload or a post starts, or is queued after the
        running one, unless syncing is paused, by the user or by _rest()."""
        starts: list[dict[str, Any]] = []
        self.replace(self.srv, "_start_sync_locked", lambda **kwargs: starts.append(kwargs) or True)
        for row in table(sync_paused=BOTH, session=BOTH, sync_running=BOTH, cancelling=BOTH):
            with self.subTest(**row):
                session, cancelling = row.pop("session"), row.pop("cancelling")
                self.given(**row, app_here=False, auth=True)
                self.srv._api = object() if session else None
                self.srv._sync_next_mode = None
                (self.srv._sync_cancel.set if cancelling else self.srv._sync_cancel.clear)()
                starts.clear()
                self.srv._sync_after_upload()
                held = row["sync_paused"] or not session
                queued = not held and row["sync_running"] and not cancelling
                self.assertEqual(self.srv._sync_next_mode, "incremental" if queued else None)
                self.assertEqual(starts, [{"mode": "incremental", "why": "upload", "trigger": "manual"}] if not held and not queued else [])
        self.srv._api = None

    def test_an_owed_sync_after_a_sign_in(self) -> None:
        """_go_on_with_owed_sync(): a sync a guest is owed starts once the session opens; anything else
        drops it, and the hub hears that it settled. Neither pause is read: it was owed."""
        starts: list[str] = []
        notes: list[str] = []
        self.replace(self.srv, "_note_attempt", lambda came_to: notes.append(came_to))
        for row in table(sync_owed=BOTH, state=("authenticated", "offline", "needs_login"), starts=BOTH,
                         stopped=BOTH, sync_paused=BOTH, user_paused=BOTH):
            with self.subTest(**row):
                state, start_ok, stopped = row.pop("state"), row.pop("starts"), row.pop("stopped")
                self.given(**row)
                self.srv._stopped = stopped
                starts.clear(), notes.clear()
                with patch.object(self.srv, "_start_sync_locked",
                                  lambda **kwargs: (starts.append(kwargs["why"]), start_ok)[1]):
                    self.srv._go_on_with_owed_sync(state)
                owed = row["sync_owed"]
                started = owed and state == "authenticated" and start_ok
                self.assertEqual(starts, ["owed"] if owed and state == "authenticated" else [])
                self.assertIs(self.srv._sync_owed, started)
                self.assertEqual(notes, ["offline"] if owed and state == "offline" and not stopped else [])
                self.assertEqual(self.settled, [True] if owed and not started else [])

    def test_a_refused_session_ends_the_work(self) -> None:
        """_report_refused(): iCloud refused the open session. It is told as ended (_emit_auth_state:
        no longer usable, the sign-in noted, a guest's owed sync dropped), and whatever went on without
        the app rests, a guest's passes included (their sync stops; _rest() leaves _guest_passes_go_on to its
        end). A session a newer sign-in has replaced only stops being usable. Only _emit is a stand-in."""
        emitted: list[tuple[str, str | None]] = []
        self.replace(self.srv, "_emit", lambda payload, clients=None: emitted.append((payload["event"],
                                                                                      payload.get("state"))))
        marker = self.srv._sign_in_marker
        api, guard = object(), object()
        for row in table(session=("open", "replaced by a sign-in", "closed"),
                         **every("working_on", "guest_passes", "auth", "sync_owed")):
            with self.subTest(**row):
                session = row.pop("session")
                self.given(**row)
                self.srv._api = object() if session == "closed" else api
                self.srv._api_guard = guard
                self.srv._session_guard = guard if session == "open" else object()
                self.srv._auth_state = None
                marker.unlink(missing_ok=True)
                emitted.clear()
                before = self.flags()
                ended = self.srv._report_refused((api, guard), PyiCloudPCSTimeoutException("refused"))
                is_open = session == "open"
                rests = is_open and (row["working_on"] or row["guest_passes"])
                drops_owed = is_open and row["sync_owed"]
                self.assertIs(ended, is_open)
                self.assertEqual(self.flags(), {**before, **({"working_on": False, "sync_paused": True} if rests else {}),
                                                **({"sync_owed": False} if drops_owed else {})})
                self.assertEqual(self.stops, [True] if rests else [])
                unusable = is_open or (session == "replaced by a sign-in" and row["auth"])
                self.assertEqual(self.settled, [True] * (drops_owed + unusable))  # a change under way may be all that is left
                self.assertIs(self.srv._auth_ready.is_set(), row["auth"] and not unusable)
                self.assertEqual((self.srv._auth_state or {}).get("state"), "adp_blocked" if is_open else None)
                self.assertEqual(marker.read_text() if marker.exists() else None, "adp_blocked" if is_open else None)
                expected = ([("auth_state", "adp_blocked"), ("capabilities", None)] if is_open
                            else [("capabilities", None)] if unusable else [])
                self.assertEqual(emitted, expected)
        self.srv._api = self.srv._api_guard = self.srv._session_guard = None

    def test_may_start_a_sync(self) -> None:
        """_start_sync_locked(), the one place a sync starts: never without a session. A running sync
        takes the request as its own, and queues a run after it only when it is being cut short, is only
        backfilling, or a guest asks after it has read the photos' changes (in full if either was full).
        Otherwise a run starts, reading. Neither pause is read: the callers look at them. Only the
        sync's thread is a stand-in, made and started but never run."""
        for row in table(**every("session", "sync_running", "reading", "backfilling", "cancelling", "for_guest",
                                 "user_paused"), mode=("incremental", "full"), queued=(None, "incremental", "full")):
            with self.subTest(**row):
                self.given(user_paused=row["user_paused"], sync_running=row["sync_running"], auth=True)
                srv = self.srv
                srv._api = object() if row["session"] else None
                srv._sync_reading, srv._sync_backfilling = row["reading"], row["backfilling"]
                (srv._sync_cancel.set if row["cancelling"] else srv._sync_cancel.clear)()
                srv._sync_next_mode, srv._sync_why, srv._sync_changes = row["queued"], "before", [3, 4]
                self.threads.made.clear()
                with self.no_threads():
                    started = srv._start_sync_locked(mode=row["mode"], for_guest=row["for_guest"], why="asked")
                state = {"running": srv._sync_running, "reading": srv._sync_reading, "queued": srv._sync_next_mode,
                         "cancelling": srv._sync_cancel.is_set(), "why": srv._sync_why, "changes": srv._sync_changes,
                         "threads": [(t.target, t.args, t.started) for t in self.threads.made]}
                unchanged = {"running": row["sync_running"], "reading": row["reading"], "queued": row["queued"],
                             "cancelling": row["cancelling"], "why": "before", "changes": [3, 4], "threads": []}
                if not row["session"]:
                    self.assertIs(started, False)
                    self.assertEqual(state, unchanged)
                elif row["sync_running"]:
                    self.assertIs(started, True)
                    queues = (row["cancelling"] or row["backfilling"]
                              or (row["for_guest"] and not row["reading"]))
                    full = "full" in (row["mode"], row["queued"])
                    self.assertEqual(state, {**unchanged, **({"queued": "full" if full else row["mode"]}
                                                             if queues else {})})
                else:
                    self.assertIs(started, True)
                    self.assertEqual(state, {**unchanged, "running": True, "reading": True, "cancelling": False,
                                             "why": "asked", "changes": [0, 0],
                                             "threads": [(srv._sync_loop, (row["mode"],), True)]})
        self.srv._api = None
        self.srv._sync_running = False

    def test_a_sync_runs_again_under_a_new_session(self) -> None:
        """_sync_until_done(): after a run, the queued run follows, paused or not. A run whose session a
        sign-in replaced runs again under the new one (in full if a full run was cut short), unless
        paused: by the user, or by _rest() when the app left with nothing to go on (_resting). No run
        follows one during which the session was refused: the sign-in's sync is the next."""
        current, old = (object(), object()), (object(), object())
        runs: list[str] = []
        first: dict[str, Any] = {}

        def run(mode: str) -> None:  # stands in for _run_sync: one run, which changes what the row says
            runs.append(mode)
            self.srv._sync_session = old if len(runs) == 1 and first["replaced"] else current
            self.srv._sync_reading = False
            if len(runs) == 1:
                if first["cut_short"]:
                    self.srv._sync_cancel.set()
                if first["refused"]:
                    self.srv._auth_ready.clear()
                self.srv._sync_next_mode = first["queued"]

        self.replace(self.srv, "_run_sync", run)
        for row in table(paused=(("none", False, False), ("user", True, True), ("rest", True, False)),
                         replaced=BOTH, cut_short=BOTH, queued=(None, "incremental"), refused=BOTH):
            with self.subTest(**row):
                _name, sync_paused, user_paused = row["paused"]
                self.given(sync_paused=sync_paused, user_paused=user_paused, auth=True, sync_running=True,
                           sync_owed=True, guest_passes=True)
                self.srv._api, self.srv._api_guard = current
                self.srv._sync_cancel.clear()
                first.update(row)
                runs.clear()
                self.srv._sync_until_done("full")
                next_mode = row["queued"]
                if row["replaced"] and not sync_paused:
                    rerun = "full" if row["cut_short"] else "incremental"
                    next_mode = "full" if "full" in (rerun, next_mode) else rerun
                if row["refused"]:
                    next_mode = None
                # #728: looks wrong: in the "rest" rows, _rest()'s pause (the app left with nothing to go
                # on) keeps a guest's sync from running again under the new session, though that pause
                # is meant to stop no guest's sync (#707), and _refuse_sync() doesn't read it.
                self.assertEqual(runs, ["full"] + ([next_mode] if next_mode else []))
                self.assertEqual((self.srv._sync_running, self.srv._sync_owed, self.srv._guest_passes_go_on),
                                 (False, False, False))
        self.srv._api = self.srv._api_guard = None

    # --- The two pauses, each on its own (#728) ---------------------------------------------------

    def pauses(self, user_paused: bool, resting: bool, **row: Any) -> None:
        """A row of given() with both pauses set as they are named, which given() can't: it never
        rests a server the user has paused."""
        self.given(user_paused=user_paused, **row)
        self.srv._resting = resting

    def pause_flags(self) -> tuple[bool, bool]:
        return self.srv._user_paused, self.srv._resting

    def test_what_sets_each_pause(self) -> None:
        """Each pause on its own: _rest() sets only _resting; the app's hello sets _user_paused as it
        says and clears _resting; sync_start clears both; sync_stop sets only _user_paused; the app
        leaving with nothing to go on rests, whatever the user's pause."""
        self.replace(self.srv._uploader, "announce", lambda: None)
        self.replace(self.srv._uploader, "kick", lambda: None)
        self.replace(self.srv, "_start_sync", lambda **kwargs: None)
        self.srv._swept = True  # no sweep thread
        for user_paused, resting in itertools.product(BOTH, BOTH):
            with self.subTest("_rest()", user_paused=user_paused, resting=resting):
                self.pauses(user_paused, resting)
                self.srv._rest()
                self.assertEqual(self.pause_flags(), (user_paused, True))
            for says in BOTH:
                with self.subTest("hello", user_paused=user_paused, resting=resting, says=says):
                    self.pauses(user_paused, resting)
                    self.app_says("hello", protocol=15, sync_paused=says)
                    self.assertEqual(self.pause_flags(), (says, False))
            with self.subTest("sync_start", user_paused=user_paused, resting=resting):
                self.pauses(user_paused, resting, app_here=True)
                self.app_says("sync_start")
                self.assertEqual(self.pause_flags(), (False, False))
            with self.subTest("sync_stop", user_paused=user_paused, resting=resting):
                self.pauses(user_paused, resting, app_here=True)
                self.app_says("sync_stop")
                self.assertEqual(self.pause_flags(), (True, resting))
            for uploading in BOTH:  # setting on and signed in: only the user's pause keeps the work from going on
                with self.subTest("the app leaving", user_paused=user_paused, resting=resting, uploading=uploading):
                    self.pauses(user_paused, resting, app_here=True, work_after_close=True, auth=True,
                                uploading=uploading)
                    self.srv.client_left(None)
                    goes_on = uploading and not user_paused
                    self.assertEqual(self.pause_flags(), (user_paused, resting or not goes_on))

    def test_either_pause_holds_a_sync_that_starts_by_itself(self) -> None:
        """A sync after an upload, _start_sync(unless_paused=True) and a rerun under a new session all
        wait while either pause is set, and only then."""
        starts: list[str] = []
        self.replace(self.srv, "_start_sync_locked", lambda **kwargs: starts.append(kwargs["why"]) or True)
        current, old = (object(), object()), (object(), object())
        runs: list[str] = []

        def run(mode: str) -> None:  # stands in for _run_sync: the first run's session is replaced
            runs.append(mode)
            self.srv._sync_session = old if len(runs) == 1 else current
            self.srv._sync_reading = False

        for user_paused, resting in itertools.product(BOTH, BOTH):
            held = user_paused or resting
            with self.subTest("a sync after an upload", user_paused=user_paused, resting=resting):
                self.pauses(user_paused, resting, auth=True)
                self.srv._api = object()
                starts.clear()
                self.srv._sync_after_upload()
                self.assertEqual(starts, [] if held else ["upload"])
            with self.subTest("_start_sync(unless_paused=True)", user_paused=user_paused, resting=resting):
                self.pauses(user_paused, resting, auth=True)
                starts.clear()
                self.srv._start_sync(mode="incremental", unless_paused=True, why="asked")
                self.srv._start_sync(mode="incremental", why="app")  # not unless_paused: always
                self.assertEqual(starts, ["app"] if held else ["asked", "app"])
            with self.subTest("a rerun under a new session", user_paused=user_paused, resting=resting):
                self.pauses(user_paused, resting, auth=True, sync_running=True)
                self.srv._api, self.srv._api_guard = current
                self.srv._sync_cancel.clear()
                self.srv._sync_next_mode = None
                runs.clear()
                with patch.object(self.srv, "_run_sync", run):
                    self.srv._sync_until_done("incremental")
                self.assertEqual(runs, ["incremental"] if held else ["incremental", "incremental"])
        self.srv._api = self.srv._api_guard = None

    def test_a_paused_hello_never_shows_neither_pause(self) -> None:
        """The app's hello sets both pauses in one hold of _state_lock, where a sync after an upload and
        a rerun read them: a paused app that comes back after _rest() is never seen unpaused between.
        Each write of either pause is recorded with the hold of the lock it happened in, if any."""
        self.replace(self.srv._uploader, "announce", lambda: None)
        self.replace(self.srv._uploader, "kick", lambda: None)
        self.srv._swept = True  # no sweep thread
        self.pauses(False, True)
        lock, writes = HoldCountingLock(), []

        class Recording(type(self.srv)):
            def __setattr__(self, name: str, value: Any) -> None:
                if name in ("_user_paused", "_resting"):
                    writes.append((name, value, lock.hold))
                super().__setattr__(name, value)
        self.replace(self.srv, "_state_lock", lock)
        self.srv.__class__ = Recording
        self.addCleanup(setattr, self.srv, "__class__", SyncServer)
        self.app_says("hello", protocol=15, sync_paused=True)
        self.assertEqual({(name, value) for name, value, _hold in writes}, {("_user_paused", True), ("_resting", False)})
        holds = {hold for *_write, hold in writes}
        self.assertEqual(len(holds), 1, writes)  # one hold for both, so no reader comes in between
        self.assertIsNotNone(holds.pop(), writes)  # and under the lock
        self.assertEqual(self.pause_flags(), (True, False))
        self.assertIs(self.srv._app_here, True)


class HoldCountingLock:
    """A lock that says which of its holds is under way: ``hold`` is its number, or None while free."""

    def __init__(self) -> None:
        self._lock, self._holds, self.hold = threading.Lock(), 0, None

    def acquire(self, *args: Any, **kwargs: Any) -> bool:
        got = self._lock.acquire(*args, **kwargs)
        if got:
            self._holds += 1
            self.hold = self._holds
        return got

    def release(self) -> None:
        self.hold = None
        self._lock.release()

    def locked(self) -> bool:
        return self._lock.locked()

    def __enter__(self) -> bool:
        return self.acquire()

    def __exit__(self, *_exc: Any) -> None:
        self.release()

if __name__ == "__main__":
    unittest.main()
