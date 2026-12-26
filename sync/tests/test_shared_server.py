"""One `chitra-sync` server for the app and the commands (#617): clients that connect to it as
src/syncbridge.cpp does, the server that `chitra-sync start` starts for them, on a temporary
library with a fake iCloud (fake_icloud/sitecustomize.py)."""

from __future__ import annotations

import contextlib
import errno
import fcntl
import json
import os
import select
import signal
import socket
import sqlite3
import stat
import subprocess
import sys
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import patch

from pyicloud.services.photos.exceptions import PhotosAuthError
from test_accounts import ALICE, BOB, AccountTestCase

from chitra_sync import onlyone, starter
from chitra_sync.downloader import PRIO_BACKGROUND, PRIO_VIEWER_OR_EXPORT

GUARD_SEC = 30.0  # against a hang, not a timing assertion
LEAVE_SEC = 1.5  # how long a client that left waits for its end: kStopMs in src/syncbridge.cpp
TESTS = Path(__file__).parent


class Client:
    """A client of the library's server, as the app and the commands are (src/syncbridge.cpp): it
    connects to the socket, and runs `chitra-sync start` when nobody there welcomes it."""

    def __init__(self, test: SharedServerCase, role: str = "app", db: Path | None = None,
                 cache: Path | None = None, sessions: Path | None = None) -> None:
        self.test = test
        self.events: list[dict[str, Any]] = []
        self.received = b""
        self.unsent = b""
        self.welcomed = False
        self.leave_by: float | None = None  # it has left
        self.code: int | None = None  # the status the connection ended with
        self.rounds = 0
        self.sock: socket.socket | None = None
        self.starter: subprocess.Popen | None = None
        paths = dict(zip(("db", "cache_dir", "session_dir"), map(str, (db or test.db, cache or test.root / "cache",
                                                                         sessions or test.sessions))))
        self.args = ["--db", paths["db"], "--cache-dir", paths["cache_dir"], "--session-dir", paths["session_dir"]]
        self.first_line = json.dumps({"role": role, **paths}).encode() + b"\n"
        self.log = test.root / f"log-{len(test.clients)}"  # the server's log lines, and what `start` said
        self.log.touch()
        test.clients.append(self)
        self._connect()

    def _connect(self) -> None:
        self.rounds += 1
        self.welcomed, self.received = False, b""
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        dir_fd = os.open(self.test.db.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            self.sock.connect(onlyone.socket_path(dir_fd))
            self.sock.sendall(self.first_line)
        except OSError:  # nobody listens
            self._start()
        finally:
            os.close(dir_fd)

    def _start(self) -> None:
        self.sock.close()
        self.sock = None
        if self.rounds > 3:
            self.code = 1
            return
        with self.log.open("ab") as log:
            self.starter = subprocess.Popen([sys.executable, "-m", "chitra_sync.cli", "start", *self.args],
                                            stdin=subprocess.PIPE, stdout=log, stderr=log, env=self.test.env)

    def send(self, cmd: str, id: int = 1, **fields: Any) -> None:
        self.write(json.dumps({"id": id, "cmd": cmd, **fields}).encode() + b"\n")

    def write(self, data: bytes) -> None:
        """Sent at once to a server that has welcomed this client, else once one has."""
        self.unsent += data
        if self.welcomed:
            with contextlib.suppress(OSError):
                self.sock.sendall(self.unsent)
            self.unsent = b""

    def read(self) -> bool:
        """Take the next output; False at its end."""
        if self.code is not None:
            return False
        if self.starter is not None:
            code = self.starter.wait(GUARD_SEC)
            self.starter.stdin.close()
            self.starter = None
            if code or self.leave_by is not None:
                self.code = code
            else:
                self._connect()
            return self.code is None
        wait = GUARD_SEC if self.leave_by is None else max(0.0, self.leave_by - time.monotonic())
        if not select.select([self.sock], [], [], wait)[0]:
            self.test.assertIsNotNone(self.leave_by, f"no more events after {self.events}\n{self.log.read_text()}")
            self.close()
            self.code = 0  # whatever the server still does, this one is done
            return False
        try:
            data = self.sock.recv(65536)
        except OSError:
            data = b""
        *lines, self.received = (self.received + data).split(b"\n")
        for line in lines:
            if not self.welcomed:
                if line != b"welcome":
                    break
                self.welcomed = True
                self.write(b"")
            elif line.startswith(b"#"):
                with self.log.open("ab") as log:
                    log.write(line[1:] + b"\n")
            elif line.startswith(b"="):
                self.code = int(line[1:])
                return False
            else:
                self.events.append(json.loads(line))
        if not self.welcomed and (lines or not data):  # a server on its way out, or of another build
            self._start()
            return self.code is None
        if not data:
            self.code = 1 if self.leave_by is None else 0
        return bool(data)

    def wait(self, event: str, **fields: Any) -> dict[str, Any]:
        """The first such event, read already or to come."""
        while not self.got(event, **fields):  # it may come with the end
            self.test.assertTrue(self.read() or self.got(event, **fields),
                                 f"ended without {event} {fields}: {self.events}\n{self.log.read_text()}")
        return self.got(event, **fields)[0]

    def wait_log(self, text: str) -> None:
        """Until the server has logged ``text`` to this client."""
        while text not in self.log.read_text():
            self.test.assertTrue(self.read(), f"ended without logging {text!r}")

    def got(self, event: str, **fields: Any) -> list[dict[str, Any]]:
        return [e for e in self.events if e["event"] == event and fields.items() <= e.items()]

    def settle(self) -> None:
        """Until the server has run everything sent so far, and its answers are here."""
        self.test.barriers += 1
        self.send("no_such_command", id=10_000 + self.test.barriers)
        self.wait("error", id=10_000 + self.test.barriers)

    def start(self, **fields: Any) -> Client:
        self.send("hello", protocol=28, icloud_writes=True, **fields)
        self.wait("hello")
        return self

    def sign_in(self, **fields: Any) -> Client:
        self.start(**fields)
        self.send("auth_resume", id=2)
        self.wait("auth_state", state="authenticated")
        return self

    def fetch(self, *assets: str, tier: str = "original", priority: str = "high", **fields: Any) -> None:
        self.send("fetch_assets", id=3, tier=tier, asset_ids=list(assets), priority=priority, **fields)

    def leave(self) -> None:
        """As ICloudSource::stop() does, after its `shutdown`: no more commands."""
        self.leave_by = time.monotonic() + LEAVE_SEC
        if self.starter is not None:
            self.starter.stdin.close()  # one that waits for a lock gives up
        elif self.welcomed:
            with contextlib.suppress(OSError):
                self.sock.shutdown(socket.SHUT_WR)
        elif self.sock is not None:
            self.sock.close()
            self.sock, self.code = None, 0

    def end(self) -> int:
        """Leave, and return the status the connection ended with."""
        self.leave()
        return self.exit_code()

    def exit_code(self) -> int:
        while self.read():
            pass
        return self.code

    def close(self) -> None:
        if self.starter is not None:
            self.starter.kill()
            self.starter.wait()
            self.starter.stdin.close()
            self.starter = None
        if self.sock is not None:
            self.sock.close()
            self.sock = None
        if self.code is None:
            self.code = -signal.SIGKILL


class SharedServerCase(AccountTestCase):
    def setUp(self) -> None:
        super().setUp()
        self.clients: list[Client] = []
        self.barriers = 0
        # The sign-in that an earlier run of the app saved, and its library. The path of its
        # folder doesn't fit in a socket's address.
        self.db = self.root / ("a-long-name-" * 10) / "catalog.db"
        self.db.parent.mkdir()
        self.srv.shutdown()
        self.srv = self.make_server(db_path=self.db, load_apple_id_fn=None, save_apple_id_fn=None,
                                    clear_apple_id_fn=None)
        self.srv._do_auth_login(ALICE, "pw")
        self.sync()
        self.srv.shutdown()
        self.a, self.b, self.c, self.d = (self.zones[ALICE].asset_name(n) for n in (3, 4, 5, 6))
        self.hold, self.hang = self.root / "hold", self.root / "hang"
        self.env = {**os.environ, "HOME": str(self.root), "XDG_DATA_HOME": str(self.root / "xdg"),
                    "PYTHON_KEYRING_BACKEND": "keyring.backends.null.Keyring", "FAKE_ICLOUD": str(self.root),
                    "CHITRA_RECORD_DIR": str(self.root / "recording"),  # a client's record=true writes there
                    "PYTHONPATH": os.pathsep.join(map(str, (TESTS / "fake_icloud", TESTS, TESTS.parent / "src")))}
        self.addCleanup(self.stop_everything)

    def stop_everything(self) -> None:
        for client in self.clients:
            client.close()
        for pidfd in self.servers():
            with contextlib.suppress(ProcessLookupError):
                signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            self.assert_gone(pidfd)

    def app(self, **kwargs: Any) -> Client:
        return Client(self, **kwargs)

    def guest(self, **kwargs: Any) -> Client:
        return Client(self, "guest", **kwargs)

    def journal(self, what: str) -> list[str]:
        path = self.root / "journal"
        lines = path.read_text().splitlines() if path.exists() else []
        return [line.split(" ", 1)[1] for line in lines if line.startswith(what + " ")]

    def status(self) -> dict[str, Any]:
        """What the server says to `chitra status`."""
        dir_fd = os.open(self.db.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.connect(onlyone.socket_path(dir_fd))
                sock.sendall(b'{"role": "status"}\n')
                return json.loads(sock.makefile("rb").readline())
        finally:
            os.close(dir_fd)

    def wait_journal(self, what: str, *entries: str) -> None:
        self.wait_until(lambda: set(entries) <= set(self.journal(what)), f"{what} {entries}")

    def wait_until(self, condition: Callable[[], Any], what: str) -> None:
        deadline = time.monotonic() + GUARD_SEC
        while not condition():
            self.assertLess(time.monotonic(), deadline, f"timed out waiting for {what}")
            time.sleep(0.005)

    def servers(self) -> list[int]:
        """A pidfd for each server started so far that hasn't been reaped."""
        found = []
        for pid in self.journal("server"):
            with contextlib.suppress(ProcessLookupError):
                found.append(os.pidfd_open(int(pid)))
                self.addCleanup(os.close, found[-1])
        return found

    def assert_gone(self, pidfd: int) -> None:
        self.assertTrue(select.select([pidfd], [], [], GUARD_SEC)[0], "the server stayed")

    def assert_running(self, pidfd: int) -> None:
        self.assertEqual(select.select([pidfd], [], [], 0)[0], [])

    def rows(self, sql: str) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.db)) as db:
            return db.execute(sql).fetchall()

    def change(self, sql: str, *values: Any) -> None:
        with contextlib.closing(sqlite3.connect(self.db)) as db, db:
            db.execute(sql, values)

    def assert_lock_free(self, name: str = onlyone.LOCK_NAME) -> None:
        with (self.db.parent / name).open() as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)


