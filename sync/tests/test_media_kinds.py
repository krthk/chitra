"""Media types (Videos, Panoramas, Screenshots, ...): derived from CPLAsset subtype fields,
stored in assets.media_kinds, and backfilled once for catalogs synced before migration 008.
How the backfill shares the sync thread is in test_backfills.py."""

from __future__ import annotations

import sqlite3
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from fake_cloudkit import FakeAsset, Fault, FakeZone
from scale_harness import EventSink, make_server

from chitra_sync import records as records_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.db import SyncDatabase

S = server_mod


def _rec(**fields: object) -> dict:
    return {"fields": {k: {"value": v} for k, v in fields.items()}}


def _stored(db_path: Path) -> dict[str, int]:
    conn = sqlite3.connect(str(db_path))
    try:
        return dict(conn.execute("SELECT asset_id, media_kinds FROM assets WHERE is_deleted = 0"))
    finally:
        conn.close()


def _zone_flags(db_path: Path) -> tuple[int, int]:
    conn = sqlite3.connect(str(db_path))
    try:
        return conn.execute(
            "SELECT media_kinds_backfilled, media_kinds_backfill_rowid FROM sync_zones "
            "WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'"
        ).fetchone()
    finally:
        conn.close()


def _rowid_keys(db_path: Path, zone: FakeZone) -> list[int]:
    """Fixture keys in rowid order, the order the backfill walks."""
    conn = sqlite3.connect(str(db_path))
    try:
        names = [r[0] for r in conn.execute("SELECT asset_id FROM assets ORDER BY rowid")]
    finally:
        conn.close()
    return [k for k in (zone.key_for_name(n) for n in names) if k is not None]


def _make_pre_008(db_path: Path) -> None:
    """The catalog as migration 008 leaves a pre-008 one: only video and Live bits."""
    conn = sqlite3.connect(str(db_path))
    conn.execute("UPDATE assets SET media_kinds = media_kinds & 3")
    conn.execute("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0")
    conn.commit()
    conn.close()


def _expected(zone: FakeZone) -> dict[str, int]:
    return {zone.asset_name(k): zone.expected_media_kinds(k) for k in zone.live}


