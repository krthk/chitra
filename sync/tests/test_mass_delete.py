"""F2.14: the mass-delete guard, and that nothing but an iCloud deletion removes a photo.

A sync that reports more deletions than max(500, 5% of the library) applies none of them
until the user says so, however the deletions arrive. Runs the production sync code against
the fake CloudKit zone.
"""

from __future__ import annotations

import sqlite3
import tempfile
import threading
import unittest
from dataclasses import replace
from pathlib import Path
from typing import Any
from unittest.mock import patch

from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError

from fake_cloudkit import Fault, FakeZone
from scale_harness import EventSink, make_server

from chitra_sync import db as db_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.db import AssetRow


class Sink(EventSink):
    """Keeps every event, as the UI sees them."""

    def __init__(self) -> None:
        super().__init__()
        self.events: list[dict[str, Any]] = []

    def _on_event(self, ev: dict[str, Any]) -> None:
        self.events.append(ev)
        super()._on_event(ev)

    def held(self) -> list[tuple[int, bool]]:
        return [(e["count"], e["notify"]) for e in self.events if e["event"] == "deletions_held"]


class GuardCase(unittest.TestCase):
    srv: Any = None

    def setUp(self) -> None:
        self.quit()  # the subtest before this one
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)
        self.addCleanup(self._td.cleanup)
        patcher = patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0)  # no downloads in the way
        patcher.start()
        self.addCleanup(patcher.stop)
        self.addCleanup(self.quit)

    def start(self, *zones: FakeZone) -> Sink:
        """The app starts: a new sidecar on the same catalog, up to its first command."""
        self.quit()
        self.zones = list(zones)
        self.srv, self.sink, self.service = make_server(self.tmp, self.zones, Sink())
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 10})
        return self.sink

    def quit(self) -> None:
        if self.srv is not None:
            self.srv.shutdown()
            self.srv = None

    def library(self, count: int, **kwargs: Any) -> FakeZone:
        """A synced library of ``count`` photos, open in a running sidecar."""
        zone = FakeZone(count=count, **kwargs)
        self.start(zone)
        self.sync()
        self.assertEqual(len(self.live()), count)
        self.sink.events.clear()
        return zone

    def sync(self, mode: str = "incremental") -> None:
        self.srv._run_sync(mode)

    def rows(self, sql: str) -> list[tuple]:
        conn = sqlite3.connect(str(self.tmp / "catalog.db"))
        try:
            return conn.execute(sql).fetchall()
        finally:
            conn.close()

    def live(self) -> set[str]:
        return {r[0] for r in self.rows("SELECT asset_id FROM assets WHERE is_deleted = 0")}

    def pending(self, held: int) -> set[str]:
        return {r[0] for r in self.rows(f"SELECT asset_id FROM pending_deletions WHERE held = {held}")}

    def apply(self, revision: int | None = None) -> None:
        """Apply the set the UI last heard of, or another."""
        if revision is None:
            revision = self.srv._held_announced[1]
        self.srv.handle_command({"id": 9, "cmd": "deletions_apply", "revision": revision})
        self.srv._apply_thread.join(10)

    def names(self, zone: FakeZone, keys: Any) -> set[str]:
        return {zone.asset_name(k) for k in keys}