class SharedServerTests(SharedServerCase):
    # --- Answers ---------------------------------------------------------------------------

    def test_each_gets_the_answers_to_its_own_commands(self) -> None:
        app, guest = self.app().sign_in(), self.guest().sign_in()
        self.assertEqual(len(self.journal("server")), 1)
        self.assertTrue(app.wait("hello")["video_streaming"])
        self.assertNotIn("video_streaming", guest.wait("hello"))

        app.send("asset_link", id=7, asset_id=self.a, request_id=1)
        guest.send("asset_link", id=7, asset_id=self.b, request_id=1)
        self.assertEqual(app.wait("asset_link", request_id=1)["url"], f"https://links.example/{self.a}")
        self.assertEqual(guest.wait("asset_link", request_id=1)["url"], f"https://links.example/{self.b}")
        app.send("set_favorite", id=8, source_id="elsewhere", asset_ids=[self.a], favorite=True)
        guest.send("set_favorite", id=8, source_id="icloud", asset_ids=[self.a], favorite=True)
        self.assertEqual(app.wait("favorite_result", id=8)["code"], "invalid_request")
        self.assertEqual(guest.wait("error", id=8)["code"], "downloads_only")
        app.fetch(self.a)
        guest.fetch(self.b)
        app.wait("asset_ready", asset_id=self.a)
        guest.wait("asset_ready", asset_id=self.b)
        app.write(b"not json\n")
        app.wait("error", code="protocol")
        app.send("sync_start", mode="incremental")
        app.wait("sync_progress", phase="idle")
        app.wait("asset_ready", asset_id=self.b)  # it shows what the guest downloaded, and makes room for it
        for client in (app, guest):
            client.settle()
            self.assertEqual(len(client.got("asset_link")), 1)
        self.assertEqual([e for e in guest.events if e.get("asset_id") == self.a], [])
        self.assertEqual(app.got("error", id=8), [])
        self.assertLessEqual({e["event"] for e in guest.events},
                             {"hello", "error", "auth_state", "asset_link", "asset_ready"})
        self.assertEqual([e["code"] for e in guest.got("error")], ["downloads_only"] * 2)

    def test_a_command_that_fails_is_answered_and_ends_nothing(self) -> None:
        app, guest = self.app().sign_in(), self.guest().sign_in()
        guest.send("fetch_assets", id=41, tier="original", asset_ids=5)
        app.send("cancel_fetches", id=42, asset_ids=5)
        guest.wait("error", id=41, code="command_failed")
        app.wait("error", id=42, code="command_failed")
        for client, asset in ((app, self.a), (guest, self.b)):
            client.fetch(asset)
            client.wait("asset_ready", asset_id=asset)
        self.assertEqual((len(app.got("error")), len(guest.got("error"))), (1, 1))
        self.assertIn("fetch_assets failed: TypeError", app.log.read_text())
        self.assertEqual(len(self.journal("server")), 1)

    def test_a_client_with_another_catalog_or_other_folders_is_refused(self) -> None:
        app = self.app().sign_in()
        for paths in ({"db": self.db.with_name("another.db")}, {"cache": self.root / "elsewhere"},
                      {"sessions": self.root / "elsewhere"}):
            with self.subTest(paths=list(paths)):
                other = self.guest(**paths)
                other.wait("error", code="other_folders")
                self.assertEqual(other.exit_code(), 1)
        link = self.root / "link"
        link.symlink_to(self.root / "cache")
        db_link = self.db.with_name("link.db")
        db_link.symlink_to(self.db)
        same = self.guest(db=db_link, cache=link).sign_in()  # the same ones by other names
        same.fetch(self.a)
        same.wait("asset_ready", asset_id=self.a)
        app.settle()
        self.assertEqual(len(self.journal("server")), 1)

    def test_a_second_client_leaves_the_open_session_alone(self) -> None:
        self.hang.touch()
        guest = self.guest().start()
        guest.send("auth_resume")
        self.wait_until(lambda: self.journal("session"), "the resume to ask iCloud")
        app = self.app().start()
        app.send("auth_resume")
        app.settle()  # while the guest's is under way
        self.assertEqual(app.got("auth_state"), [])
        self.hang.unlink()
        app.wait("auth_state", state="authenticated")
        guest.wait("auth_state", state="authenticated")
        late = self.guest().sign_in()
        app.send("auth_resume")
        for client in (app, guest, late):
            client.settle()
        self.assertEqual([len(c.got("auth_state")) for c in (app, guest, late)], [2, 1, 1])
        self.assertEqual(len(self.journal("session")), 1)

    def test_a_second_app_is_turned_away(self) -> None:
        app = self.app().start()
        second = self.app()
        second.wait("error", code="app_connected")
        self.assertEqual(second.exit_code(), 1)
        app.settle()

    # --- Shared downloads ------------------------------------------------------------------

    def test_a_photo_both_want_is_downloaded_once(self) -> None:
        self.hold.touch()
        app, guest = self.app().sign_in(), self.guest().sign_in()
        for client in (guest, app):
            client.fetch(self.a)
            client.settle()
        self.hold.unlink()
        for client in (guest, app):
            path = self.root / "cache" / client.wait("asset_ready", asset_id=self.a)["rel_path"]
            self.assertTrue(path.read_bytes().endswith(b"file"))
            client.settle()
            self.assertEqual(len(client.got("asset_ready")), 1)
        self.assertEqual(self.journal("download"), [self.a])

    def test_an_image_only_the_index_wanted_makes_way(self) -> None:
        """Its last use is recorded as long past, however the user's request and the index's meet."""
        def used(asset: str) -> int:
            key = next(e["cache_key"] for c in self.clients for e in c.got("asset_ready", asset_id=asset))
            (when,), = self.rows(f"SELECT last_access_epoch_ms FROM cache_entries WHERE cache_key = '{key}'")
            return when

        long_ago = 100_000_000_000
        index = {"tier": "display", "priority": "export", "make_way": True}
        guest = self.guest().sign_in()  # with the app closed
        guest.fetch(self.a, **index)
        guest.wait("asset_ready", asset_id=self.a)
        self.assertLess(used(self.a), long_ago)
        self.assertGreater(used(self.a), 0)

        app, other = self.app().sign_in(), self.guest().sign_in()
        other.fetch(self.b, tier="display", priority="export")  # `chitra export`
        other.wait("asset_ready", asset_id=self.b)
        self.assertGreater(used(self.b), long_ago)
        guest.fetch(self.b, **index)  # here already, and the user's
        guest.wait("asset_ready", asset_id=self.b)
        self.assertGreater(used(self.b), long_ago)

        for photo, first, second in ((self.c, (app, {"tier": "display"}), (guest, index)),
                                     (self.d, (guest, index), (app, {"tier": "display"}))):
            self.hold.touch()
            for client, how in (first, second):
                client.fetch(photo, **how)
                client.settle()
            app.send("cancel_fetches", tier="display", asset_ids=[photo])  # it was opened, and left again
            app.settle()
            self.hold.unlink()
            guest.wait("asset_ready", asset_id=photo)
            self.assertGreater(used(photo), long_ago)

        app.fetch(self.a, tier="display")  # opened later
        self.wait_until(lambda: used(self.a) > long_ago, "the user's request to count")

    def test_an_image_of_a_stopped_index_run_still_makes_way(self) -> None:
        self.hold.touch()
        app, guest = self.app().sign_in(), self.guest().sign_in()
        guest.fetch(self.a, tier="display", priority="export", make_way=True)
        self.wait_journal("download", self.a)
        guest.close()  # killed
        app.settle()
        again = self.guest().sign_in()
        again.fetch(self.a, tier="display", priority="export", make_way=True)
        again.settle()
        self.hold.unlink()
        again.wait("asset_ready", asset_id=self.a)
        self.assertLess(self.rows("SELECT max(last_access_epoch_ms) FROM cache_entries WHERE tier = 'display'")[0][0],
                        100_000_000_000)

    def test_one_that_gives_up_leaves_the_others_request_alive(self) -> None:
        def cancel(client: Client) -> None:
            client.send("cancel_fetches", tier="original", asset_ids=[self.a])
            client.settle()

        for gives_up, how in (("app", cancel), ("guest", cancel), ("app", Client.end), ("guest", Client.end),
                              ("guest", Client.close)):
            with self.subTest(gives_up=gives_up, how=how.__name__):
                (self.root / "journal").unlink(missing_ok=True)
                for cached in (self.root / "cache" / "originals").rglob("*.*"):
                    cached.unlink()
                self.hold.touch()
                clients = {"app": self.app().sign_in(), "guest": self.guest().sign_in()}
                server, = self.servers()
                for client in clients.values():
                    client.fetch(self.a)
                    client.settle()
                self.wait_journal("download", self.a)
                quitter = clients.pop(gives_up)
                how(quitter)
                stays, = clients.values()
                stays.settle()
                self.hold.unlink()
                stays.wait("asset_ready", asset_id=self.a)
                self.assertEqual(self.journal("download"), [self.a])
                if how is cancel:
                    quitter.settle()
                    quitter.end()
                # The app hears of every file that is new in the cache.
                heard = 1 if gives_up == "app" and how is cancel else 0
                self.assertEqual(len(quitter.got("asset_ready")), heard)
                stays.end()
                self.assert_gone(server)

    def test_a_client_that_leaves_takes_its_requests_with_it(self) -> None:
        self.hold.touch()
        app, guest = self.app().sign_in(), self.guest().sign_in()
        guest.fetch(self.a, self.b, self.c)  # two at a time: the last one waits
        self.wait_journal("download", self.a, self.b)
        self.assertEqual(guest.end(), 0)
        app.fetch(self.d)  # behind it
        self.wait_journal("download", self.d)
        self.hold.unlink()
        app.wait("asset_ready", asset_id=self.d)
        self.assertEqual(sorted(self.journal("download")), [self.a, self.b, self.d])
        app.settle()
        self.assertEqual({e["asset_id"] for e in app.events if "asset_id" in e}, {self.d})

    # --- The two roles ---------------------------------------------------------------------

    def test_a_guest_may_not_act_for_the_user_nor_stop_the_server(self) -> None:
        picked = self.root / "picked.jpg"
        picked.write_bytes(b"jpeg")
        self.srv = self.make_server(db_path=self.db)
        self.srv.db.enqueue_uploads([{"path": str(picked)}], hold=True)
        self.srv.shutdown()
        guest, other = self.guest().sign_in(), self.guest().sign_in()
        for n, cmd in enumerate(("auth_login", "sign_out", "clear_library", "upload_release", "sync_stop",
                                 "delete_asset", "deletions_apply")):
            guest.send(cmd, id=20 + n, upload_ids=[1])
            self.assertEqual(guest.wait("error", id=20 + n)["code"], "downloads_only")
        guest.send("shutdown", id=30)
        guest.wait("shutdown", id=30, ok=True)
        self.assertEqual(guest.exit_code(), 0)
        other.fetch(self.a)
        other.wait("asset_ready", asset_id=self.a)
        self.assertEqual(self.rows("SELECT state FROM upload_queue"), [("held",)])

    def test_the_app_gets_its_whole_start_on_a_server_a_guest_started(self) -> None:
        picked = self.root / "picked.jpg"
        picked.write_bytes(b"jpeg")
        self.srv = self.make_server(db_path=self.db)
        self.srv.db.enqueue_uploads([{"path": str(picked)}], hold=True)
        self.srv.shutdown()
        self.change("INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', ?, 1)", self.b)
        self.change("UPDATE sources SET account_id = ''")  # last synced before Chitra recorded the owner
        stale = self.root / "cache" / ".chitra_stale"
        stale.write_bytes(b"part")
        self.hold.touch()
        guest = self.guest().sign_in()
        guest.fetch(self.a)
        self.wait_journal("download", self.a)
        self.assertTrue(stale.exists())
        self.assertEqual(self.rows("SELECT account_id FROM sources WHERE source_id = 'icloud'"), [("",)])
        self.assertEqual(self.rows("SELECT state FROM upload_queue"), [("held",)])

        app = self.app().sign_in()
        app.wait("deletions_held", count=1, notify=True)
        self.assertEqual(app.got("upload_state")[0]["state"], "queued")
        self.assertNotEqual(self.rows("SELECT account_id FROM sources WHERE source_id = 'icloud'"), [("",)])
        app.wait_log("Swept 1 orphaned")
        self.assertFalse(stale.exists())
        self.hold.unlink()
        guest.wait("asset_ready", asset_id=self.a)
        app.settle()
        guest.settle()
        self.assertEqual(guest.got("deletions_held") + guest.got("upload_state") + guest.got("capabilities"), [])
        self.assertEqual(len(self.journal("server")), 1)

    def test_the_app_opens_the_libraries_of_a_session_a_guest_resumed(self) -> None:
        guest = self.guest().sign_in()
        guest.settle()
        self.assertEqual(self.journal("libraries"), [])
        self.app().sign_in()
        self.wait_journal("libraries", "opened")
        self.assertEqual(len(self.journal("session")), 1)

    def test_the_app_finishes_a_library_removal_on_a_server_a_guest_started(self) -> None:
        marker = self.db.with_name("library-removal")
        marker.touch()
        guest = self.guest().start()
        guest.send("auth_resume")
        guest.wait("auth_state", state="needs_login")
        self.assertTrue(marker.exists())
        app = self.app().start()
        app.wait("library_cleared")
        app.wait("auth_state", state="needs_login")
        self.assertFalse(marker.exists())
        self.assertEqual(self.rows("SELECT COUNT(*) FROM assets"), [(0,)])

    def test_the_app_can_come_back_while_a_guest_stays(self) -> None:
        self.hold.touch()
        guest = self.guest().sign_in()
        guest.fetch(self.a)
        for _ in range(3):
            app = self.app().sign_in()
            app.settle()
            self.assertEqual(app.end(), 0)
        self.hold.unlink()
        guest.wait("asset_ready", asset_id=self.a)
        self.assertEqual(len(self.journal("server")), 1)

    def test_an_app_that_comes_back_brings_its_pause(self) -> None:
        guest = self.guest().sign_in()  # keeps the server
        files = [self.root / f"{name}.jpg" for name in ("a", "b", "bad")]
        for file in files:
            file.write_bytes(b"jpeg")

        def upload(app: Client, file: Path, state: str = "done") -> None:
            app.send("upload", id=5, files=[{"path": str(file)}])
            app.wait("upload_state", path=str(file), state=state)

        self.assertEqual(self.app().sign_in().end(), 0)
        app = self.app().sign_in(sync_paused=True)
        self.guest().sign_in()  # not paused, which is not for a guest to say
        # The fake can't read an upload back, which asks for an incremental sync, just after the
        # upload is said to be done. It has asked by the time the next file, which it doesn't
        # take and so asks nothing for, has failed.
        upload(app, files[0])
        upload(app, files[2], state="failed")
        app.send("sync_start", mode="full")
        app.wait("sync_progress", phase="idle")
        self.assertEqual(self.journal("sync"), ["full"])
        # Its passes too: the idle they end with would reach the next app, and pass for its own.
        self.wait_until(lambda: not self.status()["sync"]["running"], "the full sync's end")
        self.assertEqual(app.end(), 0)

        app = self.app().sign_in()
        upload(app, files[1])
        self.wait_journal("sync", "incremental")
        app.wait("sync_progress", phase="idle")
        app.send("sync_start", mode="full")
        self.wait_until(lambda: self.journal("sync") == ["full", "incremental", "full"], "the sync asked for")
        guest.settle()
        self.assertEqual(len(self.journal("server")), 1)

    def test_the_apps_shutdown_leaves_the_server_working_for_a_guest(self) -> None:
        for closes_stdin in (True, False):
            with self.subTest(closes_stdin=closes_stdin):
                (self.root / "journal").unlink(missing_ok=True)
                for cached in (self.root / "cache" / "originals").rglob("*.*"):
                    cached.unlink()
                self.hold.touch()
                guest, app = self.guest().sign_in(), self.app().sign_in()
                server, = self.servers()
                guest.fetch(self.a)
                self.wait_journal("download", self.a)
                app.send("shutdown", id=9)
                if closes_stdin:  # as ICloudSource::stop() does
                    app.leave()
                self.assertEqual(app.exit_code(), 0)
                self.assertEqual(len(app.got("shutdown", id=9, ok=True)), 1)
                guest.settle()
                self.hold.unlink()
                guest.wait("asset_ready", asset_id=self.a)
                self.assertEqual(self.journal("download"), [self.a])

                app = self.app().sign_in()
                app.send("sync_start", mode="incremental")
                app.wait("sync_progress", phase="changes")
                app.wait("sync_progress", phase="idle")
                app.fetch(self.b)
                app.wait("asset_ready", asset_id=self.b)
                self.assertEqual(len(self.journal("server")), 1)
                self.assertEqual((guest.end(), app.end()), (0, 0))
                self.assert_gone(server)

    def test_signing_out_answers_what_a_guest_waits_for(self) -> None:
        for remove in (False, True):
            with self.subTest(remove_library=remove):
                (self.root / "journal").unlink(missing_ok=True)
                self.hold.touch()
                if remove:  # the first round signed out
                    self.srv = self.make_server(db_path=self.db, load_apple_id_fn=None, save_apple_id_fn=None,
                                                clear_apple_id_fn=None)
                    self.srv._do_auth_login(ALICE, "pw")
                    self.srv.shutdown()
                app, guest = self.app().sign_in(), self.guest().sign_in()
                server, = self.servers()
                guest.fetch(self.a, self.b, self.c)
                guest.send("asset_link", asset_id=self.d, request_id=5)
                self.wait_journal("link", self.d)
                self.wait_journal("download", self.a, self.b)
                app.send("sign_out", **({"remove_library": True} if remove else {}))
                for asset in (self.a, self.b, self.c):
                    guest.wait("asset_failed", asset_id=asset, tier="original")
                self.assertIn("error", guest.wait("asset_link", request_id=5))
                guest.wait("auth_state", state="needs_login")
                app.wait("auth_state", state="needs_login")
                guest.fetch(self.d)  # as if sent before it heard
                guest.wait("asset_failed", asset_id=self.d)
                self.assertEqual(app.got("asset_failed"), [])
                self.assertEqual(self.rows("SELECT COUNT(*) FROM assets"), [(0 if remove else 120,)])
                app.end()
                guest.end()
                self.assert_gone(server)

    # --- One server ------------------------------------------------------------------------

    def test_two_that_start_at_once_share_one_server(self) -> None:
        for _ in range(5):
            (self.root / "journal").unlink(missing_ok=True)
            clients = [self.guest(), self.app(), self.guest()]
            for client in clients:
                client.send("hello")
            for client in clients:
                client.wait("hello")
            server, = self.servers()
            for client in clients:
                self.assertEqual(client.end(), 0)
            self.assert_gone(server)

    def test_the_server_is_gone_after_its_last_client(self) -> None:
        def shut_down(client: Client) -> None:
            client.send("shutdown", id=9)
            client.wait("shutdown", id=9)
            self.assertEqual(client.exit_code(), 0)

        def stop_server(client: Client) -> None:
            signal.pidfd_send_signal(self.servers()[0], signal.SIGTERM)
            self.assertEqual(client.exit_code(), 0)

        ways: dict[str, Callable[[Client], Any]] = {
            "left": lambda client: self.assertEqual(client.end(), 0), "shutdown": shut_down,
            "killed": Client.close, "server terminated": stop_server}
        for name, way in ways.items():
            for busy in (False, True):
                with self.subTest(name, busy=busy):
                    (self.root / "journal").unlink(missing_ok=True)
                    app = self.app().start()
                    server, = self.servers()
                    self.assertEqual(stat.S_IMODE((self.db.parent / onlyone.SOCKET_NAME).stat().st_mode), 0o600)
                    if busy:  # with a request that never ends
                        self.hang.touch()
                        app.send("auth_resume")
                        self.wait_until(lambda: self.journal("session"), "the resume to ask iCloud")
                    way(app)
                    self.assert_gone(server)
                    self.hang.unlink(missing_ok=True)
                    self.assertFalse((self.db.parent / onlyone.SOCKET_NAME).exists())

    def test_sigterm_ends_the_server_whichever_thread_gets_it(self) -> None:
        (self.root / "signals_elsewhere").touch()
        app = self.app().start()
        server, = self.servers()
        signal.pidfd_send_signal(server, signal.SIGTERM)
        self.assert_gone(server)
        self.assertEqual(app.exit_code(), 0)

    def test_a_server_that_cannot_stop_is_gone_all_the_same(self) -> None:
        self.env["FAKE_HUB"] = json.dumps({"EXIT_SEC": 0.3})
        (self.root / "stuck").touch()
        ways: dict[str, Callable[[Client, int], Any]] = {
            "stdin closed": lambda client, _server: client.leave(),
            "shutdown": lambda client, _server: client.send("shutdown"),
            "server terminated": lambda _client, server: signal.pidfd_send_signal(server, signal.SIGTERM)}
        for name, way in ways.items():
            with self.subTest(name):
                (self.root / "journal").unlink(missing_ok=True)
                app = self.app().start()
                server, = self.servers()
                way(app, server)
                self.assert_gone(server)
                self.assertEqual(self.journal("shutdown"), ["stuck"])  # it was the deadline that ended it
                self.assertEqual(app.exit_code(), 0)
                self.assert_lock_free()

    def test_a_socket_of_another_user_is_told_nothing(self) -> None:
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(listener.close)
        dir_fd = os.open(self.db.parent, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, dir_fd)
        listener.bind(onlyone.socket_path(dir_fd))
        listener.listen()
        told = []

        def welcome_anyone() -> None:
            conn, _ = listener.accept()
            with conn:
                told.append(conn.recv(65536))
                with contextlib.suppress(BrokenPipeError):
                    conn.sendall(b"welcome\n=0\n")

        impostor = threading.Thread(target=welcome_anyone, daemon=True)
        impostor.start()
        with patch("os.getuid", return_value=os.getuid() + 1), self.assertRaises(SystemExit) as end:
            starter.start(self.db.parent, [])
        impostor.join(GUARD_SEC)
        self.assertEqual(told, [b""])
        self.assertIn("Another user", str(end.exception.code))  # Python prints it, and exits with 1

    def test_a_server_that_cannot_be_started_leaves_the_library_free(self) -> None:
        with patch("subprocess.Popen", side_effect=BlockingIOError(errno.EAGAIN, "try again")), \
                patch.object(starter, "_print_log") as said:
            self.assertEqual(starter.start(self.db.parent, []), 1)
        self.assertIn(b"try again", said.call_args.args[0])
        self.assert_lock_free()
        self.assert_lock_free(onlyone.START_LOCK_NAME)

    def test_a_server_that_nobody_connects_to_ends(self) -> None:
        lock = onlyone.wait_for_turn(self.db.parent, 0)
        proc = subprocess.Popen(
            [sys.executable, "-m", "chitra_sync.cli", "server", "--db", str(self.db), "--cache-dir",
             str(self.root / "cache"), "--session-dir", str(self.sessions), "--lock-fd", str(lock)],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, pass_fds=(lock,),
            env={**self.env, "FAKE_HUB": json.dumps({"FIRST_CLIENT_SEC": 0.2})})
        os.close(lock)
        self.addCleanup(proc.stdout.close)
        self.assertEqual(proc.stdout.read(), b"ready\n")
        self.assertEqual(proc.wait(GUARD_SEC), 0)
        self.assertFalse((self.db.parent / onlyone.SOCKET_NAME).exists())
        self.assert_lock_free()

    def test_without_sockets_nobody_is_served(self) -> None:
        (self.root / "no_sockets").touch()
        for client in (self.app(), self.guest()):
            self.assertEqual(client.exit_code(), starter.EXIT_NOT_SHAREABLE)
            self.assertEqual(client.events, [])
            self.assertIn("Could not listen for clients", client.log.read_text())
        self.assert_lock_free()
        self.assert_lock_free(onlyone.START_LOCK_NAME)

    def test_the_server_outlives_the_client_that_started_it(self) -> None:
        guest = self.guest().start()
        app = self.app().sign_in()
        server, = self.servers()
        pid, = map(int, self.journal("server"))
        self.assertEqual(os.getsid(pid), pid)  # no Ctrl+C in the command's terminal reaches it
        guest.close()
        app.fetch(self.a)
        app.wait("asset_ready", asset_id=self.a)
        self.assert_running(server)

    def test_a_crashed_server_is_replaced(self) -> None:
        app = self.app().start()
        server, = self.servers()
        signal.pidfd_send_signal(server, signal.SIGKILL)
        self.assertEqual(app.exit_code(), 1)
        self.assertTrue((self.db.parent / onlyone.SOCKET_NAME).exists())
        self.app().sign_in()

    def test_a_client_after_an_update_gets_a_server_of_its_own(self) -> None:
        self.hold.touch()
        (self.root / "build").write_text("old")
        old = self.guest().sign_in()
        old.fetch(self.a)
        self.wait_journal("download", self.a)
        (self.root / "build").write_text("new")  # Chitra was updated
        app = self.app().start()
        self.assertEqual(old.exit_code(), 0)
        old.wait("asset_failed", asset_id=self.a)
        servers = self.journal("server")
        self.assertEqual(len(servers), 2)
        app.settle()

    def test_one_that_waits_for_the_lock_ends_with_whoever_started_it(self) -> None:
        lock = onlyone.wait_for_turn(self.db.parent, 0)  # a server on its way out
        self.addCleanup(lambda: lock is not None and os.close(lock))
        guest, app = self.guest(), self.app()
        for client in (guest, app):
            client.send("hello")
        self.wait_until(lambda: self.blocked(guest) and self.blocked(app), "both to wait")
        self.assertEqual(guest.end(), 0)
        self.assertEqual((guest.events, self.journal("server")), ([], []))
        os.close(lock)
        lock = None
        app.wait("hello")

    def blocked(self, client: Client) -> bool:
        """Waiting for a lock, as the kernel lists it."""
        return client.starter is not None and any(" -> " in line and f" {client.starter.pid} " in line
                   for line in Path("/proc/locks").read_text().splitlines())


