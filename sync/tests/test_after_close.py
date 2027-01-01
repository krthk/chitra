"""What goes on once the app has closed (#620): real `serve` processes and the server they start,
as in test_shared_server.py."""

from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Callable
from unittest.mock import Mock, patch

from test_shared_server import GUARD_SEC, Client, SharedServerCase

from chitra_sync import hub, onlyone
from chitra_sync.server import LOOKUP_BATCH_ASSETS

LOOKUPS = 120 // LOOKUP_BATCH_ASSETS + 1  # to go through the fake library's photos once
# What the user can change in iCloud: the command and its fields, the requests it takes for 500 photos, and
# what the catalog then says. In this order each has what it needs, and deleting comes last.
CHANGES: dict[str, tuple[dict[str, Any], int, str, int]] = {
    "album_add": ({"album_id": "AL"}, 5, "SELECT COUNT(*) FROM album_assets WHERE album_id = 'AL'", 500),
    "album_remove": ({"album_id": "AL"}, 5, "SELECT COUNT(*) FROM album_assets WHERE album_id = 'AL'", 0),
    "set_favorite": ({"source_id": "icloud", "favorite": True}, 5,
                     "SELECT COUNT(*) FROM assets WHERE source_id = 'icloud' AND is_favorite = 1", 500),
    "shared_album_remove": ({"album_id": "FRIENDS"}, 5,
                            "SELECT COUNT(*) FROM album_assets WHERE album_id = 'FRIENDS'", 0),
    "album_create": ({"title": "Trip"}, 1, "SELECT COUNT(*) FROM albums WHERE title = 'Trip'", 1),
    "album_rename": ({"album_id": "AL", "title": "Trips", "old_title": "Album AL"}, 1,
                     "SELECT COUNT(*) FROM albums WHERE album_id = 'AL' AND title = 'Trips'", 1),
    "album_delete": ({"album_id": "AL"}, 1, "SELECT COUNT(*) FROM albums WHERE album_id = 'AL' AND is_deleted = 0", 0),
    "delete_asset": ({"source_id": "icloud"}, 5,
                     "SELECT COUNT(*) FROM assets WHERE source_id = 'icloud' AND is_deleted = 0", 0),
}


