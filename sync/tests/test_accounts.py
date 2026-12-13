"""Sign-in, sign-out and account changes, with the real pyicloud service on a fake network."""

from __future__ import annotations

import io
import json
import tempfile
import threading
import time
import unittest
from pathlib import Path

from fake_apple import FakeApple
from fake_cloudkit import FakeZone

from chitra_sync.server import SyncServer

ALICE, BOB = "alice@example.com", "bob@example.com"


class AccountTestCase(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.sessions = self.root / "sess"
        self.zones = {ALICE: FakeZone(count=120, prefix="alice-"), BOB: FakeZone(count=120, prefix="bob-")}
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
            db_path=self.root / "catalog.db", cache_dir=self.root / "cache", session_dir=self.sessions,
            out_stream=self.out, err_stream=io.StringIO(), service_factory=self.apple.service,
            load_apple_id_fn=lambda: self.saved_id, save_apple_id_fn=save, clear_apple_id_fn=clear, **kwargs,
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
        rows = self.srv.db._conn.execute("SELECT asset_id FROM assets WHERE is_deleted = 0")
        return {r[0] for r in rows.fetchall()}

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
        zone.add_new(3)
        held, release = self.hold_zone(zone, "lookup")
        self.send("sync_start", mode="incremental")
        self.assertTrue(held.wait(timeout=5))

        self.send("sign_out")
        self.assertIsNot(self.srv, old)
        self.assertEqual(self.events("sync_progress")[-1]["phase"], "idle")
        zone.fault_hook = zone.download_hook = None
        self.send("auth_login", apple_id=ALICE, password="pw")
        self.wait(lambda: self.auth_states()[-1] == "authenticated", "the second sign-in")
        # The interrupted sync did not claim the changes it never stored.
        self.assertEqual(self.stored(), zone.live_names() - {zone.asset_name(k) for k in (120, 121, 122)})
        self.sync()
        self.assertEqual(self.stored(), zone.live_names())
        self.send("fetch_assets", tier="original", asset_ids=["alice-A0000008"])
        self.wait(lambda: any(e["asset_id"] == "alice-A0000008" for e in self.events("asset_ready")), "a download")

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


if __name__ == "__main__":
    unittest.main()