class GuestAnswerTests(AccountTestCase):
    """What a guest is answered as the session it was using ends."""

    def setUp(self) -> None:
        super().setUp()
        self.sent: list[tuple[dict[str, Any], Any]] = []
        outlet = SimpleNamespace(send=lambda payload, clients: self.sent.append((payload, clients)))
        self.srv.shutdown()
        self.srv = self.make_server(outlet=outlet)
        self.srv._do_auth_login(ALICE, "pw")

    def answers(self, event: str) -> list[dict[str, Any]]:
        return [payload for payload, clients in self.sent if payload["event"] == event and clients == ("guest",)]

    def test_an_answer_under_way_as_the_app_signs_out_still_arrives(self) -> None:
        photo = self.zones[ALICE].asset_name(3)
        old, emit = self.srv, self.srv._downloader._emit
        taken, signed_out = threading.Event(), threading.Event()
        self.addCleanup(signed_out.set)

        def late(payload: dict[str, Any], clients: Any) -> None:
            taken.set()  # it is nobody's request any more, and not answered yet
            signed_out.wait(GUARD_SEC)
            emit(payload, clients)

        old._downloader._emit = late
        old._open_asset_download = lambda asset, version: SimpleNamespace(content=b"the file")
        old.handle_command({"cmd": "fetch_assets", "tier": "original", "asset_ids": [photo], "priority": "high"}, "guest")
        self.assertTrue(taken.wait(GUARD_SEC))
        self.srv = old.handle_command({"cmd": "sign_out"})
        signed_out.set()
        old._downloader.join(GUARD_SEC)
        self.assertEqual([e["asset_id"] for e in self.answers("asset_ready") + self.answers("asset_failed")], [photo])
        old._emit({"event": "albums_updated"})  # what the app gets stays with the session that ended
        old._emit({"event": "asset_ready"}, (None,))
        self.assertEqual([p for p, _ in self.sent if p["event"] in ("albums_updated", "asset_ready") and p.keys() == {"event"}], [])

    def test_a_signed_out_guest_hears_of_a_shared_album_photo_by_its_source(self) -> None:
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'S')")
            cur.execute("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day) "
                        "VALUES ('icloud_shared', 'stream', 'SharedStream:x', 'm', 0, 19700101)")
        self.send("sign_out")
        self.srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "asset_ids": ["stream", "gone"]}, "guest")
        self.assertEqual([(e["source_id"], e["asset_id"], e["tier"]) for e in self.answers("asset_failed")],
                         [("icloud_shared", "stream", "thumb"), ("icloud", "gone", "thumb")])


