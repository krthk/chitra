"""`serve --downloads-only`, the sidecar a command starts for itself (#500), and the lock that
keeps it and the app's sidecar from running at the same time."""

from __future__ import annotations

import contextlib
import json
import os
import select
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import fake_apple
from fake_cloudkit import FakeLibrary, FakePhotos, FakeZone
from test_accounts import ALICE, AccountTestCase

from chitra_sync import onlyone

GUARD_SEC = 30.0  # against a hang, not a timing assertion


class DownloadsOnlyTests(AccountTestCase):
    """The app has signed in and synced before; its sidecar is gone."""

    def setUp(self) -> None:
        super().setUp()
        self.shared = FakeZone("SharedSync-A", count=5, prefix="shared-")
        self.opened: list[str] = []  # each time the libraries were asked for

        def photos(service: fake_apple._Service) -> FakePhotos:
            self.opened.append(service.zone.name)
            return FakePhotos({"root": FakeLibrary(service.zone), "shared:SharedSync-A": FakeLibrary(self.shared)})

        libraries = patch.object(fake_apple._Service, "photos", property(photos))
        libraries.start()
        self.addCleanup(libraries.stop)
        self.srv._do_auth_login(ALICE, "pw")
        self.sync()
        self.srv.shutdown()
        self.photo = self.zones[ALICE].asset_name(3)
        self.apple.paths.clear()
        self.opened.clear()

    def catalog(self) -> list[str]:
        """Every row but the record of cached files."""
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as db:
            return [line for line in db.iterdump() if not line.startswith('INSERT INTO "cache_entries"')]

    def start(self, **kwargs) -> None:
        self.srv = self.make_server(**kwargs)
        self.srv._open_asset_download = lambda asset, version: SimpleNamespace(content=b"the file")
        self.out.seek(0)
        self.out.truncate()
        self.send("hello", protocol=15, icloud_writes=True)
        self.send("auth_resume")

    def start_command(self) -> None:
        self.start(downloads_only=True)

    def session_bytes(self) -> dict[str, bytes]:
        return {p.name: p.read_bytes() for p in self.sessions.iterdir()}

    def test_downloads_into_the_cache_on_the_saved_session(self) -> None:
        self.start_command()
        self.send("fetch_assets", tier="original", asset_ids=[self.photo], priority="high")
        self.wait(lambda: self.events("asset_ready"), "the download")
        ready = self.events("asset_ready")[0]
        self.assertEqual((self.root / "cache" / ready["rel_path"]).read_bytes(), b"the file")
        self.assertIn((ready["cache_key"], "original", ready["rel_path"]),
                      self.table("cache_entries", "cache_key, tier, rel_path"))
        self.assertFalse([p for p in self.apple.paths if "signin" in p])
        self.assertEqual(self.phases("idle"), [])  # no sync

    def test_a_resume_opens_no_library_and_records_nothing(self) -> None:
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as db, db:
            db.execute("UPDATE sources SET account_id = ''")  # last synced before Chitra recorded the owner
        before = self.catalog()
        self.srv = self.make_server(downloads_only=True)
        self.out.seek(0)
        self.out.truncate()
        for zone in (self.zones[ALICE], self.shared):
            zone.rpc_counts.clear()
        self.srv._do_auth_resume("")  # to its end, as on the thread auth_resume starts
        self.assertEqual(self.auth_states()[-1:], ["authenticated"])
        self.assertIsNone(self.srv._discovery_thread)
        self.assertIsNone(self.srv._uploader._thread)
        self.assertEqual(self.opened, [])
        self.assertEqual((self.zones[ALICE].rpc_counts, self.shared.rpc_counts), ({}, {}))
        self.assertEqual(self.catalog(), before)

    def test_a_download_or_a_link_opens_the_libraries_itself(self) -> None:
        before = self.catalog()
        shared = self.shared.asset_name(2)
        for asset_id, zone in ((self.photo, self.zones[ALICE]), (shared, self.shared)):
            for ask in ("fetch_assets", "asset_link"):
                with self.subTest(zone=zone.name, ask=ask):
                    self.start_command()
                    self.wait(self.auth_states, "the session")
                    self.opened.clear()
                    zone.rpc_counts.clear()
                    if ask == "fetch_assets":
                        self.send(ask, tier="original", asset_ids=[asset_id], priority="high")
                        self.wait(lambda: self.events("asset_ready"), "the download")
                        self.assertEqual(self.events("asset_ready")[0]["asset_id"], asset_id)
                    else:
                        with patch("chitra_sync.server._original_link", return_value={"url": "https://x.invalid/", "size": 1}):
                            self.send(ask, asset_id=asset_id, request_id=1)
                            self.wait(lambda: self.events("asset_link"), "the link")
                        self.assertEqual(self.events("asset_link")[0].get("url"), "https://x.invalid/")
                    self.assertEqual(len(self.opened), 1)
                    self.assertEqual(set(zone.rpc_counts), {"lookup"})  # nothing listed
                    self.srv.shutdown()
        self.assertEqual(self.catalog(), before)

    def test_another_accounts_library_stays_closed(self) -> None:
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as db, db:
            db.execute("UPDATE sources SET account_id = 'someone else'")
        before = self.catalog()
        self.start_command()
        self.wait(self.auth_states, "an answer")
        self.assertEqual(self.auth_states(), ["account_mismatch"])
        self.assertEqual(self.catalog(), before)

    def test_refuses_everything_else(self) -> None:
        self.start_command()
        self.wait(self.auth_states, "the session")
        refused = ["auth_login", "auth_2fa", "sign_out", "clear_library", "set_favorite", "delete_asset",
                   "deletions_apply", "album_create", "album_add", "upload", "upload_release", "upload_retry",
                   "upload_discard", "sync_start", "sync_stop", "libraries_open", "open_video", "close_video"]
        before = self.session_bytes()
        for cmd in refused:
            self.send(cmd, apple_id=ALICE, password="pw", code="123456", asset_ids=[self.photo])
        self.assertEqual([e["code"] for e in self.events("error")], ["downloads_only"] * len(refused))
        self.assertEqual(self.session_bytes(), before)
        self.assertEqual(self.srv.capabilities(), dict.fromkeys(self.srv.capabilities(), False))

    def test_what_waits_for_the_app_keeps_waiting(self) -> None:
        picked = self.root / "picked.jpg"
        picked.write_bytes(b"jpeg")
        self.srv = self.make_server()
        for hold in (True, False):  # one can still be undone, one is ready to go
            self.srv.db.enqueue_uploads([{"path": str(picked)}], hold=hold)
        self.srv.shutdown()
        partial = self.root / "cache" / ".chitra_partial"
        partial.write_bytes(b"")
        self.start_command()
        self.wait(self.auth_states, "the session")
        self.send("fetch_assets", tier="original", asset_ids=[self.photo], priority="high")
        self.wait(lambda: self.events("asset_ready"), "the download")
        self.srv._uploader.join(timeout=GUARD_SEC)
        self.assertEqual(self.table("upload_queue", "upload_id, state"), [(1, "held"), (2, "queued")])
        self.assertTrue(partial.exists())
        self.assertEqual(self.events("upload_state"), [])

        # A library the user asked to remove, which the app has yet to finish.
        self.srv.shutdown()
        self.srv._removal_marker.touch()
        self.start_command()
        self.wait(self.auth_states, "an answer")
        self.assertEqual(self.auth_states(), ["needs_login"])
        self.assertTrue(self.srv._removal_marker.exists())
        self.assertTrue(self.stored())
        self.srv._removal_marker.unlink()

    def test_a_refused_session_is_reported_once_and_the_app_can_still_use_it(self) -> None:
        self.apple.rejects_session = True
        self.start_command()
        self.wait(self.auth_states, "an answer")
        self.assertEqual(self.auth_states(), ["session_expired"])
        self.assertEqual([p for p in self.apple.paths if not p.endswith("/validate")], [])
        self.srv.shutdown()
        self.apple.rejects_session = False
        self.start()
        self.wait(self.auth_states, "the app's session")
        self.assertEqual(self.auth_states(), ["authenticated"])

    def test_no_saved_sign_in(self) -> None:
        self.saved_id = None
        self.start_command()
        self.wait(self.auth_states, "an answer")
        self.assertEqual(self.auth_states(), ["needs_login"])
        self.assertEqual(self.apple.paths, [])

    def test_the_app_resumes_after_a_command_that_was_cut_short(self) -> None:
        before = self.session_bytes()
        self.apple.hold_path = "/validate"
        self.start_command()
        self.assertTrue(self.apple.held.wait(GUARD_SEC))
        self.srv.shutdown()  # while iCloud is still being asked
        self.assertEqual(self.session_bytes(), before)
        self.apple.hold_path = ""
        self.apple.release.set()
        self.start()
        # The command's own late answer can land in the same output first: wait for the app's.
        self.wait(lambda: "authenticated" in self.auth_states(), "the app's session")


