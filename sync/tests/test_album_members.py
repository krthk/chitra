"""Which user albums a sync reads the members of (#432): only those that changed since they
were read, across pauses, restarts, failures and upgrades."""

from __future__ import annotations

import contextlib
import sqlite3
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

from fake_cloudkit import FakeZone
from scale_harness import make_server

from chitra_sync import reading as reading_mod
from chitra_sync import server as S
from chitra_sync.db import AlbumRow, SyncDatabase

ALBUMS = ["AL1", "AL2", "AL3", "AL4", "AL5"]


class AlbumMembersTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        patcher = patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.zone = FakeZone(count=30)
        for n, album_id in enumerate(ALBUMS):
            self.zone.add_album(album_id, list(range(n, n + 10)))
        self.srv: Any = None
        self.addCleanup(lambda: self.srv and self.srv.shutdown())

    def sql(self, sql: str) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            return conn.execute(sql).fetchall()

    def restart(self) -> None:
        if self.srv:
            self.srv.shutdown()
        self.srv, _, _ = make_server(self.tmp, [self.zone])

    def sync(self, on_members: Any = None) -> list[str]:
        """One sync; returns the albums it asked for members, in order. ``on_members(album,
        offset)`` is called within each of those requests."""
        if self.srv is None:
            self.restart()
        self.srv._sync_cancel.clear()  # as the next sync_start does
        zone = self.zone
        zone.member_requests.clear()
        zone.fault_hook = lambda kind, _offset: (
            on_members(*zone.member_requests[-1]) if on_members and kind == "members" else None)
        self.srv._run_sync("incremental")
        zone.fault_hook = None
        return list(dict.fromkeys(album_id for album_id, _ in zone.member_requests))

    def stored(self) -> dict[str, list[str]]:
        out: dict[str, list[str]] = {}
        for album_id, asset_id in self.sql(
                "SELECT al.album_id, aa.asset_id FROM albums al LEFT JOIN album_assets aa"
                " ON aa.source_id = al.source_id AND aa.album_id = al.album_id"
                " WHERE al.source_id = 'icloud' AND al.is_deleted = 0 ORDER BY 1, 2"):
            out.setdefault(album_id, []).extend([asset_id] if asset_id else [])
        return out

    def remote(self) -> dict[str, list[str]]:
        return {album_id: [self.zone.asset_name(k) for k in self.zone.visible_members(album_id)]
                for album_id in self.zone.albums}

    def stop_at(self, album: str, how: str) -> Any:
        def on_members(album_id: str, _offset: int) -> None:
            if album_id == album:
                (self.srv._stop_event if how == "shutdown" else self.srv._sync_cancel).set()
        return on_members

    def test_an_interrupted_pass_goes_on_at_the_next_unread_album(self) -> None:
        self.assertEqual(self.sync(), ALBUMS)
        for how in ("pause", "shutdown"):
            with self.subTest(how):
                for album_id in ALBUMS:
                    self.zone.remove_from_album(album_id, self.zone.visible_members(album_id)[:1])
                before = self.stored()
                self.assertEqual(self.sync(self.stop_at("AL3", how)), ["AL1", "AL2", "AL3"])
                expected = self.remote()
                self.assertEqual(self.stored(), {a: expected[a] if a < "AL3" else before[a] for a in ALBUMS})
                if how == "shutdown":
                    self.restart()
                self.assertEqual(self.sync(), ["AL3", "AL4", "AL5"])
                self.assertEqual(self.stored(), self.remote())
                self.assertEqual(self.sync(), [])

    def test_an_interrupted_first_sync_goes_on_too(self) -> None:
        self.sync(self.stop_at("AL2", "shutdown"))
        self.restart()
        self.assertEqual(self.sync(), ["AL2", "AL3", "AL4", "AL5"])
        self.assertEqual(self.stored(), self.remote())

    def test_an_album_that_always_fails_is_the_only_one_read_again(self) -> None:
        self.sync()
        kept = self.stored()["AL2"]
        for album_id in ALBUMS:
            self.zone.add_to_album(album_id, [25])
        self.zone.failing_albums = {"AL2"}
        self.assertEqual(self.sync(), ALBUMS)
        for _ in range(2):
            self.assertEqual(self.sync(), ["AL2"])
            self.assertEqual(self.stored(), self.remote() | {"AL2": kept})
        self.zone.failing_albums = set()
        self.assertEqual(self.sync(), ["AL2"])
        self.assertEqual(self.stored(), self.remote())
        self.assertEqual(self.sync(), [])

    def test_only_the_album_that_changed_is_read(self) -> None:
        self.sync()
        photos = self.sql("SELECT COUNT(*) FROM assets WHERE is_deleted = 0")
        changes = (lambda: self.zone.add_to_album("AL2", [20, 21]), lambda: self.zone.remove_from_album("AL2", [3]),
                   lambda: self.zone.rename_album("AL2", "Renamed"))
        for change in changes:
            change()
            self.assertEqual(self.sync(), ["AL2"])
            self.assertEqual(self.stored(), self.remote())
        self.assertEqual(self.sql("SELECT title FROM albums WHERE album_id = 'AL2'"), [("Renamed",)])
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE is_deleted = 0"), photos)

        self.zone.delete_album("AL4")
        self.zone.add_album("AL6", [7, 8])
        self.assertEqual(self.sync(), ["AL6"])
        self.assertEqual(self.stored(), self.remote())
        self.assertEqual(self.sql("SELECT COUNT(*) FROM album_assets WHERE album_id = 'AL4'"), [(0,)])

    def test_an_album_changed_after_it_was_read_is_read_again(self) -> None:
        self.sync(self.stop_at("AL3", "shutdown"))
        self.restart()
        self.zone.remove_from_album("AL1", [0])
        self.zone.add_to_album("AL1", [22])
        self.assertEqual(self.sync(), ["AL1", "AL3", "AL4", "AL5"])
        self.assertEqual(self.stored(), self.remote())

    def test_an_album_changed_during_the_pass_is_read_by_the_next_sync(self) -> None:
        self.zone = FakeZone(count=300)
        self.zone.add_album("BIG", list(range(250)))
        self.zone.add_album("SMALL", [1, 2, 3])

        def change(album_id: str, offset: int) -> None:
            if (album_id, offset) == ("BIG", 100):
                self.zone.remove_from_album("BIG", [150])  # not in a page read so far
                self.zone.remove_from_album("BIG", [5])  # in one, and moves the next page up
            elif (album_id, offset) == ("SMALL", 0):
                self.zone.add_to_album("BIG", [299])

        self.sync(change)
        self.assertNotEqual(self.stored()["BIG"], self.remote()["BIG"])
        self.assertEqual(self.sync(), ["BIG"])
        self.assertEqual(self.stored(), self.remote())

    def test_an_album_that_comes_back_is_read_even_if_no_change_names_it(self) -> None:
        # Its members were dropped when a lookup said it was gone.
        self.sync()
        row = AlbumRow(source_id="icloud", album_id="AL1", zone_name="PrimarySync", kind="album", title="One")
        self.srv.db.sync_albums_metadata("icloud", [], gone=["AL1"])
        self.assertEqual(self.srv.db.albums_with_members_pending(), set())
        self.srv.db.sync_albums_metadata("icloud", [row])
        self.assertEqual(self.srv.db.albums_with_members_pending(), {"AL1"})
        self.srv.db.sync_albums_metadata("icloud", [row])
        self.srv.db.replace_album_members("icloud", "AL1", [])
        self.assertEqual(self.srv.db.albums_with_members_pending(), set())

    def test_a_failed_page_removes_no_member(self) -> None:
        self.zone = FakeZone(count=300)
        self.zone.add_album("BIG", list(range(250)))
        self.sync()
        self.zone.remove_from_album("BIG", [0])
        before = self.stored()

        def fail(_album_id: str, offset: int) -> None:
            if offset:
                raise OSError("connection reset")

        self.assertEqual(self.sync(fail), ["BIG"])
        self.assertEqual(self.stored(), before)
        self.assertEqual(self.sync(), ["BIG"])
        self.assertEqual(self.stored(), self.remote())

    def test_a_restored_photo_returns_to_its_album(self) -> None:
        # Its album was read while it was deleted, and its return changes no album.
        self.sync()
        self.zone.soft_delete([4])
        self.zone.rename_album("AL1", "One")
        self.sync()
        self.assertNotIn(self.zone.asset_name(4), self.stored()["AL1"])
        self.zone.restore([4])
        self.sync()
        self.zone.rename_album("AL5", "Five")
        self.sync()
        self.assertIn(self.zone.asset_name(4), self.stored()["AL1"])
        self.assertEqual(self.stored(), self.remote())

    def test_a_photo_whose_deletion_waits_counts_as_not_live(self) -> None:
        self.sync()
        name = self.zone.asset_name
        self.assertFalse(self.srv.db.any_photo_not_live([name(1), name(2), "unknown"]))
        self.srv.db.record_deletions(self.zone.name, [name(2)])
        self.assertTrue(self.srv.db.any_photo_not_live([name(1), name(2)]))

    def test_the_cover_of_an_album_left_unread_follows_a_deletion(self) -> None:
        self.sync()
        self.assertEqual(self.sql("SELECT cover_asset_id FROM albums WHERE album_id = 'AL1'"),
                         [(self.zone.asset_name(9),)])
        self.zone.soft_delete([9])
        self.zone.rename_album("AL5", "Five")
        self.assertEqual(self.sync(), ["AL5"])
        self.assertEqual(self.sql("SELECT cover_asset_id, item_count FROM albums WHERE album_id = 'AL1'"),
                         [(self.zone.asset_name(8), 9)])

    def test_refreshing_albums_locks_the_catalog_for_one_album_at_a_time(self) -> None:
        self.sync()
        self.srv.shutdown()  # its download threads record thumbnails in transactions of their own
        self.srv = None
        self.sql("UPDATE albums SET item_count = 0 WHERE album_id = 'AL1'")
        db = SyncDatabase(self.tmp / "catalog.db")
        self.addCleanup(db.close)
        statements: list[str] = []
        db._conn.set_trace_callback(statements.append)
        self.assertEqual(db.refresh_album_summaries("icloud", ALBUMS)[0], 1)  # only what was wrong
        db._conn.set_trace_callback(None)
        self.assertEqual(db.txn_stats()["count"], len(ALBUMS))
        # Each photo by its key: without statistics SQLite reads every live photo per album instead.
        joins = [s for s in statements if "album_assets aa" in s]
        self.assertEqual(len(joins), 2 * len(ALBUMS))
        for join in joins[:2]:
            plan = [row[3] for row in db._conn.execute("EXPLAIN QUERY PLAN " + join)]
            self.assertTrue(any("SEARCH a " in step and "asset_id=?" in step for step in plan), plan)

    def test_refreshing_albums_stops_between_albums(self) -> None:
        self.sync()
        self.srv.shutdown()
        self.srv = None
        db = SyncDatabase(self.tmp / "catalog.db")
        self.addCleanup(db.close)
        asked: list[int] = []
        db.reset_txn_stats()
        db.refresh_album_summaries("icloud", ALBUMS, lambda: asked.append(1) is None and len(asked) > 2)
        self.assertEqual(db.txn_stats()["count"], 2)

    def test_an_album_whose_listing_lacks_an_added_photo_is_read_again(self) -> None:
        self.sync()
        added = self.zone.asset_name(25)
        self.srv.db.add_album_member("AL1", added)  # as an upload into the album does
        with patch.object(reading_mod, "_records_gone", side_effect=lambda _lib, _zone, names: dict.fromkeys(names, False)):
            self.zone.add_to_album("AL1", [22])
            self.assertEqual(self.sync(), ["AL1"])
            self.assertIn(added, self.stored()["AL1"])
            # The listing still lacks it: an unrelated change brings AL1 back too.
            self.zone.add_to_album("AL3", [23])
            self.assertEqual(self.sync(), ["AL1", "AL3"])
            self.zone.add_to_album("AL1", [25])  # now the listing has it
            self.assertEqual(self.sync(), ["AL1"])
            self.zone.add_to_album("AL3", [24])
            self.assertEqual(self.sync(), ["AL3"])
        self.assertEqual(self.stored(), self.remote())

    def test_a_stale_token_reads_every_album_again(self) -> None:
        self.sync()
        self.zone.remove_from_album("AL1", [0])  # no delta will report it
        self.sql("UPDATE sync_zones SET sync_token = 'expired' WHERE zone_name = 'PrimarySync'")
        self.restart()  # so the crawl's own token comes after that change
        self.assertEqual(self.sync(self.stop_at("AL4", "pause")), ["AL1", "AL2", "AL3", "AL4"])
        self.assertEqual(self.sync(), ["AL4", "AL5"])
        self.assertEqual(self.stored(), self.remote())

    def test_an_upgraded_catalog_reads_every_album_once(self) -> None:
        for done in (0, 1):
            with self.subTest(checkpoint_done=done):
                self.sync()
                self.srv.shutdown()
                self.srv = None
                before = self.stored()
                self.sql("ALTER TABLE albums DROP COLUMN members_pending")
                self.sql("DROP TABLE library_members")  # 028
                self.sql("DROP TABLE asset_contributors")
                for column in ("contributors_backfilled", "contributors_backfill_rowid", "members_read"):
                    self.sql(f"ALTER TABLE sync_zones DROP COLUMN {column}")
                self.sql("ALTER TABLE assets DROP COLUMN edited_thumb_checksum")  # 027
                self.sql("ALTER TABLE sync_zones DROP COLUMN edits_backfilled")
                self.sql("ALTER TABLE sync_zones DROP COLUMN edits_backfill_rowid")
                for (trigger,) in self.sql("SELECT name FROM sqlite_master WHERE type = 'trigger'"):
                    self.sql(f"DROP TRIGGER {trigger}")  # 026
                self.sql("DROP TABLE catalog_revision")
                self.sql("DROP TABLE shared_posts_waiting")  # 025
                self.sql("ALTER TABLE upload_queue DROP COLUMN post_album_id")
                self.sql("ALTER TABLE album_assets DROP COLUMN can_remove")  # 024
                self.sql("DROP TABLE album_removals")
                self.sql("DROP TABLE album_adds_waiting")  # 022
                self.sql("ALTER TABLE albums DROP COLUMN can_post")  # 021
                self.sql("DROP TABLE people")  # 019
                self.sql("DROP TABLE face_crops")
                self.sql("ALTER TABLE sync_zones DROP COLUMN people_backfilled")
                self.sql("ALTER TABLE sync_zones DROP COLUMN people_sync_token")
                self.sql("DROP TABLE asset_faces")  # 020
                self.sql("ALTER TABLE sync_zones DROP COLUMN faces_backfilled")
                self.sql("ALTER TABLE sync_zones DROP COLUMN faces_sync_token")
                self.sql("DROP TABLE asset_towns")  # 023
                self.sql("DROP TABLE asset_towns_map")
                self.sql("PRAGMA user_version = 17")
                self.sql(f"UPDATE sync_zones SET initial_crawl_done = {done}"
                         f" WHERE zone_name = '{reading_mod.USER_ALBUMS_SYNC_SENTINEL}'")
                self.restart()
                self.assertEqual(self.stored(), before)
                if done:  # nothing is owed until an album changes, as before
                    self.assertEqual(self.sync(), [])
                    self.zone.rename_album("AL5", "Five")
                self.assertEqual(self.sync(self.stop_at("AL3", "shutdown")), ["AL1", "AL2", "AL3"])
                self.restart()
                self.assertEqual(self.sync(), ["AL3", "AL4", "AL5"])
                self.assertEqual(self.stored(), self.remote())
                self.assertEqual(self.sync(), [])

    def test_the_backfills_get_their_turn_once_short_sessions_have_read_the_albums(self) -> None:
        self.sync()
        self.sql("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        for album_id in ALBUMS:
            self.zone.add_to_album(album_id, [25])

        def cursor() -> int:
            return self.sql("SELECT details_backfill_rowid FROM sync_zones WHERE zone_name = 'PrimarySync'")[0][0]

        # Each session is too short for all five; from the first album each time, none would end.
        for stop in ("AL3", "AL5"):
            self.sync(self.stop_at(stop, "shutdown"))
            self.assertEqual(cursor(), 0)
            self.restart()
        self.assertEqual(self.sync(), ["AL5"])
        self.assertGreater(cursor(), 0)


if __name__ == "__main__":
    unittest.main()