class SupersededResumeTests(AccountTestCase):
    """The app signs in while a guest's resume is still under way."""

    def sign_in_during(self, hold: threading.Event, asked: threading.Event) -> None:
        self.srv.handle_command({"cmd": "auth_resume"}, "guest")
        self.assertTrue(asked.wait(GUARD_SEC))
        resume, = (t for t in threading.enumerate() if t.name == "chitra-sign-in")
        self.send("auth_login", apple_id=BOB, password="pw")
        self.wait(self.auth_states, "the sign-in")
        hold.set()
        resume.join(GUARD_SEC)
        self.assertEqual(self.auth_states(), ["authenticated"])
        self.assertTrue(self.srv._auth_ready.is_set())
        self.assertEqual(self.srv._apple_id, BOB)
        self.assertIs(self.srv._session_guard, self.srv._api_guard)

    def held(self, result: Callable[..., Any], *, only: str = "", fails: bool = False,
             ) -> tuple[Callable[..., Any], threading.Event, threading.Event]:
        """``result``, whose first call (for the account ``only``) waits for the first event and
        sets the second."""
        hold, asked = threading.Event(), threading.Event()
        self.addCleanup(hold.set)

        def call(*args: Any, **kwargs: Any) -> Any:
            if not asked.is_set() and (not only or args[0] == only):
                asked.set()
                hold.wait(GUARD_SEC)
                if fails:
                    raise OSError("unreadable")
            return result(*args, **kwargs)

        return call, hold, asked

    def resume_and_login(self, *, login_fails: bool) -> None:
        """The resume has claimed the session when the login starts, and goes on before that claims it."""
        self.srv._factory, answer_login, login_asked = self.held(self.apple.service, only=BOB, fails=login_fails)
        reuse, go_on, resume_asked = self.held(lambda _api: True)
        with patch("chitra_sync.server.reuse_cached_session", reuse):
            self.srv.handle_command({"cmd": "auth_resume", "apple_id": ALICE}, "guest")
            self.assertTrue(resume_asked.wait(GUARD_SEC))
            guard = self.srv._session_guard
            self.assertIsNotNone(guard)
            resume, = (t for t in threading.enumerate() if t.name == "chitra-sign-in")
            self.send("auth_login", apple_id=BOB, password="pw")
            self.assertTrue(login_asked.wait(GUARD_SEC))
            if login_fails:
                answer_login.set()
                self.wait(self.auth_states, "the login")
            go_on.set()
            resume.join(GUARD_SEC)
        self.assertFalse(self.srv._auth_ready.is_set())
        self.assertIsNone(self.srv._api)
        self.assertIsNone(self.saved_id)
        self.assertTrue(guard._closed)
        answer_login.set()

    def test_one_that_goes_on_after_the_login_failed(self) -> None:
        self.resume_and_login(login_fails=True)
        self.assertEqual(self.auth_states(), ["needs_login"])
        with patch.object(self.srv._outlet, "send") as send:
            self.srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "asset_ids": ["p"]}, "guest")
        (failed, clients), = (call.args for call in send.call_args_list)
        self.assertEqual((failed["event"], failed["asset_id"], clients), ("asset_failed", "p", ("guest",)))

    def test_one_that_goes_on_before_the_login_succeeds(self) -> None:
        self.resume_and_login(login_fails=False)
        self.wait(self.auth_states, "the login")
        self.assertEqual(self.auth_states(), ["authenticated"])
        self.assertTrue(self.srv._auth_ready.is_set())
        self.assertEqual((self.srv._apple_id, self.saved_id), (BOB, BOB))
        self.assertIs(self.srv._session_guard, self.srv._api_guard)
        self.assertFalse(self.srv._api_guard._closed)

    def test_one_asked_for_as_the_old_session_expires_waits_for_the_login(self) -> None:
        self.srv._do_auth_login(ALICE, "pw")
        old = self.srv._current_session()
        self.srv._factory, answer_login, login_asked = self.held(self.apple.service)
        self.send("auth_login", apple_id=ALICE, password="pw")
        self.assertTrue(login_asked.wait(GUARD_SEC))
        login = self.srv._newest_sign_in
        # As a download under the old session does, on a thread that runs no sign-in.
        self.assertTrue(self.srv._report_refused(old, PhotosAuthError("401 Unauthorized")))
        self.assertEqual(self.auth_states()[-1], "session_expired")

        with patch.object(self.srv, "_emit", wraps=self.srv._emit) as emit:
            self.srv.handle_command({"cmd": "auth_resume"}, "guest")
            self.assertEqual([call for call in emit.call_args_list if call.args[0]["event"] == "auth_state"], [])
        self.assertIs(self.srv._newest_sign_in, login)
        answer_login.set()
        self.wait(lambda: self.auth_states()[-1] != "session_expired", "the login")
        self.assertEqual(self.auth_states(), ["authenticated", "session_expired", "authenticated"])
        self.assertTrue(self.srv._auth_ready.is_set())

    def test_one_that_finds_no_saved_sign_in(self) -> None:
        self.srv._load_apple_id, *events = self.held(lambda: None)
        self.sign_in_during(*events)

    def test_one_that_finds_another_saved_sign_in(self) -> None:
        self.srv._load_apple_id, *events = self.held(lambda: ALICE)
        self.sign_in_during(*events)

    def test_one_that_is_still_opening_its_session(self) -> None:
        self.saved_id = ALICE
        self.srv._factory, *events = self.held(self.apple.service)
        self.sign_in_during(*events)

    def test_one_that_fails_to_open_its_session(self) -> None:
        def service(apple_id: str, **kwargs: Any) -> Any:
            if apple_id == ALICE:
                raise OSError("unreadable")
            return self.apple.service(apple_id, **kwargs)

        self.saved_id = ALICE
        self.srv._factory, *events = self.held(service)
        self.sign_in_during(*events)


