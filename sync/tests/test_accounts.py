"""Sign-in, sign-out and account changes, with the real pyicloud service on a fake network."""

from __future__ import annotations

import contextlib
import errno
import io
import json
import os
import sqlite3
import stat
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest.mock import patch

from fake_apple import FakeApple
from fake_cloudkit import FACE_OF_PERSON, FakeZone

from chitra_sync import schema
from chitra_sync.db import SyncDatabase
from chitra_sync.probe import load_saved_apple_id, run_probe
from chitra_sync.server import SyncServer

ALICE, BOB = "alice@example.com", "bob@example.com"


class AccountTestCase(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.sessions = self.root / "sess"
        self.zones = {ALICE: FakeZone(count=120, prefix="alice-"), BOB: FakeZone(count=120, prefix="bob-")}
        for zone in self.zones.values():
            zone.set_person(f"{zone.prefix}person", f"{zone.prefix}name")
            zone.set_crop(f"{zone.prefix}crop", f"{zone.prefix}person")
            zone.set_faces(7, FACE_OF_PERSON)  # a face confirmed in a photo (020)
        self.apple = FakeApple({ALICE: ("1001", self.zones[ALICE]), BOB: ("2002", self.zones[BOB])})
        self.addCleanup(self.apple.release.set)
        self.saved_id: str | None = None
        self.out = io.StringIO()
        self.srv = self.make_server()

    def make_server(self, **kwargs) -> SyncServer:
        def save(apple_id: str) -> bool:
            self.saved_id = apple_id
            return True

        def clear() -> bool:
            self.saved_id = None
            return True

        srv = SyncServer(
            cache_dir=self.root / "cache", session_dir=self.sessions,
            out_stream=self.out, err_stream=io.StringIO(), service_factory=self.apple.service,
            **{"db_path": self.root / "catalog.db", "load_apple_id_fn": lambda: self.saved_id, "save_apple_id_fn": save, "clear_apple_id_fn": clear, **kwargs},
        )
        self.addCleanup(lambda: self.srv.shutdown())
        return srv

    def send(self, cmd: str, **fields) -> None:
        self.srv = self.srv.handle_command({"cmd": cmd, **fields}) or self.srv

    def events(self, name: str) -> list[dict]:
        return [e for e in map(json.loads, self.out.getvalue().splitlines()) if e["event"] == name]

    def auth_states(self) -> list[str]:
        return [e["state"] for e in self.events("auth_state")]

    def wait(self, condition, what: str) -> None:
        deadline = time.monotonic() + 10
        while not condition():
            self.assertLess(time.monotonic(), deadline, f"timed out waiting for {what}")
            time.sleep(0.005)

    def sync(self) -> None:
        idles = len(self.phases("idle"))
        self.send("sync_start", mode="incremental")
        self.wait(lambda: len(self.phases("idle")) > idles and not self.srv._sync_running, "the sync to finish")

    def phases(self, phase: str) -> list[dict]:
        return [e for e in self.events("sync_progress") if e["phase"] == phase]

    def stored(self) -> set[str]:
        with self.srv.db._lock:  # the server's download threads share this connection
            return {r[0] for r in self.srv.db._conn.execute("SELECT asset_id FROM assets WHERE is_deleted = 0")}

    def session_files(self) -> list[str]:
        return sorted(p.name for p in self.sessions.iterdir())

    def hold_zone(self, zone: FakeZone, kind: str) -> tuple[threading.Event, threading.Event]:
        """Make the next ``kind`` request of this zone hang until the second event is set."""
        held, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def hook(rpc: str, _offset: int) -> None:
            if rpc == kind:
                held.set()
                release.wait(timeout=30)

        zone.fault_hook = hook
        return held, release

    def table(self, name: str, columns: str = "*") -> list[tuple]:
        with self.srv.db._lock:
            return [tuple(r) for r in self.srv.db._conn.execute(f"SELECT {columns} FROM {name} ORDER BY 1, 2")]


class SignInDuringASyncTests(AccountTestCase):
    def test_a_sign_in_to_another_account_stops_the_face_crops(self) -> None:
        """Someone signs in to another account while Alice's people pass downloads her crops: the account
        mismatch closes her session, so nothing more is asked for or stored under it (#844)."""
        zone = self.zones[ALICE]
        for n in range(12):
            zone.set_crop(f"{zone.prefix}crop{n:02d}", f"{zone.prefix}person")
        self.srv._do_auth_login(ALICE, "pw")
        lock, asked, go_on = threading.Lock(), [], threading.Event()
        self.addCleanup(go_on.set)

        def hook(rpc: str, _offset: int) -> None:
            if rpc == "face":
                with lock:
                    asked.append(self.auth_states()[-1])
                go_on.wait(10)  # the first four wait until Bob has signed in
        zone.fault_hook = hook
        old = self.srv
        old.handle_command({"cmd": "sync_start", "mode": "incremental"})
        self.wait(lambda: len(asked) == 4, "four crops under way")
        self.srv._do_auth_login(BOB, "pw")
        self.assertEqual(self.auth_states()[-1], "account_mismatch")
        go_on.set()
        old._sync_thread.join(10)
        self.assertFalse(old._sync_thread.is_alive())
        self.assertEqual(asked, ["authenticated"] * 4)
        with old.db._lock:
            cached = old.db._conn.execute("SELECT COUNT(*) FROM face_crops WHERE cached = 1").fetchone()[0]
        self.assertEqual(cached, 0)
        faces = self.root / "cache/faces"
        self.assertEqual([p for p in faces.rglob("*") if p.is_file()] if faces.exists() else [], [])


class SignOutTests(AccountTestCase):
    def test_a_request_that_finishes_after_sign_out_leaves_no_session_behind(self) -> None:
        for method in ("get", "request_raw"):
            with self.subTest(method=method):
                self.apple.held.clear()
                self.apple.release.clear()
                self.srv._do_auth_login(ALICE, "pw")
                self.assertEqual(self.auth_states()[-1], "authenticated")
                self.assertEqual(self.session_files(), ["aliceexamplecom.cookiejar", "aliceexamplecom.session"])
                self.assertIn("SECRET-TOKEN", (self.sessions / "aliceexamplecom.session").read_text())

                session = self.apple.services[-1].session
                url = "https://photos.example.invalid/late"
                failed = []

                def late_request() -> None:
                    try:
                        session.get(url) if method == "get" else session.request_raw("GET", url)
                    except Exception as exc:
                        failed.append(exc)

                self.apple.hold_path = "/late"
                request = threading.Thread(target=late_request)
                request.start()
                self.assertTrue(self.apple.held.wait(timeout=5))
                started = time.monotonic()
                self.send("sign_out")
                self.assertLess(time.monotonic() - started, 5, "sign-out waited for a hanging request")
                self.assertEqual(self.auth_states()[-1], "needs_login")
                self.assertEqual(self.session_files(), [])
                self.assertIsNone(self.saved_id)

                self.apple.release.set()
                request.join(timeout=5)
                self.assertEqual(self.session_files(), [])
                self.assertEqual(len(failed), 1, "the late answer reached its caller")
                sent = len(self.apple.paths)
                late_request()
                self.assertEqual(len(self.apple.paths), sent, "a signed-out session used the network")

    def test_sign_in_works_while_the_old_sync_and_downloads_still_hang(self) -> None:
        zone = self.zones[ALICE]
        self.srv._do_auth_login(ALICE, "pw")
        self.sync()
        self.assertEqual(self.stored(), zone.live_names())
        old = self.srv
        download_held, release_download = threading.Event(), threading.Event()
        self.addCleanup(release_download.set)

        def hang(_asset, _version) -> None:
            download_held.set()
            release_download.wait(timeout=30)

        zone.download_hook = hang
        self.send("fetch_assets", tier="original", asset_ids=["alice-A0000007"])
        self.assertTrue(download_held.wait(timeout=5))
        zone.add_new_without_fields(3)
        held, release = self.hold_zone(zone, "lookup")
        self.send("sync_start", mode="incremental")
        self.assertTrue(held.wait(timeout=5))

        self.send("sign_out")
        self.assertIsNot(self.srv, old)
        self.assertEqual(self.events("sync_progress")[-1]["phase"], "idle")
        self.assertEqual(self.events("background_progress")[-1]["phase"], "")
        zone.fault_hook = zone.download_hook = None
        self.send("auth_login", apple_id=ALICE, password="pw")
        self.wait(lambda: self.auth_states()[-1] == "authenticated", "the second sign-in")
        # The interrupted sync did not claim the changes it never stored.
        self.assertEqual(self.stored(), zone.live_names() - {zone.asset_name(k) for k in (120, 121, 122)})
        self.sync()
        self.assertEqual(self.stored(), zone.live_names())
        self.send("fetch_assets", tier="original", asset_ids=["alice-A0000008"])
        self.wait(lambda: any(e["asset_id"] == "alice-A0000008" for e in self.events("asset_ready")), "a download")
        # The sync also fetches thumbnails for the photos it found; their events are this server's.
        self.wait(lambda: not self.srv._downloader._fetch_state, "the new server's own downloads")

        output = self.out.getvalue()
        files = {name: (self.sessions / name).read_text() for name in self.session_files()}
        self.assertIn("SECRET-TOKEN-2", files["aliceexamplecom.session"])
        release.set()
        release_download.set()
        old.shutdown()
        self.assertFalse(old._sync_thread.is_alive())
        self.assertEqual(self.out.getvalue(), output, "the signed-out server still reported events")
        self.assertEqual({name: (self.sessions / name).read_text() for name in self.session_files()}, files)

    def test_sign_out_stops_a_crawl_and_keeps_what_it_stored(self) -> None:
        zone = self.zones[ALICE]
        self.srv._do_auth_login(ALICE, "pw")
        held, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def hook(_kind: str, offset: int) -> None:
            if offset > 0:
                held.set()
                release.wait(timeout=30)

        zone.fault_hook = hook
        self.send("sync_start", mode="incremental")
        self.assertTrue(held.wait(timeout=5))
        old = self.srv
        self.send("sign_out")
        kept = self.stored()
        self.assertTrue(kept)
        requests = zone.rpc_counts["query"]
        release.set()
        old._sync_thread.join(timeout=5)
        self.assertFalse(old._sync_thread.is_alive())
        self.assertEqual(zone.rpc_counts["query"], requests)
        self.assertEqual(self.stored(), kept)

    def test_sign_out_cancels_a_sign_in_that_is_still_running(self) -> None:
        self.apple.hold_path = "/accountLogin"
        signing_in = threading.Thread(target=self.srv._do_auth_login, args=(ALICE, "pw"))
        signing_in.start()
        self.assertTrue(self.apple.held.wait(timeout=5))
        self.send("sign_out")
        self.apple.release.set()
        signing_in.join(timeout=5)
        self.assertEqual(self.auth_states(), ["needs_login"])
        self.assertEqual(self.session_files(), [])
        self.assertIsNone(self.saved_id)

    def test_a_new_sign_in_owns_the_session_files(self) -> None:
        self.srv._do_auth_login(ALICE, "pw")
        expired = self.apple.services[-1].session
        self.apple.rejects_session = True
        self.srv._do_auth_login(ALICE, "pw")
        path = self.sessions / "aliceexamplecom.session"
        self.assertIn("SECRET-TOKEN-2", path.read_text())
        expired.get("https://photos.example.invalid/late")
        self.assertIn("SECRET-TOKEN-2", path.read_text())

    def test_commands_after_sign_out_reach_the_next_session(self) -> None:
        self.srv.shutdown()
        lines = [{"cmd": "hello", "id": 1, "icloud_writes": True}, {"cmd": "sign_out", "id": 2},
                 {"cmd": "nonsense", "id": 3}, {"cmd": "shutdown", "id": 4}]
        self.srv = self.make_server(in_stream=io.StringIO("".join(json.dumps(m) + "\n" for m in lines)))
        self.assertEqual(self.srv.run_forever(), 0)
        self.assertEqual(self.auth_states(), ["needs_login"])
        self.assertEqual([e["id"] for e in self.events("error")], [3])
        self.assertEqual([e["id"] for e in self.events("shutdown")], [4])


class AccountMismatchTests(AccountTestCase):
    def setUp(self) -> None:
        super().setUp()
        self.srv._do_auth_login(ALICE, "pw")
        self.sync()
        self.alice = self.zones[ALICE].live_names()
        self.assertEqual(self.stored(), self.alice)

    def owner(self) -> str:
        with self.srv.db._lock:
            return self.srv.db._conn.execute("SELECT account_id FROM sources WHERE source_id = 'icloud'").fetchone()[0]

    def sign_in_as_bob(self) -> None:
        self.send("sign_out")
        self.srv._do_auth_login(BOB, "pw")

    def assert_nothing_was_fetched_or_written(self) -> None:
        """Try everything that could mix the libraries while the question is open."""
        zone = self.zones[BOB]
        before = {name: self.table(name) for name in ("assets", "masters", "sync_zones", "sources")}
        self.send("hello", icloud_writes=True)
        self.assertFalse(self.events("capabilities")[-1]["canFavorite"])
        self.send("sync_start", mode="full")
        self.assertFalse(self.srv._sync_running)
        self.send("fetch_assets", tier="thumb", asset_ids=["alice-A0000001"], priority="high")
        self.send("set_favorite", id=9, source_id="icloud", asset_ids=["alice-A0000001"], favorite=True)
        self.assertEqual(self.events("favorite_result")[-1]["code"], "writes_unavailable")
        time.sleep(0.2)
        self.assertEqual(sum(zone.rpc_counts.values()), 0)
        self.assertEqual({name: self.table(name) for name in before}, before)

    def test_the_owner_is_stored_as_a_digest_and_survives_a_renamed_apple_id(self) -> None:
        owner = self.owner()
        self.assertRegex(owner, r"^[0-9a-f]{64}$")
        self.assertFalse(any("1001" == str(v) or ALICE in str(v) for row in self.table("sources") for v in row))
        renamed = "alice.new@example.com"
        self.apple.accounts[renamed] = self.apple.accounts[ALICE]
        self.send("sign_out")
        self.srv._do_auth_login(renamed, "pw")
        self.assertEqual(self.auth_states()[-1], "authenticated")
        self.assertEqual(self.owner(), owner)

    def test_a_library_without_an_owner_adopts_the_next_account(self) -> None:
        with self.srv.db._write() as cur:
            cur.execute("UPDATE sources SET account_id = ''")
        self.sign_in_as_bob()
        self.assertEqual(self.auth_states()[-1], "authenticated")
        self.assertNotEqual(self.owner(), "")

    def test_password_sign_in_asks_before_anything_is_synced_or_written(self) -> None:
        self.sign_in_as_bob()
        event = self.events("auth_state")[-1]
        self.assertEqual((event["state"], event["apple_id"]), ("account_mismatch", BOB))
        self.assert_nothing_was_fetched_or_written()

    def test_2fa_asks_once_the_code_is_accepted_and_syncs_nothing_before(self) -> None:
        self.send("sign_out")
        self.apple.needs_2fa = True
        self.srv._do_auth_login(BOB, "pw")
        self.assertEqual(self.auth_states()[-1], "needs_2fa")
        self.assert_nothing_was_fetched_or_written()
        self.srv._do_auth_2fa("123456")
        self.assertEqual(self.auth_states()[-1], "account_mismatch")
        self.assert_nothing_was_fetched_or_written()

    def test_resume_after_a_restart_asks_again(self) -> None:
        self.sign_in_as_bob()
        self.srv.shutdown()
        self.srv = self.make_server()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "account_mismatch")
        self.assert_nothing_was_fetched_or_written()

    def test_cancel_keeps_the_library_and_asks_to_sign_in_after_a_restart(self) -> None:
        before = self.table("assets")
        self.sign_in_as_bob()
        self.send("sign_out")
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertEqual(self.session_files(), [])
        self.srv.shutdown()
        self.srv = self.make_server()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertEqual(self.table("assets"), before)
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(self.auth_states()[-1], "authenticated")

    def add_local_photo(self) -> Path:
        """A parked local folder: one photo with its thumbnail in the shared cache."""
        thumb = self.root / "cache/thumbs/aa/bb/local.jpg"
        thumb.parent.mkdir(parents=True)
        thumb.write_bytes(b"local thumbnail")
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO sources (source_id, kind, label) VALUES ('local:x', 'local', 'Scans')")
            cur.execute("INSERT INTO assets (source_id, asset_id, master_id) VALUES ('local:x', 'scan', 'scan')")
            cur.execute("INSERT INTO masters (source_id, master_id, thumb_checksum) VALUES ('local:x', 'scan', 'scan:1:2')")
            cur.execute("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('scan:1:2', 'thumb', 'thumbs/aa/bb/local.jpg')")
        return thumb

    def local_rows(self) -> dict[str, list[tuple]]:
        return {name: [r for r in self.table(name) if r[0] == "local:x" or "local.jpg" in str(r)]
                for name in ("sources", "assets", "masters", "cache_entries")}

    def cached_files(self) -> set[Path]:
        return {p for p in (self.root / "cache").rglob("*") if p.is_file()}

    def test_clear_and_continue_replaces_the_library_and_leaves_local_folders_alone(self) -> None:
        self.send("fetch_assets", tier="original", asset_ids=["alice-A0000007"])
        self.wait(lambda: any(e["asset_id"] == "alice-A0000007" and e["tier"] == "original"
                              for e in self.events("asset_ready")), "a download")
        orphan = self.root / "cache/videos/cc/dd/orphan.mov"
        tile = self.root / "cache/tiles/1.png"
        for path in (orphan, tile):
            path.parent.mkdir(parents=True)
            path.write_bytes(b"x")
        thumb = self.add_local_photo()
        local = self.local_rows()
        self.assertTrue(all(local.values()))
        remote_before = (len(self.zones[ALICE].live), len(self.zones[ALICE].changes))

        self.sign_in_as_bob()
        self.assertGreater(len(self.cached_files()), 3)
        backup = schema.backup_dir_for(self.root / "catalog.db") / "catalog-20260101-000000-000-v7.db"
        backup.parent.mkdir(exist_ok=True)
        backup.write_bytes(b"alice-A0000007")
        index = [self.root / f"index.db{suffix}" for suffix in ("", "-wal", "-shm")]
        for path in index:
            path.write_bytes(b"alice-A0000007")
        self.send("clear_library")
        self.wait(lambda: self.auth_states()[-1] == "authenticated", "the library to be cleared")
        self.assertEqual(self.auth_states()[-3:], ["account_mismatch", "clearing_library", "authenticated"])
        self.assertEqual(len(self.events("library_cleared")), 1)
        self.assertEqual(self.cached_files(), {thumb, tile})
        self.assertFalse(any(path.exists() for path in (backup, *index)))
        self.assertNotIn(b"alice-A0000007", b"".join(p.read_bytes() for p in self.root.glob("catalog.db*")))
        self.assertEqual(self.stored(), {"scan"})
        for name in ("sync_zones", "albums", "album_assets", "asset_details", "people", "face_crops", "asset_faces",
                     "asset_contributors", "library_members"):
            self.assertEqual(self.table(name), [], name)

        self.sync()
        self.assertEqual(self.stored(), self.zones[BOB].live_names() | {"scan"})
        self.assertEqual([r[1] for name in ("people", "face_crops") for r in self.table(name)],
                         ["bob-person", "bob-crop"])
        self.assertEqual(self.table("asset_faces", "asset_id, person_id"), [("bob-A0000007", "person")])
        self.assertEqual([p.read_bytes() for p in (self.root / "cache/faces").rglob("*.jpg")],
                         [self.zones[BOB].crop_file("bob-crop")])
        self.assertEqual(self.local_rows(), local)
        self.assertEqual((len(self.zones[ALICE].live), len(self.zones[ALICE].changes)), remote_before)
        # The new session is the one kept for the next start.
        self.srv.shutdown()
        self.srv = self.make_server()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "authenticated")

    def test_clear_without_a_mismatch_does_nothing(self) -> None:
        self.send("clear_library")
        self.assertEqual(self.stored(), self.alice)
        self.assertEqual(self.events("library_cleared"), [])
        self.send("sign_out")
        self.apple.needs_2fa = True
        self.srv._do_auth_login(BOB, "pw")
        self.send("clear_library")
        self.assertEqual(self.stored(), self.alice)

    def test_an_interrupted_clear_asks_again_and_loses_nothing_the_owner_can_sync(self) -> None:
        original = SyncDatabase._delete_in_chunks

        def die_after_half_the_assets(db, table, where, **key):
            if table == "assets":
                with db._write() as cur:
                    cur.execute("DELETE FROM assets WHERE rowid IN (SELECT rowid FROM assets LIMIT 60)")
                raise OSError("disk went away")
            original(db, table, where, **key)

        self.sign_in_as_bob()
        with patch.object(SyncDatabase, "_delete_in_chunks", die_after_half_the_assets):
            self.send("clear_library")
            self.wait(lambda: self.auth_states()[-1] == "account_mismatch" and self.events("error"), "the failure")
        self.assertEqual(len(self.stored()), 60)
        self.assert_nothing_was_fetched_or_written()

        # After a restart it is still the old owner's library: signing back in restores all of it.
        self.srv.shutdown()
        self.srv = self.make_server()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "account_mismatch")
        self.send("sign_out")
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(self.auth_states()[-1], "authenticated")
        self.sync()
        self.assertEqual(self.stored(), self.alice)

        # And the choice can be made again.
        self.sign_in_as_bob()
        self.send("clear_library")
        self.wait(lambda: self.auth_states()[-1] == "authenticated", "the second attempt")
        self.assertEqual(self.stored(), set())

    def test_sign_out_while_clearing_stops_it(self) -> None:
        self.sign_in_as_bob()
        reached, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)
        original = SyncServer._delete_cached_files

        def wait_first(server) -> None:
            reached.set()
            go_on.wait(timeout=10)
            original(server)

        with patch.object(SyncServer, "_delete_cached_files", wait_first):
            self.send("clear_library")
            self.assertTrue(reached.wait(timeout=5))
            owner = self.owner()
            self.send("auth_login", apple_id=BOB, password="pw")  # ignored until it is done
            self.send("sign_out")
            go_on.set()
            time.sleep(0.2)
        self.assertEqual(self.auth_states()[-2:], ["clearing_library", "needs_login"])
        self.assertEqual(self.owner(), owner)
        self.assertEqual(self.session_files(), [])

    def test_the_old_account_s_late_sync_cannot_write_into_the_cleared_library(self) -> None:
        zone = self.zones[ALICE]
        zone.add_new_without_fields(3)
        held, release = self.hold_zone(zone, "lookup")
        self.send("sync_start", mode="incremental")
        self.assertTrue(held.wait(timeout=5))
        old = self.srv
        # The session expired under the running sync, and someone else signs in.
        self.srv._emit_session_expired()
        self.srv._do_auth_login(BOB, "pw")
        self.assertEqual(self.auth_states()[-1], "account_mismatch")
        self.send("clear_library")
        self.wait(lambda: self.auth_states()[-1] == "authenticated", "the library to be cleared")
        release.set()
        old._sync_thread.join(timeout=5)
        self.assertFalse(old._sync_thread.is_alive())
        self.assertEqual(self.stored(), set())


