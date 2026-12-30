"""A sync that a command asks for (#621): real `serve` processes and the server they start, as in
test_shared_server.py. How long ago the last one was is written into the catalog, never waited for."""

from __future__ import annotations

import json
import os
import queue
import select
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone
from scale_harness import make_server
from test_after_close import WorkCase
from test_shared_server import GUARD_SEC, Client

from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.db import LAST_SYNC_KEY

INTERVAL = 300


class GuestSyncTests(WorkCase):
    def setUp(self) -> None:
        super().setUp()
        self.synced(ago=INTERVAL + 60)

    def synced(self, *, ago: float) -> None:
        self.change("UPDATE sync_zones SET last_sync_epoch_ms = ? WHERE zone_name = ?",
                    int((time.time() - ago) * 1000), LAST_SYNC_KEY)

    def last_sync(self) -> int:
        return self.rows(f"SELECT last_sync_epoch_ms FROM sync_zones WHERE zone_name = '{LAST_SYNC_KEY}'")[0][0]

    def ask_sync(self, guest: Client, id: int = 7) -> Client:
        guest.send("sync_start", id=id, unless_within=INTERVAL)
        return guest

    def answer(self, guest: Client, id: int = 7) -> dict[str, Any]:
        guest.wait("sync_ended", id=id)
        guest.settle()
        answer, = guest.got("sync_ended", id=id)
        return answer

    def asked(self, **fields: Any) -> dict[str, Any]:
        """What a new guest gets."""
        guest = self.guest().sign_in()
        self.ask_sync(guest)
        answer = self.answer(guest)
        guest.end()
        return answer

    def held(self) -> Client:
        """A guest whose sync is under way."""
        self.hold_sync.write_text("changes")
        guest = self.ask_sync(self.guest().sign_in())
        self.wait_until(lambda: "changes" in " ".join(self.journal("request")), "the sync's request")
        return guest

    # --- One sync ----------------------------------------------------------------------------

    def test_a_sync_ends_with_the_answer_and_then_the_server(self) -> None:
        before = self.last_sync()
        guest = self.ask_sync(self.guest().sign_in())
        self.assertEqual(self.answer(guest), {"event": "sync_ended", "id": 7, "ok": True, "reason": "",
                                              "changed": 3, "deleted": 0})
        self.assertEqual(self.count(), 123)
        self.assertGreater(self.last_sync(), before)
        self.assertLessEqual({e["event"] for e in guest.events},
                             {"hello", "error", "auth_state", "sync_ended"})
        server, = self.servers()
        guest.end()
        self.assert_gone(server)
        self.assertEqual(self.journal("sync"), ["incremental"])
        self.assertEqual(self.journal("download"), [])

    def test_the_time_is_that_of_a_sync_that_found_nothing_too(self) -> None:
        self.zone()
        before = self.last_sync()
        self.assertEqual(self.asked()["changed"], 0)
        self.assertGreater(self.last_sync(), before)

    def test_none_so_soon_after_the_last_one(self) -> None:
        self.synced(ago=INTERVAL - 60)
        before = self.last_sync()
        self.assertEqual(self.asked(), {"event": "sync_ended", "id": 7, "ok": False, "reason": "recent"})
        self.assertEqual((self.journal("sync"), self.last_sync()), ([], before))
        self.synced(ago=-3600)  # the clock was set back
        self.assertTrue(self.asked()["ok"])

    def test_the_apps_syncs_count(self) -> None:
        app = self.open()
        app.send("sync_start", mode="incremental")
        app.wait("sync_progress", phase="idle")
        self.assertEqual(self.asked()["reason"], "recent")
        self.assertEqual(self.journal("sync"), ["incremental"])

    def test_two_that_ask_share_one(self) -> None:
        first = self.held()
        second = self.ask_sync(self.guest().sign_in(), id=9)
        second.settle()
        self.hold_sync.unlink()
        self.assertTrue(self.answer(first)["ok"] and self.answer(second, 9)["ok"])
        self.assertEqual(self.journal("sync"), ["incremental"])

    def test_one_that_still_reads_is_joined_however_recent_the_last(self) -> None:
        self.synced(ago=INTERVAL - 60)
        self.syncing()
        guest = self.ask_sync(self.guest().sign_in())
        guest.settle()
        self.hold_sync.unlink()
        self.assertEqual((self.answer(guest)["ok"], self.count()), (True, 123))
        self.assertEqual(self.journal("sync"), ["incremental"])

    def test_the_app_hears_of_it(self) -> None:
        app = self.open()
        guest = self.held()
        app.wait("sync_progress", phase="changes")
        self.hold_sync.unlink()
        self.answer(guest)
        app.wait("sync_progress", phase="idle")
        self.assertEqual(app.got("sync_ended"), [])

    # --- Whose it is -------------------------------------------------------------------------

    def test_it_goes_on_without_its_guest_and_then_the_server_is_gone(self) -> None:
        self.held().end()
        server, = self.servers()
        self.assertTrue(self.ask("status")["sync"]["running"])
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual((self.count(), self.journal("sync")), (123, ["incremental"]))

    def test_it_goes_on_while_others_come_and_go(self) -> None:
        for name in ("guest", "app"):
            with self.subTest(name):
                self.synced(ago=INTERVAL + 60)
                other = self.guest().sign_in() if name == "guest" else self.open(work_after_close=False)
                before = self.last_sync()
                self.held().end()
                other.end()
                server = self.servers()[-1]
                self.hold_sync.unlink()
                self.assert_gone(server)
                self.assertGreater(self.last_sync(), before)

    def test_the_app_ends_one_whose_guest_has_left(self) -> None:
        """The server doesn't stay for it, although its request is still held."""
        ways: dict[str, Callable[[], Client]] = {
            "paused": lambda: self.open(sync_paused=True),
            "signed out": lambda: self.sign_out(), "removed": lambda: self.sign_out(remove_library=True)}
        for name, way in ways.items():
            with self.subTest(name):
                (self.root / "journal").unlink(missing_ok=True)
                self.held().end()
                app = way()
                app.settle()
                server, = self.servers()
                app.end()
                self.assert_gone(server)
                self.assertEqual((len(self.journal("sync")), self.attempt()), (1, ""))
                if name == "signed out":
                    app = self.app().start()
                    app.send("auth_login", apple_id="alice@example.com", password="pw")
                    app.wait("auth_state", state="authenticated")
                    app.end()

    def sign_out(self, **fields: Any) -> Client:
        app = self.open()
        app.send("sign_out", **fields)
        app.wait("auth_state", state="needs_login")
        return app

    # --- For a read, which waits for nothing ---------------------------------------------------

    def read_asks(self, *more: str, **env: str) -> subprocess.Popen:
        return subprocess.Popen(
            [sys.executable, "-m", "chitra_sync.cli", "sync", "--db", str(self.db), "--cache-dir", str(self.root / "cache"),
             "--session-dir", str(self.sessions), "--unless-within", str(INTERVAL), *more],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env={**self.env, **env})

    def left(self, *asked: subprocess.Popen) -> None:
        for process in asked:
            self.assertEqual((process.communicate(timeout=GUARD_SEC)[0], process.returncode), (b"", 0))

    def all_end(self) -> None:
        for server in self.servers():
            self.assert_gone(server)

    def test_a_read_has_one_made_by_a_server_that_needs_no_client(self) -> None:
        self.hold_sync.write_text("changes")
        self.left(self.read_asks())
        self.wait_until(lambda: self.journal("request"), "the sync's request")
        self.hold_sync.unlink()
        self.all_end()
        self.assertEqual((self.count(), self.journal("sync"), len(self.journal("server"))), (123, ["incremental"], 1))
        self.assertEqual(self.attempt(), "")
        self.left(self.read_asks())  # one that comes late
        self.all_end()
        self.assertEqual((len(self.journal("sync")), len(self.journal("session"))), (1, 1))

    def test_a_read_that_records_has_the_server_record_its_sync(self) -> None:
        """diagnostics.record reaches a server that a command started, with no window: `sync --record`."""
        self.left(self.read_asks("--record"))
        self.all_end()
        lines = self.recorded()
        self.assertEqual([e["proc"] for e in lines if e["ev"] == "session"], ["sync"])
        servers = [(e["what"], e.get("kind") or e.get("why")) for e in lines if e["ev"] == "server"]
        self.assertEqual((servers[0], servers[-1]), (("start", None), ("exit", "done")))
        self.assertIn(("client", "read"), servers)
        (run,) = [e for e in lines if e["ev"] == "run" and e["phase"] == "end"]
        # Owed to the read until the saved session was resumed; the app's passes were left, as nobody is there.
        self.assertEqual((run["why"], run["window"], run["outcome"]), ("owed", False, "read_only"))
        self.assertGreater(run["seen"], 0)
        self.assertEqual(lines[-1]["ev"], "quit")

    def recorded(self) -> list[dict[str, Any]]:
        folder = self.root / "recording"
        return [json.loads(line) for f in sorted(folder.glob("*.jsonl")) for line in f.read_text().splitlines()]

    def test_the_clients_already_here_when_recording_starts_are_recorded(self) -> None:
        """The first client is welcomed before its hello turns recording on; a guest comes after."""
        app = self.app().start(record=True)
        guest = self.guest().start()
        guest.end()
        app.end()
        self.all_end()
        clients = [(e["what"], e.get("kind"), e.get("clients")) for e in self.recorded()
                   if e["ev"] == "server" and e["what"] in ("client", "left")]
        self.assertEqual(clients, [("client", "app", 1), ("client", "guest", 2), ("left", "guest", 1),
                                   ("left", "app", 0)])

    def test_reads_at_the_same_time_make_one(self) -> None:
        self.hang.touch()
        asked = [self.read_asks() for _ in range(3)]
        self.left(*asked)
        self.assertTrue(self.ask("status")["sync"]["running"])  # as good as
        self.hang.unlink()
        self.all_end()
        self.assertEqual((self.journal("sync"), len(self.journal("session")), len(self.journal("server"))),
                         (["incremental"], 1, 1))

    def test_a_read_joins_the_resume_of_a_client(self) -> None:
        self.hang.touch()
        app = self.app().start(work_after_close=True)
        app.send("auth_resume")
        self.wait_until(lambda: self.journal("session"), "the resume to ask iCloud")
        self.left(self.read_asks())
        app.end()
        self.hang.unlink()
        self.all_end()
        self.assertEqual((self.count(), len(self.journal("session")), len(self.journal("server"))), (123, 1, 1))

    def test_a_read_is_told_whether_one_runs(self) -> None:
        guest = self.guest().sign_in()
        self.hold_sync.write_text("changes")
        ask = {"unless_within": INTERVAL, "db": os.path.realpath(self.db),
               "cache_dir": os.path.realpath(self.root / "cache"), "session_dir": os.path.realpath(self.sessions)}
        self.assertEqual(self.ask("sync", **ask), {"sync": "started"})
        self.wait_until(lambda: self.ask("status")["sync"]["running"], "the sync")
        self.assertEqual(self.ask("sync", **ask), {"sync": "running"})
        self.hold_sync.unlink()
        self.wait_until(lambda: not self.ask("status")["sync"]["running"], "the sync's end")
        self.assertEqual(self.journal("sync"), ["incremental"])
        guest.settle()

    def test_a_read_of_another_build_retires_the_server(self) -> None:
        guest = self.guest().sign_in()
        (self.root / "build").write_text("new")  # Chitra was updated
        self.left(self.read_asks())
        self.assertEqual(guest.exit_code(), 0)
        self.all_end()
        self.assertEqual((self.count(), len(self.journal("server"))), (123, 2))

    def test_a_session_that_cannot_be_resumed_leaves_word_and_makes_none(self) -> None:
        for state, left in (("down", ("offline", "")), ("expired", ("", "session_expired"))):
            with self.subTest(state):
                (self.root / state).touch()
                self.left(self.read_asks())
                self.all_end()
                marker = self.db.with_name("sign-in-needed")
                self.assertEqual((self.attempt(), marker.read_text() if marker.exists() else ""), left)
                (self.root / state).unlink()
                self.db.with_name("sync-attempt").unlink(missing_ok=True)
        sessions = self.journal("session")
        self.left(self.read_asks())  # one that looked before the marker was there
        self.all_end()
        self.assertEqual((self.journal("session"), self.journal("sync")), (sessions, []))

    # --- `chitra stop` -------------------------------------------------------------------------

    def test_stopping_one_is_no_failure(self) -> None:
        guest = self.held()
        server, = self.servers()
        self.ask("stop")
        self.assertEqual(self.answer_at_the_end(guest)["reason"], "stopped")
        self.assert_gone(server)
        self.assertEqual((self.count(), self.attempt()), (120, "stopped"))
        self.hold_sync.unlink()
        self.assertTrue(self.asked()["ok"])  # whoever asks for one gets it
        self.assertEqual(self.attempt(), "")

    def answer_at_the_end(self, guest: Client) -> dict[str, Any]:
        guest.exit_code()
        answer, = guest.got("sync_ended")
        return answer

    def test_stopping_the_resume_for_one(self) -> None:
        self.hang.touch()
        self.left(self.read_asks())
        self.wait_until(lambda: self.journal("session"), "the resume to ask iCloud")
        self.ask("stop")
        self.all_end()
        self.assertEqual(self.attempt(), "stopped")

    # --- A main thread that is busy as the last client leaves ------------------------------------

    def busy(self, *commands: dict[str, Any], **hello: Any) -> socket.socket:
        """An app whose last commands wait behind one that takes long. It has left."""
        app = self.connect("app", db=os.path.realpath(self.db),
                           cache_dir=os.path.realpath(self.root / "cache"), session_dir=os.path.realpath(self.sessions))
        self.hold_command = self.root / "hold_command"
        self.hold_command.touch()
        for n, command in enumerate(({"cmd": "hello", **hello}, {"cmd": "auth_resume"})):
            app.sendall(json.dumps({"id": n, **command}).encode() + b"\n")
        with app.makefile("rb") as events:
            while b'"authenticated"' not in (line := events.readline()):
                self.assertTrue(line)
        for command in (*commands, {"cmd": "busy"}):
            app.sendall(json.dumps(command).encode() + b"\n")
        self.wait_journal("busy", "now")
        return app

    def let_go(self, client: socket.socket) -> None:
        """It leaves, and the server says goodbye although the main thread is still busy."""
        client.shutdown(socket.SHUT_WR)
        with client.makefile("rb") as events:
            self.assertEqual(events.readlines()[-1], b"=0\n")
        self.assertTrue(self.hold_command.exists())

    def test_work_goes_on_although_the_last_client_left_during_a_long_command(self) -> None:
        self.env["FAKE_HUB"] = json.dumps({"EXIT_SEC": 0.2})
        self.guest().start()  # starts the server
        self.hold_sync.write_text("changes")
        app = self.busy({"cmd": "sync_start", "mode": "incremental"}, work_after_close=True)
        self.clients[0].end()
        self.let_go(app)
        server, = self.servers()
        self.assertTrue(self.ask("status")["sync"]["running"])
        self.hold_command.unlink()
        self.wait_until(lambda: "go on" in self.log(), "the app's end")
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual(self.count(), 123)

    def test_a_sync_asked_for_during_a_long_command_is_made(self) -> None:
        self.env["FAKE_HUB"] = json.dumps({"EXIT_SEC": 0.2})
        self.guest().start()
        app = self.busy(work_after_close=False)
        self.left(self.read_asks())
        self.clients[0].end()
        self.let_go(app)
        self.hold_command.unlink()
        self.all_end()
        self.assertEqual((self.count(), len(self.journal("server"))), (123, 1))

    def test_a_change_the_user_made_during_a_long_command_is_made(self) -> None:
        """#784: not dropped with the commands that nobody waits for any more."""
        self.env["FAKE_HUB"] = json.dumps({"EXIT_SEC": 0.2})
        self.guest().start()
        app = self.busy(icloud_writes=True)
        app.sendall(json.dumps({"cmd": "set_favorite", "source_id": "icloud", "asset_ids": [self.a],
                                "favorite": True}).encode() + b"\n")
        self.clients[0].end()
        self.let_go(app)
        self.hold_command.unlink()
        self.all_end()
        self.assertEqual((len(self.journal("write")), len(self.journal("server"))), (1, 1))
        self.assertEqual(self.rows(f"SELECT is_favorite FROM assets WHERE asset_id = '{self.a}'"), [(1,)])

    def test_an_app_is_welcomed_once_the_last_ones_end_was_dealt_with(self) -> None:
        self.guest().start()
        last = self.busy(work_after_close=True)
        last.close()
        app = self.connect("app", db=os.path.realpath(self.db),
                           cache_dir=os.path.realpath(self.root / "cache"), session_dir=os.path.realpath(self.sessions))
        self.ask("status")  # which the server reads after that
        self.assertEqual(select.select([app], [], [], 0)[0], [])
        self.hold_command.unlink()
        with app.makefile("rb") as events:
            self.assertEqual(events.readline(), b"welcome\n")

    def test_a_main_thread_that_never_comes_back_does_not_keep_the_server(self) -> None:
        self.env["FAKE_HUB"] = json.dumps({"EXIT_SEC": 0.2})
        self.guest().start()
        app = self.busy(work_after_close=True)  # with nothing to go on with
        self.clients[0].end()
        self.let_go(app)
        self.all_end()
        self.assertTrue(self.hold_command.exists())

    # --- Whose it is, with the app -------------------------------------------------------------

    def test_the_apps_sync_goes_on_for_a_guest_that_asked(self) -> None:
        app = self.syncing(work_after_close=False)
        guest = self.ask_sync(self.guest().sign_in())
        guest.settle()
        app.end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        guest.settle()
        self.hold_sync.unlink()
        self.assertTrue(self.answer(guest)["ok"])
        self.assertEqual(self.count(), 123)

    # --- Not now -----------------------------------------------------------------------------

    def test_none_while_the_app_paused_updates(self) -> None:
        app = self.open(sync_paused=True)
        self.assertEqual(self.asked()["reason"], "paused")
        app.send("sync_start", mode="incremental")
        app.wait("sync_progress", phase="idle")
        app.send("sync_stop")
        app.settle()
        self.synced(ago=INTERVAL + 60)
        self.assertEqual(self.asked()["reason"], "paused")
        self.assertEqual(self.journal("sync"), ["incremental"])

    def test_pausing_answers_who_waits(self) -> None:
        guest = self.held()
        app = self.open(sync_paused=True)
        app.settle()
        self.hold_sync.unlink()
        self.assertEqual(self.answer(guest)["reason"], "paused")
        self.assertEqual(self.count(), 120)

    def test_signing_out_answers_who_waits(self) -> None:
        for reason, removes in (("sign_in", False), ("removing", True)):
            with self.subTest(reason):
                guest = self.held()  # and its request stays under way
                app = self.open()
                app.send("sign_out", remove_library=removes)
                self.assertEqual(self.answer(guest)["reason"], reason)
                self.hold_sync.unlink()
                app.wait("auth_state", state="needs_login")
                if not removes:
                    app.send("auth_login", apple_id="alice@example.com", password="pw")
                    while len(app.got("auth_state", state="authenticated")) < 2:  # the first was that of open()
                        self.assertTrue(app.read(), app.events)
                for client in (guest, app):
                    client.end()
                for server in self.servers():
                    self.assert_gone(server)
                self.assertEqual(len(guest.got("sync_ended")), 1)
                (self.root / "journal").unlink()

    def test_the_apps_end_pauses_nothing(self) -> None:
        guest = self.guest().sign_in()
        self.open(work_after_close=False).end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        self.assertTrue(self.answer(self.ask_sync(guest))["ok"])

    def test_a_refused_session_is_asked_once(self) -> None:
        (self.root / "refuse").touch()
        guest = self.guest().sign_in()
        self.assertEqual(self.answer(self.ask_sync(guest))["reason"], "sign_in")
        requests = self.journal("request"), self.journal("libraries")
        self.assertEqual(self.answer(self.ask_sync(guest, 8), 8)["reason"], "sign_in")
        self.assertEqual((self.journal("request"), self.journal("libraries")), requests)
        self.assertEqual(self.db.with_name("sign-in-needed").read_text(), "session_expired")

    def test_a_sync_that_fails_is_no_sync(self) -> None:
        (self.root / "break_sync").touch()
        before = self.last_sync()
        answer = self.asked()
        self.assertEqual((answer["ok"], answer["reason"], self.attempt()), (False, "failed", "failed"))
        self.assertIn("out of order", answer["message"])
        self.assertEqual(self.last_sync(), before)
        (self.root / "break_sync").unlink()
        self.assertTrue(self.asked()["ok"])
        self.assertEqual(self.attempt(), "")

    def test_none_while_the_library_is_being_removed(self) -> None:
        guest = self.guest().sign_in()
        self.db.with_name("library-removal").touch()
        self.assertEqual(self.answer(self.ask_sync(guest))["reason"], "removing")
        self.assertEqual(self.journal("sync"), [])


