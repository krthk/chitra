"""Offline unit tests for chitra-sync WAL database and JSON-lines daemon."""

from __future__ import annotations

import datetime as dt
import io
import json
import sqlite3
import tempfile
import time
import unittest
from pathlib import Path

from chitra_sync.db import SyncDatabase, compute_local_day, sharded_rel_path
from chitra_sync.server import SyncServer


class _FakeAsset:
    def __init__(
        self,
        asset_id: str,
        filename: str,
        created: dt.datetime,
        *,
        tz_offset_sec: int = -28800,
        favorite: bool = False,
        fail_first_download: bool = False,
    ) -> None:
        self.id = asset_id
        self.asset_id = asset_id
        self.master_id = f"M_{asset_id}"
        self.filename = filename
        self.item_type = "image"
        self.is_live_photo = True
        self.created = created
        self.added_date = created
        self.dimensions = (4032, 3024)
        self.asset_record = {
            "fields": {
                "assetDate": {"value": int(created.timestamp() * 1000)},
                "timeZoneOffset": {"value": tz_offset_sec},
                "isFavorite": {"value": 1 if favorite else 0},
                "isHidden": {"value": 0},
                "isDeleted": {"value": 0},
            }
        }
        self.master_record = {}
        self.versions = {
            "thumb": {"checksum": f"cs_thumb_{asset_id}", "size": 12},
            "medium": {"checksum": f"cs_med_{asset_id}", "size": 24},
            "original": {"checksum": f"cs_orig_{asset_id}", "size": 36},
        }
        self._fail_first = fail_first_download
        self.download_calls = 0

    def download(self, version: str = "original") -> bytes:
        self.download_calls += 1
        if self._fail_first and self.download_calls == 1:
            raise RuntimeError("401 expired signed URL")
        return f"BYTES:{self.asset_id}:{version}".encode("utf-8")


class _FakeChange:
    def __init__(self, *, asset=None, deleted: bool = False, asset_id: str = "", sync_token: str = "tok2") -> None:
        self.asset = asset
        self.deleted = deleted
        self.asset_id = asset_id
        self.sync_token = sync_token


class _FakeAlbum:
    def __init__(self, assets: list[_FakeAsset]) -> None:
        self._assets = assets
        self._by_id = {a.asset_id: a for a in assets}

    def __len__(self) -> int:
        return len(self._assets)

    def _get_photos_at(self, offset: int, direction, page_size: int):
        del direction
        yield from self._assets[offset : offset + page_size]

    @property
    def photos(self):
        yield from self._assets

    def photo(self, asset_id: str):
        a = self._by_id.get(asset_id)
        if a is not None:
            a._fail_first = False
        return a


class _FakeLibrary:
    def __init__(self, zone_name: str, assets: list[_FakeAsset], changes: list[_FakeChange] | None = None) -> None:
        self.zone_id = {"zoneName": zone_name}
        self.current_sync_token = f"tok_{zone_name}_1"
        self.all = _FakeAlbum(assets)
        self._changes = changes or []
        self.iter_changes_called = 0

    def iter_changes(self, sync_token: str):
        del sync_token
        self.iter_changes_called += 1
        yield from self._changes


class _FakePhotos:
    def __init__(self, libs: dict[str, _FakeLibrary]) -> None:
        self.libraries = libs


class _FakeSession:
    def __init__(self) -> None:
        self.data = {"session_token": "valid-tok"}


class _FakeService:
    def __init__(self, libs: dict[str, _FakeLibrary]) -> None:
        self.session = _FakeSession()
        self.is_trusted_session = True
        self.requires_2fa = False
        self.photos = _FakePhotos(libs)

    def _try_reuse_cached_session(self, force_refresh: bool, pause_2fa: bool) -> bool:
        del force_refresh, pause_2fa
        return True

    def _update_state(self) -> None:
        pass