class RemoveLibraryTests(AccountTestCase):
    """Sign Out and Remove: nothing of the library stays on this computer, iCloud keeps all of it."""

    def setUp(self) -> None:
        super().setUp()
        self.srv._do_auth_login(ALICE, "pw")
        self.sync()
        self.send("fetch_assets", tier="original", asset_ids=["alice-A0000007"])
        self.wait(lambda: any(e["tier"] == "original" for e in self.events("asset_ready")), "a download")
        # A thumbnail is a temp file until it is complete: a file must not change its name
        # between two looks at the cache.
        self.wait(lambda: self.srv._downloader.fetches_pending() == 0, "the downloads to finish")
        with self.srv.db._write() as cur:  # the town the app named a photo after (#744)
            cur.execute("INSERT INTO asset_towns SELECT rowid, 36.97, -122.03, 'Santa Cruz' FROM assets")
            cur.execute("INSERT INTO library_members (user_id, given_name) VALUES ('_alice-user', 'IMG_Ada')")  # as #43 does
            cur.execute("INSERT INTO asset_contributors SELECT rowid, 1 FROM assets")
        # What else holds parts of the library: upgrade backups, pasted images, staged copies, the image index.
        backup = schema.backup_dir_for(self.root / "catalog.db") / "catalog-20260101-000000-000-v7.db"
        self.leftovers = [backup, self.root / "pasted/Pasted image.png", self.root / "cache/drag/1/copy.jpg",
                          self.root / "cache/export/pdf-1/0.jpg",
                          *(self.root / f"index.db{suffix}" for suffix in ("", "-wal", "-shm"))]
        for path in self.leftovers:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"alice-A0000007")
        self.remote = (len(self.zones[ALICE].live), len(self.zones[ALICE].changes))
        self.assertIn(b"alice-A0000007", self.bytes_on_disk())

    def bytes_on_disk(self) -> bytes:
        return b"".join(p.read_bytes() for p in self.root.rglob("*") if p.is_file())

    def cached_files(self) -> set[Path]:
        return {p for p in (self.root / "cache").rglob("*") if p.is_file()}

    def hello_until_removed(self) -> None:
        self.send("hello", id=1)
        self.send("auth_resume")  # what the UI sends next; the removal comes first
        self.wait(lambda: self.auth_states()[-1] == "needs_login" and not self.srv._clearing, "the removal")

    def assert_nothing_left(self) -> None:
        self.assertEqual(self.cached_files(), set())
        self.assertFalse(any(p.exists() for p in self.leftovers))
        self.assertFalse((self.root / "library-removal").exists())
        self.assertEqual(self.session_files(), [])
        for name in ("sources", "assets", "masters", "albums", "album_assets", "asset_details", "sync_zones",
                     "cache_entries", "people", "face_crops", "asset_faces", "asset_towns",
                     "asset_contributors", "library_members"):
            self.assertEqual([r for r in self.table(name) if r[0] != "upload"], [], name)
        self.srv.db.close()  # settles the WAL, as quitting does
        # Many SQLite builds zero deleted rows by themselves (SECURE_DELETE) and hide a missing
        # VACUUM from the byte search below; the pages it frees tell on any build.
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as catalog:
            self.assertEqual(catalog.execute("PRAGMA freelist_count").fetchone()[0], 0)
        left = self.bytes_on_disk()
        for trace in (b"alice-", b"IMG_", b"a***"):
            self.assertNotIn(trace, left)
        self.assertEqual((len(self.zones[ALICE].live), len(self.zones[ALICE].changes)), self.remote)

    def test_sign_out_and_remove_leaves_nothing_on_this_computer(self) -> None:
        self.send("sign_out", remove_library=True)
        self.wait(lambda: self.auth_states()[-1] == "needs_login", "the library to be removed")
        self.assertEqual(self.auth_states()[-2:], ["clearing_library", "needs_login"])
        self.assertEqual(len(self.events("library_cleared")), 1)
        self.assertEqual(self.events("library_removal")[0]["percent"], 0)
        self.assertEqual(self.events("error"), [])
        self.assert_nothing_left()

    def test_plain_sign_out_keeps_the_library(self) -> None:
        files, stored = self.cached_files(), self.stored()
        people = self.table("people") + self.table("face_crops")
        self.assertEqual([r[1] for r in people], ["alice-person", "alice-crop"])
        people += self.table("asset_faces")
        self.assertEqual(len(people), 3)
        self.assertIn("faces", {p.relative_to(self.root / "cache").parts[0] for p in files})
        self.send("sign_out", remove_library=False)
        self.assertEqual(self.table("people") + self.table("face_crops") + self.table("asset_faces"), people)
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertEqual(self.cached_files(), files)
        self.assertEqual(self.stored(), stored)
        self.assertTrue(all(p.exists() for p in self.leftovers))

    def test_the_library_can_be_removed_after_signing_out_and_another_account_may_follow(self) -> None:
        self.send("sign_out")
        self.send("sign_out", remove_library=True)
        self.wait(lambda: self.auth_states()[-2:] == ["clearing_library", "needs_login"], "the removal")
        self.srv._do_auth_login(BOB, "pw")
        self.assertEqual(self.auth_states()[-1], "authenticated")  # not account_mismatch
        self.sync()
        self.assertEqual(self.stored(), self.zones[BOB].live_names())

    def test_a_removal_cut_short_finishes_on_the_next_start(self) -> None:
        reached, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)
        original = SyncServer._delete_cached_files

        def wait_first(server) -> None:
            reached.set()
            go_on.wait(timeout=10)
            original(server)

        with patch.object(SyncServer, "_delete_cached_files", wait_first):
            self.send("sign_out", remove_library=True)
            self.assertTrue(reached.wait(timeout=5))
            self.srv.shutdown()
            go_on.set()
        self.assertNotEqual(self.cached_files(), set())
        self.assertEqual(self.auth_states()[-1], "clearing_library")
        self.srv = self.make_server()
        self.hello_until_removed()
        self.assert_nothing_left()

    def test_a_preview_the_app_saves_meanwhile_goes_too(self) -> None:
        late = self.root / "cache/previews/ab/cd/late.jpg"
        clear = SyncDatabase.clear_icloud_library

        def clear_then_save(db) -> None:
            clear(db)
            late.parent.mkdir(parents=True, exist_ok=True)
            late.write_bytes(b"alice-A0000007")
            db.record_cache_entry("late", "preview", "previews/ab/cd/late.jpg", 14)

        with patch.object(SyncDatabase, "clear_icloud_library", clear_then_save):
            self.send("sign_out", remove_library=True)
            self.wait(lambda: self.auth_states()[-1] == "needs_login", "the library to be removed")
        self.assertEqual(self.events("error"), [])
        self.assert_nothing_left()

    def test_a_preview_saved_in_a_new_folder_during_the_sweep_goes_too(self) -> None:
        late = self.root / "cache/previews/zz/zz/late.jpg"
        sweep, calls = SyncServer._delete_tree, []

        def save_then_sweep(server, entry, keep) -> None:
            if not calls:
                late.parent.mkdir(parents=True, exist_ok=True)
                late.write_bytes(b"alice-A0000007")
                server.db.record_cache_entry("late", "preview", "previews/zz/zz/late.jpg", 14)
            calls.append(entry)
            sweep(server, entry, keep)

        with patch.object(SyncServer, "_delete_tree", save_then_sweep):
            self.send("sign_out", remove_library=True)
            self.wait(lambda: self.auth_states()[-1] == "needs_login", "the library to be removed")
        self.assertEqual(self.events("error"), [])
        self.assert_nothing_left()

    def assert_failure_reported(self) -> None:
        self.wait(lambda: self.auth_states()[-1] == "needs_login", "the failure")
        self.assertEqual(self.events("error")[-1]["reason"], "remove_library")

    def test_a_folder_that_cannot_be_read_is_a_failure(self) -> None:
        def unreadable(_top, onerror=None, **_options):
            if onerror:
                onerror(PermissionError("denied"))
            return iter(())

        with patch("chitra_sync.server.os.walk", unreadable):
            self.send("sign_out", remove_library=True)
            self.assert_failure_reported()
        self.assertTrue((self.root / "library-removal").exists())

    def locked(self, locked: Path, calls: tuple[str, ...] = ("listdir", "scandir", "unlink")):
        """These calls are refused for ``locked`` and what is in it, whoever runs the tests."""
        def refusing(real):
            def call(path=".", *args, **kwargs):
                if not isinstance(path, int) and locked in (Path(path), Path(path).parent):
                    raise PermissionError(errno.EACCES, "denied", str(path))
                return real(path, *args, **kwargs)
            return call

        patches = contextlib.ExitStack()
        for name in calls:
            patches.enter_context(patch.object(os, name, refusing(getattr(os, name))))
        return patches

    def test_backups_that_cannot_be_listed_are_a_failure(self) -> None:
        with self.locked(schema.backup_dir_for(self.root / "catalog.db"), ("listdir", "scandir")):
            self.send("sign_out", remove_library=True)
            self.assert_failure_reported()
        self.assertIn("denied", self.events("error")[-1]["message"])
        self.assertTrue((self.root / "library-removal").exists())

    def test_a_session_that_stays_is_reported(self) -> None:
        stored = self.stored()
        with self.locked(self.sessions, ("unlink",)):
            self.send("sign_out")
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertIn("saved sign-in", self.events("error")[-1]["message"])
        # pyicloud names these files after the Apple ID, and diagnostics get shared.
        self.assertIn("aliceexamplecom", "".join(self.session_files()))
        self.assertNotIn("aliceexamplecom", self.out.getvalue())
        self.assertIsNone(self.saved_id)  # the rest still goes
        self.assertEqual(self.stored(), stored)

    def test_a_session_that_stays_fails_the_removal_and_goes_on_the_next_start(self) -> None:
        with self.locked(self.sessions):
            self.send("sign_out", remove_library=True)
            self.assert_failure_reported()
        self.assertIn("denied", self.events("error")[-1]["message"])
        self.assertNotEqual(self.session_files(), [])
        self.srv.shutdown()
        self.srv = self.make_server()
        self.hello_until_removed()
        self.assert_nothing_left()

    def test_a_saved_sign_in_never_calls_off_a_removal_that_failed(self) -> None:
        with self.locked(self.sessions):
            self.send("sign_out", remove_library=True)
            self.assert_failure_reported()
            self.saved_id = ALICE  # as if it had stayed too
            self.srv.shutdown()
            self.srv = self.make_server()
            failures = len(self.events("error"))
            self.send("hello", id=1)
            self.wait(lambda: len(self.events("error")) > failures and not self.srv._clearing, "the second failure")
            self.saved_id = ALICE
        with patch.object(SyncServer, "_do_auth_resume") as resume:
            self.send("auth_resume")  # what the UI sends after hello
            resume.assert_not_called()
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertTrue((self.root / "library-removal").exists())

    def test_a_removal_is_recorded_before_anything_is_deleted(self) -> None:
        recorded = []
        delete = SyncServer._delete_session

        def check_then_delete(server) -> Exception | None:
            recorded.append((self.root / "library-removal").exists())
            return delete(server)

        retire = SyncServer._retire

        def check_then_retire(server) -> None:  # it waits for what is still running
            recorded.append((self.root / "library-removal").exists())
            retire(server)

        with (patch.object(SyncServer, "_delete_session", check_then_delete),
              patch.object(SyncServer, "_retire", check_then_retire)):
            self.send("sign_out", remove_library=True)
            self.wait(lambda: self.auth_states()[-1] == "needs_login", "the library to be removed")
        self.assertEqual(recorded, [True, True])

    def test_a_removal_never_deletes_the_session_of_a_later_sign_in(self) -> None:
        scrubbed, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)
        scrub = SyncDatabase.scrub

        def scrub_then_wait(db) -> None:
            scrub(db)
            scrubbed.set()
            go_on.wait(timeout=10)

        with patch.object(SyncDatabase, "scrub", scrub_then_wait):
            self.send("sign_out", remove_library=True)
            self.assertTrue(scrubbed.wait(timeout=5))
            remover = next(t for t in threading.enumerate() if t.name == "chitra-remove")
            self.send("sign_out")
            self.srv._do_auth_login(BOB, "pw")
            self.assertEqual(self.auth_states()[-1], "authenticated")
            files = self.session_files()
            go_on.set()
            remover.join(timeout=5)
        self.assertEqual(self.session_files(), files)
        self.assertEqual(self.saved_id, BOB)

    def test_keeping_the_library_says_when_it_cannot_call_off_a_removal(self) -> None:
        (self.root / "library-removal").mkdir()  # can't be unlinked
        self.send("sign_out")
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertIn("may still be removed", self.events("error")[-1]["message"])

    def test_deleted_rows_still_in_the_catalog_are_a_failure(self) -> None:
        reader = sqlite3.connect(self.root / "catalog.db")
        self.addCleanup(reader.close)
        reader.execute("BEGIN")
        reader.execute("SELECT COUNT(*) FROM assets").fetchone()

        def remove_impatiently(server, session_left) -> None:
            with server.db._lock:
                server.db._conn.execute("PRAGMA busy_timeout = 50")
            server._remove_library(session_left)

        with patch.object(SyncServer, "_start_removing_library", remove_impatiently):
            self.send("sign_out", remove_library=True)
        self.assert_failure_reported()
        self.assertTrue((self.root / "library-removal").exists())

    def test_a_removal_that_could_not_resume_does_not_start(self) -> None:
        stored = self.stored()
        with patch.object(Path, "touch", side_effect=PermissionError("denied")):
            self.send("sign_out", remove_library=True)
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertNotIn("reason", self.events("error")[-1])  # its text promises another try
        self.assertIn("denied", self.events("error")[-1]["message"])
        self.assertEqual(self.stored(), stored)
        self.assertEqual(self.session_files(), [])  # signed out all the same

    def test_keeping_the_library_calls_off_a_removal_that_failed(self) -> None:
        stored = self.stored()
        with patch.object(SyncDatabase, "clear_icloud_library", side_effect=sqlite3.OperationalError("locked")):
            self.send("sign_out", remove_library=True)
            self.assert_failure_reported()
        self.srv._do_auth_login(BOB, "pw")
        self.assertEqual(self.auth_states()[-1], "account_mismatch")
        self.send("sign_out")  # Cancel: "keeps the old library"
        self.srv.shutdown()
        self.srv = self.make_server()
        self.send("hello", id=1)
        self.assertFalse(self.srv._clearing)
        self.assertEqual(self.stored(), stored)

    def test_signing_in_fails_rather_than_leave_a_removal_pending(self) -> None:
        self.send("sign_out")
        marker = self.root / "library-removal"
        marker.mkdir()  # can't be unlinked
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(self.auth_states()[-1], "needs_login")
        self.assertEqual(self.events("error")[-1]["code"], "auth")
        self.assertIsNone(self.srv._api)
        marker.rmdir()
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(self.auth_states()[-1], "authenticated")

    def test_a_failed_removal_says_so_and_never_takes_a_library_signed_in_to_since(self) -> None:
        with patch.object(SyncServer, "_delete_cached_files", side_effect=OSError("read-only")):
            self.send("sign_out", remove_library=True)
            self.wait(lambda: self.auth_states()[-1] == "needs_login", "the failure")
        self.assertEqual(self.events("error")[-1]["reason"], "remove_library")
        self.assertTrue((self.root / "library-removal").exists())
        self.srv._do_auth_login(ALICE, "pw")
        self.sync()
        self.srv.shutdown()
        self.srv = self.make_server()
        self.send("hello", id=1)
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "authenticated")
        self.assertEqual(self.stored(), self.zones[ALICE].live_names())