class ThresholdTests(GuardCase):
    def test_the_limits_are_500_photos_and_5_percent(self) -> None:
        self.assertEqual((db_mod.MASS_DELETE_MIN, db_mod.MASS_DELETE_PERCENT), (500, 5))

    def test_500_deletions_go_through_and_501_are_held(self) -> None:
        for kind in ("remove_permanently", "soft_delete"):
            for n, held in ((500, False), (501, True)):
                with self.subTest(kind=kind, n=n):
                    self.setUp()
                    zone = self.library(2000)
                    victims = list(range(100, 100 + n))
                    getattr(zone, kind)(victims)
                    self.sync()
                    self.assertEqual(len(self.live()), 2000 if held else 2000 - n)
                    self.assertEqual(self.pending(1), self.names(zone, victims) if held else set())
                    self.assertEqual(self.pending(0), set())
                    self.assertEqual(self.sink.held(), [(n, True)] if held else [])
                    self.assertEqual(sum(b["deleted"] for b in self.sink.batches), 0 if held else n)

    def test_in_a_large_library_5_percent_go_through_and_one_more_is_held(self) -> None:
        with patch.object(db_mod, "MASS_DELETE_MIN", 10):
            for n, held in ((50, False), (51, True)):
                with self.subTest(n=n):
                    self.setUp()
                    zone = self.library(1000)
                    zone.remove_permanently(list(range(n)))
                    self.sync()
                    self.assertEqual(len(self.live()), 1000 if held else 1000 - n)

    def test_everything_else_in_the_sync_still_applies(self) -> None:
        zone = self.library(1500)
        zone.soft_delete(list(range(600)))
        new = zone.add_new(5)
        zone.set_favorite([1000, 3])  # 3 is one of the deleted
        self.sync()
        self.assertEqual(len(self.live()), 1505)
        self.assertLessEqual(self.names(zone, new), self.live())
        self.assertLessEqual(self.names(zone, [3, 1000]),
                             {r[0] for r in self.rows("SELECT asset_id FROM assets WHERE is_favorite = 1")})
        self.assertEqual(self.pending(1), self.names(zone, range(600)))

    def test_a_wave_in_small_pages_over_two_zones_is_one_sync(self) -> None:
        personal = FakeZone(count=900, changes_page=20)
        shared = FakeZone("SharedSync-1", count=900, prefix="S", changes_page=20)
        self.start(personal, shared)
        self.sync()
        personal.remove_permanently(list(range(0, 150)))
        personal.soft_delete(list(range(150, 300)))
        shared.remove_permanently(list(range(300)), typed_masters=True)
        with patch.object(reading_mod, "TOMBSTONE_APPLY_CHUNK", 30), patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 30):
            self.sync()
        self.assertEqual(len(self.live()), 1800)
        self.assertEqual(self.pending(1), self.names(personal, range(300)) | self.names(shared, range(300)))
        self.assertEqual(self.sink.held(), [(600, True)])


class ZoneTests(GuardCase):
    def test_a_deletion_removes_only_the_photo_of_its_own_zone(self) -> None:
        """#699: the Personal zone holds a private record, named like the photo, for many
        Shared Library photos. Its deletion must not delete the shared photo."""
        personal = FakeZone(count=20)
        shared = FakeZone("SharedSync-1", count=20, prefix="S")
        self.start(personal, shared)
        self.sync()
        with personal.lock:  # the private records of two shared photos go, by tombstone and by type
            personal.changes.append((shared.asset_name(3), None, True))
            personal.changes.append((shared.master_name(3), None, True))
            personal.changes.append((shared.master_name(4), "CPLMaster", True))
        personal.remove_permanently([5])
        personal.remove_permanently([6], typed_masters=True)
        shared.remove_permanently([7])
        self.sync()
        gone = self.names(personal, [5, 6]) | self.names(shared, [7])
        self.assertEqual(self.live(), (self.names(personal, range(20)) | self.names(shared, range(20))) - gone)
        self.assertEqual(self.pending(0) | self.pending(1), set())

    def test_a_record_deleted_in_another_zone_leaves_the_photo_as_it_was(self) -> None:
        """The same for a private record that a lookup returns deleted (Recently Deleted)."""
        self.library(0)
        db = self.srv.db
        photo = AssetRow(
            source_id="icloud", asset_id="S1", zone_name="SharedSync-1", master_id="m1",
            filename="IMG.JPG", item_type="image", width=10, height=10,
            capture_epoch_ms=1_700_000_000_000, tz_offset_sec=0, local_day=20231114,
            added_epoch_ms=1_700_000_000_000, is_favorite=False, is_hidden=False,
            is_deleted=False, is_live_photo=False, has_adjustments=False,
            original_checksum="o", thumb_checksum="t", medium_checksum="m",
            edited_checksum="", resources_meta={},
        )
        db.upsert_asset_batch([photo])
        stored = ("SELECT a.zone_name, a.is_deleted, a.in_recently_deleted, m.original_checksum, m.thumb_checksum "
                  "FROM assets a JOIN masters m USING (source_id, master_id) WHERE a.asset_id = 'S1'")
        before = self.rows(stored)
        private = replace(photo, zone_name="PrimarySync", is_deleted=True, in_recently_deleted=True,
                          original_checksum="o2", thumb_checksum="t2")
        self.assertEqual(db.upsert_asset_batch([private]), (0, 0))
        self.assertEqual(self.rows(stored), before)
        self.assertEqual(self.pending(0), set())
        # In its own zone the deletion is recorded as before,
        db.upsert_asset_batch([replace(photo, is_deleted=True, in_recently_deleted=True)])
        self.assertEqual(self.pending(0), {"S1"})
        self.assertEqual(db.settle_deletions(), (1, 0))
        # and once the photo is deleted, the private record's deletion still leaves it where it is.
        deleted = self.rows(stored)
        self.assertEqual(deleted[0][:3], ("SharedSync-1", 1, 1))
        self.assertEqual(db.upsert_asset_batch([private]), (0, 0))
        self.assertEqual(self.rows(stored), deleted)