class OneSidecarTests(unittest.TestCase):
    """Real processes: `chitra-sync serve` as the app and the commands start it."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def serve(self, *extra: str) -> subprocess.Popen[bytes]:
        proc = subprocess.Popen(
            [sys.executable, "-m", "chitra_sync.cli", "serve", "--db", str(self.root / "data" / "catalog.db"),
             "--cache-dir", str(self.root / "cache"), "--session-dir", str(self.root / "session"), *extra],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=0,
            env={**os.environ, "HOME": str(self.root), "XDG_DATA_HOME": str(self.root / "xdg")})

        def stop() -> None:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            proc.stdin.close()
            proc.stdout.close()

        self.addCleanup(stop)
        proc.stdin.write(b'{"id":1,"cmd":"hello"}\n')
        return proc

    def assert_serving(self, proc: subprocess.Popen[bytes]) -> None:
        self.assertTrue(select.select([proc.stdout], [], [], GUARD_SEC)[0], "no answer")
        self.assertEqual(json.loads(proc.stdout.readline())["event"], "hello")

    def assert_waiting(self, proc: subprocess.Popen[bytes]) -> None:
        """Blocked on the lock, as the kernel lists it, with nothing of the library open."""
        deadline = time.monotonic() + GUARD_SEC
        while not any(" -> " in line and f" {proc.pid} " in line for line in Path("/proc/locks").read_text().splitlines()):
            self.assertIsNone(proc.poll())
            self.assertLess(time.monotonic(), deadline, "never waited for the lock")
            time.sleep(0.01)
        opened = [os.readlink(fd) for fd in Path(f"/proc/{proc.pid}/fd").iterdir()]
        self.assertEqual([p for p in opened if "catalog.db" in p], [])
        self.assertEqual(select.select([proc.stdout], [], [], 0)[0], [])

    def test_the_next_one_waits_until_the_first_is_gone(self) -> None:
        command = self.serve("--downloads-only")
        self.assert_serving(command)
        app = self.serve()
        self.assert_waiting(app)
        command.stdin.close()
        self.assertEqual(command.wait(GUARD_SEC), 0)
        self.assert_serving(app)

        # Killed, it lets go too.
        second = self.serve("--downloads-only")
        self.assert_waiting(second)
        app.send_signal(signal.SIGKILL)
        app.wait(GUARD_SEC)
        self.assert_serving(second)

    def test_one_that_waits_ends_with_whoever_started_it(self) -> None:
        app = self.serve()
        self.assert_serving(app)
        command = self.serve("--downloads-only")
        self.assert_waiting(command)
        command.stdin.close()
        self.assertEqual(command.wait(GUARD_SEC), 0)
        self.assertIsNone(app.poll())

    def test_without_locks_only_the_app_serves(self) -> None:
        from chitra_sync import cli

        args = ["serve", "--db", str(self.root / "data" / "catalog.db"), "--cache-dir", str(self.root / "cache"),
                "--session-dir", str(self.root / "session")]
        with patch.object(onlyone.fcntl, "flock", side_effect=OSError(95, "Operation not supported")), \
                patch.object(cli, "SyncServer") as server, patch.object(sys, "stdin", open(os.devnull)) as stdin, \
                patch.object(sys, "stderr"), patch.object(sys, "stdout"):
            self.addCleanup(stdin.close)
            server.return_value.run_forever.return_value = 0
            self.assertEqual(cli.main([*args, "--downloads-only"]), 4)
            server.assert_not_called()
            self.assertEqual(cli.main(args), 0)
            server.assert_called_once()


if __name__ == "__main__":
    unittest.main()