class ResumeTests(AccountTestCase):
    def setUp(self) -> None:
        super().setUp()
        self.srv._do_auth_login(ALICE, "pw")
        self.restart()

    def restart(self) -> None:
        self.srv.shutdown()
        self.srv = self.make_server()

    def test_no_network_is_offline_and_the_same_session_resumes_later(self) -> None:
        files = self.session_files()
        self.apple.down = True
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "offline")
        self.assertEqual(self.session_files(), files)
        self.apple.down = False
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "authenticated")
        self.sync()
        self.assertEqual(self.stored(), self.zones[ALICE].live_names())

    def test_a_session_apple_refuses_is_expired(self) -> None:
        self.apple.rejects_session = True
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "session_expired")

    def test_a_session_that_is_no_longer_trusted_is_expired(self) -> None:
        self.apple.needs_2fa = True
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "session_expired")
        self.send("sync_start", mode="full")
        self.assertFalse(self.srv._sync_running)

    def test_a_slow_resume_cannot_undo_a_newer_sign_in(self) -> None:
        for outcome in ("down", "rejects_session"):
            with self.subTest(outcome):
                self.restart()
                self.apple.held.clear()
                self.apple.release.clear()
                self.apple.hold_path = "/validate"
                resume = threading.Thread(target=self.srv._do_auth_resume, args=("",))
                resume.start()
                self.assertTrue(self.apple.held.wait(timeout=5))
                self.apple.hold_path = ""
                self.srv._do_auth_login(ALICE, "pw")
                self.assertEqual(self.auth_states()[-1], "authenticated")
                setattr(self.apple, outcome, True)
                self.apple.release.set()
                resume.join(timeout=5)
                setattr(self.apple, outcome, False)
                self.assertFalse(resume.is_alive())
                self.assertEqual(self.auth_states()[-1], "authenticated")
                self.assertTrue(self.srv._auth_ready.is_set())

    def test_the_probe_says_when_icloud_cannot_be_reached(self) -> None:
        self.apple.down = True
        result = run_probe(apple_id=ALICE, session_dir=self.srv.session_dir, recheck_only=True,
                           service_factory=self.apple.service, save_apple_id_fn=lambda _: True,
                           input_fn=lambda _: self.fail("asked a question"),
                           password_fn=lambda _: self.fail("asked for a password"))
        self.assertFalse(result.ok)
        self.assertIn("reach iCloud", result.error)