class CostTests(GuardCase):
    def test_following_a_few_deletions_does_not_read_the_whole_library(self) -> None:
        """SQLite's own steps, not time: a query by a list of names walked every live photo."""
        zone = self.library(5000)
        steps = 0

        def count() -> int:
            nonlocal steps
            steps += 100
            return 0

        with self.srv.db._lock:
            self.srv.db._conn.set_progress_handler(count, 100)
        victims = [zone.asset_name(k) for k in (10, 2000, 4990)]
        self.srv.db.record_deletions(zone.name, victims)
        self.assertEqual(self.srv.db.settle_deletions(), (3, 0))
        self.assertGreater(steps, 0)
        self.assertLess(steps, 5000)
        self.assertEqual(len(self.live()), 4997)


class InterruptedTests(GuardCase):
    """The sync position may pass a deletion only once it is recorded."""

    def test_a_wave_over_syncs_that_were_cut_short_counts_as_one(self) -> None:
        zone = self.library(1200, changes_page=50)
        zone.remove_permanently(list(range(600)))
        with patch.object(reading_mod, "TOMBSTONE_APPLY_CHUNK", 100):
            for _ in range(3):
                calls = 0

                def fail_later(kind: str, offset: int) -> None:
                    nonlocal calls
                    calls += kind == "changes"
                    if calls == 8:
                        raise Fault("network down")

                zone.fault_hook = fail_later
                self.sync()
                self.assertEqual(len(self.live()), 1200, "an unfinished sync deletes nothing")
                self.assertEqual(self.sink.held(), [])
                self.start(zone)  # and the app restarts
            self.assertGreater(len(self.pending(0)), 100, "recorded before the sync position moved")
            zone.fault_hook = None
            self.sync()
        self.assertEqual(self.pending(1), self.names(zone, range(600)))
        self.assertEqual(self.sink.held(), [(600, True)])
        self.assertEqual(len(self.live()), 1200)

    def test_a_few_deletions_wait_for_the_sync_that_reads_every_zone(self) -> None:
        personal, shared = FakeZone(count=200), FakeZone("SharedSync-1", count=200, prefix="S")
        self.start(personal, shared)
        self.sync()
        personal.remove_permanently([5])
        shared.remove_permanently([6])

        def offline(kind: str, offset: int) -> None:
            if kind == "changes":
                raise PhotosApiError("HTTP 503", status=503)

        shared.fault_hook = offline
        self.sync()
        self.assertEqual(len(self.live()), 400)
        shared.fault_hook = None
        self.start(personal, shared)
        self.sync()
        self.assertEqual(len(self.live()), 398)
        self.assertEqual(self.sink.held(), [])

    def test_a_sync_that_finds_no_zones_decides_nothing(self) -> None:
        zone = self.library(200)
        self.srv.db.record_deletions(zone.name, [zone.asset_name(5)])  # left by a sync that was cut short
        with patch.object(self.srv, "_session_libraries", return_value=({}, None, (None, None))):
            self.sync()
        self.assertEqual(len(self.live()), 200)
        self.assertEqual(self.pending(0), self.names(zone, [5]))

    def test_held_deletions_survive_a_restart_and_are_not_applied_by_later_syncs(self) -> None:
        zone = self.library(1200)
        zone.remove_permanently(list(range(600)))
        self.sync()
        for _ in range(2):
            self.assertEqual(self.start(zone).held(), [(600, True)], "announced once per start")
            self.sync()
            self.sync("full")
            self.assertEqual(self.sink.held(), [(600, True)])
            self.assertEqual(len(self.live()), 1200)
        self.apply()
        self.assertEqual(len(self.live()), 600)

    def test_an_apply_cut_short_leaves_the_rest_held(self) -> None:
        zone = self.library(1200)
        zone.remove_permanently(list(range(700)))
        self.sync()
        real, calls = self.srv.db._mark_deleted, []

        def fail_second(*args: Any) -> int:
            calls.append(args)
            if len(calls) == 2:
                raise sqlite3.OperationalError("disk I/O error")
            return real(*args)

        with patch.object(self.srv.db, "_mark_deleted", fail_second):
            self.apply()
        self.assertEqual((len(self.live()), len(self.pending(1))), (700, 200))
        self.assertEqual(self.sink.held()[-1], (200, True), "asked about the rest")
        self.assertEqual(sum(b["deleted"] for b in self.sink.batches), 500, "the grid hears of those gone")
        self.assertEqual(self.start(zone).held(), [(200, True)])
        self.sync()
        self.assertEqual(len(self.live()), 700)