class SharedFetchTests(AccountTestCase):
    """How urgent a shared fetch is, signed out so that nothing is taken from the queue."""

    def fetch(self, client: str | None, priority: str) -> None:
        self.srv.handle_command({"cmd": "fetch_assets", "tier": "original", "asset_ids": ["p"],
                                 "priority": priority}, client)

    def cancel(self, client: str | None) -> None:
        self.srv.handle_command({"cmd": "cancel_fetches", "tier": "original", "asset_ids": ["p"]}, client)

    def test_as_urgent_as_the_most_urgent_that_is_left(self) -> None:
        downloads = self.srv._downloader
        self.fetch(None, "normal")
        self.fetch("guest", "high")
        self.assertEqual(downloads._fetch_state["p", "original"].prio, PRIO_VIEWER_OR_EXPORT)
        self.cancel("guest")
        self.assertEqual(downloads._fetch_state["p", "original"].prio, PRIO_BACKGROUND)
        self.cancel("guest")  # not its to cancel
        with downloads._cond:
            self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[:2], ("p", "original"))
            self.assertIsNone(downloads._pop_fetch_locked(viewer_only=True))
        self.cancel(None)
        self.assertTrue(downloads._fetch_state["p", "original"].cancelled)

    def test_a_guest_uses_every_worker_while_the_app_is_away(self) -> None:
        for app_here, taken in ((True, 1), (False, 2)):
            with self.subTest(app_here=app_here):
                self.srv.shutdown()
                self.srv = self.make_server(app_here=app_here)
                downloads = self.srv._downloader
                self.srv.handle_command({"cmd": "fetch_assets", "tier": "original", "asset_ids": ["p", "q", "r"],
                                         "priority": "export"}, "guest")
                with downloads._cond:
                    popped = [downloads._pop_fetch_locked(viewer_only=True) for _ in range(2)]
                self.assertEqual(len([p for p in popped if p]), taken)

    def test_a_request_just_before_the_answer_keeps_the_image(self) -> None:
        """The user opens it after the index's download was recorded and before that is answered."""
        self.fetch_display("guest", make_way=True)
        downloads, record = self.srv._downloader, self.srv.db.record_cache_entry
        made_way: list[bool] = []

        def record_then_open(*args: Any, make_way: bool = False) -> None:
            record(*args, make_way=make_way)
            made_way.append(make_way)
            if len(made_way) == 1:
                self.fetch_display(None)

        with downloads._cond:
            aid, tier, gen = downloads._pop_fetch_locked(viewer_only=True)
        with (patch.object(self.srv.db, "record_cache_entry", record_then_open),
              patch.object(downloads, "_download", return_value=1)):
            downloads.download_one(aid, tier, gen)
        self.assertEqual(made_way, [True, False])

    def test_the_app_hears_of_a_file_whose_guest_gave_up_as_it_was_recorded(self) -> None:
        downloads, record = self.srv._downloader, self.srv.db.record_cache_entry
        self.fetch("guest", "high")

        def record_then_cancel(*args: Any, **kwargs: Any) -> None:
            record(*args, **kwargs)
            self.cancel("guest")

        with downloads._cond:
            aid, tier, gen = downloads._pop_fetch_locked(viewer_only=True)
        with (patch.object(self.srv.db, "record_cache_entry", record_then_cancel),
              patch.object(downloads, "_download", return_value=1)):
            downloads.download_one(aid, tier, gen)
        self.assertEqual([(e["asset_id"], e["tier"]) for e in self.events("asset_ready")], [("p", "original")])

    def test_the_worker_kept_for_the_viewer_is_free_once_the_app_leaves(self) -> None:
        """It looks again when it is woken, and nothing wakes it after that."""
        downloads = self.srv._downloader
        for asset_id in ("p", "q"):
            self.srv.handle_command({"cmd": "fetch_assets", "tier": "original", "asset_ids": [asset_id],
                                     "priority": "export"}, "guest")
        waiting = threading.Event()
        taken: list[Any] = []

        def worker() -> None:
            with downloads._cond:
                taken.append(downloads._pop_fetch_locked(viewer_only=True))
                waiting.set()  # under the lock: nobody can notify before the wait
                downloads._cond.wait()
                taken.append(downloads._pop_fetch_locked(viewer_only=True))

        with downloads._cond:
            self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[0], "p")
        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        self.assertTrue(waiting.wait(GUARD_SEC))
        drop_client = downloads.drop_client

        def drop_and_let_it_look(client: Any) -> None:
            drop_client(client)
            thread.join(GUARD_SEC)

        with patch.object(downloads, "drop_client", drop_and_let_it_look):
            self.srv.client_left(None)
        self.assertFalse(thread.is_alive())
        self.assertIsNone(taken[0])
        self.assertEqual(taken[1] and taken[1][0], "q")

    def fetch_display(self, client: str | None, **fields: Any) -> None:
        self.srv.handle_command({"cmd": "fetch_assets", "tier": "display", "asset_ids": ["p"], "priority": "high",
                                 **fields}, client)

    def test_the_apps_stream_has_only_what_is_the_apps(self) -> None:
        for clients in (None, (None,), ("guest", None), ("guest",), ()):
            self.srv._emit({"event": "asset_ready", "clients": repr(clients)}, clients)
        self.assertEqual([e["clients"] for e in self.events("asset_ready")], ["None", "(None,)", "('guest', None)"])

    def test_a_request_that_comes_as_another_is_answered_gets_its_own_answer(self) -> None:
        answered: list[tuple[str, Any]] = []

        class Outlet:
            def send(_, payload: dict[str, Any], clients: Any) -> None:
                if payload["event"] == "asset_failed":
                    answered.append((payload["asset_id"], clients))
                    if len(answered) == 1:  # the worker isn't done with this download yet
                        self.fetch("late", "high")

        self.srv.shutdown()
        self.srv = self.make_server(outlet=Outlet())
        self.fetch("first", "high")
        self.srv._auth_ready.set()  # with no session: every download fails
        self.wait(lambda: len(answered) >= 2, "both answers")
        self.assertEqual(answered, [("p", ("first",)), ("p", ("late",))])


class ListeningTests(unittest.TestCase):
    def test_only_a_server_that_answers_and_stays_listens(self) -> None:
        """One that closes before it answers is on its way out: `start` starts the next one."""
        for answer, listening in ((None, None), (b"", None), (b"{", None), (b"[]", None),
                                  (b'{"stopping":true}', None), (b'{"app":false,"stopping":false}', True)):
            with self.subTest(answer=answer), patch.object(starter, "_ask", lambda *_, a=answer: a):
                self.assertIs(starter._listening(Path("/nonexistent")), listening)


if __name__ == "__main__":
    unittest.main()
