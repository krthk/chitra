"""A photo edited in Photos shows as edited (#678): its files are the CPLAsset's, those of its CPLMaster
are as taken. The keys they are cached under, what is downloaded for a key, and the one-off pass
for catalogs synced before their keys were stored (migration 027)."""

from __future__ import annotations

import contextlib
import itertools
import sqlite3
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError

from fake_cloudkit import FakeAsset, FakeZone
from scale_harness import EventSink, make_server

from chitra_sync import downloader as downloader_mod
from chitra_sync import reading as reading_mod
from chitra_sync import records as records_mod
from chitra_sync import server as server_mod
from chitra_sync.db import sharded_rel_path

VIDEO, PHOTO, OTHER = 12, 13, 14  # keys of the zone: one of 12 is a video
START = {"cmd": "sync_start", "mode": "incremental"}


class EditedPhotoTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.zone = FakeZone(count=30)
        self.srv: Any = None
        self.start()

    def start(self, zone: FakeZone | None = None) -> None:
        """The sidecar, or a new one on the same catalog."""
        if self.srv is not None:
            self.srv.shutdown()
        self.zone = zone or self.zone
        self.srv, self.sink, self.service = make_server(self.root, [self.zone])
        self.addCleanup(self.srv.shutdown)

    def sync(self) -> EventSink:
        """One sync, on the sidecar's own thread."""
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv.handle_command(START)
            self.srv._sync_thread.join(timeout=30)  # a guard against a hang
        self.assertFalse(self.srv._sync_running)
        return self.sink

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def keys(self, key: int) -> tuple[str, str]:
        """What a photo's thumbnail and its medium size are cached under."""
        info = self.srv.db.lookup_asset_zone(self.zone.asset_name(key))
        return info["thumb_checksum"], info["edited_checksum"]

    def fetched(self, key: int, tier: str) -> str | None:
        """Download it: the file that is on disk then, as ``medium`` or ``resJPEGMed.1``; None if that failed."""
        name = self.zone.asset_name(key)
        self.srv._downloader.download_one(name, tier)  # can correct the photo's keys
        cache_key, ext, _ = records_mod._cache_plan_for_info(name, tier, self.srv.db.lookup_asset_zone(name))
        path = self.root / "cache" / sharded_rel_path(tier, cache_key, ext)
        return path.read_bytes().rpartition(b":")[2].decode() if path.is_file() else None

    def as_before_027(self) -> None:
        """The keys as a version before it stored them, and the pass owed."""
        self.sql("UPDATE assets SET edited_thumb_checksum = '', edited_checksum = (SELECT medium_checksum FROM masters m"
                 " WHERE m.source_id = assets.source_id AND m.master_id = assets.master_id)")
        self.sql("UPDATE sync_zones SET edits_backfilled = 0, edits_backfill_rowid = 0")

    # --- keys ---
    def test_the_keys_follow_the_edit_and_return_when_it_is_reverted(self) -> None:
        for key in (PHOTO, VIDEO):
            with self.subTest(video=key == VIDEO):
                taken = (f"resJPEGThumb{key}", f"resJPEGMed{key}")
                self.sync()
                self.assertEqual(self.keys(key), taken)
                for rev in (1, 2):
                    self.zone.edit([key])
                    self.sync()
                    self.assertEqual(self.keys(key), (f"resJPEGThumb{key}.{rev}", f"resJPEGMed{key}.{rev}"))
                    self.assertEqual(self.sql("SELECT thumb_checksum, medium_checksum FROM masters WHERE master_id = ?",
                                              self.zone.master_name(key)), [taken])
                    self.assertEqual(self.srv.db.lookup_assets_zone_batch([self.zone.asset_name(key)])[
                        self.zone.asset_name(key)]["thumb_checksum"], f"resJPEGThumb{key}.{rev}")
                self.zone.revert([key])
                self.sync()
                self.assertEqual(self.keys(key), taken)

    def test_a_first_crawl_stores_them_too_and_owes_no_pass(self) -> None:
        self.zone.edit([PHOTO, VIDEO])
        lookups = self.zone.rpc_counts["lookup"]
        self.sync()
        self.assertEqual(self.keys(PHOTO), (f"resJPEGThumb{PHOTO}.1", f"resJPEGMed{PHOTO}.1"))
        self.assertEqual(self.sql("SELECT edits_backfilled FROM sync_zones WHERE zone_name = 'PrimarySync'"), [(1,)])
        self.assertEqual(self.zone.rpc_counts["lookup"], lookups)

    def test_the_next_size_stands_in_for_one_that_iCloud_lacks(self) -> None:
        def row(*files: str) -> tuple[str, str]:
            asset = FakeAsset(self.zone, PHOTO)
            asset.asset_record["fields"] |= {f"{f}Fingerprint": {"type": "STRING", "value": f} for f in files}
            got = records_mod._asset_to_row(asset, "PrimarySync")
            return got.edited_thumb_checksum, got.edited_checksum

        self.assertEqual(row("resJPEGMed", "resJPEGFull"), ("resJPEGMed", "resJPEGMed"))
        self.assertEqual(row("resJPEGLarge", "resJPEGFull"), ("", "resJPEGLarge"))
        self.assertEqual(row("resJPEGThumb", "resJPEGFull"), ("resJPEGThumb", "resJPEGFull"))
        self.assertEqual(row(), ("", f"resJPEGMed{PHOTO}"))

    def test_a_change_that_comes_without_the_files_of_an_edit_is_looked_up(self) -> None:
        """Else the photo's keys would be those of the photo as taken again."""
        name = self.zone.asset_name(PHOTO)
        self.zone.edit([PHOTO])
        self.sync()
        files = [f"{file}{part}" for file in ("resJPEGThumb", "resJPEGMed", "resJPEGFull")
                 for part in ("Res", "Fingerprint", "Width", "Height")]
        for left_out in (["resJPEGMedFingerprint"], ["resJPEGThumbFingerprint"], files):
            with self.subTest(left_out[0], n=len(left_out)):
                self.zone.feed_fields = {name: dict.fromkeys(left_out)}
                self.zone.set_favorite([PHOTO])
                self.assertFalse(records_mod._has_row_fields(CKRecord.model_validate(
                    self.zone.fed_record(name, "CPLAsset", False))))
                self.sync()
                self.assertEqual(self.keys(PHOTO), (f"resJPEGThumb{PHOTO}.1", f"resJPEGMed{PHOTO}.1"))

    # --- downloads ---
    def test_an_edited_photo_is_downloaded_as_edited_and_another_as_taken(self) -> None:
        self.zone.edit([PHOTO, VIDEO])
        self.sync()
        tiers = ("thumb", "preview_source", "display", "edited")
        self.assertEqual([self.fetched(PHOTO, tier) for tier in tiers],
                         ["resJPEGThumb.1", "resJPEGThumb.1", "resJPEGMed.1", "resJPEGFull.1"])
        self.assertEqual([self.fetched(OTHER, tier) for tier in tiers], ["thumb", "thumb", "medium", "medium"])
        self.assertEqual([self.fetched(VIDEO, tier) for tier in tiers[:3]],
                         ["resJPEGThumb.1", "resJPEGThumb.1", "resJPEGMed.1"], "an edited video's poster")
        self.assertEqual(self.fetched(PHOTO, "original"), "original")
        self.assertEqual({row[0].partition("/")[0] for row in self.sql("SELECT rel_path FROM cache_entries"
                                                                       " WHERE tier = 'edited'")}, {"edited"})

    def test_after_another_edit_or_a_revert_what_is_downloaded_is_the_photo_as_it_is_now(self) -> None:
        """Also right after the sync, while the record of the photo before that is still in memory."""
        self.sync()
        self.assertEqual(self.fetched(PHOTO, "display"), "medium")
        for rev in (1, 2):
            self.zone.edit([PHOTO])
            self.sync()
            self.assertEqual([self.fetched(PHOTO, t) for t in ("thumb", "display", "edited")],
                             [f"resJPEGThumb.{rev}", f"resJPEGMed.{rev}", f"resJPEGFull.{rev}"])
        self.zone.revert([PHOTO])
        self.sync()
        self.assertEqual([self.fetched(PHOTO, t) for t in ("thumb", "display")], ["thumb", "medium"])

    def test_a_crawl_that_finds_the_edit_leaves_no_older_record_in_memory_either(self) -> None:
        self.sync()
        self.assertEqual(self.fetched(PHOTO, "thumb"), "thumb")
        self.zone.edit([PHOTO])
        with patch.object(reading_mod, "PINNED_HEAD_ASSET_LIMIT", 0), patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv._run_sync("full")
        self.assertEqual([self.fetched(PHOTO, t) for t in ("thumb", "display")], ["resJPEGThumb.1", "resJPEGMed.1"])

    def test_an_album_cover_that_is_edited_has_the_edited_thumbnail(self) -> None:
        self.zone.add_album("AL1", [PHOTO])
        self.zone.edit([PHOTO])
        self.sync()
        self.assertEqual([c["thumb_checksum"] for c in self.srv.db.list_album_cover_assets()], [f"resJPEGThumb{PHOTO}.1"])

    def test_an_edit_since_the_sync_gives_the_new_files_and_a_revert_those_as_taken(self) -> None:
        self.zone.edit([PHOTO, OTHER])
        self.sync()
        self.start()  # no record of them is in memory
        self.zone.edit([PHOTO])
        self.zone.revert([OTHER])
        self.assertEqual([self.fetched(PHOTO, t) for t in ("display", "edited")], ["resJPEGMed.2", "resJPEGFull.2"])
        self.assertEqual([self.fetched(OTHER, t) for t in ("display", "edited")], ["medium", "medium"])
        self.assertEqual(self.keys(PHOTO), (f"resJPEGThumb{PHOTO}.2", f"resJPEGMed{PHOTO}.2"))
        self.assertEqual({row[0] for row in self.sql("SELECT cache_key FROM cache_entries")},
                         {self.keys(PHOTO)[1], self.keys(OTHER)[1]}, "nothing is stored under the keys of before")

    def test_a_record_from_before_the_edit_that_comes_in_late_is_not_used(self) -> None:
        """A lookup under way as the sync stored the new keys puts the old record in memory after it."""
        self.sync()
        name = self.zone.asset_name(PHOTO)
        zone, before = self.srv._lookup_live_asset(name, force_refresh=True)
        self.zone.edit([PHOTO])
        self.sync()
        keys = self.keys(PHOTO)
        for tier, file in (("thumb", "resJPEGThumb.1"), ("display", "resJPEGMed.1"), ("edited", "resJPEGFull.1")):
            with self.subTest(tier):
                self.srv._cache_live_asset(name, zone, before)
                self.assertEqual(self.fetched(PHOTO, tier), file)
        self.assertEqual(self.keys(PHOTO), keys)

    def test_an_edit_and_then_a_deletion_leave_no_picture_of_before_either(self) -> None:
        self.sync()
        self.assertEqual(self.fetched(PHOTO, "thumb"), "thumb")  # its record stays in memory
        self.zone.edit([PHOTO])
        self.zone.soft_delete([PHOTO])
        self.sync()
        self.assertEqual([self.fetched(PHOTO, t) for t in ("thumb", "display")], ["resJPEGThumb.1", "resJPEGMed.1"])

    def test_a_download_never_takes_back_the_keys_that_a_sync_stored_meanwhile(self) -> None:
        self.zone.edit([PHOTO])
        self.sync()
        name = self.zone.asset_name(PHOTO)
        now = self.keys(PHOTO)
        self.assertFalse(self.srv.db.replace_edits(name, ("before", "", True), ("older", "older", True)))
        self.assertEqual(self.keys(PHOTO), now)

    def test_a_download_that_finds_an_edit_tells_the_app_and_marks_the_photo(self) -> None:
        """What it is marked as decides which file a converted export takes."""
        self.zone.edit([OTHER])
        self.sync()
        self.start()
        self.zone.edit([PHOTO])
        self.zone.revert([OTHER])
        for key, marked in ((PHOTO, 1), (OTHER, 0)):
            self.sink.batches.clear()
            self.fetched(key, "thumb")
            self.assertEqual(self.sql("SELECT has_adjustments FROM assets WHERE asset_id = ?", self.zone.asset_name(key)), [(marked,)])
            self.assertEqual([(b["updated"], b["edited"]) for b in self.sink.batches], [(1, True)])

    def test_a_sync_that_changes_the_key_a_download_has_chosen_makes_it_choose_again(self) -> None:
        self.zone.edit([PHOTO])
        self.sync()
        chosen = self.keys(PHOTO)[1]
        self.zone.revert([PHOTO])
        self.sync()
        target = self.root / "cache" / "chosen.jpg"
        with self.assertRaises(downloader_mod.KeysChangedError):
            self.srv._download_to_path_with_retry(self.zone.asset_name(PHOTO), ("medium",), cache_key=chosen,
                                                  target=target, tier="display", gen=0)
        self.assertFalse(target.exists())

    def test_the_pass_leaves_alone_what_a_download_corrected_during_its_lookup(self) -> None:
        names = self.owing(3)
        batch = self.srv.db.list_assets_for_edits("PrimarySync", 0, 50)
        self.assertEqual([name for _, name, *_ in batch], names)
        self.sql("UPDATE assets SET edited_checksum = 'newer' WHERE asset_id = ?", names[0])
        self.sql("UPDATE assets SET has_adjustments = 0 WHERE asset_id = ?", names[1])  # reverted: the keys are the same
        updated = self.srv.db.store_backfilled_edits([(name, "older", "older", *keys) for _, name, *keys in batch],
                                                     zone_name="PrimarySync", last_rowid=batch[-1][0], done=True)
        self.assertEqual(updated, 1)
        self.assertEqual([self.sql("SELECT edited_checksum = 'older' FROM assets WHERE asset_id = ?", name) for name in names],
                         [[(0,)], [(0,)], [(1,)]])

    def test_two_edits_of_one_master_do_not_share_a_file_before_the_pass_either(self) -> None:
        self.zone.shared_masters[OTHER] = PHOTO
        self.zone.edit([PHOTO])
        self.zone.edit([PHOTO, OTHER])  # so that their files differ: the second edit of one, the first of the other
        self.sync()
        self.as_before_027()
        self.assertEqual(self.keys(PHOTO), self.keys(OTHER))
        self.assertEqual([self.fetched(key, "edited") for key in (PHOTO, OTHER)], ["resJPEGFull.2", "resJPEGFull.1"])

    def test_copies_that_share_a_master_each_get_their_own_file(self) -> None:
        """Before the pass both have the key of the file as taken. It never holds the edited one, whose download
        corrects its own key, but if it is there already the edited one shows it until the pass."""
        for order, migrated in itertools.product(((PHOTO, OTHER), (OTHER, PHOTO)), (False, True)):
            with self.subTest(order=order, migrated=migrated), tempfile.TemporaryDirectory() as folder:
                self.root = Path(folder)
                zone = FakeZone(count=30)
                zone.shared_masters[OTHER] = PHOTO
                zone.edit([PHOTO])
                self.start(zone)
                self.sync()
                if not migrated:
                    self.as_before_027()
                got = {(key, tier): self.fetched(key, tier) for key in order for tier in ("thumb", "display")}
                as_taken_is_there = not migrated and order[0] == OTHER
                edited = ("thumb", "medium") if as_taken_is_there else ("resJPEGThumb.1", "resJPEGMed.1")
                self.assertEqual((got[PHOTO, "thumb"], got[PHOTO, "display"]), edited)
                self.assertEqual((got[OTHER, "thumb"], got[OTHER, "display"]), ("thumb", "medium"))
                self.srv.shutdown()

    def test_a_photo_marked_as_edited_without_files_of_it_falls_back_to_those_as_taken(self) -> None:
        self.zone.edits_without_files = {PHOTO}
        self.zone.edit([PHOTO])
        self.sync()
        self.assertEqual(self.sql("SELECT has_adjustments, edited_thumb_checksum FROM assets WHERE asset_id = ?",
                                  self.zone.asset_name(PHOTO)), [(1, "")])
        self.assertEqual([self.fetched(PHOTO, t) for t in ("thumb", "display", "edited")], ["thumb", "medium", "medium"])

    def test_an_expired_link_is_asked_for_again(self) -> None:
        self.zone.edit([PHOTO])
        self.sync()
        for tier, file in (("thumb", "resJPEGThumb.1"), ("display", "resJPEGMed.1"), ("edited", "resJPEGFull.1")):
            with self.subTest(tier):
                self.srv._lookup_live_asset(self.zone.asset_name(PHOTO), force_refresh=True)
                self.zone.edited_urls_expired_up_to = self.zone.edited_urls
                self.zone.downloads.clear()
                self.assertEqual(self.fetched(PHOTO, tier), file)
                self.assertEqual(self.zone.downloads, [(self.zone.asset_name(PHOTO), file)] * 2)

    def test_a_file_as_edited_that_fails_is_never_replaced_by_one_as_taken(self) -> None:
        self.zone.edit([PHOTO])
        self.sync()
        self.zone.edited_file_status = {"resJPEGMed": 500}
        self.assertEqual(self.fetched(PHOTO, "display"), "resJPEGFull.1")  # the same picture
        self.zone.edited_file_status = {"resJPEGThumb": 500, "resJPEGMed": 500, "resJPEGFull": 500}
        self.assertEqual([self.fetched(PHOTO, tier) for tier in ("thumb", "edited")], [None, None])
        self.assertEqual([e["tier"] for e in self.sink.failed], ["thumb", "edited"])

    def test_the_edited_tier_is_served_and_waits_like_the_original(self) -> None:
        self.assertLessEqual({"original", "edited"}, set(downloader_mod.VIEWER_TIERS))
        self.zone.edit([PHOTO])
        self.sync()
        name = self.zone.asset_name(PHOTO)
        self.srv.handle_command({"cmd": "fetch_assets", "tier": "edited", "asset_ids": [name], "priority": "high"})
        self.assertIsNotNone(self.sink.wait_ready({name}, timeout=30))
        self.assertEqual([(aid, tier) for _, aid, tier in self.sink.ready], [(name, "edited")])

    def test_the_cache_index_keeps_the_edited_files(self) -> None:
        self.zone.edit([PHOTO])
        self.sync()
        for tier in ("thumb", "display", "edited"):
            self.fetched(PHOTO, tier)
        entries = self.sql("SELECT tier, cache_key FROM cache_entries ORDER BY tier")
        self.assertEqual(len(entries), 3)
        self.srv.db.record_cache_entry("of no photo", "edited", "edited/x.jpg", 1)
        self.srv.db.drop_unused_cache_entries()
        self.assertEqual(self.sql("SELECT tier, cache_key FROM cache_entries ORDER BY tier"), entries)

    # --- the one-off pass ---
    def owing(self, edited: int) -> list[str]:
        """A catalog from before 027 whose first photos, this many, are edited: their names, in the order of the pass."""
        zone = FakeZone(count=edited + 40, video_every=0)
        zone.edit(list(range(edited)))
        self.start(zone)
        self.sync()
        self.as_before_027()
        self.start()
        return [name for (name,) in self.sql("SELECT asset_id FROM assets WHERE has_adjustments = 1 ORDER BY rowid")]

    def watch(self, on_lookup: Any = lambda n: None) -> list[tuple[list[str], list[str]]]:
        """The names and fields of each lookup from now on; ``on_lookup`` gets how many there were."""
        client = self.service.library("PrimarySync").all._client
        asked: list[tuple[list[str], list[str]]] = []
        real = type(client).lookup

        def lookup(*, record_names: list[str], desired_keys: Any = None, **kw: Any) -> Any:
            asked.append((list(record_names), desired_keys))
            on_lookup(len(asked))
            return real(client, record_names=record_names, desired_keys=desired_keys, **kw)

        client.lookup = lookup
        return asked

    def state(self) -> tuple[int, int]:
        return self.sql("SELECT edits_backfilled, edits_backfill_rowid FROM sync_zones WHERE zone_name = 'PrimarySync'")[0]

    def assert_all_edited(self, names: list[str]) -> None:
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE edited_checksum LIKE 'resJPEGMed%.1'"
                                  " AND edited_thumb_checksum LIKE 'resJPEGThumb%.1'"), [(len(names),)])
        self.assertEqual(self.state()[0], 1)

    def test_the_pass_asks_once_for_the_edited_photos_alone_and_tells_the_app(self) -> None:
        names = self.owing(120)
        asked = self.watch()
        with patch.object(server_mod, "SYNC_PROGRESS_MIN_INTERVAL_SEC", 0.0):
            sink = self.sync()
        self.assertEqual(asked, [(names[n:n + 50], records_mod.EDIT_KEYS) for n in (0, 50, 100)])
        self.assert_all_edited(names)
        self.assertEqual(sum(b["updated"] for b in sink.batches), 120)
        self.assertEqual([(e["phase"], e["done"], e["total"]) for name, e in sink.activity if name == "background_progress"],
                         [("edits", n, 120) for n in (0, 50, 100, 120)] + [("", 0, 0)])
        self.assertEqual(self.fetched(1, "display"), "resJPEGMed.1")
        self.start()
        asked = self.watch()
        self.sync()
        self.assertEqual(asked, [])

    def test_the_pass_comes_before_the_others(self) -> None:
        self.owing(3)
        self.sql("UPDATE sync_zones SET media_kinds_backfilled = 0, details_backfilled = 0")
        phases = [e["phase"] for name, e in self.sync().activity if name == "background_progress"]
        self.assertEqual(phases, ["edits", "media_types", "details", ""])

    def test_the_pass_goes_on_from_where_it_was_interrupted(self) -> None:
        def fail() -> None:
            raise PhotosApiError("Request failed to iCloud")

        def refuse() -> None:
            raise PhotosAuthError("401 Unauthorized")

        for how in (fail, refuse, lambda: self.srv.handle_command({"cmd": "sync_stop"})):
            with self.subTest(how.__name__), tempfile.TemporaryDirectory() as folder:
                self.root = Path(folder)
                names = self.owing(120)
                self.watch(lambda n, how=how: how() if n == 2 else None)
                self.sync()
                kept = 100 if how.__name__ == "<lambda>" else 50  # what was answered is kept
                last = self.sql("SELECT rowid FROM assets WHERE asset_id = ?", names[kept - 1])[0][0]
                self.assertEqual(self.state(), (0, last))
                self.start()
                asked = self.watch()
                self.sync()
                self.assertEqual([n for batch, _ in asked for n in batch], names[kept:])
                self.assert_all_edited(names)
                self.srv.shutdown()

    def test_a_throttled_record_stops_the_pass_before_its_batch_is_counted(self) -> None:
        names = self.owing(60)
        self.zone.record_errors = {names[55]: "THROTTLED"}
        asked = self.watch()
        self.sync()
        self.assertEqual(len(asked), 2)
        self.assertEqual(self.state()[0], 0)
        self.zone.record_errors = {}
        self.start()
        asked = self.watch()
        self.sync()
        self.assertEqual([batch for batch, _ in asked], [names[50:]])
        self.assert_all_edited(names)

    def test_the_pass_gives_way_to_a_sync_and_goes_on_after_it(self) -> None:
        names = self.owing(120)
        asked = self.watch(lambda n: self.srv.handle_command(START) if n == 1 else None)
        syncs = []
        run_sync = self.srv._run_sync
        with patch.object(self.srv, "_run_sync", lambda mode: (syncs.append(len(asked)), run_sync(mode))):
            self.sync()
        self.assertEqual(syncs, [0, 1])
        self.assertEqual([batch for batch, _ in asked], [names[n:n + 50] for n in (0, 50, 100)])
        self.assert_all_edited(names)

    def test_the_pass_leaves_a_photo_as_it_is_that_iCloud_has_no_files_of(self) -> None:
        names = self.owing(6)
        self.zone.edits_without_files = {0}
        self.zone.record_errors = {self.zone.asset_name(1): "NOT_FOUND"}
        self.zone.lookup_tombstones = {self.zone.asset_name(2)}
        self.zone.lookup_missing = {self.zone.asset_name(3)}
        self.sync()
        self.assert_all_edited(names[:2])
        self.assertEqual([self.keys(k) for k in range(4)], [(f"resJPEGThumb{k}", f"resJPEGMed{k}") for k in range(4)])

    def test_the_pass_includes_hidden_photos_and_those_in_recently_deleted(self) -> None:
        names = self.owing(5)
        self.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = ?", names[0])
        self.sql("UPDATE assets SET is_deleted = 1, in_recently_deleted = 1 WHERE asset_id = ?", names[1])
        self.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = ?", names[2])  # iCloud no longer has it
        asked = self.watch()
        self.sync()
        self.assertEqual([batch for batch, _ in asked], [names[:2] + names[3:]])


if __name__ == "__main__":
    unittest.main()