class DecisionTests(GuardCase):
    def held_library(self) -> FakeZone:
        zone = self.library(1200)
        zone.remove_permanently(list(range(600)))
        self.sync()
        self.assertEqual(self.sink.held(), [(600, True)])
        self.sink.events.clear()
        self.sink.batches.clear()
        return zone

    def test_apply_follows_exactly_the_held_set_and_keeps_rows(self) -> None:
        zone = self.held_library()
        # Another sync has read more deletions and has not decided on them yet.
        self.srv.db.record_deletions(zone.name, [zone.asset_name(700)])
        self.apply()
        self.assertEqual(self.live(), self.names(zone, range(600, 1200)))
        self.assertEqual(self.pending(0), self.names(zone, [700]))
        self.assertEqual(self.sink.held(), [(0, False)])
        self.assertEqual(sum(b["deleted"] for b in self.sink.batches), 600)
        self.assertIn("albums_updated", [e["event"] for e in self.sink.events])
        self.assertEqual(self.rows("SELECT COUNT(*) FROM assets"), [(1200,)])
        self.assertEqual(self.rows("SELECT COUNT(*) FROM masters WHERE is_deleted"), [(600,)])

    def test_apply_for_another_set_of_the_same_size_changes_nothing_and_asks_again(self) -> None:
        zone = self.library(1200)
        zone.soft_delete(list(range(600)))
        self.sync()
        seen = self.sink.events[-1 - [e["event"] for e in reversed(self.sink.events)].index("deletions_held")]
        with zone.lock:  # one comes back, another goes
            zone.overrides[0]["deleted"] = False
            zone._log_asset(0, with_master=False)
        zone.soft_delete([700])
        self.sync()
        self.assertEqual(self.sink.held(), [(600, True), (600, True)])
        self.apply(seen["revision"])
        self.assertEqual(len(self.live()), 1200)
        self.assertEqual(self.sink.held()[2:], [(600, True)])
        for junk in (0, -1, "600", None, True):
            self.srv.handle_command({"id": 9, "cmd": "deletions_apply", "revision": junk})
            self.srv._apply_thread.join(10)
        self.assertEqual(len(self.live()), 1200)
        self.apply()
        self.assertEqual(self.live(), self.names(zone, [0, *range(600, 700), *range(701, 1200)]))

    def test_signing_out_during_apply_asks_about_the_rest(self) -> None:
        self.held_library()
        real = self.srv.db._mark_deleted
        took_one, go_on = threading.Event(), threading.Event()

        def pause_second(*args: Any) -> int:
            if took_one.is_set():
                go_on.wait(10)
                raise sqlite3.OperationalError("the catalog closed")
            took_one.set()
            return real(*args)

        old = self.srv
        with patch.object(old.db, "_mark_deleted", pause_second):
            old.handle_command({"id": 9, "cmd": "deletions_apply", "revision": old.db.held_deletions()[1]})
            self.assertTrue(took_one.wait(10))
            threading.Timer(0.2, go_on.set).start()
            self.srv = old.handle_command({"id": 5, "cmd": "sign_out"})
            old._apply_thread.join(10)
        self.assertEqual(self.sink.held(), [(100, True)])
        self.apply()
        self.assertEqual(len(self.live()), 600)

    def test_signing_out_does_not_ask_again_by_itself(self) -> None:
        self.held_library()
        self.srv = self.srv.handle_command({"id": 5, "cmd": "sign_out"})
        self.assertEqual(self.sink.held(), [(600, False)])

    def test_apply_works_signed_out(self) -> None:
        self.held_library()
        self.srv = self.srv.handle_command({"id": 5, "cmd": "sign_out"})
        self.apply()
        self.assertEqual(len(self.live()), 600)

    def test_an_unchanged_set_is_not_announced_again_and_a_larger_one_is(self) -> None:
        zone = self.held_library()
        self.sync()
        zone.add_new(1)
        zone.remove_permanently([3, 4])  # reported once more
        self.sync()
        self.assertEqual(self.sink.held(), [])
        zone.remove_permanently([800])  # joins them, although one alone would go through
        self.sync()
        self.assertEqual(self.sink.held(), [(601, True)])
        self.assertIn(zone.asset_name(800), self.live())

    def test_photos_icloud_reports_live_again_leave_the_set_quietly(self) -> None:
        zone = self.library(1200)
        zone.soft_delete(list(range(600)))
        self.sync()
        self.sink.events.clear()
        for key in range(599):
            zone.overrides[key]["deleted"] = False
        with zone.lock:
            for key in range(599):
                zone._log_asset(key, with_master=False)
        self.sync()
        self.assertEqual(self.sink.held(), [(1, False)])
        self.assertEqual(self.pending(1), self.names(zone, [599]), "still the user's decision")
        self.apply()
        self.assertEqual(len(self.live()), 1199)

    def test_the_users_own_deletions_do_not_count(self) -> None:
        zone = self.library(1500)
        for key in range(300):
            self.srv.db.mark_assets_deleted([zone.asset_name(key)])  # confirmed by iCloud
        self.assertEqual(len(self.live()), 1200)
        zone.soft_delete(list(range(300)))  # what the next sync reads back
        zone.remove_permanently(list(range(1000, 1400)))
        self.sync()
        self.assertEqual(len(self.live()), 800)
        self.assertEqual(self.sink.held(), [])

    def test_deleting_a_held_photo_yourself_takes_it_out_of_the_set(self) -> None:
        zone = self.held_library()
        self.srv.db.mark_assets_deleted([zone.asset_name(7)])
        self.assertEqual(len(self.live()), 1199)
        self.sync()
        self.assertEqual(self.sink.held(), [(599, False)])


