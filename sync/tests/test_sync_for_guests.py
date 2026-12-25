"""A sync that a command asks for (#621): real `serve` processes and the server they start, as in
test_shared_server.py. How long ago the last one was is written into the catalog, never waited for."""

from __future__ import annotations

import time
import unittest
from typing import Any

from test_after_close import WorkCase
from test_shared_server import Client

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
        self.assertLessEqual({e["event"] for e in guest.events}, {"hello", "error", "auth_state", "sync_ended"})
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

    def test_the_app_hears_of_it(self) -> None:
        app = self.open()
        guest = self.held()
        app.wait("sync_progress", phase="changes")
        self.hold_sync.unlink()
        self.answer(guest)
        app.wait("sync_progress", phase="idle")
        self.assertEqual(app.got("sync_ended"), [])

    # --- Whose it is -------------------------------------------------------------------------

    def test_it_ends_with_its_guest(self) -> None:
        guest = self.held()
        server, = self.servers()
        before = self.last_sync()
        guest.end()
        self.assert_gone(server)  # although the sync's request is still held
        self.assertEqual((self.count(), self.last_sync()), (120, before))

    def test_it_ends_although_another_guest_downloads(self) -> None:
        other = self.guest().sign_in()
        self.held().end()
        self.hold_sync.unlink()
        self.wait_until(lambda: not self.ask("status")["sync"]["running"], "the sync's end")
        self.assertEqual(self.count(), 120)
        other.fetch(self.a)
        other.wait("asset_ready", asset_id=self.a)

    def test_it_goes_on_for_another_that_asked_and_for_the_app(self) -> None:
        for name in ("guest", "app"):
            with self.subTest(name):
                self.synced(ago=INTERVAL + 60)
                other = self.guest().sign_in() if name == "guest" else self.open()
                first = self.held()
                if name == "guest":
                    self.ask_sync(other).settle()
                before = self.last_sync()
                first.end()
                other.settle()
                self.hold_sync.unlink()
                self.wait_until(lambda: self.last_sync() > before, "the sync")
                server = self.servers()[-1]
                other.end()
                self.assert_gone(server)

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
        self.assertEqual((answer["ok"], answer["reason"]), (False, "failed"))
        self.assertIn("out of order", answer["message"])
        self.assertEqual(self.last_sync(), before)
        (self.root / "break_sync").unlink()
        self.assertTrue(self.asked()["ok"])

    def test_none_while_the_library_is_being_removed(self) -> None:
        guest = self.guest().sign_in()
        self.db.with_name("library-removal").touch()
        self.assertEqual(self.answer(self.ask_sync(guest))["reason"], "removing")
        self.assertEqual(self.journal("sync"), [])


if __name__ == "__main__":
    unittest.main()
