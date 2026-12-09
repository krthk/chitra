"""Offline unit and real-pyicloud contract tests for chitra-sync."""

from __future__ import annotations

import datetime as dt
import inspect
import io
import json
import sqlite3
import tempfile
import unittest
from pathlib import Path

from pyicloud.services.photos.models import PhotoChangeEvent
from pyicloud.services.photos.service import BasePhotoAlbum, PhotoAsset, PhotoLibrary

from chitra_sync.db import compute_local_day, sharded_rel_path
from chitra_sync.redact import redact_text
from chitra_sync.server import SyncServer


class _FakeAsset:
    def __init__(
        self,
        asset_id: str,
        filename: str,
        created: dt.datetime,
        *,
        item_type: str = "image",
        dimensions: tuple[int | None, int | None] = (4032, 3024),
        tz_offset_sec: int = -28800,
        favorite: bool = False,
        fail_first_download: bool = False,
        always_fail_download: bool = False,
    ) -> None:
        self.id = asset_id
        self.asset_id = asset_id
        self.master_id = f"M_{asset_id}"
        self.filename = filename
        self.item_type = item_type
        self.is_live_photo = item_type == "image"
        self.created = created
        self.added_date = created
        self.dimensions = dimensions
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
        if item_type == "movie":
            self.versions = {
                "thumb": {"checksum": f"cs_vid_small_{asset_id}", "size": 99},
                "medium": {"checksum": f"cs_vid_med_{asset_id}", "size": 199},
                "thumb_image": {"checksum": f"cs_poster_thumb_{asset_id}", "size": 12},
                "medium_image": {"checksum": f"cs_poster_med_{asset_id}", "size": 24},
                "original": {"checksum": f"cs_orig_{asset_id}", "size": 360},
            }
        else:
            self.versions = {
                "thumb": {"checksum": f"cs_thumb_{asset_id}", "size": 12},
                "medium": {"checksum": f"cs_med_{asset_id}", "size": 24},
                "original": {"checksum": f"cs_orig_{asset_id}", "size": 36},
            }
        self._fail_first = fail_first_download
        self._always_fail = always_fail_download
        self.download_calls = 0

    def download(self, version: str = "original") -> bytes:
        self.download_calls += 1
        if self._always_fail:
            raise RuntimeError("500 CDN error")
        if self._fail_first and self.download_calls == 1:
            raise RuntimeError("410 expired signed URL")
        return f"BYTES:{self.asset_id}:{version}".encode("utf-8")


class _FakeAlbum:
    """Matches real pyicloud 2026.11.2 BasePhotoAlbum signatures: photo(int) and _get_photo(str)."""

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

    def photo(self, index: int) -> _FakeAsset:
        if not isinstance(index, int):
            raise TypeError("photo() takes an int index, not a string asset_id")
        return self._assets[index]

    def _get_photo(self, photo_id: str) -> _FakeAsset:
        a = self._by_id[photo_id]
        a._fail_first = False
        return a


class _FakeLibrary:
    """Matches real pyicloud 2026.11.2 PhotoLibrary.iter_changes(*, since=...) signature."""

    def __init__(
        self,
        zone_name: str,
        assets: list[_FakeAsset],
        changes: list[PhotoChangeEvent] | None = None,
        extra_lookup: dict[str, _FakeAsset] | None = None,
    ) -> None:
        self.zone_id = {"zoneName": zone_name}
        self.current_sync_token = f"tok_{zone_name}_1"
        self.all = _FakeAlbum(assets)
        if extra_lookup:
            self.all._by_id.update(extra_lookup)
        self._changes = changes or []
        self.iter_changes_called = 0

    def iter_changes(self, *, since: str | None = None):
        del since
        self.iter_changes_called += 1
        self.current_sync_token = f"tok_{self.zone_id['zoneName']}_2"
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


class RealPyiCloudContractTests(unittest.TestCase):
    """Pin expectations against the actual installed pyicloud classes so API drift is caught immediately."""

    def test_real_pyicloud_signatures_and_lookups(self) -> None:
        sig = inspect.signature(PhotoLibrary.iter_changes)
        self.assertIn("since", sig.parameters)
        self.assertEqual(sig.parameters["since"].kind, inspect.Parameter.KEYWORD_ONLY)

        get_photo_sig = inspect.signature(BasePhotoAlbum._get_photo)
        self.assertIn("photo_id", get_photo_sig.parameters)

        event_fields = set(PhotoChangeEvent.__annotations__.keys())
        self.assertIn("record_name", event_fields)
        self.assertIn("record_type", event_fields)
        self.assertIn("deleted", event_fields)

        self.assertIn("thumb_image", PhotoAsset.VIDEO_VERSION_LOOKUP)
        self.assertIn("medium_image", PhotoAsset.VIDEO_VERSION_LOOKUP)
        self.assertEqual(PhotoAsset.ITEM_TYPES["com.apple.quicktime-movie"], "movie")


