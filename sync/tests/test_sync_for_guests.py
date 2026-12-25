"""A sync that a command asks for (#621): real `serve` processes and the server they start, as in
test_shared_server.py. How long ago the last one was is written into the catalog, never waited for."""

from __future__ import annotations

import queue
import tempfile
import threading
import time
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone
from scale_harness import make_server
from test_after_close import WorkCase
from test_shared_server import GUARD_SEC, Client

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
                             {"hello", "error", "auth_state", "sync_accepted", "sync_ended"})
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
        guest.wait("sync_accepted", id=7)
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


class WhatASyncReadTests(unittest.TestCase):
    """In this process: what a sync has read when it counts, and what the next one makes up for."""

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        patcher = patch.multiple(server_mod, EAGER_THUMB_PREFETCH=0, CRAWL_PAGE_SIZE=100)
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
            id, name, _album_ctag = "guid-1", "Hike", "c1"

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

        def post(_url: str, **_: Any) -> dict[str, Any]:
            answer = answers.pop(0) if answers else {}
            if isinstance(answer, Exception):
                raise answer
            if answer is None:
                return {}
            return {"zones": [{"syncToken": "relations", "moreComing": False, "records": [], **answer}]}

        library = service.library("PrimarySync")
        library.service.service_endpoint, library.service.session.post = "https://ck.example.invalid", post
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

    def test_the_albums_come_with_the_next_sync_if_the_guest_leaves_with_its_answer(self) -> None:
        self.srv._app_here = False  # nor anything else that would keep the sync going
        for n, listed_first in enumerate((False, True)):
            with self.subTest(listed_first=listed_first):
                self.write("UPDATE albums SET is_deleted = 1")
                self.zone.albums.clear()
                self.app_syncs()
                self.forget_last_sync()
                changes = len(self.zone.changes)
                self.zone.add_album(f"AL{n}", [1, 2])
                if listed_first:  # the changes don't tell of it, and won't
                    del self.zone.changes[changes:]
                release = self.hold("members")
                self.ask()
                self.assert_synced()
                self.srv.client_left("guest")
                release.set()
                self.srv._sync_thread.join(GUARD_SEC)
                self.assertEqual(self.members(f"AL{n}"), set())
                self.zone.fault_hook = None
                self.app_syncs()
                self.assertEqual(self.members(f"AL{n}"), self.names(1, 2))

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


if __name__ == "__main__":
    unittest.main()