class WhatASyncReadTests(unittest.TestCase):
    """In this process: what a sync has read when it counts, and what the next one makes up for."""

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        patcher = patch.multiple(reading_mod, EAGER_THUMB_PREFETCH=0, CRAWL_PAGE_SIZE=100)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.zone = FakeZone(count=600)
        self.srv, _, self.service = make_server(Path(folder.name), [self.zone])
        self.addCleanup(self.srv.shutdown)
        self.answers: queue.Queue[dict[str, Any]] = queue.Queue()
        emit = self.srv._emit
        self.srv._emit = lambda event, clients=None: (  # type: ignore[method-assign]
            self.answers.put(event) if event["event"] == "sync_ended" else emit(event, clients))

    def current(self) -> bool:
        return self.srv.db.synced_within(INTERVAL)

    def ask(self, id: int = 1) -> None:
        self.srv._sync_for_guest(("guest", id), INTERVAL)

    def write(self, sql: str) -> None:
        with self.srv.db._write() as cur:
            cur.execute(sql)

    def forget_last_sync(self) -> None:
        self.write(f"DELETE FROM sync_zones WHERE zone_name = '{LAST_SYNC_KEY}'")

    def is_favorite(self, key: int) -> bool:
        with self.srv.db._write() as cur:
            return bool(cur.execute("SELECT is_favorite FROM assets WHERE asset_id = ?",
                                    (self.zone.asset_name(key),)).fetchone()[0])

    def begin_crawl(self) -> None:
        """A first sync that ends halfway, and a change in what it read that the rest won't show."""
        def cut_short(kind: str, offset: int) -> None:
            if kind == "query" and offset >= 300:
                raise Fault("network down")

        self.zone.fault_hook = cut_short
        self.srv._run_sync("incremental")
        self.zone.fault_hook = None
        self.zone.set_favorite([450], True)

    def rows(self, sql: str) -> list[tuple]:
        with self.srv.db._write() as cur:
            return cur.execute(sql).fetchall()

    def deleted(self) -> set[str]:
        return {name for name, in self.rows("SELECT asset_id FROM assets WHERE is_deleted = 1")}

    def members(self, album: str = "AL1") -> set[str]:
        return {name for name, in self.rows(f"SELECT asset_id FROM album_assets WHERE album_id = '{album}'")}

    def names(self, *keys: int) -> set[str]:
        return {self.zone.asset_name(key) for key in keys}

    def test_the_app_hears_once_a_sync_whether_the_library_is_up_to_date(self) -> None:
        """#335: that is all it shows of a failure the next sync makes good."""
        told: list[tuple[Any, ...]] = []
        emit = self.srv._emit

        def listen(event: dict[str, Any], clients: Any = None) -> None:
            if event["event"] in ("sync_outcome", "error"):
                told.append((event["event"], event.get("ok", event.get("reason"))))
            emit(event, clients)

        self.srv._emit = listen  # type: ignore[method-assign]
        self.begin_crawl()  # iCloud goes away halfway
        self.assertEqual(told, [("error", "sync_failed"), ("sync_outcome", False)])
        told.clear()
        self.srv._run_sync("incremental")
        self.assertEqual(told, [("sync_outcome", True)])
        told.clear()
        with patch.object(self.srv, "_session_libraries", side_effect=Fault("network down")):
            self.srv._run_sync("incremental")
        self.assertEqual(told, [("error", "sync_failed"), ("sync_outcome", False)])
        told.clear()
        self.srv._sync_cancel.set()  # the user paused it: neither
        self.srv._run_sync("incremental")
        self.assertEqual(told, [])
        self.srv._sync_cancel.clear()

        def paused_meanwhile(**_: Any) -> Any:
            self.srv._sync_cancel.set()
            raise Fault("network down")

        with patch.object(self.srv, "_session_libraries", side_effect=paused_meanwhile):
            self.srv._run_sync("incremental")
        self.assertNotIn("sync_outcome", [event for event, _ in told])
        self.srv._sync_cancel.clear()
        told.clear()

        for step, outcome in (("_sync_recently_deleted", False), ("_queue_missing_album_covers", True)):  # after the photos
            with self.subTest(step), patch.object(self.srv, step, side_effect=OSError("disk")), self.assertRaises(OSError):
                self.srv._sync_until_done("incremental")
            self.assertEqual(told, [("sync_outcome", outcome)])
            told.clear()

    def app_syncs(self) -> None:
        self.srv._start_sync(mode="incremental")
        self.srv._sync_thread.join(GUARD_SEC)

    def hold(self, held: str, *, failing: str = "") -> threading.Event:
        """Until the event is set, iCloud answers no request of the kind ``held``, and those of ``failing`` fail."""
        release = threading.Event()
        self.addCleanup(release.set)

        def fault(kind: str, _offset: int) -> None:
            if kind == held:
                release.wait(GUARD_SEC)
            if kind == failing:
                raise Fault("network down")

        self.zone.fault_hook = fault
        return release

    def answer(self) -> dict[str, Any]:
        """Well before a held request ends by itself."""
        return self.answers.get(timeout=GUARD_SEC / 3)

    def assert_synced(self) -> None:
        answer = self.answer()
        self.assertTrue(answer["ok"] and self.current(), answer)

    def test_a_crawl_is_answered_after_one_run(self) -> None:
        """Also one that an earlier sync began. What changed meanwhile in the photos it had read is the next one's."""
        self.begin_crawl()
        self.assertFalse(self.current())
        with patch.object(self.srv, "_run_sync", wraps=self.srv._run_sync) as run:
            self.ask()
            self.assert_synced()
            self.srv._sync_thread.join(GUARD_SEC)
        self.assertEqual(run.call_count, 1)
        self.assertFalse(self.is_favorite(450))
        self.app_syncs()
        self.assertTrue(self.is_favorite(450))

    def test_the_albums_are_not_waited_for(self) -> None:
        self.zone.add_album("AL1", [1, 2])
        release = self.hold("members")
        self.ask()
        self.assert_synced()
        self.assertEqual(self.members(), set())
        state = self.srv.report()["sync"]
        self.assertEqual((state["running"], state["reading"]), (True, False))  # so a later read asks again
        release.set()
        self.srv._sync_thread.join(GUARD_SEC)
        self.assertEqual(self.members(), self.names(1, 2))

    def test_nor_are_they_by_who_hears_that_the_photos_could_not_be_read(self) -> None:
        self.zone.add_album("AL1", [1])
        self.app_syncs()
        self.forget_last_sync()
        self.zone.add_to_album("AL1", [2])
        self.zone.set_favorite([5])
        release = self.hold("albums", failing="lookup")
        self.ask()
        answer = self.answer()
        self.assertEqual((answer["reason"], self.current()), ("failed", False))
        self.assertIn("network down", answer["message"])
        release.set()

    def test_the_deletions_are_settled_before_the_answer(self) -> None:
        self.zone.add_album("AL1", [599])
        self.app_syncs()
        for gone, held in ((range(2), 0), (range(2, 512), 510)):
            with self.subTest(held=held):
                self.forget_last_sync()
                self.zone.remove_permanently(list(gone))
                self.zone.add_to_album("AL1", [590 + bool(held)])
                release = self.hold("members")
                self.ask()
                answer = self.answer()
                self.assertEqual((answer["ok"], answer["deleted"]), (True, 0 if held else 2))
                self.assertEqual(self.deleted() & self.names(*gone), set() if held else self.names(*gone))
                self.assertEqual(self.srv.db.held_deletions()[0], held)
                release.set()
                self.srv._sync_thread.join(GUARD_SEC)

    def test_an_album_that_could_not_be_read_is_read_by_the_next_sync(self) -> None:
        self.app_syncs()
        for n, failing in enumerate(("albums", "members")):
            with self.subTest(failing):
                self.forget_last_sync()
                self.zone.add_album(f"AL{n}", [n])
                self.hold("", failing=failing)
                self.ask()
                self.assert_synced()
                self.srv._sync_thread.join(GUARD_SEC)
                self.assertEqual(self.members(f"AL{n}"), set())
                self.zone.fault_hook = None
                self.app_syncs()
                self.assertEqual(self.members(f"AL{n}"), self.names(n))

    def test_so_is_a_shared_album(self) -> None:
        """First their listing fails, then the one album's photos: neither fails the sync, and the album
        counts as read (its tag) only once it was."""
        class Album:
            id, name, _album_ctag, sharing_type = "guid-1", "Hike", "c1", "owned"

            def _get_photos_at(self, _offset: int, _direction: Any, _page_size: int) -> list[Any]:
                if "photos" in failing:
                    raise Fault("network down")
                return []

        class SharedAlbums:
            def refresh_albums(self) -> list[Album]:
                if "listing" in failing:
                    raise Fault("network down")
                return [Album()]

        def tags() -> dict[str, str]:
            return self.srv.db.get_album_sync_tags("icloud_shared")

        self.app_syncs()
        self.service.photos._shared_library = SharedAlbums()
        for failing, read in (({"listing"}, {}), ({"photos"}, {"guid-1": ""}), (set(), {"guid-1": "c1"})):
            with self.subTest(failing=failing):
                self.forget_last_sync()
                self.ask()
                self.assert_synced()
                self.srv._sync_thread.join(GUARD_SEC)
                self.assertEqual(tags(), read)

    def test_so_are_the_album_relations_of_a_shared_library(self) -> None:
        self.srv.shutdown()
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        shared = FakeZone("SharedSync-1", count=5, prefix="s-")
        self.srv, _, service = make_server(Path(folder.name), [self.zone, shared])
        self.addCleanup(self.srv.shutdown)
        answers: list[Any] = []  # to the next requests; after them there is nothing new

        def post(_url: str, **_: Any) -> Any:
            answer = answers.pop(0) if answers else {}
            if isinstance(answer, Exception):
                raise answer
            zones = [] if answer is None else [
                {"syncToken": "relations", "moreComing": False, "records": [], **answer}]
            return SimpleNamespace(json=lambda: {"zones": zones})

        library = service.library("PrimarySync")
        library.service.service_endpoint, library.service.session.post = "https://ck.example.invalid", post
        library.service.params = {}
        self.zone.add_album("AL1", [1])
        self.app_syncs()
        refused = {"serverErrorCode": "TRY_AGAIN_LATER"}
        # Refused, it drops the token and asks again. None: a reply that names no zone.
        for key, failure in enumerate(([Fault("network down")], [refused, refused], [None])):
            with self.subTest(failure=failure):
                name = shared.asset_name(key)
                self.forget_last_sync()
                self.zone.rename_album("AL1", f"Title {key}")  # an album change, which comes only once
                answers[:] = [*failure, {"records": [
                    {"recordName": f"{name}-IN-AL1", "recordType": "CPLContainerRelation",
                     "fields": {"containerId": {"value": "AL1"}, "itemId": {"value": name}}}]}]
                self.app_syncs()
                self.assertTrue(self.current())
                self.assertNotIn(name, self.members())
                self.app_syncs()
                self.assertIn(name, self.members())

    def test_a_recently_deleted_that_could_not_be_listed_is_listed_by_the_next_sync(self) -> None:
        self.app_syncs()
        self.forget_last_sync()
        self.zone.soft_delete([5], log=False)  # only the listing tells
        self.zone.set_favorite([7])
        self.zone.remove_permanently([9])
        self.zone.deleted_index_ignores_rank = True
        self.ask()
        self.assert_synced()
        self.srv._sync_thread.join(GUARD_SEC)
        self.assertEqual(self.deleted(), self.names(9))  # it doesn't hold the others up
        self.zone.deleted_index_ignores_rank = False
        self.app_syncs()
        self.assertEqual(self.deleted(), self.names(5, 9))

    def passes_done(self) -> bool:
        (kinds, details), = self.rows("SELECT media_kinds_backfilled, details_backfilled FROM sync_zones "
                                      "WHERE zone_name = 'PrimarySync'")
        return bool(kinds and details)

    def test_what_goes_on_once_whoever_asked_and_the_app_have_left(self) -> None:
        """The albums always; the passes after them only for an app that closed with work to go on."""
        self.app_syncs()
        self.assertTrue(self.passes_done())
        for n, (closes, work_after_close) in enumerate(((False, False), (True, False), (True, True))):
            with self.subTest(closes=closes, work_after_close=work_after_close):
                self.write("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0, "
                           "details_backfilled = 0, details_backfill_rowid = 0")
                self.forget_last_sync()
                self.zone.add_album(f"AL{n}", [1, 2])
                self.srv._app_here, self.srv._work_after_close = closes, work_after_close
                self.srv._user_paused = self.srv._resting = False  # as the app's hello says
                release = self.hold("members")
                self.ask()
                self.assert_synced()
                self.srv.client_left("guest")
                if closes:
                    self.srv.client_left(None)
                self.assertTrue(self.srv.works_alone())
                release.set()
                self.srv._sync_thread.join(GUARD_SEC)
                self.assertEqual(self.members(f"AL{n}"), self.names(1, 2))
                self.assertEqual(self.passes_done(), work_after_close)
                self.assertFalse(self.srv.works_alone() or self.srv._app_work_goes_on)

    def test_a_guests_sync_after_an_idle_app_has_left_has_its_passes(self) -> None:
        """#707: an app that leaves with nothing to do pauses what it left, not a guest's sync to come."""
        self.app_syncs()
        self.srv._app_here, self.srv._work_after_close, self.srv._resting = True, True, False  # its hello
        self.srv._uploader.join(GUARD_SEC)  # the session's start has it look for files to send
        self.srv.client_left(None)
        self.assertTrue(self.srv._resting)
        self.write("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0, "
                   "details_backfilled = 0, details_backfill_rowid = 0")
        self.forget_last_sync()
        self.srv._sync_for_guest(("guest", 1), INTERVAL, True)
        self.assert_synced()
        self.srv.client_left("guest")
        self.srv._sync_thread.join(GUARD_SEC)
        self.assertTrue(self.passes_done())
        self.assertFalse(self.srv.works_alone() or self.srv._app_work_goes_on)

    def test_the_server_has_work_throughout_the_handover_to_the_passes(self) -> None:
        """#707: the hub asks works_alone() without the server's lock, whenever a client has left."""
        seen: list[bool] = []

        def owed(srv: server_mod.SyncServer, value: bool) -> None:
            srv.__dict__["_owed"] = value
            if not value and srv._sync_running:  # a sync that goes on: not the one that ends
                seen.append(srv.works_alone())

        self.app_syncs()
        self.write("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        self.forget_last_sync()
        self.srv._app_here = False
        with patch.object(server_mod.SyncServer, "_sync_owed",
                          property(lambda srv: srv.__dict__.get("_owed", False), owed), create=True):
            self.srv._sync_for_guest(("guest", 1), INTERVAL, True)
            self.assert_synced()
            self.srv.client_left("guest")
            self.srv._sync_thread.join(GUARD_SEC)
        self.assertTrue(self.passes_done())
        self.assertEqual(seen, [True])

    def owe_passes(self) -> None:
        self.write("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0, "
                   "details_backfilled = 0, details_backfill_rowid = 0")
        self.forget_last_sync()

    def test_a_guest_turned_away_has_no_say_in_the_running_syncs_passes(self) -> None:
        """#707: one asking during the albums is told the sync was recent, and changes nothing."""
        self.app_syncs()
        self.owe_passes()
        self.zone.add_album("AL9", [1, 2])
        self.srv._app_here = False
        release = self.hold("members")
        self.srv._sync_for_guest(("guest", 1), INTERVAL, True)
        self.assert_synced()
        self.ask(2)  # work_after_close: false
        answer = self.answer()
        self.assertEqual((answer["id"], answer["reason"]), (2, "recent"))
        release.set()
        self.srv._sync_thread.join(GUARD_SEC)
        self.assertEqual(self.members("AL9"), self.names(1, 2))
        self.assertTrue(self.passes_done())

    def test_an_app_that_switches_off_and_leaves_as_the_albums_end_stops_the_passes(self) -> None:
        """#707: what the handover to the passes reads, and what it decides, belong together."""
        self.app_syncs()
        self.owe_passes()
        self.srv._app_here, self.srv._work_after_close, self.srv._resting = True, True, False  # its hello
        snapshot = self.srv._may_go_on_without_app
        leaving: list[threading.Thread] = []

        def leaves_meanwhile() -> bool:
            seen = snapshot()
            if not leaving and self.srv._sync_owed:  # the handover after the guest's albums
                leaving.append(threading.Thread(target=lambda: (
                    self.srv.handle_command({"cmd": "work_after_close", "on": False}),
                    self.srv.client_left(None))))
                leaving[0].start()
                leaving[0].join(0.5)  # it can't, while the handover holds the session
            return seen

        with patch.object(self.srv, "_may_go_on_without_app", leaves_meanwhile):
            self.ask()
            self.assert_synced()
            self.srv._sync_thread.join(GUARD_SEC)
            leaving[0].join(GUARD_SEC)
        self.assertFalse(self.srv._app_here)
        self.assertFalse(self.passes_done())
        self.assertFalse(self.srv.works_alone() or self.srv._app_work_goes_on)

    def test_an_app_that_leaves_nothing_to_do_leaves_no_mark(self) -> None:
        self.srv._work_after_close = True
        self.srv._uploader.join(GUARD_SEC)  # the session's start has it look for files to send
        self.srv.client_left(None)
        self.assertFalse(self.srv._app_work_goes_on or self.srv.works_alone())

    def test_what_the_albums_bring_is_in_no_answer(self) -> None:
        self.app_syncs()
        self.forget_last_sync()
        self.zone.add_album("AL1", [1])
        release = self.hold("members")
        self.ask()
        self.assert_synced()
        changes = len(self.zone.changes)
        self.zone.set_favorite([1])
        del self.zone.changes[changes:]  # so it comes with the album alone
        self.forget_last_sync()
        self.ask(2)
        release.set()
        answer = self.answers.get(timeout=GUARD_SEC)
        self.assertTrue(self.is_favorite(1))
        self.assertEqual((answer["id"], answer["ok"], answer["changed"]), (2, True, 0))

    def test_a_shared_library_that_could_not_be_listed_makes_it_one_that_failed(self) -> None:
        self.srv._run_sync("incremental")
        self.srv.db.upsert_zone_state("SharedSync-1", sync_token="t", total_remote_count=1, initial_crawl_done=True)
        self.forget_last_sync()
        discover = server_mod._discover_libraries

        def without_it(photos: Any, previous: Any, unlisted: list[Exception]) -> Any:
            unlisted.append(Fault("network down"))
            return discover(photos, previous)

        with patch.object(server_mod, "_discover_libraries", side_effect=without_it):
            self.srv._run_sync("incremental")
        self.assertFalse(self.current())
        self.srv._run_sync("incremental")  # it was left
        self.assertTrue(self.current())

    def test_one_who_asks_as_the_answers_go_out_gets_one_too(self) -> None:
        answer, asked = self.srv._answer_askers, []

        def and_another(askers: Any, reason: str = "") -> None:
            if not asked:
                asked.append(1)
                self.forget_last_sync()
                self.ask(2)
            answer(askers, reason)

        self.srv._answer_askers = and_another  # type: ignore[method-assign]
        self.ask(1)
        got = [self.answers.get(timeout=GUARD_SEC) for _ in range(2)]
        self.assertEqual([(a["id"], a["ok"]) for a in got], [(1, True), (2, True)])

    # As `chitra index-after-close --after-sync` asks (#759): every sync before counts as recent, so it only joins one.
    WAITER = float(2 ** 31)

    def test_a_waiter_joins_a_sync_queued_behind_a_pass(self) -> None:
        """The running sync has read the photos and lists the albums; an upload has queued another. The waiter
        is answered by that one, with what it read, and no other sync runs."""
        self.zone.add_album("AL1", [1])
        release = self.hold("members")
        with patch.object(self.srv, "_run_sync", wraps=self.srv._run_sync) as run:
            self.ask()
            self.assert_synced()
            self.srv._sync_after_upload()
            self.assertTrue(self.srv.report()["sync"]["reading"])
            self.srv._sync_for_guest(("waiter", 2), self.WAITER)
            self.assertTrue(self.answers.empty())  # the queued sync can't start while the running one is held
            new, = self.zone.add_new(1)
            release.set()
            self.assertEqual(self.answer(), {"event": "sync_ended", "id": 2, "ok": True, "reason": "",
                                             "changed": 1, "deleted": 0})
            self.srv._sync_thread.join(GUARD_SEC)
        self.assertEqual(run.call_count, 2)
        self.assertIn(self.zone.asset_name(new), {name for name, in self.rows("SELECT asset_id FROM assets")})

    def test_a_waiter_joins_a_sync_owed_until_the_session_opens(self) -> None:
        """A read had the session resumed for its sync, which starts once the session is open
        (_go_on_with_owed_sync). A waiter that asks in between joins it, and the owed sync is that one."""
        self.app_syncs()
        new, = self.zone.add_new(1)
        with self.srv._state_lock:
            self.srv._sync_owed = True  # as the read left it
        self.assertTrue(self.srv.report()["sync"]["reading"])
        with patch.object(self.srv, "_run_sync", wraps=self.srv._run_sync) as run:
            self.srv._sync_for_guest(("waiter", 2), self.WAITER)
            self.srv._go_on_with_owed_sync("authenticated")
            self.assertEqual(self.answer(), {"event": "sync_ended", "id": 2, "ok": True, "reason": "",
                                             "changed": 1, "deleted": 0})
            self.srv._sync_thread.join(GUARD_SEC)
        self.assertEqual(run.call_count, 1)
        self.assertIn(self.zone.asset_name(new), {name for name, in self.rows("SELECT asset_id FROM assets")})


if __name__ == "__main__":
    unittest.main()


class NoServerTests(unittest.TestCase):
    def test_a_read_leaves_word_when_no_server_can_be_started(self) -> None:
        """Else each read of the old catalog would start a process that fails the same way."""
        from chitra_sync import starter

        def no_server(lock: int, _args: list[str]) -> int:
            os.close(lock)
            return 3

        with tempfile.TemporaryDirectory() as folder, patch.object(starter, "_start_server", no_server):
            code = starter.ask_for_sync(Path(folder), [], {}, 300)
            self.assertEqual((code, Path(folder, "sync-attempt").read_text()), (3, "failed"))

    def test_so_does_one_that_a_server_turns_away(self) -> None:
        """As it does a client that names other folders: welcome, the error, and the end."""
        from chitra_sync import starter

        for answer, code in ((b"welcome", 1), (b'{"sync":"started"}', 0)):  # the first line of the answer
            with self.subTest(code=code), tempfile.TemporaryDirectory() as folder, \
                    patch.object(starter, "_find_or_start", lambda *_: answer):
                self.assertEqual(starter.ask_for_sync(Path(folder), [], {}, 300), code)
                self.assertEqual(Path(folder, "sync-attempt").exists(), bool(code))