class NothingIsLostTests(GuardCase):
    """Sign-out, refused sessions, missing zones and stale tokens keep every row and file."""

    def setUp(self) -> None:
        super().setUp()
        self.zone = self.library(300)
        self.files = []
        for key in range(20):
            path = self.tmp / "cache" / "thumbs" / f"{key}.jpg"
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"x")
            self.srv.db.record_cache_entry(f"k{key}", "thumb", f"thumbs/{key}.jpg", 1)
            self.files.append(path)
        self.before = self.snapshot()

    def snapshot(self) -> tuple:
        return (self.rows("SELECT asset_id, is_deleted FROM assets ORDER BY asset_id"),
                self.rows("SELECT master_id, is_deleted FROM masters ORDER BY master_id"),
                self.rows("SELECT cache_key, rel_path FROM cache_entries ORDER BY cache_key"))

    def assert_kept(self) -> None:
        self.assertEqual(self.snapshot(), self.before)
        self.assertEqual([p for p in self.files if not p.exists()], [])

    def recover(self) -> None:
        """Back to normal, a sync follows what changed meanwhile."""
        self.zone.fault_hook = None
        self.start(self.zone)
        self.zone.remove_permanently([1])
        new = self.zone.add_new(1)
        self.sync()  # after an interrupted crawl this one finishes it,
        self.sync()  # and this one reads the changes since it began
        self.assertIn(self.zone.asset_name(new[0]), self.live())
        self.assertNotIn(self.zone.asset_name(1), self.live())
        self.assertEqual(len(self.live()), 300)

    def test_sign_out(self) -> None:
        self.srv = self.srv.handle_command({"id": 5, "cmd": "sign_out"})
        self.assert_kept()
        self.recover()

    def test_a_session_that_expired_and_other_failures(self) -> None:
        for exc in (PhotosAuthError("HTTP 401: unauthorized"), PhotosAuthError("HTTP 421: Authentication required"),
                    PhotosApiError("HTTP 500", status=500), Fault("network down")):
            for mode in ("incremental", "full"):
                with self.subTest(exc=str(exc), mode=mode):
                    def refuse(kind: str, offset: int, exc: Exception = exc) -> None:
                        raise exc

                    self.zone.fault_hook = refuse
                    self.sync(mode)
                    self.assert_kept()
                    self.zone.fault_hook = None
                    self.start(self.zone)
        self.recover()

    def test_a_zone_that_is_missing(self) -> None:
        with patch.dict(self.service.photos.libraries, clear=True):  # no longer listed
            for mode in ("incremental", "full"):
                self.sync(mode)
                self.assert_kept()

        def gone(kind: str, offset: int) -> None:  # or listed, and refused by name
            raise PhotosApiError("ZONE_NOT_FOUND", status=404)

        for mode in ("incremental", "full"):
            self.zone.fault_hook = gone
            self.sync(mode)
            self.assert_kept()
        self.recover()

    def test_a_library_icloud_lists_as_empty(self) -> None:
        live, self.zone.live = self.zone.live, self.zone.live[:0]
        for mode in ("incremental", "full"):
            self.sync(mode)
            self.assert_kept()
        self.zone.live = live
        self.recover()

    def test_an_expired_sync_token_crawls_again_over_what_is_here(self) -> None:
        self.srv.db.save_sync_token("PrimarySync", "tok-unknown")
        new = self.zone.add_new(1)
        queries = self.zone.rpc_counts["query"]
        self.sync()
        self.assertGreater(self.zone.rpc_counts["query"], queries, "crawled again")
        self.assertEqual(len(self.live()), 301)
        self.assertIn(self.zone.asset_name(new[0]), self.live())
        self.assertEqual([p for p in self.files if not p.exists()], [])
        self.zone.remove_permanently([1])
        self.sync()
        self.assertEqual(len(self.live()), 300, "and deletions are followed from there")

    def test_an_expired_sync_token_keeps_every_photo_visible_during_the_crawl(self) -> None:
        self.srv.db.save_sync_token("PrimarySync", "tok-unknown")
        seen: list[int] = []

        def look(kind: str, offset: int) -> None:
            if kind == "query":
                seen.append(len(self.live()))

        self.zone.fault_hook = look
        self.sync()
        self.assertEqual(set(seen), {300})
        self.assert_kept()

    def test_clearing_the_library_for_another_account_forgets_the_held_deletions(self) -> None:
        self.srv.db.record_deletions(self.zone.name, [self.zone.asset_name(1)])
        self.srv.db.clear_icloud_library()
        self.assertEqual(self.rows("SELECT * FROM pending_deletions"), [])


if __name__ == "__main__":
    unittest.main()
