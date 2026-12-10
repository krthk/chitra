"""Video runtimes: parsed from CPLAsset ``duration``, stored, and backfilled for upgraded catalogs."""

from __future__ import annotations

import sqlite3
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone
from scale_harness import EventSink, make_server

from chitra_sync import schema, server as server_mod
from chitra_sync.db import AssetRow, SyncDatabase


def _rec(value: object) -> dict:
    return {"fields": {"duration": {"value": value}}}


def _video_runtimes(db_path: Path) -> dict[str, int]:
    conn = sqlite3.connect(str(db_path))
    try:
        rows = conn.execute(
            "SELECT a.asset_id, a.duration_ms FROM assets a "
            "JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
            "WHERE m.item_type = 'video'"
        ).fetchall()
    finally:
        conn.close()
    return {r[0]: int(r[1]) for r in rows}


def _zone_flags(db_path: Path) -> tuple[int, int]:
    conn = sqlite3.connect(str(db_path))
    try:
        return conn.execute(
            "SELECT durations_backfilled, duration_backfill_rowid FROM sync_zones "
            "WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'"
        ).fetchone()
    finally:
        conn.close()


def _expected(zone: FakeZone) -> dict[str, int]:
    return {
        zone.asset_name(k): round(zone.video_duration_sec(k) * 1000)
        for k in zone.live
        if zone.is_video(k)
    }


class DurationParsingTests(unittest.TestCase):
    def test_extract_duration_ms(self) -> None:
        cases = [
            (_rec(12), 12),
            (_rec(7.6), 8),
            (_rec("3250"), 3_250),
            (_rec(0.0004), 0),  # rounds to 0 ms: unknown, not "0:00"
            (_rec(47_967), 47_967),  # 47.967 s, not 13 hours
            (_rec(3_725_000), 3_725_000),  # 1:02:05, beyond the old parser's limit
            (_rec(48 * 3600 * 1000), 48 * 3600 * 1000),
            (_rec(0), 0),
            (_rec(-4), 0),
            (_rec(float("nan")), 0),
            (_rec(float("inf")), 0),
            (_rec(True), 0),
            (_rec("abc"), 0),
            (_rec(49 * 3600 * 1000), 0),  # beyond any real video: a corrupt field
            ({"fields": {}}, 0),
            ({}, 0),
        ]
        for rec, want in cases:
            with self.subTest(rec=rec):
                self.assertEqual(server_mod._extract_duration_ms(rec), want)

    def test_asset_to_row_keeps_runtime_for_videos_only(self) -> None:
        zone = FakeZone(count=30, video_every=12)
        from fake_cloudkit import FakeAsset

        video = server_mod._asset_to_row(FakeAsset(zone, 24), "PrimarySync")
        self.assertEqual(video.item_type, "video")
        self.assertEqual(video.duration_ms, 24_400)

        photo_asset = FakeAsset(zone, 25)
        photo_asset.asset_record["fields"]["duration"] = {"value": 3}  # stray field on a photo
        photo = server_mod._asset_to_row(photo_asset, "PrimarySync")
        self.assertEqual(photo.item_type, "image")
        self.assertEqual(photo.duration_ms, 0)