class WorkCase(SharedServerCase):
    def setUp(self) -> None:
        super().setUp()
        self.hold_sync, self.hold_upload = self.root / "hold_sync", self.root / "hold_upload"
        self.zone(new=3)

    def zone(self, **changes: int) -> None:
        (self.root / "zone").write_text(json.dumps(changes))

    def open(self, **fields: Any) -> Client:
        return self.app().sign_in(**{"work_after_close": True, **fields})

    def syncing(self, held: str = "changes", mode: str = "incremental", **fields: Any) -> Client:
        """The app, with a sync whose next request of the kind ``held`` doesn't end."""
        self.hold_sync.write_text(held)
        app = self.open(**fields)
        app.send("sync_start", mode=mode)
        self.wait_until(lambda: any(r.startswith(held) for r in self.journal("request")), "the sync's request")
        return app

    def upload(self, app: Client, *names: str, **fields: Any) -> None:
        files = [self.root / f"{name}.jpg" for name in names]
        for file in files:
            file.write_bytes(b"jpeg")
        app.send("upload", id=5, files=[{"path": str(file)} for file in files], **fields)
        app.wait("upload_queued", id=5, ok=True)

    def connect(self, role: str, **fields: Any) -> socket.socket:
        """To the server that runs, with this first line."""
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(sock.close)
        sock.settimeout(GUARD_SEC)
        dir_fd = os.open(self.db.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            sock.connect(onlyone.socket_path(dir_fd))
        finally:
            os.close(dir_fd)
        sock.sendall(json.dumps({"role": role, **fields}).encode() + b"\n")
        return sock

    def ask(self, role: str, **fields: Any) -> dict[str, Any]:
        """As `chitra status` and `chitra stop` do."""
        with self.connect(role, **fields) as sock, sock.makefile("rb") as answer:
            return json.loads(answer.readline())

    def attempt(self) -> str:
        """Why the last sync came to nothing, as reads are told."""
        path = self.db.with_name("sync-attempt")
        return path.read_text() if path.exists() else ""

    def log(self) -> str:
        path = self.db.with_name(hub.LOG_NAME)
        return path.read_text() if path.exists() else ""

    def owe(self, *passes: str) -> None:
        """The people or the faces confirmed in photos are to be read from the start."""
        self.zone()
        for name in passes:
            self.change(f"UPDATE sync_zones SET {name}_backfilled = 0, {name}_sync_token = NULL")

    def finished(self, *passes: str) -> list[tuple]:
        return self.rows(f"SELECT {', '.join(name + '_backfilled' for name in passes)} FROM sync_zones "
                         "WHERE zone_name = 'PrimarySync'")

    def count(self) -> int:
        return self.rows("SELECT COUNT(*) FROM assets WHERE is_deleted = 0 AND asset_id LIKE 'alice%'")[0][0]


class AfterCloseTests(WorkCase):
    # --- Going on ----------------------------------------------------------------------------

    def test_a_sync_finishes_and_the_server_is_gone(self) -> None:
        app = self.syncing()
        server, = self.servers()
        self.assertEqual(app.end(), 0)
        self.assert_running(server)
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual(self.count(), 123)
        self.assertEqual(self.journal("sync"), ["incremental"])
        self.assertFalse((self.db.parent / onlyone.SOCKET_NAME).exists())
        self.assert_lock_free()
        self.assertIn("Chitra has closed; its sync, uploads and Shared Album posts go on", self.log())
        self.assertIn("Nothing is left to do until Chitra is open", self.log())

    def test_the_passes_after_a_sync_finish_too(self) -> None:
        self.zone()
        self.change("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0, "
                    "media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0")
        app = self.syncing("lookup")
        app.wait("background_progress", phase="media_types")
        server, = self.servers()
        app.end()
        report = self.ask("status")
        self.assertEqual((report["app"], report["background"]["phase"]), (False, "media_types"))
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual(self.rows("SELECT media_kinds_backfilled, details_backfilled FROM sync_zones "
                                   "WHERE zone_name = 'PrimarySync'"), [(1, 1)])

    def guest_syncs(self, then: Callable[[], None] = lambda: None, **fields: Any) -> None:
        """As `chitra sync` and the agent's `sync` tool do: they wait for the photos' changes only.
        ``then`` runs once the server has the request."""
        guest = self.guest().sign_in()
        guest.send("sync_start", id=7, unless_within=0, **fields)
        guest.settle()
        then()
        guest.wait("sync_ended", id=7, ok=True)
        guest.end()

    def test_a_pass_that_a_commands_sync_interrupts_goes_on_after_it(self) -> None:
        """#707: an agent that syncs every few minutes doesn't keep the window's passes from ending."""
        for name in ("people", "faces"):
            with self.subTest(name):
                self.owe(name)
                before = len(self.journal("server"))
                app = self.syncing(name)
                app.wait("background_progress", phase=name)
                server = self.servers()[-1]
                app.end()
                syncs = len(self.journal("sync"))
                self.guest_syncs(self.hold_sync.unlink, work_after_close=True)  # the pass gives way to it
                self.assert_gone(server)
                self.assertEqual(len(self.journal("server")), before + 1)
                self.assertEqual(len(self.journal("sync")), syncs + 1)
                self.assertEqual(self.finished(name), [(1,)])

    def test_a_commands_sync_finishes_the_passes_owed_without_the_window(self) -> None:
        """#707: the window that started them has gone, and with it its server: by an update, say."""
        self.owe("people", "faces")
        self.hold_sync.write_text("faces")
        guest = self.guest().sign_in()
        guest.send("sync_start", id=7, unless_within=0, work_after_close=True)
        guest.wait("sync_ended", id=7, ok=True)
        server, = self.servers()
        guest.end()
        self.wait_until(lambda: any(r.startswith("faces") for r in self.journal("request")), "the faces pass")
        report = self.ask("status")
        self.assertEqual((report["app"], report["sync"]["running"], report["background"]["phase"]),
                         (False, True, "faces"))
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual(self.finished("people", "faces"), [(1, 1)])

    def test_a_read_finishes_the_passes_owed_without_the_window(self) -> None:
        """The sync that a command's read of an old catalog starts (starter.py), and waits for nobody."""
        self.owe("people", "faces")
        read = subprocess.run(
            [sys.executable, "-m", "chitra_sync.cli", "sync", "--db", str(self.db), "--cache-dir",
             str(self.root / "cache"), "--session-dir", str(self.sessions), "--work-after-close"],
            stdin=subprocess.DEVNULL, capture_output=True, env=self.env, timeout=GUARD_SEC)
        self.assertEqual((read.returncode, read.stdout + read.stderr), (0, b""))
        for server in self.servers():
            self.assert_gone(server)
        self.assertEqual(self.finished("people", "faces"), [(1, 1)])

    def test_without_work_after_close_a_commands_sync_leaves_the_passes(self) -> None:
        self.owe("people", "faces")
        self.guest_syncs()
        server, = self.servers()
        self.assert_gone(server)
        self.assertEqual(self.finished("people", "faces"), [(0, 0)])

    def test_a_commands_sync_starts_no_upload_that_the_window_left_waiting(self) -> None:
        """#707: uploads are writes to iCloud, which the window's setting, not a command's, lets go on."""
        self.owe("faces")
        guest = self.guest().sign_in()
        self.hold_upload.touch()
        app = self.open(work_after_close=False)
        self.upload(app, "one", "two")
        self.wait_journal("upload", "one")
        app.end()  # the one under way finishes, the other waits
        self.hold_sync.write_text("faces")
        guest.send("sync_start", id=7, unless_within=0, work_after_close=True)
        guest.wait("sync_ended", id=7, ok=True)
        self.wait_until(lambda: any(r.startswith("faces") for r in self.journal("request")), "the faces pass")
        self.hold_upload.unlink()
        self.wait_until(lambda: not self.ask("status")["uploading"], "the upload under way")
        self.hold_sync.unlink()
        server, = self.servers()
        guest.end()
        self.assert_gone(server)
        self.assertEqual(self.journal("upload"), ["one"])
        self.assertEqual(len(self.rows("SELECT * FROM upload_queue")), 1)
        self.assertEqual(self.finished("faces"), [(1,)])

    def test_uploads_finish_with_the_sync_they_ask_for(self) -> None:
        self.hold_upload.touch()
        app = self.open()
        self.upload(app, "one", "two")
        self.wait_journal("upload", "one")
        server, = self.servers()
        app.end()
        self.assertTrue(self.ask("status")["uploading"])
        self.hold_upload.unlink()
        self.assert_gone(server)
        self.assertEqual(self.journal("upload"), ["one", "two"])
        self.assertEqual(self.rows("SELECT * FROM upload_queue"), [])
        # The fake can't read an upload back, which takes a sync. That one is waited for as well.
        self.assertIn("incremental", self.journal("sync"))
        self.assertEqual(self.count(), 123)

    def test_posts_to_a_shared_album_finish(self) -> None:
        (self.root / "shared_albums").touch()
        (self.root / "hold_post").touch()
        app = self.open()
        app.send("sync_start", mode="incremental")
        app.wait("albums_updated")
        app.wait("sync_progress", phase="idle")
        self.wait_until(lambda: not self.ask("status")["sync"]["running"], "the sync's end")  # just after that
        app.send("shared_album_add", id=9, album_id="FRIENDS", asset_ids=[self.a, self.b])
        self.wait_until(lambda: self.journal("post"), "the first post")
        server, = self.servers()
        app.end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        report = self.ask("status")
        self.assertEqual((report["posting"], report["sync"]["running"], report["uploading"]), (True, False, False))
        self.assert_running(server)
        (self.root / "hold_post").unlink()
        self.assert_gone(server)
        self.assertEqual(len(self.journal("post")), 2)
        self.assertNotIn("Error", self.log())

    def test_with_a_guest_here_posts_go_on_only_if_they_may(self) -> None:
        (self.root / "shared_albums").touch()
        for on in (False, True):
            with self.subTest(work_after_close=on):
                (self.root / "journal").unlink(missing_ok=True)
                (self.root / "hold_post").touch()
                app = self.open(work_after_close=on)
                guest = self.guest().sign_in()
                app.send("sync_start", mode="incremental")
                app.wait("sync_progress", phase="idle")
                app.send("shared_album_add", id=9, album_id="FRIENDS", asset_ids=[self.a, self.b])
                self.wait_until(lambda: self.journal("post"), "the first post")
                server, = self.servers()
                app.end()
                self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
                guest.settle()  # its leaving has been dealt with
                (self.root / "hold_post").unlink()
                self.wait_until(lambda: not self.ask("status")["posting"], "the run's end")
                self.assertEqual(len(self.journal("post")), 2 if on else 1)
                self.assert_running(server)
                guest.end()
                self.assert_gone(server)

    def drop_on_shared_album(self, app: Client) -> None:
        """Uploads a file for FRIENDS (#670), which holds on in its upload; the photo it uploads as is in
        the catalog, so it can be posted once the upload ends."""
        (self.root / "shared_albums").touch()
        app.send("sync_start", mode="incremental")
        app.wait("albums_updated")
        app.wait("sync_progress", phase="idle")
        self.wait_until(lambda: not self.ask("status")["sync"]["running"], "the sync's end")
        self.hold_upload.touch()
        self.upload(app, self.a, post_album_id="FRIENDS")
        self.wait_journal("upload", self.a)

    def test_files_dropped_on_a_shared_album_upload_and_are_posted(self) -> None:
        app = self.open()
        self.drop_on_shared_album(app)
        (self.root / "hold_post").touch()
        server, = self.servers()
        app.end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        self.assert_running(server)
        self.hold_upload.unlink()
        self.wait_until(lambda: self.journal("post"), "the post")
        self.assertTrue(self.ask("status")["posting"])
        self.assert_running(server)
        (self.root / "hold_post").unlink()
        self.assert_gone(server)
        self.assertEqual(len(self.journal("post")), 1)
        self.assertEqual(self.rows("SELECT * FROM shared_posts_waiting"), [])
        self.assertEqual(self.rows("SELECT * FROM upload_queue"), [])
        self.assertNotIn("Error", self.log())

    def test_without_work_after_close_files_dropped_on_a_shared_album_wait_to_be_posted(self) -> None:
        guest = self.guest().sign_in()  # keeps the server, which would otherwise end with the app
        app = self.open(work_after_close=False)
        self.drop_on_shared_album(app)
        server, = self.servers()
        app.end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        self.hold_upload.unlink()  # the upload under way finishes
        self.wait_until(lambda: not self.rows("SELECT * FROM upload_queue"), "the upload's end")
        guest.send("sync_start", id=7, unless_within=0)  # whose end looks at the queue again
        guest.wait("sync_ended", id=7, ok=True)
        guest.settle()
        self.wait_until(lambda: not self.ask("status")["posting"], "the end of any post")
        guest.end()
        self.assert_gone(server)
        self.assertEqual(self.journal("post"), [])
        self.assertEqual(self.rows("SELECT album_id, asset_id FROM shared_posts_waiting"), [("FRIENDS", self.a)])

    def test_the_undo_window_of_an_upload_waits_for_the_app(self) -> None:
        self.hold_upload.touch()
        app = self.open()
        self.upload(app, "one")
        self.wait_journal("upload", "one")
        self.upload(app, "undo", hold=True)
        self.wait_until(lambda: len(self.rows("SELECT 1 FROM upload_queue")) == 2, "both to be queued")
        server, = self.servers()
        app.end()
        self.hold_upload.unlink()
        self.assert_gone(server)
        self.assertEqual(self.journal("upload"), ["one"])
        self.assertEqual(self.rows("SELECT state FROM upload_queue"), [("held",)])

    def test_what_only_the_window_wanted_ends_with_it(self) -> None:
        self.hold.touch()
        cached = self.rows("SELECT * FROM cache_entries")
        app = self.syncing()
        app.fetch(self.a, self.b, self.c)
        self.wait_journal("download", self.a, self.b)
        server, = self.servers()
        app.end()
        self.hold_sync.unlink()  # which finds new photos, whose thumbnails nobody waits for
        self.assert_gone(server)
        self.assertEqual(sorted(self.journal("download")), [self.a, self.b])
        self.assertEqual(self.rows("SELECT * FROM cache_entries"), cached)

    def test_a_guest_stays_served_and_the_work_goes_on(self) -> None:
        guest = self.guest().sign_in()
        app = self.syncing()
        server, = self.servers()
        app.end()
        guest.fetch(self.a)
        guest.wait("asset_ready", asset_id=self.a)
        self.hold_sync.unlink()
        self.wait_until(lambda: self.count() == 123, "the sync")
        guest.settle()
        self.assert_running(server)
        guest.end()
        self.assert_gone(server)

    # --- Changes the user made (#784) -----------------------------------------------------------

    def fill(self) -> None:
        """A library of 500 photos, the album AL, and the Shared Album FRIENDS with 500 posts of the user's."""
        (self.root / "album").touch()
        (self.root / "shared_albums").touch()
        self.zone(new=380)
        app = self.open()
        app.send("sync_start", mode="incremental")
        self.wait_until(lambda: self.journal("sync") and not self.ask("status")["sync"]["running"], "the sync")
        server = self.servers()[-1]
        app.end()
        self.assert_gone(server)
        self.photos = [i for i, in self.rows("SELECT asset_id FROM assets WHERE source_id = 'icloud'")]
        self.assertEqual(len(self.photos), 500)
        self.change("INSERT INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms, can_remove)"
                    " SELECT 'icloud_shared', 'FRIENDS', asset_id, 0, 0, 1 FROM assets WHERE source_id = 'icloud'")
        (self.root / "journal").unlink()

    def changing(self, cmd: str, **fields: Any) -> Client:
        """The app, with a change to 500 photos whose first request doesn't end."""
        (self.root / "hold_write").touch()
        app = self.open(**fields)
        app.wait("capabilities", canAlbums=True, canSharedAlbums=True)
        app.send(cmd, id=9, **CHANGES[cmd][0], asset_ids=self.photos)
        self.wait_until(lambda: self.journal("write"), "the change's request")
        return app

    def test_changes_the_user_made_are_finished(self) -> None:
        """Whatever the setting and the pause say: they are for what goes on by itself."""
        self.assertEqual({*CHANGES, "deletions_apply"}, hub.CHANGE_COMMANDS)
        self.fill()
        for cmd, (_, requests, stored, left) in CHANGES.items():
            with self.subTest(cmd):
                (self.root / "journal").unlink(missing_ok=True)
                app = self.changing(cmd, work_after_close=cmd == "album_add", sync_paused=cmd != "album_add")
                server, = self.servers()
                app.end()
                listens = (self.db.parent / onlyone.SOCKET_NAME).exists()  # else it is on its way out
                (self.root / "hold_write").unlink()
                self.assert_gone(server)
                self.assertEqual((len(self.journal("write")), listens), (requests, True))
                self.assertEqual(self.rows(stored), [(left,)])
                self.assertEqual(self.journal("sync"), [])  # nothing new was started
                self.assert_lock_free()

    def test_a_change_that_ends_as_the_app_leaves_keeps_no_server(self) -> None:
        self.fill()
        for _ in range(3):
            (self.root / "journal").unlink(missing_ok=True)
            app = self.open()
            app.wait("capabilities", canAlbums=True)
            server, = self.servers()
            app.send("album_remove", id=9, album_id="AL", asset_ids=self.photos)
            app.end()
            self.assert_gone(server)
            self.assertEqual(len(self.journal("write")), 5)

    def test_a_change_that_fails_lets_the_server_end(self) -> None:
        self.fill()
        (self.root / "break_write").touch()
        for cmd in ("album_remove", "delete_asset"):
            with self.subTest(cmd):
                (self.root / "journal").unlink(missing_ok=True)
                app = self.changing(cmd)
                server, = self.servers()
                app.end()
                (self.root / "hold_write").unlink()
                self.assert_gone(server)
                self.assertEqual(len(self.journal("write")), 1)

    def test_a_change_ends_with_its_session_or_its_server(self) -> None:
        """With its request still held: nobody waits for that, and the rest isn't sent."""
        def sign_out(app: Client, server: int) -> None:
            app.send("sign_out")
            app.wait("auth_state", state="needs_login")
            app.end()

        def stop(app: Client, server: int) -> None:
            app.end()
            self.assertTrue(self.ask("stop")["stopping"])

        def terminate(app: Client, server: int) -> None:
            app.end()
            signal.pidfd_send_signal(server, signal.SIGTERM)

        def update(app: Client, server: int) -> None:
            app.end()
            (self.root / "build").write_text("new")
            after = self.app().sign_in()
            successor = self.servers()[-1]
            after.end()
            self.assert_gone(successor)  # or the next round's app would find it

        self.fill()
        for how in (stop, terminate, update, sign_out):
            with self.subTest(how.__name__):
                (self.root / "journal").unlink(missing_ok=True)
                app = self.changing("album_remove")
                server, = self.servers()
                how(app, server)
                self.assert_gone(server)
                self.assertEqual(len(self.journal("write")), 1)

    def refused(self, cmd: str) -> tuple[Client, int]:
        """The app has left during a change, and a guest, which stays, had iCloud refuse the session."""
        (self.root / "refuse_downloads").unlink(missing_ok=True)
        (self.root / "journal").unlink(missing_ok=True)
        guest = self.guest().sign_in()
        app = self.changing(cmd)
        server, = self.servers()
        app.end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        (self.root / "refuse_downloads").touch()
        guest.fetch(self.photos[0])
        guest.wait("auth_state", state="session_expired")
        return guest, server

    def test_a_change_of_a_refused_session_is_not_waited_for(self) -> None:
        self.fill()
        guest, server = self.refused("album_remove")
        guest.end()
        self.assert_gone(server)
        self.assertTrue((self.root / "hold_write").exists())  # its request never ended
        self.assertEqual(len(self.journal("write")), 1)

    def test_a_change_of_a_refused_session_asks_nothing_more(self) -> None:
        """Of iCloud: no lookup either."""
        self.fill()
        for cmd in ("album_add", "album_remove", "set_favorite", "delete_asset", "shared_album_remove"):
            with self.subTest(cmd):
                guest, server = self.refused(cmd)
                requests = self.journal("request")
                (self.root / "hold_write").unlink()
                self.wait_journal("change", "ended")
                asked = self.journal("request"), len(self.journal("write"))
                guest.end()
                self.assert_gone(server)
                self.assertEqual(asked, (requests, 1))

    def test_an_app_that_comes_back_during_a_change_is_served(self) -> None:
        self.fill()
        self.changing("album_remove").end()
        server, = self.servers()
        app = self.open()
        app.fetch(self.a)
        app.wait("asset_ready", asset_id=self.a)
        app.send("album_add", id=10, album_id="AL", asset_ids=[self.a])
        app.wait("album_added", id=10, code="write_busy")
        (self.root / "hold_write").unlink()
        app.wait("albums_updated")
        self.assertEqual(len(self.journal("write")), 5)
        app.settle()
        self.assert_running(server)
        app.end()
        self.assert_gone(server)
        self.assertEqual((len(self.journal("server")), len(self.journal("session"))), (1, 1))

    # --- Not going on --------------------------------------------------------------------------

    def test_nothing_goes_on_when_it_should_not(self) -> None:
        def nothing(app: Client) -> None:
            pass

        def pause(app: Client) -> None:
            app.send("sync_stop")

        def switch_off(app: Client) -> None:
            app.send("work_after_close", on=False)

        def sign_out(app: Client) -> None:
            app.send("sign_out")
            app.wait("auth_state", state="needs_login")

        ways: dict[str, tuple[dict[str, Any], Callable[[Client], None]]] = {
            "switched off": ({"work_after_close": False}, nothing), "not said": ({"work_after_close": None}, nothing),
            "switched off later": ({}, switch_off), "paused": ({}, pause),
            "signed out": ({}, sign_out)}
        for name, (fields, then) in ways.items():
            with self.subTest(name):
                (self.root / "journal").unlink(missing_ok=True)
                app = self.syncing(**fields)
                then(app)
                server, = self.servers()
                app.end()
                self.assert_gone(server)  # although the sync's request is still held
                self.assertEqual((self.count(), self.attempt()), (120, ""))  # cut short is not failed
                self.assertNotIn("go on", self.log())

    def test_a_library_removal_waits_for_the_app(self) -> None:
        app = self.syncing()
        app.send("sign_out", remove_library=True)
        server, = self.servers()
        app.end()
        self.assert_gone(server)
        # How far the removal got before the app's end reached the server is anyone's guess (#647).
        # Cut short, its marker is what has the next start finish it.
        marker = self.db.with_name("library-removal")
        self.assertNotIn("go on", self.log())
        if marker.exists():
            self.app().start().wait("auth_state", state="needs_login")
        self.assertEqual(self.count(), 0)
        self.assertFalse(marker.exists())

    def test_switched_on_while_open(self) -> None:
        app = self.syncing(work_after_close=False)
        app.send("work_after_close", on=True)
        server, = self.servers()
        app.end()
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual(self.count(), 123)

    def test_with_nothing_to_do_the_server_is_gone_at_once(self) -> None:
        app = self.open()
        app.settle()
        server, = self.servers()
        app.end()
        self.assert_gone(server)
        self.assertEqual(self.journal("sync"), [])

    def test_an_expired_session_ends_the_work_once(self) -> None:
        self.hold_upload.touch()
        app = self.syncing()
        self.upload(app, "one", "two")
        self.wait_journal("upload", "one")
        server, = self.servers()
        app.end()
        (self.root / "refuse").touch()
        requests, sessions = self.journal("request"), self.journal("session")
        self.hold_sync.unlink()
        self.hold_upload.unlink()
        self.assert_gone(server)
        self.assertEqual((self.journal("request"), self.journal("session")), (requests, sessions))
        self.assertEqual(self.journal("upload"), ["one"])
        self.assertEqual(self.rows("SELECT state FROM upload_queue"), [("queued",), ("queued",)])
        self.assertEqual(self.db.with_name("sign-in-needed").read_text(), "session_expired")

        (self.root / "refuse").unlink()
        app = self.open()
        self.assertFalse(self.db.with_name("sign-in-needed").exists())
        for name in ("one", "two"):
            app.wait("upload_state", path=str(self.root / f"{name}.jpg"), state="done")

    def test_a_guests_refused_download_ends_the_work_too(self) -> None:
        guest = self.guest().sign_in()
        app = self.syncing()
        server, = self.servers()
        app.end()
        self.wait_until(lambda: not self.ask("status")["app"], "the app's end")
        (self.root / "refuse_downloads").touch()
        guest.fetch(self.a)
        guest.wait("auth_state", state="session_expired")
        requests = self.journal("request")
        self.hold_sync.unlink()  # iCloud would answer the sync's next request
        self.wait_until(lambda: not self.ask("status")["sync"]["running"], "the sync's end")
        self.assertEqual(self.journal("request"), requests)
        guest.end()
        self.assert_gone(server)

    def test_a_guests_refused_download_ends_a_commands_passes_too(self) -> None:
        """#707: without the window, the passes after a command's sync end as the window's do."""
        self.owe("people", "faces")
        guest = self.guest().sign_in()
        self.hold_sync.write_text("people")
        guest.send("sync_start", id=7, unless_within=0, work_after_close=True)
        guest.wait("sync_ended", id=7, ok=True)
        self.wait_until(lambda: any(r.startswith("people") for r in self.journal("request")), "the people pass")
        server, = self.servers()
        (self.root / "refuse_downloads").touch()
        guest.fetch(self.a)
        guest.wait("auth_state", state="session_expired")
        requests = self.journal("request")
        self.hold_sync.unlink()  # iCloud would answer the faces pass's requests
        self.wait_until(lambda: not self.ask("status")["sync"]["running"], "the sync's end")
        self.assertEqual(self.journal("request"), requests)
        self.assertEqual(self.finished("faces"), [(0,)])
        guest.end()
        self.assert_gone(server)

    def test_an_error_that_no_client_hears_is_logged(self) -> None:
        app = self.syncing()
        server, = self.servers()
        app.end()
        self.wait_until(lambda: "go on" in self.log(), "the app's end")
        (self.root / "break_sync").touch()
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertRegex(self.log(), r"Error \w+: .*out of order")

    def test_held_deletions_stay_held(self) -> None:
        self.env["FAKE_DB"] = json.dumps({"MASS_DELETE_MIN": 5})
        self.zone(gone=20)
        app = self.syncing()
        server, = self.servers()
        app.end()
        self.hold_sync.unlink()
        self.assert_gone(server)
        self.assertEqual(self.count(), 120)
        self.assertEqual(self.rows("SELECT COUNT(*) FROM pending_deletions WHERE held = 1"), [(20,)])
        self.open().wait("deletions_held", count=20)

    def test_photos_waiting_to_be_added_to_an_album_keep_no_server_running(self) -> None:
        """They may wait for hours (#686): only a sync that runs anyway adds them."""
        self.change("INSERT INTO album_adds_waiting (album_id, asset_id, queued_epoch_ms) VALUES ('AL', 'alice1', 1)")
        app = self.open()
        app.wait("album_waiting", count=1)
        app.settle()
        server, = self.servers()
        app.end()
        self.assert_gone(server)
        self.assertEqual(self.journal("sync"), [])
        self.assertEqual(self.rows("SELECT album_id, asset_id FROM album_adds_waiting"), [("AL", "alice1")])

    # --- Coming back -----------------------------------------------------------------------------

    def test_a_returning_app_is_told_what_goes_on_and_restarts_nothing(self) -> None:
        self.hold.touch()
        self.hold_upload.touch()
        app = self.syncing("query", mode="full")
        self.upload(app, "one", "two")
        self.wait_journal("upload", "one")
        app.fetch(self.a)
        self.wait_journal("download", self.a)
        app.settle()
        crawl = app.got("sync_progress")[-1]
        app.end()

        app = self.open()
        self.assertEqual(app.got("sync_progress"), [crawl])
        self.assertEqual([(Path(e["path"]).stem, e["state"]) for e in app.got("upload_state")],
                         [("one", "uploading"), ("two", "queued")])
        app.send("sync_start", mode="incremental")  # as it does once signed in
        self.hold.unlink()
        self.hold_upload.unlink()
        app.wait("upload_state", path=str(self.root / "two.jpg"), state="done")
        self.hold_sync.unlink()
        app.wait("sync_progress", phase="idle")
        app.settle()
        self.assertEqual(self.journal("upload"), ["one", "two"])
        self.assertEqual(self.journal("sync")[0], "full")
        self.assertNotIn("full", self.journal("sync")[1:])
        self.assertEqual((len(self.journal("server")), len(self.journal("session"))), (1, 1))
        self.assertEqual([e for e in app.events if e.get("asset_id") == self.a], [])  # the last app's request
        self.assertEqual(self.count(), 123)

    def test_a_returning_app_hears_of_the_pass_under_way(self) -> None:
        self.zone()
        self.change("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        app = self.syncing("lookup")
        told = app.wait("background_progress", phase="details")
        app.end()
        app = self.open()
        self.assertEqual(app.got("background_progress"), [told])

    def test_reopening_during_a_pass_keeps_what_the_pass_has_done(self) -> None:
        self.zone()
        self.change("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        self.syncing("lookup").end()
        server, = self.servers()
        app = self.open()
        app.send("sync_start", mode="incremental")
        app.settle()
        self.hold_sync.unlink()
        self.wait_until(lambda: self.rows("SELECT details_backfilled FROM sync_zones WHERE zone_name = 'PrimarySync'")
                        == [(1,)], "the pass")
        app.end()
        self.assert_gone(server)
        self.assertEqual(self.journal("sync"), ["incremental", "incremental"])
        # Every photo looked up once, the batch under way as the app came back included.
        self.assertEqual(len([r for r in self.journal("request") if r.startswith("lookup")]), LOOKUPS)
        self.assertEqual([r for r in self.journal("request") if r.startswith("query")], [])

    def test_a_returning_app_that_is_paused_ends_the_sync(self) -> None:
        self.syncing().end()
        app = self.open(sync_paused=True)
        self.hold_sync.unlink()
        app.wait("sync_progress", phase="idle")
        self.assertEqual(self.count(), 120)

    def test_an_app_of_another_build_takes_over(self) -> None:
        self.syncing().end()
        server, = self.servers()
        self.hold_sync.write_text("nothing")
        (self.root / "build").write_text("new")  # Chitra was updated
        app = self.app().sign_in(work_after_close=True)
        self.assert_gone(server)
        self.assertEqual(len(self.journal("server")), 2)
        app.send("sync_start", mode="incremental")
        self.wait_until(lambda: self.count() == 123, "the sync")

    # --- `chitra status` and `chitra stop` -----------------------------------------------------------

    def test_status_is_no_client(self) -> None:
        app = self.syncing()
        report = self.ask("status")
        self.assertEqual((report["app"], report["stopping"], report["auth"]), (True, False, "authenticated"))
        self.assertTrue(report["sync"]["running"])
        app.end()
        server, = self.servers()
        self.assertFalse(self.ask("status")["app"])
        self.hold_sync.unlink()
        self.assert_gone(server)

    def test_stop_ends_the_work_and_the_next_start_resumes_it(self) -> None:
        self.hold_upload.touch()
        app = self.syncing()
        self.upload(app, "one")
        self.wait_journal("upload", "one")
        server, = self.servers()
        self.assertFalse(self.ask("stop")["stopping"])  # the app is open
        app.settle()
        app.end()
        self.assertTrue(self.ask("stop")["stopping"])
        self.assert_gone(server)  # with both requests still held
        self.assertEqual(self.attempt(), "stopped")
        self.assert_lock_free()
        self.hold_upload.unlink()
        self.hold_sync.unlink()
        self.assertEqual(self.count(), 120)
        app = self.open()
        app.wait("upload_state", path=str(self.root / "one.jpg"), state="done")
        app.send("sync_start", mode="incremental")
        self.wait_until(lambda: self.count() == 123, "the sync")

    # --- The log -------------------------------------------------------------------------------------

    def test_the_log_is_bounded_and_only_for_a_server_without_a_client(self) -> None:
        self.env["FAKE_HUB"] = json.dumps({"LOG_MAX_BYTES": 40})
        for _ in range(3):
            (self.root / "journal").unlink(missing_ok=True)
            app = self.syncing()
            server, = self.servers()
            before = self.log()
            app.settle()
            self.assertEqual(self.log(), before)
            app.end()
            signal.pidfd_send_signal(server, signal.SIGTERM)
            self.assert_gone(server)
        self.assertEqual(sorted(p.name for p in self.db.parent.glob(hub.LOG_NAME + "*")),
                         [hub.LOG_NAME, hub.LOG_NAME + ".1"])
        self.assertEqual(self.db.with_name(hub.LOG_NAME).stat().st_mode & 0o777, 0o600)
        self.assertLessEqual(len(self.log().splitlines()), 2)


class LogFileTests(unittest.TestCase):
    def test_a_slow_disk_holds_up_nobody_else(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            log = hub.Hub(Path(folder), {})
            self.addCleanup(os.close, log._dir)
            self.addCleanup(log.close)
            log._early_log = None  # clients have come, and gone
            written = []
            with patch.object(log, "_log_to_file", lambda line: written.append((line, log._lock.locked()))):
                log.write("one\ntwo\n")
            self.assertEqual(written, [("one", False), ("two", False)])


class BuildIdTests(unittest.TestCase):
    def test_it_changes_with_the_code(self) -> None:
        with tempfile.TemporaryDirectory() as package:
            module = Path(package, "onlyone.py")
            module.write_text("a = 1\n")
            with patch.object(onlyone, "__file__", str(module)):
                first = onlyone.build_id()
                self.assertEqual(onlyone.build_id(), first)
                os.utime(module, ns=(1, 1))
                second = onlyone.build_id()
                Path(package, "another.py").touch()
                self.assertEqual(len({first, second, onlyone.build_id()}), 3)

    def test_chitra_stop_has_its_answer_before_the_main_thread_ends(self) -> None:
        """The main thread may end the process as soon as it is told to: the answer goes first."""
        with tempfile.TemporaryDirectory() as folder:
            server = hub.Hub(Path(folder), {})
            self.addCleanup(os.close, server._dir)
            self.addCleanup(server.close)
            server._server = Mock(report=Mock(return_value={"sync": {}}))
            mine, theirs = socket.socketpair()
            self.addCleanup(mine.close)
            self.addCleanup(theirs.close)
            theirs.setblocking(False)
            answered: list[bool] = []

            class Commands:  # the main thread's queue: it may end the process once it has the None
                def put(self, item: Any) -> None:
                    if item is None:
                        try:
                            answered.append(theirs.recv(4096).endswith(b"\n"))
                        except BlockingIOError:
                            answered.append(False)

            server._commands = Commands()
            # No exit timer: it would end this test process.
            with patch.object(hub.threading, "Thread") as timer:
                # stop_syncing() may hang: the exit timer has started before it.
                timer_started: list[bool] = []
                server._server.stop_syncing.side_effect = lambda: timer_started.append(timer.return_value.start.called)
                server._report(hub._Conn(mine), stop=True)
            self.assertEqual((timer_started, answered), ([True], [True]))
            timer.return_value.start.assert_called_once()

    def test_files_that_go_as_they_are_read_are_an_update(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            server = hub.Hub(Path(folder), {})
            self.addCleanup(os.close, server._dir)
            self.addCleanup(server.close)
            mine, theirs = socket.socketpair()
            self.addCleanup(mine.close)
            self.addCleanup(theirs.close)
            conn = hub._Conn(mine)
            stopped = []
            with patch.object(hub, "build_id", side_effect=FileNotFoundError), \
                    patch.object(server, "_stop", lambda why: stopped.append(why)):
                server._introduce(conn, {"role": "app"})
            self.assertEqual(stopped, ["updated"])
            self.assertTrue(conn.done)
            self.assertFalse(conn.known)