class SyncDbTests(unittest.TestCase):
    def test_compute_local_day_respects_capture_timezone(self) -> None:
        utc_ms = int(dt.datetime(2026, 12, 9, 2, 30, tzinfo=dt.timezone.utc).timestamp() * 1000)
        self.assertEqual(compute_local_day(utc_ms, -28800), 20261208)
        self.assertEqual(compute_local_day(utc_ms, 0), 20261209)
        self.assertEqual(compute_local_day(utc_ms, 19800), 20261209)

    def test_sharded_rel_path_format(self) -> None:
        rel = sharded_rel_path("thumb", "abc", ".JPG")
        self.assertTrue(rel.startswith("thumbs/"))
        self.assertTrue(rel.endswith(".jpg"))
        self.assertEqual(len(rel.split("/")), 4)

    def test_redact_text_scrubs_icloud_cdn_paths(self) -> None:
        raw = "GET https://cvws.icloud-content.com/B/AXYZ-SECRET-SIG/IMG_0001.JPG failed"
        scrubbed = redact_text(raw)
        self.assertNotIn("AXYZ-SECRET-SIG", scrubbed)
        self.assertIn("https://cvws.icloud-content.com/<redacted>", scrubbed)


class SyncServerTests(unittest.TestCase):
    def test_crawl_movies_incremental_tombstones_and_download_retry(self) -> None:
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
            dimensions=(None, None),  # None-safe dimensions check (P1-8)
        )
        vid = _FakeAsset(
            "asset-vid",
            "IMG_0003.MOV",
            dt.datetime(2026, 12, 7, 10, 0, tzinfo=dt.timezone.utc),
            item_type="movie",
        )
        added_later = _FakeAsset(
            "asset-added",
            "IMG_0004.HEIC",
            dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc),
            favorite=True,
        )
        changes = [
            PhotoChangeEvent(kind="asset", record_name="asset-old", record_type="CPLAsset", deleted=True, modified=None),
            PhotoChangeEvent(kind="asset", record_name="asset-added", record_type="CPLAsset", deleted=False, modified=None),
        ]
        shared_lib = _FakeLibrary(
            "SharedSync-TEST",
            [a1, a2, vid],
            changes=changes,
            extra_lookup={"asset-added": added_later},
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

                conn = sqlite3.connect(str(db_path))
                rows = conn.execute(
                    "SELECT a.asset_id, m.item_type, a.is_favorite, a.is_deleted "
                    "FROM assets a JOIN masters m ON m.master_id = a.master_id "
                    "ORDER BY a.capture_epoch_ms DESC"
                ).fetchall()
                # movie normalized to 'video', None dimensions survived cleanly!
                self.assertEqual(
                    rows,
                    [("asset-new", "image", 1, 0), ("asset-old", "image", 0, 0), ("asset-vid", "video", 0, 0)],
                )

                # Movie thumb uses thumb_image (JPEG poster), NOT video stream 'thumb'!
                srv._download_one("asset-vid", "thumb")
                events = [json.loads(line) for line in out.getvalue().splitlines() if line.strip()]
                vid_ready = [e for e in events if e.get("event") == "asset_ready" and e.get("asset_id") == "asset-vid"]
                self.assertTrue(vid_ready)
                self.assertEqual((cache_dir / vid_ready[-1]["rel_path"]).read_bytes(), b"BYTES:asset-vid:thumb_image")

                # Display download retries via _get_photo(str) after first 410 expiry!
                srv._download_one("asset-new", "display")
                events = [json.loads(line) for line in out.getvalue().splitlines() if line.strip()]
                disp_ready = [
                    e for e in events
                    if e.get("event") == "asset_ready" and e.get("asset_id") == "asset-new" and e.get("tier") == "display"
                ]
                self.assertEqual(len(disp_ready), 1)
                self.assertEqual((cache_dir / disp_ready[0]["rel_path"]).read_bytes(), b"BYTES:asset-new:medium")

                # Cancelling thumb tier does NOT cancel display tier!
                srv._cancel_fetches(tier="thumb", asset_ids=["asset-new"])
                self.assertFalse(srv._is_cancelled("asset-new", "display", 1))

                # Incremental changes/zone applies BOTH tombstone deletions AND new CPLAsset re-fetches!
                srv._run_sync("incremental")
                self.assertEqual(shared_lib.iter_changes_called, 1)
                active_ids = [
                    r[0]
                    for r in conn.execute(
                        "SELECT asset_id FROM assets WHERE is_deleted = 0 ORDER BY capture_epoch_ms DESC"
                    ).fetchall()
                ]
                self.assertEqual(active_ids, ["asset-added", "asset-new", "asset-vid"])
                conn.close()
            finally:
                srv.shutdown()

    def test_failed_download_emits_asset_failed_event(self) -> None:
        bad = _FakeAsset(
            "asset-bad",
            "IMG_0009.HEIC",
            dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc),
            always_fail_download=True,
        )
        lib = _FakeLibrary("PrimarySync", [bad])
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            out = io.StringIO()
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=Path(tmp) / "cache",
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                srv._run_sync("incremental")
                srv._download_one("asset-bad", "display")
                events = [json.loads(line) for line in out.getvalue().splitlines() if line.strip()]
                failed = [e for e in events if e.get("event") == "asset_failed" and e.get("asset_id") == "asset-bad"]
                self.assertEqual(len(failed), 1)
                self.assertEqual(failed[0]["tier"], "display")
            finally:
                srv.shutdown()


if __name__ == "__main__":
    unittest.main()