class MediaKindParsingTests(unittest.TestCase):
    def test_asset_record_kinds_follow_the_smart_album_encodings(self) -> None:
        cases = [
            (_rec(assetSubtype=1, assetSubtypeV2=1), records_mod.MEDIA_PANORAMA),
            (_rec(assetSubtype=0, assetSubtypeV2=3), records_mod.MEDIA_SCREENSHOT),
            (_rec(assetSubtype=100, assetSubtypeV2=100), records_mod.MEDIA_SLOMO),
            (_rec(assetSubtype=101, assetSubtypeV2=101), records_mod.MEDIA_TIMELAPSE),
            (_rec(assetSubtype=0, assetSubtypeV2=2), 0),  # Live Photo: known from the master
            (_rec(burstFlags=16), records_mod.MEDIA_BURST),
            (_rec(burstFlags=20, burstFlagsExt=32), records_mod.MEDIA_BURST),
            # Portrait: values seen on DEPTH members, then the same values without the bit.
            *[(_rec(adjustmentRenderType=v), records_mod.MEDIA_PORTRAIT)
              for v in (26626, 27138, 33282, 16386, 18946, 32770, 66050)],
            *[(_rec(adjustmentRenderType=v), 0) for v in (26624, 27136, 33280, 16384, 32768, 0)],
            (_rec(assetSubtypeV2=1, adjustmentRenderType=2), records_mod.MEDIA_PANORAMA | records_mod.MEDIA_PORTRAIT),
            (_rec(assetSubtype=1), records_mod.MEDIA_PANORAMA),  # older records without V2
            (_rec(assetSubtypeV2=999), 0),  # an unknown subtype is no media type
            (_rec(assetSubtypeV2="3"), records_mod.MEDIA_SCREENSHOT),
            (_rec(assetSubtypeV2=True, burstFlags=False), 0),
            (_rec(assetSubtypeV2="junk"), 0),
            ({"fields": {}}, 0),
            ({}, 0),
        ]
        for rec, want in cases:
            with self.subTest(rec=rec):
                self.assertEqual(records_mod._asset_record_kinds(rec), want)

    def test_master_record_kinds_mark_gifs_only(self) -> None:
        self.assertEqual(records_mod._master_record_kinds(_rec(itemType="com.compuserve.gif")), records_mod.MEDIA_ANIMATED)
        self.assertEqual(records_mod._master_record_kinds(_rec(itemType="COM.COMPUSERVE.GIF")), records_mod.MEDIA_ANIMATED)
        for other in ("public.heic", "public.jpeg", "com.apple.quicktime-movie", None):
            self.assertEqual(records_mod._master_record_kinds(_rec(itemType=other)), 0, other)
        self.assertEqual(records_mod._master_record_kinds({}), 0)

    def test_asset_to_row_combines_video_live_and_subtype_bits(self) -> None:
        zone = FakeZone(count=200, video_every=12)
        seen = 0
        for key in range(200):
            row = records_mod._asset_to_row(FakeAsset(zone, key), "PrimarySync")
            self.assertEqual(row.media_kinds, zone.expected_media_kinds(key), key)
            seen |= row.media_kinds
        # The fixture covers every bit.
        every = (records_mod.MEDIA_VIDEO | records_mod.MEDIA_LIVE | records_mod.MEDIA_PORTRAIT | records_mod.MEDIA_PANORAMA | records_mod.MEDIA_TIMELAPSE
                 | records_mod.MEDIA_SLOMO | records_mod.MEDIA_BURST | records_mod.MEDIA_SCREENSHOT | records_mod.MEDIA_ANIMATED)
        self.assertEqual(seen, every)


