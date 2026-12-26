"""Video runtimes: parsed from CPLAsset ``duration`` and stored by a crawl."""

from __future__ import annotations

import sqlite3
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from fake_cloudkit import FakeZone
from scale_harness import EventSink, make_server

from chitra_sync import records as records_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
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
                self.assertEqual(records_mod._extract_duration_ms(rec), want)

    def test_asset_to_row_keeps_runtime_for_videos_only(self) -> None:
        zone = FakeZone(count=30, video_every=12)
        from fake_cloudkit import FakeAsset

        video = records_mod._asset_to_row(FakeAsset(zone, 24), "PrimarySync")
        self.assertEqual(video.item_type, "video")
        self.assertEqual(video.duration_ms, 24_400)

        photo_asset = FakeAsset(zone, 25)
        photo_asset.asset_record["fields"]["duration"] = {"value": 3}  # stray field on a photo
        photo = records_mod._asset_to_row(photo_asset, "PrimarySync")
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
            with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def test_fresh_crawl_stores_runtimes_and_needs_no_lookups(self) -> None:
        zone = FakeZone(count=120, video_every=12)
        self.sync_once(zone)
        self.assertEqual(_video_runtimes(self.db), _expected(zone))

        before = zone.lookup_names
        self.sync_once(zone)
        self.assertEqual(zone.lookup_names, before, "a crawled zone must not look anything up again")


if __name__ == "__main__":
    unittest.main()
