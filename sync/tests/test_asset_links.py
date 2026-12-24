"""`asset_link` (Sync Protocol v15): iCloud's own download link to an original, looked up afresh."""

from __future__ import annotations

import threading
import time
from typing import Any

from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError
from test_mass_delete import GuardCase

GUARD_SEC = 10.0  # against a hang, not a timing assertion
SECRET = "synthetic-signature"


class AssetLinkTests(GuardCase):
    def setUp(self) -> None:
        super().setUp()
        self.zone = self.library(13)  # 0 and 12 are videos
        self.video = self.zone.asset_name(0)
        self.query = ""
        self.lookups = 0
        self.last_request = 0

        def new_link(kind: str, _offset: int) -> None:
            if kind == "lookup":
                self.lookups += 1
                self.zone.master_details[0] = {"resOriginalRes": {"downloadURL": self.url(self.lookups), "size": 61_000_000}}

        self.zone.fault_hook = new_link

    def url(self, lookup: int) -> str:
        return f"https://video.icloud-content.com/{SECRET}/{lookup}?o={SECRET}{self.query}"

    def send(self, asset_id: str) -> int:
        self.last_request += 1
        self.srv.handle_command({"id": 50 + self.last_request, "cmd": "asset_link", "asset_id": asset_id,
                                 "request_id": self.last_request})
        return self.last_request

    def links(self) -> list[dict[str, Any]]:
        return [e for e in list(self.sink.events) if e["event"] == "asset_link"]

    def wait_answers(self, count: int) -> list[dict[str, Any]]:
        with self.sink.cond:
            self.sink.cond.wait_for(lambda: self.sink.counts.get("asset_link", 0) >= count, GUARD_SEC)
        self.assertEqual(len(self.links()), count)
        return self.links()

    def ask(self, asset_id: str) -> dict[str, Any]:
        before = len(self.links())
        request = self.send(asset_id)
        answer = self.wait_answers(before + 1)[-1]
        self.assertEqual((answer["request_id"], answer["asset_id"]), (request, asset_id))
        return answer

    def assert_not_logged(self) -> None:
        self.assertNotIn(SECRET, self.srv._err.getvalue())

    def test_every_request_looks_the_link_up_again(self) -> None:
        expires = int(time.time()) + 900
        self.query = f"&e={expires}"
        for lookup in (1, 2):
            self.assertEqual(self.ask(self.video), {
                "event": "asset_link", "source_id": "icloud", "asset_id": self.video, "request_id": lookup,
                "url": self.url(lookup), "size": 61_000_000, "expires": expires})
            self.assertEqual(self.lookups, lookup)
        self.assert_not_logged()

    def test_an_end_that_makes_no_sense_is_left_out(self) -> None:
        now = int(time.time())
        for end in ("", "&e=", "&e=soon", "&e=-5", "&e=12", f"&e={now - 60}", f"&e={now + 2 * 86400}",
                    "&e=" + "9" * 5000, "&e=\u0661\u0662"):
            with self.subTest(end[:20]):
                self.query = end
                answer = self.ask(self.video)
                self.assertEqual(answer["url"], self.url(self.lookups))
                self.assertNotIn("expires", answer)

    def test_what_has_no_link_is_refused_without_a_lookup(self) -> None:
        with self.srv.db._lock:
            self.srv.db._conn.execute("INSERT OR IGNORE INTO sources (source_id, kind, label) "
                                      "VALUES ('icloud_shared', 'icloud_shared', 'Shared Albums')")
            self.srv.db._conn.execute("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                      "local_day) VALUES ('icloud_shared', 'stream', 'SharedStream:x', 'm', 0, 19700101)")
            self.srv.db._conn.commit()
        self.assertEqual(self.ask("stream")["error"], "not available for Shared Albums")
        self.assertEqual(self.ask("nope")["error"], "no such photo")
        self.srv._auth_ready.clear()  # signed out, expired and offline alike
        self.assertEqual(self.ask(self.video)["error"], "offline or signed out of iCloud")
        self.assertEqual(self.lookups, 0)
        self.assertTrue(all("url" not in e for e in self.links()))

    def test_a_lookup_without_a_usable_original_is_an_error(self) -> None:
        photo = self.zone.asset_name(1)  # iCloud lists no file for it here
        self.assertEqual(self.ask(photo)["error"], "iCloud lists no original for it")
        self.zone.fault_hook = None
        for url in (f"http://video.icloud-content.com/{SECRET}", f"https://example.com/{SECRET}"):
            self.zone.master_details[0] = {"resOriginalRes": {"downloadURL": url, "size": 1}}
            self.assertEqual(self.ask(self.video)["error"], "iCloud lists no original for it")
        self.zone.lookup_missing.add(self.video)
        self.assertEqual(self.ask(self.video)["error"], "iCloud could not be asked for it")
        self.assert_not_logged()

    def test_a_failed_lookup_is_answered_and_not_logged_with_its_link(self) -> None:
        def fail(exc: Exception) -> None:
            def hook(kind: str, _offset: int) -> None:
                if kind == "lookup":
                    raise exc
            self.zone.fault_hook = hook

        fail(PhotosApiError(f"bad answer: {self.url(1)}", status=400))
        self.assertEqual(self.ask(self.video)["error"], "iCloud could not be asked for it")
        fail(PhotosAuthError(f"401 Unauthorized {self.url(1)}"))
        self.assertEqual(self.ask(self.video)["error"], "offline or signed out of iCloud")
        self.assertEqual([e["state"] for e in self.sink.events if e["event"] == "auth_state"], ["session_expired"])
        self.assert_not_logged()

    def test_all_requests_are_answered_when_the_session_ends(self) -> None:
        for end in ("sign_out", "shutdown"):
            with self.subTest(end):
                self.setUp()
                asked, release = threading.Event(), threading.Event()
                self.addCleanup(release.set)

                def hold(kind: str, _offset: int) -> None:
                    if kind == "lookup":
                        asked.set()
                        release.wait(GUARD_SEC)

                self.zone.fault_hook = hold
                requests = [self.send(self.video), self.send(self.zone.asset_name(12)), self.send(self.video)]
                self.assertTrue(asked.wait(GUARD_SEC))
                worker, first = self.srv._link_worker, self.srv
                if end == "sign_out":
                    self.srv = self.srv.handle_command({"id": 90, "cmd": "sign_out"})
                else:
                    self.srv.shutdown()
                answers = self.links()
                self.assertEqual([a["request_id"] for a in answers], requests)
                self.assertEqual({a["error"] for a in answers}, {"offline or signed out of iCloud"})
                release.set()  # the lookup under way comes back to nobody
                worker.join(GUARD_SEC)
                self.assertFalse(worker.is_alive())
                self.assertEqual(self.links(), answers)
                self.assertNotIn(SECRET, first._err.getvalue())

    def test_queued_requests_are_answered_in_order(self) -> None:
        self.zone.master_details[12] = {"resOriginalRes": {
            "downloadURL": f"https://video.icloud-content.com/{SECRET}/twelve", "size": 7}}
        requests = [self.send(self.video), self.send(self.zone.asset_name(12)), self.send(self.video)]
        answers = self.wait_answers(3)
        self.assertEqual([a["request_id"] for a in answers], requests)
        self.assertEqual([a["size"] for a in answers], [61_000_000, 7, 61_000_000])