class MediaKindSyncTests(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)
        self.db = self.tmp / "catalog.db"

    def tearDown(self) -> None:
        self._td.cleanup()

    def sync_once(self, zone: FakeZone, sink: EventSink | None = None) -> EventSink:
        srv, sink, _ = make_server(self.tmp, [zone], sink)
        try:
            with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def test_fresh_crawl_stores_media_kinds_and_needs_no_backfill(self) -> None:
        zone = FakeZone(count=300, video_every=12)
        self.sync_once(zone)
        self.assertEqual(_stored(self.db), _expected(zone))
        self.assertEqual(_zone_flags(self.db)[0], 1)

        before = zone.lookup_names
        self.sync_once(zone)
        self.assertEqual(zone.lookup_names, before, "a crawled zone must not look anything up again")

    def test_interrupted_fresh_crawl_resumes_without_a_backfill(self) -> None:
        # The crawl checkpoints its zone row before the first page; a crawl cut off there
        # and resumed must not look up every asset again (bin/sync-scale's resume phase).
        zone = FakeZone(count=600, video_every=12)
        calls = {"n": 0}

        def drop_third_page(kind: str, _offset: int) -> None:
            if kind == "query":
                calls["n"] += 1
                if calls["n"] == 3:
                    raise Fault("network down")

        zone.fault_hook = drop_third_page
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 100):
            self.sync_once(zone)
            conn = sqlite3.connect(str(self.db))
            done = conn.execute("SELECT initial_crawl_done FROM sync_zones WHERE zone_name = 'PrimarySync'").fetchone()
            conn.close()
            self.assertEqual(done, (0,), "the fault must leave the crawl unfinished")
            self.assertEqual(_zone_flags(self.db)[0], 1)
            zone.fault_hook = None
            before = zone.lookup_names
            self.sync_once(zone)
        self.assertEqual(_stored(self.db), _expected(zone))
        self.assertEqual(zone.lookup_names, before, "a resumed fresh crawl needs no media-kind lookups")

    def test_changed_record_updates_its_media_kinds(self) -> None:
        zone = FakeZone(count=60, video_every=12)
        self.sync_once(zone)
        key = 8  # a plain photo
        self.assertEqual(zone.expected_media_kinds(key), 0)
        original = zone.subtype_fields
        zone.subtype_fields = lambda k: {"assetSubtype": 0, "assetSubtypeV2": 3} if k == key else original(k)
        zone.edit([key])  # the record changes in iCloud and comes back through changes/zone
        self.sync_once(zone)
        self.assertEqual(_stored(self.db)[zone.asset_name(key)], records_mod.MEDIA_SCREENSHOT)

    def test_upgraded_catalog_backfills_every_asset_once_and_resumes(self) -> None:
        zone = FakeZone(count=600, video_every=12)
        self.sync_once(zone)
        expected = _expected(zone)

        _make_pre_008(self.db)
        self.assertNotEqual(_stored(self.db), expected)
        order = _rowid_keys(self.db, zone)

        with patch.object(server_mod, "LOOKUP_BATCH_ASSETS", 100), patch.object(reading_mod, "LOOKUP_BATCH_ASSETS", 100):
            calls = {"n": 0}

            def drop_third_lookup(kind: str, _offset: int) -> None:
                if kind == "lookup":
                    calls["n"] += 1
                    if calls["n"] == 3:
                        raise Fault("network down")

            zone.fault_hook = drop_third_lookup
            before = zone.lookup_names
            sink = self.sync_once(zone)
            self.assertGreater(sum(1 for k in order[:200] if zone.is_gif(k)), 0)
            self.assertEqual(zone.lookup_names - before, 300 + sum(1 for k in order[:300] if zone.is_gif(k)),
                             "asset records plus the masters of .gif files, 100 assets a batch")
            # The two committed batches reach the UI even though the pass stopped.
            self.assertGreater(sum(int(b.get("updated", 0)) for b in sink.batches), 0)
            done, cursor = _zone_flags(self.db)
            self.assertEqual(done, 0)
            self.assertGreater(cursor, 0)
            # Video and Live bits survive a partial pass.
            for name, kinds in _stored(self.db).items():
                self.assertEqual(kinds & 3, expected[name] & 3, name)

            # Resumed on the next sync: the first 200 assets are not looked up again.
            zone.fault_hook = None
            before = zone.lookup_names
            sink = self.sync_once(zone)
            self.assertEqual(zone.lookup_names - before, 400 + sum(1 for k in order[200:] if zone.is_gif(k)))
            self.assertEqual(_stored(self.db), expected)
            self.assertEqual(_zone_flags(self.db)[0], 1)
            updated = sum(int(b.get("updated", 0)) for b in sink.batches)
            self.assertGreater(updated, 0, "the UI must be told rows changed")

            before = zone.lookup_names
            self.sync_once(zone)
            self.assertEqual(zone.lookup_names, before)

    def test_backfill_retries_throttled_records_and_skips_failed_ones(self) -> None:
        zone = FakeZone(count=300, video_every=12)
        self.sync_once(zone)
        expected = _expected(zone)
        _make_pre_008(self.db)
        order = _rowid_keys(self.db, zone)
        with patch.object(server_mod, "LOOKUP_BATCH_ASSETS", 100), patch.object(reading_mod, "LOOKUP_BATCH_ASSETS", 100):
            # Throttled inside a successful lookup: nothing of that batch is committed.
            throttled = zone.asset_name(order[150])
            zone.record_errors[throttled] = "THROTTLED"
            self.sync_once(zone)
            done, cursor = _zone_flags(self.db)
            self.assertEqual(done, 0)
            stored = _stored(self.db)
            for k in order[100:200]:
                self.assertEqual(stored[zone.asset_name(k)], expected[zone.asset_name(k)] & 3)

            # Once the throttle clears the batch is looked up again. A record that
            # fails for good is skipped rather than classified from an empty record.
            gone = zone.asset_name(order[250])
            zone.record_errors = {gone: "NOT_FOUND"}
            self.sync_once(zone)
            self.assertEqual(_zone_flags(self.db)[0], 1)
            stored = _stored(self.db)
            self.assertEqual(stored[gone], expected[gone] & 3)
            del stored[gone]
            self.assertEqual(stored, {n: v for n, v in expected.items() if n != gone})

    def test_backfill_keeps_the_kinds_of_records_that_come_back_as_tombstones(self) -> None:
        # Deleted in iCloud, still shown here (its deletion held, say): a tombstone has no
        # fields, which isn't the same as a photo of no media type.
        zone = FakeZone(count=60, video_every=12)
        self.sync_once(zone)
        expected = _expected(zone)
        gif = next(k for k in range(60) if zone.is_gif(k))
        typed = next(k for k in range(60) if expected[zone.asset_name(k)] & ~records_mod.MEDIA_KINDS_NOT_FROM_ASSET)
        conn = sqlite3.connect(str(self.db))
        conn.execute("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0")
        conn.commit()
        conn.close()
        zone.lookup_tombstones = {zone.master_name(gif), zone.asset_name(typed)}
        self.sync_once(zone)
        self.assertEqual(_stored(self.db), expected)
        self.assertEqual(_zone_flags(self.db)[0], 1)

    def test_backfill_marks_every_asset_that_shares_a_gif_master(self) -> None:
        zone = FakeZone(count=300, video_every=12)
        self.sync_once(zone)
        _make_pre_008(self.db)
        # Both in one lookup batch, the case a master -> asset map got wrong.
        order = _rowid_keys(self.db, zone)
        size = S.LOOKUP_BATCH_ASSETS
        gif, plain = next(
            (g, p)
            for i, g in enumerate(order) if zone.is_gif(g)
            for p in order[i - i % size : i - i % size + size] if zone.expected_media_kinds(p) == 0
        )
        conn = sqlite3.connect(str(self.db))
        conn.execute("UPDATE assets SET master_id = ? WHERE asset_id = ?", (zone.master_name(gif), zone.asset_name(plain)))
        conn.commit()
        conn.close()
        self.sync_once(zone)
        stored = _stored(self.db)
        self.assertEqual(stored[zone.asset_name(gif)], records_mod.MEDIA_ANIMATED)
        self.assertEqual(stored[zone.asset_name(plain)], records_mod.MEDIA_ANIMATED)

    def test_backfill_batches_seek_the_rowid_cursor(self) -> None:
        # The resumable backfill pages by rowid; a plan that sorts the source per batch
        # made a 300k-asset pass spend minutes in SQLite.
        zone = FakeZone(count=30, video_every=12)
        self.sync_once(zone)
        db = SyncDatabase(self.db)
        try:
            for list_batch in (db.list_assets_for_media_kinds,):
                traced: list[str] = []
                db._conn.set_trace_callback(traced.append)  # statements with their values bound
                list_batch("PrimarySync", 0, 25)
                db._conn.set_trace_callback(None)
                sql = next(t for t in traced if "FROM assets" in t)
                plan = " ".join(str(r[3]) for r in db._conn.execute("EXPLAIN QUERY PLAN " + sql))
                with self.subTest(list_batch.__name__):
                    self.assertIn("INTEGER PRIMARY KEY", plan)
                    self.assertNotIn("TEMP B-TREE", plan)
            traced = []
            db._conn.set_trace_callback(traced.append)
            self.assertEqual(db.count_assets_to("PrimarySync", 0), (0, 30))
            db._conn.set_trace_callback(None)
            plan = [str(r[3]) for r in db._conn.execute("EXPLAIN QUERY PLAN " + traced[-1])]
            self.assertEqual(plan, ["SCAN assets"])  # by the capture time's index: a lookup per asset
        finally:
            db.close()


if __name__ == "__main__":
    unittest.main()
