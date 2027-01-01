"""Bursts (migration 029, #29): one tile for the top photo, the other frames folded under it
(``assets.is_hidden`` 2), and the pass that reads the frames iCloud's photo list leaves out."""

from __future__ import annotations

import sqlite3
import unittest
from typing import Any
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone
from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.exceptions import PhotosAuthError, PhotosRateLimited
from scale_harness import CatalogCase, LiveSyncCase, make_server

from chitra_sync import db as db_mod
from chitra_sync import reading as reading_mod
from chitra_sync.db import AssetDetails, AssetRow, SyncDatabase
from chitra_sync.records import _burst_frames

NOT_PICKED, DEFAULT_PICK, PICKED, TOP = 2, 4, 8, 16
START = {"cmd": "sync_start", "mode": "incremental"}
TILE, HIDDEN, FOLDED, MISSING = 0, 1, 2, None
SHARED = "SharedSync-1A2B"


class BurstTests(LiveSyncCase):
    """In the Personal Library; SharedLibraryBurstTests runs the same in a Shared Library."""

    REQUESTS = "bursts_requests"

    def setUp(self) -> None:
        super().setUp()
        self.zone.add_burst("B", NOT_PICKED, NOT_PICKED, TOP | DEFAULT_PICK, NOT_PICKED)
        self.names = [self.zone.asset_name(k) for k in range(20, 24)]
        self.top = 22

    def tiles(self, names: list[str] | None = None) -> list[int | None]:
        """is_hidden of each of these photos that is live."""
        found = dict(self.sql("SELECT asset_id, is_hidden FROM assets WHERE is_deleted = 0"))
        return [found.get(name) for name in names or self.names]

    def state(self) -> tuple[int, str | None]:
        return self.sql("SELECT bursts_backfilled, bursts_sync_token FROM sync_zones"
                        " WHERE source_id = 'icloud' AND zone_name = ?", self.zone.name)[0]

    def make_pre_029(self) -> None:
        """The catalog as migration 029 leaves one synced before it: with the photos iCloud lists."""
        self.sql("DELETE FROM assets WHERE is_hidden = 2")
        self.sql("UPDATE assets SET burst_id = ''")
        self.sql("UPDATE sync_zones SET bursts_backfilled = 0, bursts_sync_token = NULL")
        self.restart()

    def watch(self, on_rpc: Any = None) -> Any:
        """An on_rpc that checks at every request that no frame but the top one has a tile."""
        def check(kind: str) -> None:
            self.shown.update(n for n, tile in zip(self.names, self.tiles()) if tile == TILE)
            if on_rpc:
                on_rpc(kind)
        self.shown: set[str] = set()
        return check

    def assert_folded(self) -> None:
        self.assertEqual(self.tiles(), [FOLDED, FOLDED, TILE, FOLDED])
        self.assertEqual(self.state()[0], 1)

    def test_a_new_library_gets_the_frames_its_crawl_did_not_see(self) -> None:
        told: list[int] = []
        watch = self.watch(lambda kind: told.append(len(self.sink.batches)) if kind == "bursts" else None)
        asked = self.sync(watch)
        self.assertGreater(len(self.sink.batches), told[0], "the app is told of the frames")
        self.assertEqual(asked[0], None)
        self.assertEqual(len(asked), -(-len(self.zone.changes) // 3), "one request a page")
        self.assert_folded()
        self.assertEqual(self.shown, {self.names[2]})
        rows = self.sql("SELECT a.burst_id, d.burst_flags, a.media_kinds & 64, m.filename != '' FROM assets a"
                        " JOIN asset_details d USING (source_id, asset_id) JOIN masters m USING (source_id, master_id)"
                        " WHERE a.burst_id = 'B' ORDER BY a.asset_id")
        self.assertEqual(rows, [("B", flags, 64, 1) for flags in (2, 2, 20, 2)])
        self.assertEqual(self.sink.order[-1][1].get("phase"), "idle")
        self.assertEqual(self.sync(), [], "nothing more until the next crawl")

    def test_a_library_synced_before_never_shows_another_frame_than_the_top_one(self) -> None:
        self.sync()
        self.make_pre_029()
        self.zone._log_asset(self.top, with_master=False)  # the top photo comes last in changes/zone
        self.zone.feed_leaves_out.add(self.names[2])  # and not in the photos' delta of this sync
        told = len(self.sink.batches)
        self.assertEqual(self.sync(self.watch())[0], None)
        self.assert_folded()
        self.assertEqual(self.shown, {self.names[2]})
        self.assertGreater(len(self.sink.batches), told, "the app is told")

    def test_no_frame_is_read_before_the_photos_known_are_told_from_it(self) -> None:
        self.sync()
        self.make_pre_029()
        self.zone.record_errors[self.names[2]] = "THROTTLED"
        self.assertEqual(self.sync(), [])
        self.assertEqual((self.state(), self.tiles()), ((0, None), [MISSING, MISSING, TILE, MISSING]))
        self.zone.record_errors.clear()
        self.assertEqual(self.sync()[0], None)
        self.assert_folded()

    def test_a_zone_without_a_burst_asks_for_nothing(self) -> None:
        self.zone.asset_details.clear()
        self.zone._drop_live({4, *range(20, 24)})  # 4 is a burst of the fixture
        self.assertEqual(self.sync(), [])
        self.assertEqual(self.state(), (1, None))
        # A later burst comes whole with the delta.
        self.names = [self.zone.asset_name(k) for k in self.zone.add_burst("C", NOT_PICKED, NOT_PICKED, TOP, NOT_PICKED)]
        self.assertEqual(self.sync(), [])
        self.assert_folded()

    def test_until_the_media_types_are_known_a_zone_still_owes_its_bursts(self) -> None:
        self.sync()
        self.make_pre_029()
        self.sql("UPDATE assets SET media_kinds = 0")
        self.sql("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0")
        self.zone.record_errors[self.zone.asset_name(1)] = "THROTTLED"
        self.assertEqual(self.sync(), [])
        self.assertEqual(self.state()[0], 0)
        self.zone.record_errors.clear()
        self.assertEqual(self.sync()[0], None)
        self.assert_folded()

    def test_an_interrupted_reading_goes_on_from_its_position(self) -> None:
        for how in ("shutdown", "sync_stop"):
            with self.subTest(how):
                self.setUp()
                self.restart()
                asked = self.sync(self.at("bursts", 3, lambda: self.srv.handle_command({"cmd": how})))
                self.assertEqual(len(asked), 3)
                self.assertEqual(self.state()[0], 0)
                position = self.state()[1]
                self.assertIn(position, (asked[2], self.zone.token(9)))  # with the third page or without
                self.restart()
                self.assertEqual(self.sync(self.watch())[0], position)
                self.assert_folded()
                self.assertEqual(self.shown, {self.names[2]})

    def test_it_gives_way_to_a_queued_sync_and_goes_on_after_it(self) -> None:
        self.restart()
        asked = self.sync(self.at("bursts", 2, lambda: self.srv.handle_command(START)))
        self.assertLessEqual(len(asked), -(-len(self.zone.changes) // 3) + 1, "at most the page in flight again")
        self.assertEqual(asked.count(None), 1)
        self.assert_folded()

    def test_a_failed_or_throttled_lookup_keeps_the_position_before_its_page(self) -> None:
        def fail(exc: Exception) -> None:
            def hook(kind: str, _offset: int) -> None:
                if kind == "lookup":
                    raise exc
            self.zone.fault_hook = hook

        for how in ("THROTTLED", Fault("network down"), PhotosRateLimited("429")):
            with self.subTest(how=how):
                self.setUp()
                self.restart()
                on_rpc = None
                if isinstance(how, str):
                    self.zone.record_errors[self.names[3]] = how  # on the page after other frames
                else:
                    on_rpc = self.at("bursts", 3, lambda: fail(how))
                asked = self.sync(on_rpc)
                self.zone.record_errors.clear()
                self.assertEqual(self.state(), (0, asked[-1]))
                self.assertEqual(self.tiles()[3], MISSING)
                self.assertEqual([e for name, e in self.sink.order if name == "error"], [], "no failed sync")
                self.assertEqual(self.sync()[0], asked[-1])
                self.assert_folded()

    def test_a_frame_left_out_of_an_answer_is_passed_over_and_told(self) -> None:
        self.restart()
        self.zone.lookup_missing.add(self.names[1])
        with patch.object(self.srv, "_record_skip", wraps=self.srv._record_skip) as skip:
            self.sync()
        self.assertEqual([call.args for call in skip.call_args_list], [("CPLAsset", "not_found", self.names[1])])
        self.assertEqual((self.state()[0], self.tiles()), (1, [FOLDED, MISSING, TILE, FOLDED]))

    def test_a_frame_that_cannot_be_parsed_does_not_hold_up_the_others(self) -> None:
        self.restart()
        later = self.zone.add_burst("C", NOT_PICKED, TOP, NOT_PICKED, NOT_PICKED)
        bad, parse = self.names[1], self.zone.photo_record

        def record(name: str, keys: list[str] | None = None) -> Any:
            found = parse(name, keys)
            # Only in full, which its lookup alone asks for: the crawl doesn't list it. pyicloud refuses the whole answer.
            return {**found, "fields": "not fields"} if name == bad and keys is None else found

        with patch.object(self.zone, "photo_record", record):
            self.sync()
        self.assertEqual(self.tiles(), [FOLDED, MISSING, TILE, FOLDED])
        self.assertEqual(self.tiles([self.zone.asset_name(k) for k in later]), [FOLDED, TILE, FOLDED, FOLDED])
        self.assertEqual(self.state()[0], 1)

    def test_the_photos_known_are_told_once_not_at_every_start(self) -> None:
        self.sync()
        self.make_pre_029()
        self.sync(self.at("bursts", 2, lambda: self.srv.handle_command({"cmd": "sync_stop"})))
        self.assertEqual(self.state()[0], 0)
        self.sql("UPDATE assets SET burst_id = '' WHERE asset_id = ?", self.names[2])  # as if iCloud gave no burstId
        self.restart()
        kinds: list[str] = []
        self.sync(kinds.append)
        self.assertNotIn("lookup", kinds[:kinds.index("bursts")])

    def test_a_refused_session_ends_it_and_keeps_the_position(self) -> None:
        self.restart()
        asked = self.sync(self.at("bursts", 2, self.raising(PhotosAuthError("401 Unauthorized"))))
        self.assertEqual(self.state(), (0, asked[-1]))
        self.assertFalse(self.srv._auth_ready.is_set())

    def test_a_position_that_is_too_old_starts_over(self) -> None:
        self.sync()
        self.make_pre_029()
        self.sql("UPDATE sync_zones SET bursts_sync_token = 'expired' WHERE bursts_backfilled = 0")
        self.assertEqual(self.sync(), ["expired"])
        self.assertEqual(self.state(), (0, None))
        self.assertEqual(self.sync()[0], None)
        self.assert_folded()

    def test_a_crawl_after_a_stale_token_reads_what_it_does_not_see(self) -> None:
        self.sync()
        position = self.state()[1]
        self.zone.asset_details |= {self.top: {"burstId": "B", "burstFlags": NOT_PICKED},
                                    21: {"burstId": "B", "burstFlags": TOP}}  # another top photo
        for key in (21, self.top):
            self.zone._log_asset(key, with_master=False)
        self.sql("UPDATE sync_zones SET sync_token = 'expired' WHERE zone_name = ?", self.zone.name)
        self.assertEqual(self.sync()[0], position)
        self.assertEqual(self.tiles(), [FOLDED, TILE, FOLDED, FOLDED])

    def test_what_waits_for_the_user_goes_by_what_icloud_says_now(self) -> None:
        self.sync()
        with patch.object(db_mod, "MASS_DELETE_MIN", 1), patch.object(db_mod, "MASS_DELETE_PERCENT", 1):
            self.zone.soft_delete(list(range(20, 24)))
            self.sync()
            held = [(name, 1) for name in self.names]
            self.assertEqual(self.sql("SELECT asset_id, held FROM pending_deletions ORDER BY asset_id"), held)
            self.sql("UPDATE sync_zones SET bursts_backfilled = 0, bursts_sync_token = NULL")
            self.sync()
            self.assertEqual(self.sql("SELECT asset_id, held FROM pending_deletions ORDER BY asset_id"), held)
            self.zone.restore(list(range(20, 24)))
            self.expire_the_photos_token()
            self.sync()
            self.assertEqual(self.srv._held_announced[0], 0, "the app is told")
        self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions"), [(0,)])
        self.assert_folded()

    def test_a_frame_that_the_catalog_has_in_the_other_library_comes_back_to_its_own(self) -> None:
        self.sync()
        self.sql("UPDATE assets SET zone_name = 'SharedSync-other' WHERE asset_id = ?", self.names[0])
        self.sql("UPDATE sync_zones SET bursts_backfilled = 0, bursts_sync_token = NULL")
        self.sync()
        self.assertEqual(self.sql("SELECT zone_name FROM assets WHERE asset_id = ?", self.names[0]), [(self.zone.name,)])
        self.assert_folded()

    def expire_the_photos_token(self) -> None:
        """What happened since is in no delta: a crawl follows, which doesn't see the folded frames."""
        self.sql("UPDATE sync_zones SET sync_token = 'expired' WHERE zone_name = ?", self.zone.name)

    def test_a_burst_deleted_while_the_position_expired_leaves_no_tile(self) -> None:
        keys = list(range(20, 24))
        for how, delete, in_recently_deleted in (("moved to Recently Deleted", self.zone.soft_delete, 1),
                                                 ("gone for good", self.zone.remove_permanently, 0)):
            with self.subTest(how):
                self.sync()
                self.assert_folded()
                delete(keys)
                self.expire_the_photos_token()
                self.sync()
                self.assertEqual(self.tiles(), [MISSING] * 4)
                self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions"), [(0,)])
                self.assertEqual(self.sql("SELECT DISTINCT in_recently_deleted FROM assets WHERE asset_id = ?", self.names[0]),
                                 [(in_recently_deleted,)])
                if in_recently_deleted:
                    self.zone.restore(keys)

    def test_the_guard_holds_a_burst_deleted_while_the_position_expired(self) -> None:
        self.sync()
        self.zone.soft_delete(list(range(20, 24)))
        self.expire_the_photos_token()
        with patch.object(db_mod, "MASS_DELETE_MIN", 1), patch.object(db_mod, "MASS_DELETE_PERCENT", 1):
            self.sync()
        self.assertNotIn(MISSING, self.tiles()[:2])
        self.assertLessEqual({(self.names[0], 1), (self.names[1], 1), (self.names[3], 1)},
                             set(self.sql("SELECT asset_id, held FROM pending_deletions")))

    def test_a_pass_cut_short_records_no_deletion_until_it_has_read_them_all(self) -> None:
        """Or the guard would see a few at a time, and hold none."""
        self.sync()
        self.zone.changes_page = 1
        self.zone.remove_permanently([20, 21, 23])  # folded, so the crawl can't miss them
        self.restart()  # its crawl stores the position after that, not the one this server began with
        self.expire_the_photos_token()
        with patch.object(db_mod, "MASS_DELETE_MIN", 2), patch.object(db_mod, "MASS_DELETE_PERCENT", 1):
            for _ in range(2):
                self.sync(self.at("bursts", 2, lambda: self.srv.handle_command({"cmd": "sync_stop"})))
                self.assertEqual((self.state()[0], self.tiles()), (0, [FOLDED, FOLDED, TILE, FOLDED]))
                self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions"), [(0,)])
                self.restart()
            self.sync()
        self.assertEqual(self.sql("SELECT asset_id, held FROM pending_deletions ORDER BY asset_id"),
                         [(self.names[n], 1) for n in (0, 1, 3)])
        self.assert_folded()

    def test_a_frame_restored_while_the_pass_runs_is_not_deleted(self) -> None:
        self.sync()
        self.zone.changes_page = 1
        self.zone.soft_delete([20, 21, 23])
        self.restart()
        self.expire_the_photos_token()
        with patch.object(self.srv, "_sync_recently_deleted"):  # or it would find them first
            self.sync(self.at("bursts", 3, lambda: self.zone.restore([20, 21, 23])))
        self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions"), [(0,)])
        self.assert_folded()

    def test_the_guard_counts_frames_with_what_the_same_sync_deleted_before(self) -> None:
        """Recently Deleted finds some of a wave before the photos' deletions are decided on, this pass the rest."""
        self.sync()
        self.restart()
        self.zone.soft_delete([1, 2])
        self.zone.remove_permanently([20, 21])
        self.expire_the_photos_token()
        with patch.object(db_mod, "MASS_DELETE_MIN", 3), patch.object(db_mod, "MASS_DELETE_PERCENT", 1):
            self.sync()
        self.assertEqual(self.tiles([self.zone.asset_name(k) for k in (1, 2)]), [MISSING, MISSING])
        self.assertEqual(self.sql("SELECT asset_id, held FROM pending_deletions ORDER BY asset_id"),
                         [(name, 1) for name in self.names[:2]])

    def test_a_frame_hidden_or_favorited_while_the_position_expired_is_told(self) -> None:
        self.sync()
        for hidden, favorite, tiles in ((True, True, [HIDDEN, TILE, TILE, FOLDED]), (False, False, [FOLDED, FOLDED, TILE, FOLDED])):
            with self.subTest(hidden=hidden, favorite=favorite):
                self.zone.overrides.setdefault(20, {})["hidden"] = hidden
                self.zone._log_asset(20, with_master=False)
                self.zone.set_favorite([21], favorite)
                self.restart()
                self.expire_the_photos_token()
                self.sync()
                self.assertEqual(self.tiles(), tiles)
                self.assertEqual(self.sql("SELECT is_favorite FROM assets WHERE asset_id = ?", self.names[1]), [(int(favorite),)])

    def test_a_burst_restored_while_the_position_expired_is_back(self) -> None:
        keys = list(range(20, 24))
        self.sync()
        self.zone.soft_delete(keys)
        self.sync()
        self.assertEqual(self.tiles(), [MISSING] * 4)
        self.zone.restore(keys)
        self.expire_the_photos_token()
        self.sync()
        self.assert_folded()

    def test_a_zone_whose_only_burst_lost_its_top_photo_still_reads_the_rest(self) -> None:
        self.zone.asset_details = {k: d for k, d in self.zone.asset_details.items() if k in range(20, 24)}
        self.zone._drop_live({4})  # a burst of the fixture
        self.sync(self.at("bursts", 1, lambda: self.srv.handle_command({"cmd": "sync_stop"})))
        self.zone.soft_delete([self.top])
        self.restart()
        self.sync()
        self.assertEqual(self.tiles(), [TILE, FOLDED, MISSING, FOLDED])

    def test_it_tells_how_far_it_is(self) -> None:
        self.sync()
        self.sql("UPDATE sync_zones SET bursts_backfilled = 0, bursts_sync_token = NULL")
        self.sink.activity.clear()
        with patch.object(self.srv, "_step_background", wraps=self.srv._step_background) as step:  # what it tells is throttled
            self.sync()
        live = self.sql("SELECT COUNT(*) FROM assets WHERE source_id = 'icloud' AND is_deleted = 0")[0][0]
        self.assertEqual([(e["phase"], e["done"], e["total"]) for name, e in self.sink.activity if name == "background_progress"][0],
                         ("details", 0, live))
        self.assertEqual(sum(call.args[0] for call in step.call_args_list), 4)  # the fake's changes/zone has only the burst

    def test_a_delta_brings_a_burst_as_one_tile_and_only_its_thumbnail_is_queued(self) -> None:
        self.sync()
        self.names = [self.zone.asset_name(k) for k in self.zone.add_burst("C", NOT_PICKED, NOT_PICKED, TOP, NOT_PICKED)]
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 80), patch.object(self.srv, "_queue_thumbs") as queue:
            self.srv._run_sync("incremental")
        self.assert_folded()
        self.assertEqual([list(call.args[0]) for call in queue.call_args_list], [[self.names[2]]])

    def test_the_next_frame_takes_the_place_of_a_deleted_top_photo_until_it_is_back(self) -> None:
        self.sync()
        self.zone.soft_delete([self.top])
        self.sync()
        self.assertEqual(self.tiles(), [TILE, FOLDED, MISSING, FOLDED])
        self.zone.restore([self.top])
        self.sync()
        self.assert_folded()
        # Deleted in Chitra.
        self.srv.db.mark_assets_deleted([self.names[2], self.names[0]])
        self.assertEqual(self.tiles(), [MISSING, TILE, MISSING, FOLDED])

    def test_a_deleted_burst_leaves_no_tile_and_comes_back_as_one(self) -> None:
        self.sync()
        self.zone.soft_delete(list(range(20, 24)))
        self.sync()
        self.assertEqual(self.tiles(), [MISSING] * 4)
        self.zone.restore(list(range(20, 24)))
        self.sync()
        self.assert_folded()

    def test_a_frame_has_a_tile_while_it_is_a_favorite(self) -> None:
        self.sync()
        for where in ("Chitra", "the phone"):
            for favorite in (True, False):
                with self.subTest(where=where, favorite=favorite):
                    if where == "Chitra":
                        self.srv.db.set_assets_favorite([self.names[0]], favorite)
                        self.zone.overrides[20] = {"favorite": favorite}
                    else:
                        self.zone.set_favorite([20], favorite)
                        told = len(self.sink.batches)
                        self.sync()
                        self.assertGreater(len(self.sink.batches), told)
                    self.assertEqual(self.tiles(), [TILE if favorite else FOLDED, FOLDED, TILE, FOLDED])

    def test_a_folded_frame_can_be_in_an_album_and_its_change_has_none_read_again(self) -> None:
        self.sync()
        db = self.srv.db
        self.assertEqual(db.album_candidates(self.names), set(self.names))
        self.assertFalse(db.any_photo_not_live(self.names))
        db.add_created_album("AL", "Trip")
        db.add_album_member("AL", self.names[0])
        db.refresh_album_summaries("icloud", ["AL"])
        self.assertEqual(self.sql("SELECT item_count, cover_asset_id FROM albums"), [(1, self.names[0])])
        self.assertEqual(db.get_album_counts("icloud"), {"AL": 1})
        self.assertEqual([c["asset_id"] for c in db.list_album_cover_assets()], [self.names[0]])
        self.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = ?", self.names[0])
        self.assertEqual(db.album_candidates(self.names), set(self.names[1:]))
        self.assertTrue(db.any_photo_not_live(self.names))


class SharedLibraryBurstTests(BurstTests):
    def setUp(self) -> None:
        super().setUp()
        self.zone = FakeZone(SHARED, count=20, prefix="S", changes_page=3)
        self.zones = [FakeZone(count=3), self.zone]
        self.zone.add_burst("B", NOT_PICKED, NOT_PICKED, TOP | DEFAULT_PICK, NOT_PICKED)
        self.names = [self.zone.asset_name(k) for k in range(20, 24)]


class TwoLibrariesTests(CatalogCase):
    def test_bursts_of_the_same_id_in_two_libraries_do_not_mix(self) -> None:
        zones = [FakeZone(count=1), FakeZone(SHARED, count=1, prefix="S")]
        for zone in zones:
            zone.add_burst("B", NOT_PICKED, TOP, NOT_PICKED)
        srv, _, _ = make_server(self.tmp, zones)
        self.addCleanup(srv.shutdown)
        srv._run_sync("incremental")
        tiles = "SELECT asset_id FROM assets WHERE burst_id = 'B' AND is_hidden = 0 AND is_deleted = 0 ORDER BY 1"
        self.assertEqual(self.sql(tiles), [("A0000002",), ("SA0000002",)])
        srv.db.mark_assets_deleted(["A0000002"])
        self.assertEqual(self.sql(tiles), [("A0000001",), ("SA0000002",)])

    def test_a_burst_that_moved_to_the_other_library_is_not_deleted(self) -> None:
        """The library that it left reports it gone, and is read first."""
        zones = [FakeZone(count=1), FakeZone(SHARED, count=1, prefix="S")]
        for zone in zones:
            zone.add_burst("B", NOT_PICKED, TOP, NOT_PICKED)
        srv, _, _ = make_server(self.tmp, zones)
        self.addCleanup(srv.shutdown)
        srv._run_sync("incremental")
        names = [f"SA000000{n}" for n in (1, 2, 3)]
        # The crawl saw the top photo move, but not the folded frames.
        self.sql("UPDATE assets SET zone_name = 'PrimarySync' WHERE asset_id IN (?, ?)", names[0], names[2])
        self.sql("UPDATE sync_zones SET bursts_backfilled = 0, bursts_sync_token = NULL")
        zones[0].feed_leaves_out.update(names)  # the photos' delta of before doesn't say so
        zones[0].changes.extend((name, None, True) for name in names)
        zones[1].record_errors[names[0]] = "THROTTLED"
        frames = "SELECT zone_name, is_deleted, is_hidden FROM assets WHERE asset_id LIKE 'SA%' AND burst_id = 'B' ORDER BY asset_id"
        srv._run_sync("incremental")
        self.assertEqual(self.sql(frames), [("PrimarySync", 0, 2), (SHARED, 0, 0), ("PrimarySync", 0, 2)])
        self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions"), [(0,)])
        zones[1].record_errors.clear()
        srv._run_sync("incremental")
        self.assertEqual(self.sql(frames), [(SHARED, 0, 2), (SHARED, 0, 0), (SHARED, 0, 2)])
        self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions"), [(0,)])
        self.assertEqual(self.sql("SELECT bursts_backfilled FROM sync_zones WHERE zone_name IN ('PrimarySync', ?)", SHARED), [(1,), (1,)])


class FoldingTests(CatalogCase):
    """Which frames have a tile, by what iCloud says of each."""

    def setUp(self) -> None:
        super().setUp()
        self.catalog = SyncDatabase(self.db)
        self.addCleanup(self.catalog.close)

    @staticmethod
    def frame(name: str, flags: int, *, burst: str = "B", at: int = 1000, **fields: Any) -> AssetRow:
        return AssetRow("icloud", name, "PrimarySync", f"M{name}", capture_epoch_ms=at, burst_id=burst,
                        media_kinds=64 if flags else 0, details=AssetDetails(burst_flags=flags), **fields)

    def tiles(self) -> dict[str, int]:
        return dict(self.sql("SELECT asset_id, is_hidden FROM assets WHERE is_deleted = 0 ORDER BY asset_id"))

    def revision(self) -> int:
        return self.sql("SELECT revision FROM catalog_revision")[0][0]

    def test_the_top_photo_and_the_frames_with_a_tile(self) -> None:
        for what, frames, expected in (
            ("iCloud's top photo", [(2, {}), (4, {}), (16, {})], [2, 2, 0]),
            ("the default pick without one", [(2, {}), (2, {}), (4, {})], [2, 2, 0]),
            ("else a picked one, and the others picked too", [(2, {}), (8, {}), (8, {})], [2, 0, 0]),
            ("else the first taken", [(2, {"at": 3}), (2, {"at": 1}), (2, {"at": 2})], [2, 0, 2]),
            ("taken at once", [(2, {}), (2, {}), (2, {})], [0, 2, 2]),
            ("not among iCloud's bursts, so Bursts would not show them", [(20, {}), (0, {}), (2, {})], [0, 0, 2]),
            ("nor as the top photo, though taken first", [(0, {}), (2, {}), (2, {})], [0, 0, 2]),
            ("picked beside the top photo", [(20, {}), (8, {}), (2, {})], [0, 0, 2]),
            ("a favorite", [(20, {}), (2, {"is_favorite": True}), (2, {})], [0, 0, 2]),
            ("hidden in iCloud", [(20, {"is_hidden": True}), (2, {}), (2, {"is_hidden": True})], [1, 0, 1]),
            ("all hidden in iCloud", [(20, {"is_hidden": True}), (2, {"is_hidden": True})], [1, 1]),
            ("no burst", [(0, {"burst": ""}), (0, {"burst": ""})], [0, 0]),
            ("one frame alone", [(2, {})], [0]),
        ):
            with self.subTest(what):
                self.sql("DELETE FROM assets")
                self.catalog.upsert_asset_batch(
                    [self.frame(f"A{n}", flags, **fields) for n, (flags, fields) in enumerate(frames)])
                self.assertEqual(list(self.tiles().values()), expected)

    def test_a_burst_that_comes_in_parts_ends_with_one_tile(self) -> None:
        for name, flags in (("A0", 2), ("A1", 20), ("A2", 2)):
            self.catalog.upsert_asset_batch([self.frame(name, flags)])
            self.assertEqual(list(self.tiles().values()).count(0), 1)
        self.assertEqual(self.tiles(), {"A0": 2, "A1": 0, "A2": 2})

    def test_storing_the_same_again_changes_nothing(self) -> None:
        rows = [self.frame("A0", 20), self.frame("A1", 2), self.frame("A2", 2, is_hidden=True), self.frame("A3", 0, burst="")]
        self.assertEqual(self.catalog.upsert_asset_batch(rows), (4, 0))
        before = self.revision()
        self.assertEqual(self.catalog.upsert_asset_batch(rows), (0, 0))
        self.assertEqual(self.catalog.upsert_asset_batch(rows[1:2]), (0, 0))
        self.assertEqual(self.catalog.store_bursts("PrimarySync", {"A0": ("B", 20), "A1": ("B", 2)}), 0)
        self.assertEqual(self.revision(), before)

    def test_a_tile_that_moves_counts_as_a_change(self) -> None:
        self.catalog.upsert_asset_batch([self.frame("A0", 20), self.frame("A1", 2)])
        # Only the flags, which are no column of the photo: the user chose another top photo.
        self.assertGreater(self.catalog.upsert_asset_batch([self.frame("A0", 2), self.frame("A1", 20)])[0], 0)
        self.assertEqual(self.tiles(), {"A0": 2, "A1": 0})
        self.assertGreater(self.catalog.store_bursts("PrimarySync", {"A0": ("B", 20), "A1": ("B", 2)}), 0)
        self.assertEqual(self.tiles(), {"A0": 0, "A1": 2})

    def test_changed_flags_say_whether_a_photo_is_of_the_burst(self) -> None:
        def of_a_burst() -> list[int]:
            return [kinds for kinds, in self.sql("SELECT media_kinds FROM assets ORDER BY asset_id")]

        self.catalog.upsert_asset_batch([self.frame("A0", 20), self.frame("A1", 2), self.frame("A2", 0)])
        self.sql("UPDATE assets SET media_kinds = media_kinds | 2")  # Live Photos too, which stays
        self.assertGreater(self.catalog.store_bursts("PrimarySync", {"A1": ("B", 0), "A2": ("B", 2)}), 0)
        self.assertEqual((of_a_burst(), self.tiles()), ([66, 2, 66], {"A0": 0, "A1": 0, "A2": 2}))
        before = self.revision()
        self.assertEqual(self.catalog.store_bursts("PrimarySync", {"A1": ("B", 0), "A2": ("B", 2)}), 0)
        self.assertEqual(self.revision(), before)

    def test_the_top_photo_moves_between_two_with_a_tile(self) -> None:
        def top() -> list[tuple[str]]:
            return self.sql("SELECT asset_id FROM assets WHERE burst_top != 0")

        self.catalog.upsert_asset_batch([self.frame("A0", 24), self.frame("A1", 8), self.frame("A2", 2)])
        self.assertEqual(top(), [("A0",)])
        before = self.revision()  # which the app reads the count on the top photo by
        self.assertGreater(self.catalog.upsert_asset_batch([self.frame("A0", 8), self.frame("A1", 24)])[0], 0)
        self.assertEqual((top(), self.tiles()), ([("A1",)], {"A0": 0, "A1": 0, "A2": 2}))
        self.assertGreater(self.revision(), before)
        self.catalog.mark_assets_deleted(["A1"])
        self.assertEqual(top(), [("A0",)])
        self.catalog.upsert_asset_batch([self.frame("A0", 0, burst="")])
        self.assertEqual(top(), [("A2",)], "one that left the burst is the top photo of none")
        self.catalog.upsert_asset_batch([self.frame("A2", 2, is_hidden=True)])
        self.assertEqual(top(), [])

    def test_a_folded_frame_hidden_and_shown_again_in_icloud(self) -> None:
        self.catalog.upsert_asset_batch([self.frame("A0", 20), self.frame("A1", 2)])
        for hidden, tile in ((True, 1), (False, 2)):
            self.assertEqual(self.catalog.upsert_asset_batch([self.frame("A1", 2, is_hidden=hidden)]), (1, 0))
            self.assertEqual(self.tiles(), {"A0": 0, "A1": tile})

    def test_a_frame_that_left_its_burst_has_a_tile(self) -> None:
        self.catalog.upsert_asset_batch([self.frame("A0", 20), self.frame("A1", 2), self.frame("A2", 2)])
        self.catalog.upsert_asset_batch([self.frame("A1", 0, burst="")])
        self.assertEqual(self.tiles(), {"A0": 0, "A1": 0, "A2": 2})

    def test_the_frames_left_when_the_top_photo_leaves_still_have_a_tile(self) -> None:
        frames = [self.frame("A0", 20), self.frame("A1", 2, at=2000), self.frame("A2", 2, at=3000)]
        for what, leave in (
            ("the burst", lambda: self.catalog.upsert_asset_batch([self.frame("A0", 0, burst="")])),
            ("for another burst", lambda: self.catalog.upsert_asset_batch([self.frame("A0", 20, burst="C")])),
            ("as the pass over the bursts finds", lambda: self.catalog.store_bursts("PrimarySync", {"A0": ("C", 20)})),
        ):
            with self.subTest(what):
                self.catalog.upsert_asset_batch(frames)
                self.assertEqual(self.tiles(), {"A0": 0, "A1": 2, "A2": 2})
                leave()
                self.assertEqual(self.tiles(), {"A0": 0, "A1": 0, "A2": 2})

    def test_folding_goes_by_the_burst_not_through_the_library(self) -> None:
        plans: list[str] = []
        with self.catalog._lock:
            self.catalog._conn.set_trace_callback(plans.append)
        self.catalog.upsert_asset_batch([self.frame("A0", 0, burst="")])
        self.assertFalse([sql for sql in plans if "burst_flags & 16" in sql], "nothing asked without a burst")
        self.catalog.upsert_asset_batch([self.frame("A1", 20)])
        self.catalog._conn.set_trace_callback(None)
        folding = next(sql for sql in plans if "burst_flags & 16" in sql)  # again for the trigger it fires
        plan = [row[3] for row in self.sql("EXPLAIN QUERY PLAN " + folding)]
        self.assertIn("SEARCH a USING INDEX idx_assets_burst (burst_id=?)", plan)

    def test_a_failed_write_folds_nothing(self) -> None:
        self.catalog.upsert_asset_batch([self.frame("A0", 20), self.frame("A1", 2)])
        self.sql("CREATE TRIGGER broken BEFORE UPDATE ON masters BEGIN SELECT RAISE(ABORT, 'disk'); END")
        with self.assertRaises(sqlite3.Error):
            self.catalog.mark_assets_deleted(["A0"])
        self.assertEqual(self.tiles(), {"A0": 0, "A1": 2})


class RecordTests(unittest.TestCase):
    def test_deleted_records_and_stand_ins_are_no_frames(self) -> None:
        def record(name: str, rtype: str = "CPLAsset", **fields: Any) -> CKRecord:
            return CKRecord.model_validate({"recordName": name, "recordType": rtype, "fields": {
                k: {"type": "STRING" if isinstance(v, str) else "INT64", "value": v} for k, v in fields.items()}})

        burst = {"burstId": "B", "burstFlags": 2}
        self.assertEqual(_burst_frames([
            record("A", **burst), record("no flags", burstId="B"), record("other", burstFlags=2), record("empty", burstId=""),
            record("master", "CPLMaster", **burst), record("trashed", **burst, isDeleted=1),
            record("expunged", **burst, isExpunged=1), record("stand-in", **burst, isSparsePrivateRecord=1),
        ]), {"A": ("B", 2), "no flags": ("B", 0)})


if __name__ == "__main__":
    unittest.main()