class FakeKeyring:
    """Replaces the keyring module, where older versions kept the Apple ID."""

    def __init__(self, stored: str | None = None, *, broken: bool = False) -> None:
        self.stored = stored
        self.broken = broken

    def get_password(self, _service: str, _user: str) -> str | None:
        if self.broken:
            raise RuntimeError("No recommended backend was available")
        return self.stored

    def set_password(self, _service: str, _user: str, _value: str) -> None:
        raise AssertionError("the Apple ID belongs in the session folder")

    def delete_password(self, _service: str, _user: str) -> None:
        if self.broken:
            raise RuntimeError("No recommended backend was available")
        self.stored = None


class SavedAppleIdTests(AccountTestCase):
    def make_server(self) -> SyncServer:
        # The real storage functions, over a keyring module that isn't the real one.
        return super().make_server(load_apple_id_fn=None, save_apple_id_fn=None, clear_apple_id_fn=None)

    def use_keyring(self, stored: str | None = None, *, broken: bool = False, default_folder: bool = True) -> FakeKeyring:
        keyring = FakeKeyring(stored, broken=broken)
        folder = self.sessions if default_folder else self.root / "another"
        for patcher in (patch.dict(sys.modules, {"keyring": keyring}),
                        patch("chitra_sync.probe.default_session_dir", lambda: folder)):
            patcher.start()
            self.addCleanup(patcher.stop)
        return keyring

    def restart(self) -> None:
        self.srv.shutdown()
        self.srv = self.make_server()

    def test_the_next_start_resumes_whatever_the_keyring_does(self) -> None:
        for broken in (False, True):
            with self.subTest(broken=broken):
                self.use_keyring(broken=broken)
                self.srv._do_auth_login(ALICE, "hunter2-secret")
                saved = self.sessions / "apple-id"
                self.assertEqual(saved.read_text(), ALICE)
                self.assertEqual(stat.S_IMODE(saved.stat().st_mode), 0o600)
                self.assertEqual(stat.S_IMODE(self.sessions.stat().st_mode), 0o700)
                for path in self.sessions.iterdir():
                    self.assertNotIn("hunter2-secret", path.read_text())

                self.restart()
                self.srv._do_auth_resume("")
                self.assertEqual(self.auth_states()[-1], "authenticated")

                self.send("sign_out")
                self.assertEqual(self.session_files(), [])
                self.restart()
                self.srv._do_auth_resume("")
                self.assertEqual(self.auth_states()[-1], "needs_login")

    def test_a_sign_in_kept_in_the_keyring_survives_the_upgrade_and_then_the_keyring(self) -> None:
        self.srv._do_auth_login(ALICE, "pw")
        (self.sessions / "apple-id").unlink()
        keyring = self.use_keyring(ALICE)
        self.restart()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "authenticated")

        keyring.stored = None
        self.restart()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "authenticated")

    def test_sign_out_clears_what_an_older_version_left_in_the_keyring(self) -> None:
        keyring = self.use_keyring(ALICE)
        self.send("sign_out")
        self.assertIsNone(keyring.stored)

    def test_another_session_folder_leaves_the_keyring_entry_alone(self) -> None:
        # Tests signing out of throwaway folders used to delete the developer's own entry.
        keyring = self.use_keyring(BOB, default_folder=False)
        self.assertIsNone(load_saved_apple_id(self.sessions))
        self.srv._do_auth_login(ALICE, "pw")
        self.send("sign_out")
        self.assertEqual(keyring.stored, BOB)

    def test_a_stale_keyring_entry_does_not_win_over_the_last_sign_in(self) -> None:
        self.use_keyring(BOB)
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(load_saved_apple_id(self.sessions), ALICE)

    def test_a_valid_session_does_not_excuse_a_wrong_password(self) -> None:
        self.srv._do_auth_login(ALICE, "pw")
        self.apple.wrong_password = True
        self.srv._do_auth_login(ALICE, "dummy")
        self.assertEqual(self.events("error")[-1].get("reason"), "invalid_credentials")
        self.assertEqual(self.auth_states()[-1], "needs_login")

        # The typo didn't cost the session that was there.
        self.restart()
        self.srv._do_auth_resume("")
        self.assertEqual(self.auth_states()[-1], "authenticated")

    def test_a_sign_in_that_finishes_after_sign_out_saves_nothing(self) -> None:
        self.apple.hold_path = "/accountLogin"
        login = threading.Thread(target=self.srv._do_auth_login, args=(ALICE, "pw"))
        login.start()
        self.assertTrue(self.apple.held.wait(timeout=5))
        self.send("sign_out")
        self.apple.release.set()
        login.join(timeout=5)
        self.assertFalse(login.is_alive())
        self.assertEqual(self.session_files(), [])

    def test_auth_errors_and_hints_emit_structured_codes(self) -> None:
        import requests
        from pyicloud.exceptions import (
            PyiCloudAccountLockedException,
            PyiCloudConnectionException,
            PyiCloudFailedLoginException,
            PyiCloudPCSTimeoutException,
            PyiCloudSecurityKeyException,
            PyiCloudServiceNotActivatedException,
        )

        self.srv._do_auth_login("", "")
        self.assertEqual(self.events("auth_state")[-1].get("hint_code"), "credentials_required")

        self.srv._do_auth_2fa("123456")
        self.assertEqual(self.events("auth_state")[-1].get("hint_code"), "sign_in_first")

        self.apple.down = True
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(self.events("error")[-1].get("reason"), "icloud_unreachable")
        self.apple.down = False

        self.apple.needs_2fa = True
        self.srv._do_auth_login(ALICE, "pw")
        self.assertEqual(self.events("auth_state")[-1].get("hint_code"), "enter_2fa_code")
        with patch.object(self.srv._unverified_api, "validate_2fa_code", return_value=False):
            self.srv._do_auth_2fa("000000")
        self.assertEqual(self.events("error")[-1].get("reason"), "invalid_2fa_code")
        with patch.object(self.srv._unverified_api, "validate_2fa_code", side_effect=PyiCloudConnectionException("offline")):
            self.srv._do_auth_2fa("123456")
        self.assertEqual(self.events("error")[-1].get("reason"), "icloud_unreachable")

        original_factory = self.srv._factory
        try:
            for exc, expected_reason in (
                (PyiCloudFailedLoginException("bad"), "invalid_credentials"),
                (PyiCloudAccountLockedException(403, requests.Response()), "account_locked"),
                (PyiCloudSecurityKeyException("key"), "security_keys_unsupported"),
                (PyiCloudServiceNotActivatedException("off"), "photos_not_enabled"),
            ):
                def fail_factory(*args, _exc=exc, **kwargs):
                    raise _exc
                self.srv._factory = fail_factory
                self.srv._do_auth_login(ALICE, "pw")
                self.assertEqual(self.events("error")[-1].get("reason"), expected_reason)

            def adp_factory(*args, **kwargs):
                raise PyiCloudPCSTimeoutException("adp")
            self.srv._factory = adp_factory
            self.srv._do_auth_login(ALICE, "pw")
            self.assertEqual(self.events("auth_state")[-1].get("hint_code"), "adp_web_access")

            self.srv._do_auth_resume(ALICE)
            self.assertEqual(self.events("auth_state")[-1].get("state"), "adp_blocked")
            self.assertEqual(self.events("auth_state")[-1].get("hint_code"), "adp_blocked")
        finally:
            self.srv._factory = original_factory


if __name__ == "__main__":
    unittest.main()