class SyncDbTests(unittest.TestCase):
    def test_compute_local_day_respects_capture_timezone(self) -> None:
        # 2026-12-09 02:30 UTC in PST (-8h) is still 2026-12-08 18:30 local!
        utc_ms = int(dt.datetime(2026, 12, 9, 2, 30, tzinfo=dt.timezone.utc).timestamp() * 1000)
        self.assertEqual(compute_local_day(utc_ms, -28800), 20261208)
        self.assertEqual(compute_local_day(utc_ms, 0), 20261209)
        self.assertEqual(compute_local_day(utc_ms, 19800), 20261209)  # IST +05:30

    def test_sharded_rel_path_format(self) -> None:
        rel = sharded_rel_path("thumb", "abc", ".JPG")
        self.assertTrue(rel.startswith("thumbs/"))
        self.assertTrue(rel.endswith(".jpg"))
        parts = rel.split("/")
        self.assertEqual(len(parts), 4)
        self.assertEqual(len(parts[1]), 2)
        self.assertEqual(len(parts[2]), 2)


class SyncServerTests(unittest.TestCase):
    def test_crawl_incremental_tombstones_and_download_retry(self) -> None:
        a1 = _FakeAsset(
            "asset-new",
            "IMG_0001.HEIC",
            dt.datetime(2026, 12, 9, 16, 46, tzinfo=dt.timezone.utc),
            favorite=True,
            fail_first_download=True,
        )
        a2 = _FakeAsset(
            "asset-old",
            "IMG_0002.HEIC",
            dt.datetime(2026, 12, 8, 12, 0, tzinfo=dt.timezone.utc),
        )
        shared_lib = _FakeLibrary(
            "SharedSync-TEST",
            [a1, a2],
            changes=[_FakeChange(deleted=True, asset_id="asset-old", sync_token="tok_SharedSync-TEST_2")],
        )
        fake_api = _FakeService({"shared:SharedSync-TEST": shared_lib})

        with tempfile.TemporaryDirectory() as tmp:
            db_path = Path(tmp) / "catalog.db"
            cache_dir = Path(tmp) / "cache"
            sess_dir = Path(tmp) / "session"
            out = io.StringIO()
            err = io.StringIO()

            srv = SyncServer(
                db_path=db_path,
                cache_dir=cache_dir,
                session_dir=sess_dir,
                out_stream=out,
                err_stream=err,
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )

            try:
                srv.handle_command({"id": 1, "cmd": "hello", "protocol": 1})
                srv._do_auth_resume("alice@example.com")
                srv._run_sync("incremental")

                # Verify both assets were written to SQLite WAL.
                conn = sqlite3.connect(str(db_path))
                rows = conn.execute(
                    "SELECT asset_id, is_favorite, is_deleted FROM assets ORDER BY capture_epoch_ms DESC"
                ).fetchall()
                self.assertEqual(rows, [("asset-new", 1, 0), ("asset-old", 0, 0)])

                # Download display derivative (first call simulates 401 expiry -> refreshes via photo() -> succeeds).
                srv._download_one("asset-new", "display")
                events = [json.loads(line) for line in out.getvalue().splitlines() if line.strip()]
                ready = [e for e in events if e.get("event") == "asset_ready" and e.get("tier") == "display"]
                self.assertEqual(len(ready), 1)
                cached_file = cache_dir / ready[0]["rel_path"]
                self.assertTrue(cached_file.is_file())
                self.assertEqual(cached_file.read_bytes(), b"BYTES:asset-new:medium")

                # Second sync uses incremental changes/zone and applies tombstone deletion!
                srv._run_sync("incremental")
                self.assertEqual(shared_lib.iter_changes_called, 1)
                deleted_flag = conn.execute(
                    "SELECT is_deleted FROM assets WHERE asset_id = 'asset-old'"
                ).fetchone()[0]
                self.assertEqual(deleted_flag, 1)
                conn.close()
            finally:
                srv.shutdown()


if __name__ == "__main__":
    unittest.main()