class DurationStorageTests(unittest.TestCase):
    def test_record_without_runtime_keeps_the_stored_one(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            db = SyncDatabase(Path(tmp) / "catalog.db")
            try:
                def row(ms: int) -> AssetRow:
                    return AssetRow(
                        source_id="icloud", asset_id="v1", zone_name="PrimarySync", master_id="m1",
                        filename="CLIP.MOV", item_type="video", width=1920, height=1080,
                        capture_epoch_ms=1_700_000_000_000, tz_offset_sec=0, local_day=20231114,
                        added_epoch_ms=1_700_000_000_000, is_favorite=False, is_hidden=False,
                        is_deleted=False, is_live_photo=False, has_adjustments=False,
                        original_checksum="o", thumb_checksum="t", medium_checksum="m",
                        edited_checksum="", resources_meta={}, duration_ms=ms,
                    )

                self.assertEqual(db.upsert_asset_batch([row(65_000)]), (1, 0))
                self.assertEqual(db.upsert_asset_batch([row(0)]), (0, 0))  # no change, no churn
                self.assertEqual(db.upsert_asset_batch([row(66_000)]), (1, 0))  # trimmed in Photos
            finally:
                db.close()
            self.assertEqual(_video_runtimes(Path(tmp) / "catalog.db"), {"v1": 66_000})


class DurationUpgradeTests(unittest.TestCase):
    def test_v5_runtime_repair_is_offline_scoped_and_applied_once(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "catalog.db"
            conn = sqlite3.connect(path)
            for step in schema.load_migrations()[:5]:
                conn.executescript(step.sql)
            conn.execute("PRAGMA user_version = 5")
            for sid, aid, kind, ms, zone in [
                ("icloud", "short", "video", 47_967_000, "PrimarySync"),
                ("icloud", "unknown", "video", 0, "PrimarySync"),
                ("icloud", "shared", "video", 7_600_000, "SharedSync-test"),
                ("local:test", "local", "video", 47_967, ""),
                ("icloud", "photo", "image", 0, "PrimarySync"),
            ]:
                conn.execute("INSERT INTO masters(source_id,master_id,item_type) VALUES(?,?,?)", (sid, aid, kind))
                conn.execute("INSERT INTO assets(source_id,asset_id,master_id,zone_name,duration_ms) VALUES(?,?,?,?,?)", (sid, aid, aid, zone, ms))
            for zone in ("PrimarySync", "SharedSync-test"):
                conn.execute("INSERT INTO sync_zones(source_id,zone_name,durations_backfilled,duration_backfill_rowid,sync_token,initial_crawl_done) VALUES('icloud',?,1,42,'keep-token',1)", (zone,))
            conn.commit()
            conn.close()

            schema.migrate(path)
            conn = sqlite3.connect(path)
            self.assertEqual(dict(conn.execute("SELECT asset_id,duration_ms FROM assets")), {
                "short": 47_967, "unknown": 0, "shared": 7_600, "local": 47_967, "photo": 0,
            })
            self.assertEqual(conn.execute("SELECT durations_backfilled,duration_backfill_rowid,sync_token,initial_crawl_done FROM sync_zones WHERE zone_name='PrimarySync'").fetchone(), (0, 0, "keep-token", 1))
            # A complete zone with only known runtimes requires no network repair.
            self.assertEqual(conn.execute("SELECT durations_backfilled,duration_backfill_rowid FROM sync_zones WHERE zone_name='SharedSync-test'").fetchone(), (1, 42))
            conn.close()
            schema.migrate(path)
            conn = sqlite3.connect(path)
            self.assertEqual(conn.execute("SELECT duration_ms FROM assets WHERE asset_id='short'").fetchone()[0], 47_967)
            conn.close()


class DurationSyncTests(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)
        self.db = self.tmp / "catalog.db"

    def tearDown(self) -> None:
        self._td.cleanup()

    def sync_once(self, zone: FakeZone, sink: EventSink | None = None) -> EventSink:
        srv, sink, _ = make_server(self.tmp, [zone], sink)
        try:
            with patch.object(server_mod, "EAGER_THUMB_PREFETCH", 0):
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def test_fresh_crawl_stores_runtimes_and_needs_no_backfill(self) -> None:
        zone = FakeZone(count=120, video_every=12)
        self.sync_once(zone)
        self.assertEqual(_video_runtimes(self.db), _expected(zone))
        self.assertEqual(_zone_flags(self.db)[0], 1)

        before = zone.lookup_names
        self.sync_once(zone)
        self.assertEqual(zone.lookup_names, before, "a crawled zone must not look anything up again")

    def test_upgraded_catalog_backfills_only_videos_and_resumes(self) -> None:
        zone = FakeZone(count=600, video_every=12)  # 50 videos among 600 assets
        self.sync_once(zone)
        expected = _expected(zone)
        self.assertEqual(len(expected), 50)

        # The catalog as a pre-005 build left it: no runtimes, no backfill done.
        conn = sqlite3.connect(str(self.db))
        conn.execute("UPDATE assets SET duration_ms = 0")
        conn.execute("UPDATE sync_zones SET durations_backfilled = 0, duration_backfill_rowid = 0")
        conn.commit()
        conn.close()

        with patch.object(server_mod, "LOOKUP_BATCH_ASSETS", 10):
            # Interrupted: the network drops on the third lookup.
            calls = {"n": 0}

            def drop_third_lookup(kind: str, _offset: int) -> None:
                if kind == "lookup":
                    calls["n"] += 1
                    if calls["n"] == 3:
                        raise Fault("network down")

            zone.fault_hook = drop_third_lookup
            before = zone.lookup_names
            self.sync_once(zone)
            self.assertEqual(zone.lookup_names - before, 30, "only videos, in batches of 10")
            got = _video_runtimes(self.db)
            self.assertEqual(sum(1 for ms in got.values() if ms > 0), 20)
            done, cursor = _zone_flags(self.db)
            self.assertEqual(done, 0)
            self.assertGreater(cursor, 0)

            # Resumed on the next sync: the first 20 videos are not looked up again.
            zone.fault_hook = None
            before = zone.lookup_names
            sink = self.sync_once(zone)
            self.assertEqual(zone.lookup_names - before, 30)
            self.assertEqual(_video_runtimes(self.db), expected)
            self.assertEqual(_zone_flags(self.db)[0], 1)
            updated = sum(int(b.get("updated", 0)) for b in sink.batches)
            self.assertGreaterEqual(updated, 30, "the UI must be told rows changed")

            # Done: later syncs cost nothing.
            before = zone.lookup_names
            self.sync_once(zone)
            self.assertEqual(zone.lookup_names, before)

    def test_v5_rejected_long_runtimes_backfill_without_recrawling(self) -> None:
        zone = FakeZone(count=600, video_every=12)
        self.sync_once(zone)
        expected = _expected(zone)
        conn = sqlite3.connect(self.db)
        # Reproduce v5: longer raw millisecond values exceeded its seconds bound.
        conn.execute("UPDATE assets SET duration_ms = CASE WHEN duration_ms <= 172800 THEN duration_ms * 1000 ELSE 0 END")
        missing = conn.execute("SELECT count(*) FROM assets a JOIN masters m USING(source_id,master_id) WHERE m.item_type='video' AND a.duration_ms=0").fetchone()[0]
        conn.execute("PRAGMA user_version = 5")
        conn.commit()
        conn.close()
        before_lookup, before_query = zone.lookup_names, zone.rpc_counts["query"]
        self.sync_once(zone)
        self.assertEqual(_video_runtimes(self.db), expected)
        self.assertEqual(zone.lookup_names - before_lookup, missing)
        self.assertEqual(zone.rpc_counts["query"], before_query, "repair must retain the crawl/token checkpoint")
        self.assertEqual(_zone_flags(self.db)[0], 1)

    def test_v5_interrupted_crawl_keeps_duration_repair_pending(self) -> None:
        zone = FakeZone(count=600, video_every=12)
        self.sync_once(zone)
        expected = _expected(zone)
        conn = sqlite3.connect(self.db)
        # Old crawl stopped after the newest 400 rows. Every video there exceeded
        # v5's mistaken bound, so finishing the remaining pages cannot repair them.
        conn.execute("DELETE FROM assets WHERE asset_id < ?", (zone.asset_name(200),))
        conn.execute("UPDATE assets SET duration_ms=0")
        conn.execute("UPDATE sync_zones SET initial_crawl_done=0,crawl_offset=400,durations_backfilled=0 WHERE zone_name='PrimarySync'")
        conn.execute("PRAGMA user_version=5")
        conn.commit()
        conn.close()
        self.sync_once(zone)
        self.assertEqual(_video_runtimes(self.db), expected)
        self.assertEqual(_zone_flags(self.db)[0], 1)

    def test_video_without_runtime_is_looked_up_once(self) -> None:
        zone = FakeZone(count=48, video_every=12)
        self.sync_once(zone)
        conn = sqlite3.connect(str(self.db))
        conn.execute("UPDATE assets SET duration_ms = 0")
        conn.execute("UPDATE sync_zones SET durations_backfilled = 0, duration_backfill_rowid = 0")
        conn.commit()
        conn.close()

        with patch.object(zone, "video_duration_sec", lambda key: 0):  # iCloud has no runtime either
            before = zone.lookup_names
            self.sync_once(zone)
            self.assertEqual(zone.lookup_names - before, 4)
            self.assertEqual(_zone_flags(self.db)[0], 1)
            before = zone.lookup_names
            self.sync_once(zone)
            self.assertEqual(zone.lookup_names, before)


if __name__ == "__main__":
    unittest.main()
