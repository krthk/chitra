"""Recently Deleted (#24): the listing, what it may change, and what it never does."""

from __future__ import annotations

import sqlite3
import tempfile
import unittest
from pathlib import Path

from unittest.mock import patch

from chitra_sync import server as server_mod
from fake_cloudkit import FakeAsset, Fault, FakeZone
from scale_harness import EventSink, make_server

EXPUNGE_MS = 1_800_000_000_000


class RecentlyDeletedTests(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)
        self.db = self.tmp / "catalog.db"

    def tearDown(self) -> None:
        self._td.cleanup()

    def sync_once(self, zone: FakeZone, *, logs: list[str] | None = None) -> EventSink:
        srv, sink, _ = make_server(self.tmp, [zone])
        if logs is not None:
            srv._log = logs.append  # type: ignore[method-assign]
        try:
            srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def rows(self) -> dict[str, tuple[int, int, int]]:
        """asset_id -> (is_deleted, in_recently_deleted, expunge_epoch_ms), every row."""
        conn = sqlite3.connect(str(self.db))
        try:
            return {r[0]: r[1:] for r in conn.execute(
                "SELECT asset_id, is_deleted, in_recently_deleted, expunge_epoch_ms FROM assets")}
        finally:
            conn.close()

    def shown(self) -> set[str]:
        return {aid for aid, (_, listed, _) in self.rows().items() if listed}

    def test_photos_deleted_before_the_first_crawl_are_listed(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3, 4], expunge_ms=EXPUNGE_MS)
        self.sync_once(zone)
        rows = self.rows()
        self.assertEqual(len(rows), 30)
        for key in (3, 4):
            self.assertEqual(rows[zone.asset_name(key)], (1, 1, EXPUNGE_MS))
        self.assertEqual(self.shown(), {zone.asset_name(3), zone.asset_name(4)})

    def test_a_delete_on_another_device_enters_the_view_and_a_restore_leaves_it(self) -> None:
        zone = FakeZone(count=30)
        self.sync_once(zone)
        self.assertEqual(self.shown(), set())
        zone.soft_delete([7])
        sink = self.sync_once(zone)
        self.assertEqual(self.rows()[zone.asset_name(7)][:2], (1, 1))
        self.assertEqual(sum(b["deleted"] for b in sink.batches), 1)
        zone.restore([7])
        self.sync_once(zone)
        self.assertEqual(self.rows()[zone.asset_name(7)], (0, 0, 0))

    def test_a_delete_no_delta_reported_is_found_by_the_listing(self) -> None:
        """After a stale token the crawl can't see deletions; the listing can."""
        zone = FakeZone(count=30)
        self.sync_once(zone)
        zone.soft_delete([5], log=False)
        zone.add_new(1)  # any change makes the zone's listing due
        sink = self.sync_once(zone)
        self.assertEqual(self.rows()[zone.asset_name(5)][:2], (1, 1))
        self.assertEqual(sum(b["deleted"] for b in sink.batches), 1, sink.batches)

    def test_permanent_removal_only_hides_the_row_from_the_view(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3, 4])
        self.sync_once(zone)
        cached = self.tmp / "cache" / "thumb" / "kept.jpg"
        cached.parent.mkdir(parents=True, exist_ok=True)
        cached.write_bytes(b"x")
        zone.remove_permanently([3])
        sink = self.sync_once(zone)
        rows = self.rows()
        self.assertEqual(len(rows), 30, "no catalog row is removed")
        self.assertEqual(rows[zone.asset_name(3)][:2], (1, 0))
        self.assertEqual(self.shown(), {zone.asset_name(4)})
        self.assertTrue(cached.exists(), "no cached file is removed")
        self.assertTrue(sink.batches, "the view is told to reload")

    def test_missing_from_a_complete_listing_hides_without_a_tombstone(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3, 4])
        self.sync_once(zone)
        with zone.lock:
            zone.trashed.remove(3)  # expired, and no delta says so
        zone.add_new(1)
        self.sync_once(zone)
        rows = self.rows()
        self.assertEqual(len(rows), 31)
        self.assertEqual(rows[zone.asset_name(3)][:2], (1, 0))
        self.assertEqual(self.shown(), {zone.asset_name(4)})

    def test_a_failed_listing_changes_nothing_and_the_next_sync_reads_it_again(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete(list(range(10)))
        self.sync_once(zone)
        before = self.rows()
        with zone.lock:
            del zone.trashed[:5]  # five expired without a delta
        zone.soft_delete([20], log=False)
        zone.add_new(1)

        def fail_second_page(kind: str, offset: int) -> None:
            if kind == "deleted_query" and offset > 0:
                raise Fault("down")

        zone.fault_hook = fail_second_page
        logs: list[str] = []
        from chitra_sync import server as server_mod
        from unittest.mock import patch
        with patch.object(server_mod, "CRAWL_PAGE_SIZE", 2):
            sink = self.sync_once(zone, logs=logs)
        after = self.rows()
        self.assertEqual({k: v for k, v in after.items() if k in before}, before)
        self.assertTrue(any("Recently Deleted listing failed" in line for line in logs), logs)
        self.assertEqual([e for kind, e in sink.order if kind == "error"], [], "not a sync error")

        zone.fault_hook = None
        calls = zone.rpc_counts.get("deleted_query", 0)
        self.sync_once(zone)  # nothing new in the zone, yet the listing is still owed
        self.assertGreater(zone.rpc_counts["deleted_query"], calls)
        self.assertEqual(self.shown(), {zone.asset_name(k) for k in (5, 6, 7, 8, 9, 20)})
        self.assertEqual(len(self.rows()), 31)

    def test_a_listing_with_a_live_record_changes_nothing(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3])
        self.sync_once(zone)
        with zone.lock:
            zone.trashed[:] = [9]  # the index answers with a photo that is not deleted
        zone.add_new(1)
        self.sync_once(zone)
        rows = self.rows()
        self.assertEqual(rows[zone.asset_name(9)][:2], (0, 0))
        self.assertEqual(self.shown(), {zone.asset_name(3)})

    def test_an_unchanged_zone_is_not_listed_again(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3])
        self.sync_once(zone)
        calls = zone.rpc_counts["deleted_query"]
        self.assertEqual(calls, 2, "one page and the empty page that ends it")
        self.sync_once(zone)
        self.sync_once(zone)
        self.assertEqual(zone.rpc_counts["deleted_query"], calls)

    def test_the_listing_leaves_the_sync_position_alone(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3])
        self.sync_once(zone)
        zone.add_new(2)
        self.sync_once(zone)
        self.assertEqual(sum(1 for v in self.rows().values() if v[0] == 0), 31)

    def test_a_confirmed_delete_is_shown_at_once(self) -> None:
        zone = FakeZone(count=5)
        self.sync_once(zone)
        srv, _, _ = make_server(self.tmp, [zone])
        try:
            self.assertEqual(srv.db.mark_asset_deleted(zone.asset_name(1)), 1)
            self.assertEqual(srv.db.mark_asset_deleted(zone.asset_name(1)), 0)
        finally:
            srv.shutdown()
        self.assertEqual(self.rows()[zone.asset_name(1)], (1, 1, 0))

    def test_a_delete_confirmed_while_the_listing_was_read_stays_shown(self) -> None:
        zone = FakeZone(count=5)
        zone.soft_delete([0])
        self.sync_once(zone)
        srv, _, _ = make_server(self.tmp, [zone])
        try:
            srv.db.mark_asset_deleted(zone.asset_name(2))
            newly, other = srv.db.apply_recently_deleted_listing(
                zone.name, [], keep=[zone.asset_name(2)])
        finally:
            srv.shutdown()
        self.assertEqual((newly, other), (0, 1))
        self.assertEqual(self.shown(), {zone.asset_name(2)})

    def test_a_stale_record_cannot_take_a_confirmed_delete_out_of_the_view(self) -> None:
        zone = FakeZone(count=5)
        self.sync_once(zone)
        name = zone.asset_name(2)
        srv, _, _ = make_server(self.tmp, [zone])
        try:
            srv.db.mark_asset_deleted(name)
            srv._deleted_overrides.add((zone.name, name))
            stale = server_mod._asset_to_row(FakeAsset(zone, 2), zone.name)  # read before the delete
            self.assertFalse(stale.is_deleted)
            stale.is_favorite = True  # and different from the stored row, so it is written
            srv._upsert_asset_batch([stale])
        finally:
            srv.shutdown()
        self.assertEqual(self.rows()[name][:2], (1, 1))

    def test_the_listing_waits_for_the_first_crawl_to_finish(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3])

        def fail_crawl_after_its_first_page(kind: str, offset: int) -> None:
            if kind == "query" and offset > 0:
                raise Fault("down")

        zone.fault_hook = fail_crawl_after_its_first_page
        with patch.object(server_mod, "CRAWL_PAGE_SIZE", 4):
            self.sync_once(zone)
        # Every stored row is the crawl's, so it resumes from the oldest of them.
        self.assertNotIn("deleted_query", zone.rpc_counts)
        self.assertEqual(self.shown(), set())
        self.assertTrue(self.rows())

        zone.fault_hook = None
        self.sync_once(zone)
        self.assertEqual(self.shown(), {zone.asset_name(3)})
        self.assertEqual(len(self.rows()), 30)

    def test_an_index_that_repeats_a_page_fails_the_listing_instead_of_reading_forever(self) -> None:
        zone = FakeZone(count=30)
        zone.soft_delete([3])
        self.sync_once(zone)
        zone.soft_delete([4, 5])
        zone.deleted_index_ignores_rank = True
        calls = zone.rpc_counts["deleted_query"]

        def give_up(kind: str, offset: int) -> None:  # so a regression fails instead of hanging
            if kind == "deleted_query" and zone.rpc_counts.get("deleted_query", 0) > calls + 10:
                raise AssertionError("the listing keeps reading the same page")

        zone.fault_hook = give_up
        logs: list[str] = []
        self.sync_once(zone, logs=logs)
        self.assertTrue(any("a page repeated records already listed" in line for line in logs), logs)

    def test_a_date_that_is_no_time_shows_the_photo_without_one(self) -> None:
        zone = FakeZone(count=5)
        zone.soft_delete([1], expunge_ms=float("inf"))  # type: ignore[arg-type]
        zone.soft_delete([2], expunge_ms=float("nan"))  # type: ignore[arg-type]
        self.sync_once(zone)
        rows = self.rows()
        self.assertEqual((rows[zone.asset_name(1)], rows[zone.asset_name(2)]), ((1, 1, 0), (1, 1, 0)))

    def test_a_pause_during_the_last_request_leaves_the_listing_for_the_next_sync(self) -> None:
        zone = FakeZone(count=5)
        zone.soft_delete([1], log=False)
        srv, _, _ = make_server(self.tmp, [zone])

        def pause_on_the_empty_page(kind: str, offset: int) -> None:
            if kind == "deleted_query" and offset > 0:
                srv._sync_cancel.set()

        zone.fault_hook = pause_on_the_empty_page
        try:
            srv._run_sync("incremental")
        finally:
            srv.shutdown()
        self.assertEqual(self.shown(), set())
        zone.fault_hook = None
        self.sync_once(zone)
        self.assertEqual(self.shown(), {zone.asset_name(1)})


if __name__ == "__main__":
    unittest.main()
