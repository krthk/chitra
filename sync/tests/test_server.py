"""Offline unit and real-pyicloud contract tests for chitra-sync."""

from __future__ import annotations

import datetime as dt
import collections
import heapq
import itertools
import inspect
import io
import json
import sqlite3
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import requests
from fake_cloudkit import FakeTransport, real_session
from pyicloud.common.cloudkit.models import CKFields, CKZoneChangesZone, CKZoneChangesZoneReq, CKZoneID, CKZoneIDReq
from pyicloud.exceptions import PyiCloudConnectionException
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.exceptions import PhotosAuthError
from pyicloud.services.photos.service import BasePhotoAlbum, PhotoAsset

from chitra_sync import records as records_mod
from chitra_sync import downloader as downloader_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.db import PARTIAL_PREFIX, compute_local_day, sharded_rel_path
from chitra_sync.redact import redact_text
from chitra_sync.downloader import Downloader
from chitra_sync.server import SyncServer


class _StreamingResponse:
    def __init__(self, chunks: list[bytes]) -> None:
        self._chunks = chunks
        self.closed = False

    def iter_content(self, chunk_size: int = 262144):
        del chunk_size
        yield from self._chunks

    def close(self) -> None:
        self.closed = True


class _FakeFields:
    def __init__(self, data: dict[str, object]) -> None:
        self._data = data

    def get_value(self, key: str):
        return self._data.get(key)


class _FakeCKRecord:
    def __init__(self, record_name: str, record_type: str, master_ref: str | None = None) -> None:
        self.recordName = record_name
        self.recordType = record_type
        fields: dict[str, object] = {}
        if master_ref is not None:
            fields["masterRef"] = SimpleNamespace(recordName=master_ref)
        self.fields = _FakeFields(fields)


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
        versions: dict[str, dict[str, object]] | None = None,
        payload_override: bytes | None = None,
        streaming_chunks: list[bytes] | None = None,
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
        if versions is not None:
            self.versions = versions
        elif item_type == "movie":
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
        self._payload_override = payload_override
        self._streaming_chunks = streaming_chunks
        self.download_calls = 0

    def download(self, version: str = "original"):
        self.download_calls += 1
        if self._always_fail:
            raise RuntimeError("500 CDN error")
        if self._fail_first and self.download_calls == 1:
            raise RuntimeError("410 expired signed URL")
        if self._streaming_chunks is not None:
            return _StreamingResponse(self._streaming_chunks)
        if self._payload_override is not None:
            return self._payload_override
        return f"BYTES:{self.asset_id}:{version}".encode("utf-8")


class _FakeCloudKitClient:
    """Fake PhotosCloudKitClient supporting O(1) batched lookup(record_names=..., zone_id=...),
    and changes/zone serving its library's changes as one page (and no people or faces)."""

    def __init__(self, assets_by_id: dict[str, _FakeAsset]) -> None:
        self._assets_by_id = assets_by_id
        self._by_master_id = {a.master_id: a for a in assets_by_id.values()}
        self.lookup_calls: list[tuple[list[str], CKZoneIDReq]] = []
        self.feed: _FakeLibrary | None = None

    def iter_changes(self, *, zone_req: CKZoneChangesZoneReq):
        lib = self.feed
        assert lib is not None
        photos = zone_req.desiredRecordTypes is None
        if photos:
            lib.iter_changes_called += 1
        zone_name = zone_req.zoneID.zoneName
        yield CKZoneChangesZone.model_validate({
            "zoneID": {"zoneName": zone_name}, "syncToken": f"tok_{zone_name}_2", "moreComing": False,
            "records": list(lib._changes) if photos else []})

    def add_asset(self, asset: _FakeAsset) -> None:
        self._assets_by_id[asset.asset_id] = asset
        self._by_master_id[asset.master_id] = asset

    def lookup(self, *, record_names: list[str], zone_id: CKZoneIDReq, desired_keys=None):
        del desired_keys
        assert isinstance(zone_id, CKZoneIDReq), "zone_id must be CKZoneIDReq"
        self.lookup_calls.append((list(record_names), zone_id))
        records: list[_FakeCKRecord] = []
        for rn in record_names:
            if rn in self._assets_by_id:
                a = self._assets_by_id[rn]
                a._fail_first = False
                records.append(_FakeCKRecord(a.asset_id, "CPLAsset", master_ref=a.master_id))
            elif rn in self._by_master_id:
                a = self._by_master_id[rn]
                records.append(_FakeCKRecord(a.master_id, "CPLMaster"))
            else:  # as CloudKit answers for a record the zone doesn't hold
                records.append(SimpleNamespace(recordName=rn, serverErrorCode="NOT_FOUND"))
        return SimpleNamespace(records=records)


class _FakeAlbum:
    """Matches real pyicloud 2026.11.2 BasePhotoAlbum with _client.lookup + _process_photo_list_response."""

    def __init__(self, assets: list[_FakeAsset]) -> None:
        self._assets = assets
        self._by_id = {a.asset_id: a for a in assets}
        self._client = _FakeCloudKitClient(self._by_id)
        self.get_at_calls: list[tuple[int, int]] = []

    def __len__(self) -> int:
        return len(self._assets)

    def _get_photos_at(self, offset: int, direction, page_size: int):
        del direction
        self.get_at_calls.append((offset, page_size))
        yield from self._assets[offset : offset + page_size]

    @property
    def photos(self):
        yield from self._assets

    def photo(self, index: int) -> _FakeAsset:
        if not isinstance(index, int):
            raise TypeError("photo() takes an int index, not a string asset_id")
        return self._assets[index]

    def _get_photo(self, photo_id: str) -> _FakeAsset:
        raise AssertionError(f"NEVER call lib.all._get_photo({photo_id!r}); use batched records/lookup!")

    def _process_photo_list_response(self, records):
        assets_by_master: dict[str, list[str]] = {}
        masters: set[str] = set()
        for rec in records:
            if getattr(rec, "recordType", None) == "CPLAsset":
                mref = rec.fields.get_value("masterRef")
                mname = getattr(mref, "recordName", None) or rec.recordName
                assets_by_master.setdefault(mname, []).append(rec.recordName)
            elif getattr(rec, "recordType", None) == "CPLMaster":
                masters.add(rec.recordName)
        for mname in masters:
            for aid in assets_by_master.get(mname, ()):
                if aid in self._by_id:
                    yield self._by_id[aid]


class _FakeLibrary:
    """pyicloud's PhotoLibrary as a sync reads it. ``changes`` are changes/zone records as iCloud
    sends them, served by the library's client."""

    def __init__(
        self,
        zone_name: str,
        assets: list[_FakeAsset],
        changes: list[dict[str, Any]] | None = None,
        extra_lookup: dict[str, _FakeAsset] | None = None,
    ) -> None:
        self.zone_id = {"zoneName": zone_name}
        self.current_sync_token = f"tok_{zone_name}_1"
        self.all = _FakeAlbum(assets)
        if extra_lookup:
            for a in extra_lookup.values():
                self.all._client.add_asset(a)
        self._changes = changes or []
        self.iter_changes_called = 0
        self.all._client.feed = self

    @property
    def _changes(self) -> list[dict[str, Any]]:
        return self._change_records

    @_changes.setter
    def _changes(self, records: list[dict[str, Any]]) -> None:
        # Raw changes/zone records, checked here: inside a sync a record that isn't one fails the
        # delta, which the sync answers with a crawl, so the test would pass without reading it.
        CKZoneChangesZone.model_validate({"zoneID": {"zoneName": "check"}, "syncToken": "check", "records": list(records)})
        self._change_records = list(records)

    @property
    def _client(self) -> Any:  # pyicloud's library and its All Photos album share one client
        return self.all._client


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

    def _validate_token(self) -> dict:
        return {}

    def _update_state(self) -> None:
        pass


def _parse_events(out: io.StringIO) -> list[dict]:
    return [json.loads(line) for line in out.getvalue().splitlines() if line.strip()]


class RealPyiCloudContractTests(unittest.TestCase):
    """Pin expectations against the actual installed pyicloud classes so API drift is caught immediately."""

    def test_real_pyicloud_signatures_and_lookups(self) -> None:
        sig = inspect.signature(PhotosCloudKitClient.iter_changes)
        self.assertIn("zone_req", sig.parameters)
        self.assertEqual(sig.parameters["zone_req"].kind, inspect.Parameter.KEYWORD_ONLY)
        self.assertTrue(callable(getattr(CKFields, "get_value", None)))

        lookup_sig = inspect.signature(PhotosCloudKitClient.lookup)
        self.assertIn("record_names", lookup_sig.parameters)
        self.assertIn("zone_id", lookup_sig.parameters)

        proc_sig = inspect.signature(BasePhotoAlbum._process_photo_list_response)
        self.assertIn("records", proc_sig.parameters)

        zone_req = CKZoneIDReq(zoneName="PrimarySync")
        self.assertEqual(zone_req.zoneName, "PrimarySync")

        self.assertIn("thumb_image", PhotoAsset.VIDEO_VERSION_LOOKUP)
        self.assertIn("medium_image", PhotoAsset.VIDEO_VERSION_LOOKUP)
        self.assertEqual(PhotoAsset.ITEM_TYPES["com.apple.quicktime-movie"], "movie")

    def test_changes_are_read_through_pyicloud_with_the_stand_in_flag(self) -> None:
        sparse = {"isSparsePrivateRecord": {"type": "INT64", "value": 1},
                  "linkedShareZoneName": {"type": "STRING", "value": "SharedSync-X"}}
        pages = [
            {"zoneID": {"zoneName": "PrimarySync"}, "syncToken": "mid", "moreComing": True, "records": [
                {"recordName": "photo-IN-album", "deleted": True},  # a deletion has no record type
                {"recordName": "A1", "recordType": "CPLAsset", "fields": {}},
                {"recordName": "S1", "recordType": "CPLAsset", "fields": sparse},
                {"recordName": "M1", "recordType": "CPLMaster", "deleted": True},
                {"recordName": "A2", "serverErrorCode": "THROTTLED"},
                {"serverErrorCode": "THROTTLED"}]},  # of what record, it doesn't say
            {"zoneID": {"zoneName": "PrimarySync"}, "syncToken": "new", "moreComing": False, "records": []},
        ]
        with tempfile.TemporaryDirectory() as tmp:
            session = real_session(tmp, FakeTransport(
                *[(200, json.dumps({"zones": [page]}).encode()) for page in pages]))
            client = PhotosCloudKitClient(base_url="https://cloudkit.invalid", session=session, base_params={})
            lib = SimpleNamespace(zone_id={"zoneName": "PrimarySync"}, all=SimpleNamespace(_client=client),
                                  current_sync_token="unrelated")
            changes = list(reading_mod._zone_changes(lib, "old"))
        self.assertEqual([brought for *_, brought in changes], [{}] * 5, "no record a photo could be stored from")
        self.assertEqual([change[:-1] for change in changes], [
            ("photo-IN-album", "", True, False, "mid"),
            ("A1", "CPLAsset", False, False, "mid"),
            ("S1", "CPLAsset", False, True, "mid"),
            ("M1", "CPLMaster", True, False, "mid"),
            ("A2", "", False, False, "mid"),
        ])
        self.assertEqual(lib.current_sync_token, "new", "an empty last page moves the token too")

    @staticmethod
    def _changes_failure(answer: Any) -> Exception:
        """What pyicloud raises for a changes/zone request that gets ``answer``."""
        with tempfile.TemporaryDirectory() as tmp:
            client = PhotosCloudKitClient(
                base_url="https://cloudkit.invalid", session=real_session(tmp, FakeTransport(answer)), base_params={})
            req = CKZoneChangesZoneReq(zoneID=CKZoneID(zoneName="PrimarySync"), syncToken="old")
            try:
                list(client.iter_changes(zone_req=req))
            except Exception as exc:
                return exc
        raise AssertionError("the request did not fail")

    def test_only_a_rejected_change_request_means_a_stale_token(self) -> None:
        stale = {"zones": [{"zoneID": {"zoneName": "PrimarySync"}, "serverErrorCode": "BAD_REQUEST"}]}
        throttled = {"zones": [{"zoneID": {"zoneName": "PrimarySync"}, "serverErrorCode": "THROTTLED"}]}
        for answer, transient in (
            ((503, b""), True),
            ((429, b""), True),
            # pyicloud calls a 409 "Authentication required"; CloudKit means a busy or conflicting zone.
            ((409, json.dumps({"serverErrorCode": "TRY_AGAIN_LATER"}).encode()), True),
            ((409, b""), True),
            (requests.ConnectionError("offline"), True),
            (requests.ReadTimeout("slow"), True),
            ((200, json.dumps(throttled).encode()), True),
            ((200, json.dumps(stale).encode()), False),
            ((400, b""), False),
        ):
            with self.subTest(answer=answer), tempfile.TemporaryDirectory() as tmp:
                client = PhotosCloudKitClient(
                    base_url="https://cloudkit.invalid", session=real_session(tmp, FakeTransport(answer)), base_params={})
                req = CKZoneChangesZoneReq(zoneID=CKZoneID(zoneName="PrimarySync"), syncToken="old")
                with self.assertRaises(Exception) as caught:
                    list(client.iter_changes(zone_req=req))
                self.assertFalse(server_mod._is_auth_error(caught.exception))
                self.assertEqual(reading_mod._is_transient_error(caught.exception), transient)

    def test_a_409_on_changes_keeps_the_token_and_the_session(self) -> None:
        for body in (json.dumps({"serverErrorCode": "TRY_AGAIN_LATER"}).encode(), b""):
            with self.subTest(body=body), tempfile.TemporaryDirectory() as tmp:
                root, out = Path(tmp), io.StringIO()
                srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache", session_dir=root / "session",
                                 out_stream=out, err_stream=io.StringIO())
                try:
                    failure = self._changes_failure((409, body))

                    def changes(**_kwargs: Any) -> Any:
                        raise failure
                    lib = SimpleNamespace(zone_id={"zoneName": "PrimarySync"},
                                          all=SimpleNamespace(_client=SimpleNamespace(iter_changes=changes)))
                    ok, _ = srv._sync_zone_incremental("PrimarySync", lib, "old", 0)
                    events = _parse_events(out)
                    self.assertTrue(ok)  # not a stale token: no crawl, and the token stays
                    self.assertFalse([e for e in events if e.get("event") == "auth_state"])
                    self.assertTrue([e for e in events if e.get("event") == "error" and e.get("code") == "network"])
                finally:
                    srv.shutdown()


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
    def test_preview_preparation_downloads_still_images_at_thumbnail_priority(self) -> None:
        for item_type, expected in (("image", ("thumb", "medium")), ("video", ("thumb_image", "medium_image"))):
            _, ext, versions = records_mod._cache_plan_for_info("asset", "preview_source", {"item_type": item_type})
            self.assertEqual(ext, "jpg")
            self.assertEqual(versions, expected)
        self.assertTrue(sharded_rel_path("preview_source", "asset", "jpg").startswith("preview-sources/"))

    def test_preview_preparation_leaves_a_thumbnail_slot_for_visible_photos(self) -> None:
        queue = Downloader.__new__(Downloader)
        queue._dl_active = collections.Counter()
        queue._dl_stale = 0
        queue._fetch_state = {}
        for n in range(downloader_mod.THUMB_DOWNLOAD_WORKERS - 1):
            queue._fetch_state[(f"active-{n}", "preview_source")] = downloader_mod._Fetch(gen=n, prio=3, active=True)
            queue._dl_active[f"active-{n}"] += 1  # running, as _start_locked has it
        queue._fetch_state[("next-preview", "preview_source")] = downloader_mod._Fetch(gen=10, prio=3)
        queue._dl_heap = [(3, 0, 10, "next-preview", "preview_source", 10)]
        self.assertIsNone(queue._pop_fetch_locked())
        queue._fetch_state[("visible", "thumb")] = downloader_mod._Fetch(gen=11, prio=1)
        heapq.heappush(queue._dl_heap, (1, 0, 11, "visible", "thumb", 11))
        self.assertEqual(queue._pop_fetch_locked(), ("visible", "thumb", 11))

    def test_a_failed_original_is_never_replaced_by_another_version(self) -> None:
        stamp = dt.datetime(2026, 12, 9, tzinfo=dt.timezone.utc)
        asked: list[str] = []

        class Broken(_FakeAsset):
            def download(self, version: str = "original"):
                asked.append(version)
                if version == "original":
                    raise RuntimeError("500 CDN error")
                return super().download(version)

        photo = Broken("edited", "PHOTO.HEIC", stamp)
        none = Broken("no-original", "OLD.HEIC", stamp, versions={"medium": {"checksum": "cs_med", "size": 24}})
        api = _FakeService({"root": _FakeLibrary("PrimarySync", [photo, none])})
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = io.StringIO()
            srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                             session_dir=root / "session", out_stream=out, err_stream=io.StringIO(),
                             service_factory=lambda *a, **kw: api,
                             load_apple_id_fn=lambda: "fixture@example.com", save_apple_id_fn=lambda _: True)
            try:
                srv._do_auth_resume("fixture@example.com")
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")
                asked.clear()
                srv._downloader.download_one("edited", "original")
                self.assertEqual(set(asked), {"original"})
                srv._downloader.download_one("no-original", "original")
                ready = [e for e in _parse_events(out) if e.get("event") == "asset_ready"]
                # Another version in its place is kept apart: under the photo's own key.
                self.assertEqual([(e["asset_id"], e["cache_key"]) for e in ready],
                                 [("no-original", "icloud|no-original")])
            finally:
                srv.shutdown()

    def test_viewer_read_ahead_never_takes_the_last_viewer_worker(self) -> None:
        queue = Downloader.__new__(Downloader)
        queue._app_here = lambda: True
        queue._dl_active = collections.Counter()
        queue._dl_stale = 0
        # A neighbour read ahead and then stepped onto: running, and now waited for.
        queue._fetch_state = {("N1", "display"): downloader_mod._Fetch(gen=1, prio=downloader_mod.PRIO_VIEWER_OR_EXPORT,
                                                                 active=True)}
        queue._dl_active["N1"] += 1  # running, as _start_locked has it
        queue._fetch_state[("N2", "display")] = downloader_mod._Fetch(gen=2, prio=downloader_mod.PRIO_BACKGROUND)
        queue._viewer_heap = [(downloader_mod.PRIO_BACKGROUND, 0, 2, "N2", "display", 2)]
        self.assertIsNone(queue._pop_fetch_locked(viewer_only=True))  # the free worker waits for a step
        del queue._fetch_state[("N1", "display")], queue._dl_active["N1"]
        self.assertEqual(queue._pop_fetch_locked(viewer_only=True), ("N2", "display", 2))

    def test_a_fetch_queued_while_the_heap_is_compacted_still_reaches_a_worker(self) -> None:
        queue = Downloader.__new__(Downloader)
        queue._app_here = lambda: True
        queue._lock = threading.Lock()
        queue._cond = threading.Condition(queue._lock)
        queue._dl_heap, queue._viewer_heap = [], []
        queue._dl_seq, queue._dl_gen = itertools.count(), itertools.count(1)
        queue._fetch_state = {}
        queue._dl_active = collections.Counter()
        queue._dl_stale = 0
        queue._on_queue_moved = lambda: None
        heap_for_tier = queue._heap_for_tier

        def compacted_meanwhile(tier: str) -> list:
            heap = heap_for_tier(tier)
            # As when another thread's cancel compacts the heaps right after this lookup.
            queue._dl_stale = downloader_mod.QUEUE_COMPACT_MIN_STALE
            queue._compact_heap_locked()
            return heap

        queue._heap_for_tier = compacted_meanwhile
        queue.queue_fetches(tier="thumb", asset_ids=["A"], priority=downloader_mod.PRIO_VIEWPORT_THUMB)
        self.assertEqual(queue._pop_fetch_locked(), ("A", "thumb", 1))

    def test_a_page_looked_up_as_the_app_leaves_queues_nothing(self) -> None:
        queue = Downloader.__new__(Downloader)
        queue._lock = threading.Lock()
        queue._cond = threading.Condition(queue._lock)
        queue._dl_heap, queue._viewer_heap = [], []
        queue._fetch_state = {}
        here = [True]
        queue._app_here = lambda: here[0]

        def lookup(ids: list[str]) -> dict[str, Any]:
            here[0] = False
            return {}

        queue._db = SimpleNamespace(lookup_assets_zone_batch=lookup)
        queue.queue_fetches(tier="thumb", asset_ids=["A"], priority=downloader_mod.PRIO_EAGER_NEWEST)
        self.assertEqual((queue._fetch_state, queue._dl_heap), ({}, []))

    def test_preview_source_is_transient_and_never_downloads_an_original(self) -> None:
        stamp = dt.datetime(2026, 12, 9, tzinfo=dt.timezone.utc)
        photo = _FakeAsset("preview-photo", "PHOTO.HEIC", stamp)
        original = _FakeAsset("original-only", "ORIGINAL.HEIC", stamp,
                              versions={"original": {"checksum": "original", "size": 9000000}})
        api = _FakeService({"root": _FakeLibrary("PrimarySync", [photo, original])})
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = io.StringIO()
            srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                             session_dir=root / "session", out_stream=out, err_stream=io.StringIO(),
                             service_factory=lambda *a, **kw: api,
                             load_apple_id_fn=lambda: "fixture@example.com", save_apple_id_fn=lambda _: True)
            try:
                srv._do_auth_resume("fixture@example.com")
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")
                srv._downloader.download_one("preview-photo", "preview_source")
                ready = [e for e in _parse_events(out) if e.get("event") == "asset_ready"
                         and e.get("tier") == "preview_source"]
                self.assertEqual(len(ready), 1)
                self.assertTrue(ready[0]["rel_path"].startswith("preview-sources/"))
                self.assertTrue((root / "cache" / ready[0]["rel_path"]).is_file())
                with srv.db._lock:
                    self.assertEqual(srv.db._conn.execute(
                        "SELECT 1 FROM cache_entries WHERE tier IN ('thumb', 'original')").fetchall(), [])
                self.assertIs(srv._downloader._heap_for_tier("preview_source"), srv._downloader._heap_for_tier("thumb"))
                srv._downloader.download_one("original-only", "preview_source")
                self.assertEqual(original.download_calls, 0)
                failed = [e for e in _parse_events(out) if e.get("event") == "asset_failed"
                          and e.get("asset_id") == "original-only"]
                self.assertEqual(len(failed), 1)
            finally:
                srv.shutdown()

    def test_crawl_movies_incremental_tombstones_and_batched_lookup_retry(self) -> None:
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
            dimensions=(None, None),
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
            {"recordName": "asset-old", "recordType": "CPLAsset", "deleted": True},
            {"recordName": "asset-added", "recordType": "CPLAsset", "deleted": False},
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

            # Every download and lookup here is the test's own: thumbnails the syncs queue would
            # race it for the one failing download and add their lookups to the count.
            srv._downloader.queue_fetches = lambda **_kwargs: None
            try:
                srv.handle_command({"id": 1, "cmd": "hello", "protocol": 1})
                srv._do_auth_resume("alice@example.com")
                srv._run_sync("incremental")

                conn = sqlite3.connect(str(db_path))
                rows = conn.execute(
                    "SELECT a.asset_id, m.item_type, a.is_favorite, a.is_deleted, m.resources_json "
                    "FROM assets a JOIN masters m ON m.master_id = a.master_id "
                    "ORDER BY a.capture_epoch_ms DESC"
                ).fetchall()
                self.assertEqual(
                    rows,
                    [
                        ("asset-new", "image", 1, 0, "{}"),
                        ("asset-old", "image", 0, 0, "{}"),
                        ("asset-vid", "video", 0, 0, "{}"),
                    ],
                )

                # Movie thumb uses thumb_image (JPEG poster), NOT video stream 'thumb'.
                srv._downloader.download_one("asset-vid", "thumb")
                events = _parse_events(out)
                vid_ready = [e for e in events if e.get("event") == "asset_ready" and e.get("asset_id") == "asset-vid"]
                self.assertTrue(vid_ready)
                self.assertEqual((cache_dir / vid_ready[-1]["rel_path"]).read_bytes(), b"BYTES:asset-vid:thumb_image")

                # Display download retries via O(1) records/lookup after first 410 expiry (never _get_photo)!
                srv._downloader.download_one("asset-new", "display")
                events = _parse_events(out)
                disp_ready = [
                    e for e in events
                    if e.get("event") == "asset_ready" and e.get("asset_id") == "asset-new" and e.get("tier") == "display"
                ]
                self.assertEqual(len(disp_ready), 1)
                self.assertEqual((cache_dir / disp_ready[0]["rel_path"]).read_bytes(), b"BYTES:asset-new:medium")
                self.assertTrue(
                    any("asset-new" in names and "M_asset-new" in names for names, _ in shared_lib.all._client.lookup_calls)
                )

                # Cancelling thumb tier does NOT cancel display tier.
                srv._downloader.cancel_fetches(tier="thumb", asset_ids=["asset-new"])
                self.assertFalse(srv._downloader.is_cancelled("asset-new", "display", 1))

                # A changed record without its fields, of an unknown master, takes the two-step batched lookup.
                shared_lib.all._client.lookup_calls.clear()
                srv._run_sync("incremental")
                self.assertEqual(shared_lib.iter_changes_called, 1)
                self.assertEqual(len(shared_lib.all._client.lookup_calls), 2)
                self.assertEqual(shared_lib.all._client.lookup_calls[0][0], ["asset-added"])
                self.assertEqual(shared_lib.all._client.lookup_calls[1][0], ["M_asset-added"])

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

    def test_fetch_assets_batch_resolves_viewport_in_single_lookup_rpc(self) -> None:
        base_dt = dt.datetime(2026, 12, 9, 12, 0, tzinfo=dt.timezone.utc)
        assets = [
            _FakeAsset(f"vp-{i:02d}", f"IMG_{i:04d}.HEIC", base_dt - dt.timedelta(minutes=i))
            for i in range(24)
        ]
        lib = _FakeLibrary("PrimarySync", assets)
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            db_path = Path(tmp) / "catalog.db"
            cache_dir = Path(tmp) / "cache"
            sess_dir = Path(tmp) / "session"
            out = io.StringIO()

            srv = SyncServer(
                db_path=db_path,
                cache_dir=cache_dir,
                session_dir=sess_dir,
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                # Seed DB directly (simulating app restart with cold in-memory _live_assets).
                rows = [records_mod._asset_to_row(a, "PrimarySync") for a in assets]
                srv.db.upsert_asset_batch(rows)
                srv._do_auth_resume("alice@example.com")

                # Request all 24 viewport tiles at once.
                srv.handle_command({
                    "cmd": "fetch_assets",
                    "tier": "thumb",
                    "priority": "high",
                    "asset_ids": [a.asset_id for a in assets],
                })

                deadline = time.monotonic() + 5.0
                while time.monotonic() < deadline:
                    ready = [e for e in _parse_events(out) if e.get("event") == "asset_ready"]
                    if len(ready) >= 24:
                        break
                    time.sleep(0.02)

                ready = [e for e in _parse_events(out) if e.get("event") == "asset_ready"]
                self.assertEqual(len(ready), 24)
                # All 24 missing assets (48 recordNames) must resolve in 1 single lookup RPC!
                self.assertEqual(len(lib.all._client.lookup_calls), 1)
                self.assertEqual(len(lib.all._client.lookup_calls[0][0]), 48)
            finally:
                srv.shutdown()

    def test_pre_auth_fetch_assets_waits_for_auth_without_emitting_asset_failed(self) -> None:
        asset = _FakeAsset(
            "preauth-1",
            "IMG_0001.HEIC",
            dt.datetime(2026, 12, 9, 15, 0, tzinfo=dt.timezone.utc),
        )
        lib = _FakeLibrary("PrimarySync", [asset])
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
                srv.db.upsert_asset_batch([records_mod._asset_to_row(asset, "PrimarySync")])
                # Enqueue BEFORE auth completes!
                srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "high", "asset_ids": ["preauth-1"]})
                time.sleep(0.25)

                # Must NOT have failed before auth!
                pre_events = _parse_events(out)
                self.assertEqual([e for e in pre_events if e.get("event") == "asset_failed"], [])

                # Now complete auth: queued worker must wake up and emit asset_ready.
                srv._do_auth_resume("alice@example.com")
                deadline = time.monotonic() + 5.0
                while time.monotonic() < deadline:
                    if any(e.get("event") == "asset_ready" and e.get("asset_id") == "preauth-1" for e in _parse_events(out)):
                        break
                    time.sleep(0.02)

                post_events = _parse_events(out)
                self.assertEqual([e for e in post_events if e.get("event") == "asset_failed"], [])
                self.assertTrue(
                    any(e.get("event") == "asset_ready" and e.get("asset_id") == "preauth-1" for e in post_events)
                )
            finally:
                srv.shutdown()

    def test_crawl_offset_resume_preserves_initial_token_and_fetches_page0_then_backfill(self) -> None:
        base_dt = dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc)
        # 10 total assets; simulate interrupted crawl at crawl_offset=6 (with CRAWL_PAGE_SIZE=2).
        assets = [
            _FakeAsset(f"c-{i:02d}", f"IMG_{i:04d}.HEIC", base_dt - dt.timedelta(minutes=i))
            for i in range(10)
        ]
        lib = _FakeLibrary("PrimarySync", assets)
        lib.current_sync_token = "tok_newer_after_interrupt"
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            db_path = Path(tmp) / "catalog.db"

            out = io.StringIO()
            srv = SyncServer(
                db_path=db_path,
                cache_dir=Path(tmp) / "cache",
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                # Seed first 6 items as already crawled, with initial_crawl_done=False, crawl_offset=6.
                srv.db.upsert_asset_batch([records_mod._asset_to_row(a, "PrimarySync") for a in assets[:6]])
                srv.db.upsert_zone_state(
                    "PrimarySync",
                    sync_token="tok_initial_pre_crawl",
                    total_remote_count=10,
                    initial_crawl_done=False,
                    crawl_offset=6,
                )

                srv._do_auth_resume("alice@example.com")
                with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 2), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 4):
                    srv._run_sync("incremental")

                # Must fetch page 0 first, then resume at the stored offset 6, starting
                # CRAWL_OVERLAP (1) rank early so the page proves it reaches the stored
                # frontier (NEVER re-fetching offsets 2..4). With 2-item pages each later
                # page adds one new rank; the final page returns only the overlap.
                fetched_offsets = [off for off, _ in lib.all.get_at_calls]
                self.assertEqual(fetched_offsets, [0, 5, 6, 7, 8, 9])

                # Initial pre-crawl sync_token MUST be preserved when initial_crawl_done finishes!
                final_state = srv.db.get_zone_state("PrimarySync")
                self.assertIsNotNone(final_state)
                assert final_state is not None
                self.assertTrue(final_state.initial_crawl_done)
                self.assertEqual(final_state.sync_token, "tok_initial_pre_crawl")
                self.assertEqual(final_state.crawl_offset, 10)
                self.assertEqual(srv.db.count_zone_assets("PrimarySync"), 10)

                # Page 0 had zero changed rows -> catalog_batch must only report the 4 genuinely new rows (6..9).
                batches = [e for e in _parse_events(out) if e.get("event") == "catalog_batch"]
                self.assertEqual(sum(b["inserted"] for b in batches), 4)
            finally:
                srv.shutdown()

    def test_upgraded_db_bootstraps_crawl_offset_from_existing_rows(self) -> None:
        base_dt = dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc)
        # 12 total assets; simulate an upgraded DB that already has 8 rows synced,
        # initial_crawl_done=0, and crawl_offset=0 (default from ALTER TABLE migration).
        assets = [
            _FakeAsset(f"u-{i:02d}", f"IMG_{i:04d}.HEIC", base_dt - dt.timedelta(minutes=i))
            for i in range(12)
        ]
        lib = _FakeLibrary("PrimarySync", assets)
        lib.current_sync_token = "tok_after_upgrade"
        fake_api = _FakeService({"root": lib})

        self.assertEqual(server_mod.MAX_LIVE_ASSET_CACHE, 200)
        self.assertEqual(server_mod.PINNED_HEAD_ASSET_LIMIT, 80)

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
                srv.db.upsert_asset_batch([records_mod._asset_to_row(a, "PrimarySync") for a in assets[:8]])
                srv.db.upsert_zone_state(
                    "PrimarySync",
                    sync_token="tok_original_pre_upgrade",
                    total_remote_count=12,
                    initial_crawl_done=False,
                    crawl_offset=0,
                )

                srv._do_auth_resume("alice@example.com")
                with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 2), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 4):
                    srv._run_sync("incremental")

                # Must fetch page 0 first, then jump straight to the 8 existing rows, one
                # rank early for the overlap check (skipping already-synced offsets 2..6!).
                fetched_offsets = [off for off, _ in lib.all.get_at_calls]
                self.assertEqual(fetched_offsets, [0, 7, 8, 9, 10, 11])

                final_state = srv.db.get_zone_state("PrimarySync")
                self.assertIsNotNone(final_state)
                assert final_state is not None
                self.assertTrue(final_state.initial_crawl_done)
                self.assertEqual(final_state.sync_token, "tok_original_pre_upgrade")
                self.assertEqual(final_state.crawl_offset, 12)
                self.assertEqual(srv.db.count_zone_assets("PrimarySync"), 12)

                batches = [e for e in _parse_events(out) if e.get("event") == "catalog_batch"]
                self.assertEqual(sum(b["inserted"] for b in batches), 4)
            finally:
                srv.shutdown()

    def test_smaller_stored_offset_jumps_to_max_existing_count_and_suppresses_noop_catalog_batch(self) -> None:
        base_dt = dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc)
        # 12 total assets; DB already has 10 rows synced, but an earlier run wrote a smaller
        # stored crawl_offset=4 (e.g. 22k vs 58k). Must jump straight to max(4, 10) - 2 = 8!
        assets = [
            _FakeAsset(f"s-{i:02d}", f"IMG_{i:04d}.HEIC", base_dt - dt.timedelta(minutes=i))
            for i in range(12)
        ]
        lib = _FakeLibrary("PrimarySync", assets)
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
                rows_10 = [records_mod._asset_to_row(a, "PrimarySync") for a in assets[:10]]
                self.assertEqual(srv.db.upsert_asset_batch(rows_10), (10, 0))
                # Identical re-upsert must report (0, 0) actual changes!
                self.assertEqual(srv.db.upsert_asset_batch(rows_10), (0, 0))

                srv.db.upsert_zone_state(
                    "PrimarySync",
                    sync_token="tok_initial_smaller_offset",
                    total_remote_count=12,
                    initial_crawl_done=False,
                    crawl_offset=4,
                )

                srv._do_auth_resume("alice@example.com")
                with (
                    patch.object(reading_mod, "CRAWL_PAGE_SIZE", 2),
                    patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 2),
                    patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0),
                ):
                    srv._run_sync("incremental")

                # Must fetch page 0, then jump straight to max(4, 10) = 10, one rank early
                # for the overlap check (skipping already-known offsets 2..8!).
                fetched_offsets = [off for off, _ in lib.all.get_at_calls]
                self.assertEqual(fetched_offsets, [0, 9, 10, 11])

                # Page 0 (0..1) and overlap rank 9 were identical -> they add nothing to any
                # catalog_batch; only the 2 genuinely new items (10..11) are reported. (F0.8b
                # coalescing sends the first change at once and the rest by the end of the sync.)
                batches = [e for e in _parse_events(out) if e.get("event") == "catalog_batch"]
                self.assertTrue(batches)
                self.assertTrue(all(b["inserted"] > 0 for b in batches), batches)
                self.assertEqual(sum(b["inserted"] for b in batches), 2)
                self.assertEqual(sum(b["deleted"] for b in batches), 0)

                # Re-running full crawl over 12 completely unchanged items must emit ZERO catalog_batch!
                out.truncate(0)
                out.seek(0)
                with (
                    patch.object(reading_mod, "CRAWL_PAGE_SIZE", 2),
                    patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 4),
                    patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0),
                ):
                    srv._run_sync("full")
                noop_batches = [e for e in _parse_events(out) if e.get("event") == "catalog_batch"]
                self.assertEqual(noop_batches, [])
            finally:
                srv.shutdown()

    def test_pinned_head_assets_not_evicted_by_backfill_crawl(self) -> None:
        base_dt = dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc)
        assets = [
            _FakeAsset(f"p-{i:02d}", f"IMG_{i:04d}.HEIC", base_dt - dt.timedelta(minutes=i))
            for i in range(12)
        ]
        lib = _FakeLibrary("PrimarySync", assets)
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=Path(tmp) / "cache",
                session_dir=Path(tmp) / "session",
                out_stream=io.StringIO(),
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                with (
                    patch.object(reading_mod, "CRAWL_PAGE_SIZE", 2),
                    patch.object(server_mod, "PINNED_HEAD_ASSET_LIMIT", 3),
                    patch.object(reading_mod, "PINNED_HEAD_ASSET_LIMIT", 3),
                    patch.object(server_mod, "MAX_LIVE_ASSET_CACHE", 4),
                ):
                    srv._run_sync("incremental")

                # _live_assets is capped at 4 (contains oldest tail items),
                # while _pinned_head_assets still retains newest head items p-00..p-02!
                self.assertLessEqual(len(srv._live_assets), 4)
                self.assertIn("p-00", srv._pinned_head_assets)
                self.assertIn("p-01", srv._pinned_head_assets)
                self.assertIn("p-02", srv._pinned_head_assets)
                self.assertIsNotNone(srv._get_cached_live_asset("p-00"))
            finally:
                srv.shutdown()

    def test_startup_sweeps_orphan_temp_files(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "cache"
            orphan_tmp = cache_dir / "thumbs" / ".chitra_orphan_123"
            orphan_tmp.parent.mkdir(parents=True, exist_ok=True)
            orphan_tmp.write_bytes(b"partial")
            kept = cache_dir / sharded_rel_path("thumb", "cs_jpg_ok", "jpg")
            kept.parent.mkdir(parents=True, exist_ok=True)
            kept.write_bytes(b"\xff\xd8\xff\xe0")

            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=cache_dir,
                session_dir=Path(tmp) / "session",
                out_stream=io.StringIO(),
                err_stream=io.StringIO(),
                load_apple_id_fn=lambda: None,
            )
            try:
                writing = cache_dir / "thumbs" / f"{PARTIAL_PREFIX}123"  # a download in flight
                writing.write_bytes(b"part")
                srv.handle_command({"id": 1, "cmd": "hello"})
                sweep = next((t for t in threading.enumerate() if t.name == "chitra-sweep"), None)
                if sweep is not None:
                    sweep.join(timeout=30)
                self.assertFalse(orphan_tmp.exists())
                self.assertTrue(kept.exists())
                self.assertTrue(writing.exists())
            finally:
                srv.shutdown()

    def test_download_guards_video_ftyp_no_original_thumb_fallback_and_streams_chunks(self) -> None:
        base_dt = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        mp4_in_thumb = _FakeAsset(
            "bad-mp4-thumb",
            "IMG_0010.JPG",
            base_dt,
            payload_override=b"\x00\x00\x00\x18ftypisom\x00\x00\x00\x00VIDEO",
        )
        orig_only = _FakeAsset(
            "orig-only",
            "IMG_0011.HEIC",
            base_dt,
            versions={"original": {"checksum": "cs_big_orig", "size": 9_000_000}},
        )
        streamed_vid = _FakeAsset(
            "stream-orig",
            "IMG_0012.MOV",
            base_dt,
            item_type="movie",
            streaming_chunks=[b"\x00\x00\x00\x18ftypmp42", b"CHUNK1", b"CHUNK2"],
        )
        lib = _FakeLibrary("PrimarySync", [mp4_in_thumb, orig_only, streamed_vid])
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "cache"
            out = io.StringIO()
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=cache_dir,
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")

                # 1. Refuses MP4 payload in thumb tier!
                for tier in ("thumb", "edited"):
                    srv._downloader.download_one("bad-mp4-thumb", tier)
                # 2. Refuses falling back to "original" for thumb tier!
                srv._downloader.download_one("orig-only", "thumb")
                # 3. Streams original video in chunks via iter_content()!
                srv._downloader.download_one("stream-orig", "original")

                events = _parse_events(out)
                mp4_failed = [e for e in events if e.get("event") == "asset_failed" and e.get("asset_id") == "bad-mp4-thumb"]
                self.assertEqual([e["tier"] for e in mp4_failed], ["thumb", "edited"])
                for event in mp4_failed:
                    self.assertIn("video container", event["reason"].lower())

                orig_failed = [e for e in events if e.get("event") == "asset_failed" and e.get("asset_id") == "orig-only"]
                self.assertEqual(len(orig_failed), 1)
                self.assertEqual(orig_only.download_calls, 0)

                stream_ready = [
                    e for e in events
                    if e.get("event") == "asset_ready" and e.get("asset_id") == "stream-orig" and e.get("tier") == "original"
                ]
                self.assertEqual(len(stream_ready), 1)
                self.assertEqual(
                    (cache_dir / stream_ready[0]["rel_path"]).read_bytes(),
                    b"\x00\x00\x00\x18ftypmp42CHUNK1CHUNK2",
                )
            finally:
                srv.shutdown()

    def test_sign_out_clears_api_auth_ready_cookies_keyring_and_emits_needs_login(self) -> None:
        lib = _FakeLibrary("PrimarySync", [])
        fake_api = _FakeService({"root": lib})
        cleared_keyring = []

        with tempfile.TemporaryDirectory() as tmp:
            sess_dir = Path(tmp) / "session"
            sess_dir.mkdir(parents=True, exist_ok=True)
            cookie_file = sess_dir / "aliceexamplecom.cookiejar"
            cookie_file.write_text("SECRET_COOKIE", encoding="utf-8")

            out = io.StringIO()
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=Path(tmp) / "cache",
                session_dir=sess_dir,
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
                clear_apple_id_fn=lambda: cleared_keyring.append(True) or True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                self.assertTrue(srv._auth_ready.is_set())
                self.assertIsNotNone(srv._api)

                signed_out = srv.handle_command({"cmd": "sign_out"})
                self.addCleanup(signed_out.shutdown)

                for server in (srv, signed_out):
                    self.assertIsNone(server._api)
                    self.assertFalse(server._auth_ready.is_set())
                self.assertFalse(cookie_file.exists())
                self.assertEqual(cleared_keyring, [True])
                events = _parse_events(out)
                # Protocol v2: the auth_state is followed by the capabilities it leaves.
                self.assertEqual(events[-2]["event"], "auth_state")
                self.assertEqual(events[-2]["state"], "needs_login")
                self.assertEqual(events[-1]["event"], "capabilities")
                self.assertFalse(any(v for k, v in events[-1].items() if k != "event"))
            finally:
                srv.shutdown()

    def test_ensure_libraries_serialized_by_lib_lock(self) -> None:
        discover_in_flight = 0
        max_concurrent = 0
        lock = threading.Lock()
        lib = _FakeLibrary("PrimarySync", [])
        fake_api = _FakeService({"root": lib})

        def slow_discover(_photos, _previous=None, *_):
            nonlocal discover_in_flight, max_concurrent
            with lock:
                discover_in_flight += 1
                max_concurrent = max(max_concurrent, discover_in_flight)
            time.sleep(0.05)
            with lock:
                discover_in_flight -= 1
            return {"root": lib}

        with tempfile.TemporaryDirectory() as tmp:
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=Path(tmp) / "cache",
                session_dir=Path(tmp) / "session",
                out_stream=io.StringIO(),
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                srv._discovery_thread.join(timeout=10)  # the libraries open after sign-in; start over
                srv._libraries.clear()
                with patch("chitra_sync.server._discover_libraries", side_effect=slow_discover) as mock_disc:
                    threads = [threading.Thread(target=srv._ensure_libraries) for _ in range(6)]
                    for t in threads:
                        t.start()
                    for t in threads:
                        t.join()
                    self.assertEqual(max_concurrent, 1)
                    self.assertEqual(mock_disc.call_count, 1)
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
                srv._downloader.download_one("asset-bad", "display")
                events = _parse_events(out)
                # The crawl's eager thumbnail prefetch of the same asset may fail too, on
                # a worker thread; this test is about the display download.
                failed = [
                    e for e in events
                    if e.get("event") == "asset_failed" and e.get("asset_id") == "asset-bad" and e.get("tier") == "display"
                ]
                self.assertEqual(len(failed), 1)
            finally:
                srv.shutdown()

    def test_video_and_live_photo_downloads_adjusted_videos_and_live_detection(self) -> None:
        now = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        mp4_payload = b"\x00\x00\x00\x18ftypmp42\x00\x00\x00\x00mp42isom" + b"\x00" * 64
        mov_payload = b"\x00\x00\x00\x14ftypqt  \x00\x00\x02\x00qt  " + b"\x00" * 64
        slomo_payload = b"\x00\x00\x00\x18ftypisom\x00\x00\x00\x00isom" + b"\x00" * 64

        # 1. Standard iCloud video: video tier downloads medium stream and allows MP4 ftyp header.
        vid = _FakeAsset(
            "asset-video-1",
            "CLIP_0001.MOV",
            now,
            item_type="movie",
            payload_override=mp4_payload,
        )

        # 2. Adjusted/slo-mo iCloud video: CPLAsset has rendered resVidMedRes downloadURL.
        slomo = _FakeAsset(
            "asset-slomo-1",
            "SLOMO_0002.MOV",
            now - dt.timedelta(minutes=1),
            item_type="movie",
        )
        slomo.asset_record["fields"]["adjustmentType"] = {"value": "com.apple.video.slomo"}
        slomo.asset_record["fields"]["resVidMedRes"] = {
            "value": {"downloadURL": "https://cvws.icloud-content.com/slomo-rendered.mp4"}
        }

        class _FakeSession:
            def request_raw(self, _method: str, url: str, **_kwargs):
                assert url == "https://cvws.icloud-content.com/slomo-rendered.mp4"
                return _StreamingResponse([slomo_payload])

        slomo._service = SimpleNamespace(session=_FakeSession())

        # 3. Live Photo: is_live_photo detected from master_record resOriginalVidComplRes even if
        #    asset.is_live_photo is False; video tier downloads original_video as .mov into videos/.
        live = _FakeAsset(
            "asset-live-1",
            "IMG_0003.HEIC",
            now - dt.timedelta(minutes=2),
            item_type="image",
            versions={
                "thumb": {"checksum": "cs_live_thumb", "size": 12},
                "medium": {"checksum": "cs_live_med", "size": 24},
                "original": {"checksum": "cs_live_heic", "size": 36},
                "original_video": {"checksum": "cs_live_mov", "size": 128},
                "medium_video": {"checksum": "cs_live_mov_med", "size": 64},
            },
            payload_override=mov_payload,
        )
        live.is_live_photo = False
        live.master_record = {
            "fields": {
                "resOriginalVidComplRes": {"value": {"downloadURL": "https://cvws.icloud-content.com/live.mov"}}
            }
        }

        # 4. Plain still photo with no companion video: video tier emits asset_failed.
        still = _FakeAsset(
            "asset-still-1",
            "IMG_0004.JPG",
            now - dt.timedelta(minutes=3),
            item_type="image",
        )
        still.is_live_photo = False

        lib = _FakeLibrary("PrimarySync", [vid, slomo, live, still])
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "cache"
            db_path = Path(tmp) / "catalog.db"
            out = io.StringIO()
            srv = SyncServer(
                db_path=db_path,
                cache_dir=cache_dir,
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

                conn = sqlite3.connect(db_path)
                live_flag = conn.execute(
                    "SELECT is_live_photo FROM assets WHERE asset_id = 'asset-live-1'"
                ).fetchone()[0]
                self.assertEqual(live_flag, 1)

                # Regular video download.
                srv._downloader.download_one("asset-video-1", "video")
                # Adjusted slo-mo video prefers CPLAsset rendered derivative (no master download).
                slomo_calls_before = slomo.download_calls
                srv._downloader.download_one("asset-slomo-1", "video")
                # Live Photo companion video downloads into videos/*.mov.
                srv._downloader.download_one("asset-live-1", "video")
                # Plain still photo has no video resource -> asset_failed.
                srv._downloader.download_one("asset-still-1", "video")

                events = _parse_events(out)
                ready_by_id = {
                    e["asset_id"]: e
                    for e in events
                    if e.get("event") == "asset_ready" and e.get("tier") == "video"
                }
                self.assertIn("asset-video-1", ready_by_id)
                self.assertTrue(ready_by_id["asset-video-1"]["rel_path"].startswith("videos/"))
                self.assertEqual((cache_dir / ready_by_id["asset-video-1"]["rel_path"]).read_bytes(), mp4_payload)

                self.assertIn("asset-slomo-1", ready_by_id)
                self.assertEqual((cache_dir / ready_by_id["asset-slomo-1"]["rel_path"]).read_bytes(), slomo_payload)
                self.assertEqual(slomo.download_calls, slomo_calls_before)

                self.assertIn("asset-live-1", ready_by_id)
                self.assertTrue(ready_by_id["asset-live-1"]["rel_path"].endswith(".mov"))
                self.assertEqual((cache_dir / ready_by_id["asset-live-1"]["rel_path"]).read_bytes(), mov_payload)

                still_failed = [
                    e for e in events
                    if e.get("event") == "asset_failed"
                    and e.get("asset_id") == "asset-still-1"
                    and e.get("tier") == "video"
                ]
                self.assertEqual(len(still_failed), 1)
                conn.close()
            finally:
                srv.shutdown()

    def test_viewer_preempts_thumb_backlog_and_cancelled_thumbs_are_pruned(self) -> None:
        now = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        old_thumbs = [
            _FakeAsset(f"thumb-{i:03d}", f"IMG_{i:03d}.JPG", now - dt.timedelta(days=500 + i))
            for i in range(40)
        ]
        target_vid = _FakeAsset(
            "old-video-target",
            "OLD_CLIP.MOV",
            now - dt.timedelta(days=900),
            item_type="movie",
        )
        orig_download = target_vid.download

        def _vid_download(version: str = "original"):
            if version in ("medium", "original", "thumb"):
                return _StreamingResponse([b"\x00\x00\x00\x18ftypmp42" + b"X" * 1024, b"Y" * 1024])
            return orig_download(version)

        target_vid.download = _vid_download  # type: ignore[method-assign]
        lib = _FakeLibrary("PrimarySync", [*old_thumbs, target_vid])
        fake_api = _FakeService({"root": lib})

        # Seed DB cold (nothing in _live_assets or _pinned_head_assets).
        with tempfile.TemporaryDirectory() as tmp:
            db_path = Path(tmp) / "catalog.db"
            cache_dir = Path(tmp) / "cache"
            out = io.StringIO()
            srv = SyncServer(
                db_path=db_path,
                cache_dir=cache_dir,
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                # Insert all rows directly in DB without populating in-memory _live_assets.
                from chitra_sync.records import _asset_to_row
                srv.db.upsert_asset_batch([_asset_to_row(a, "PrimarySync") for a in [*old_thumbs, target_vid]])

                # Pause auth briefly to enqueue 40 thumbs, cancel 35 of them, and enqueue viewer video + display.
                srv._auth_ready.clear()
                srv.handle_command({
                    "cmd": "fetch_assets",
                    "tier": "thumb",
                    "asset_ids": [a.asset_id for a in old_thumbs],
                    "priority": "normal",
                })
                cancelled_ids = [a.asset_id for a in old_thumbs[:35]]
                srv.handle_command({
                    "cmd": "cancel_fetches",
                    "tier": "thumb",
                    "asset_ids": cancelled_ids,
                })
                # Cancelled thumbnails must already be dropped from the resolver's queue head.
                pending_ids = set(srv._downloader.queue_head_ids(100))
                self.assertTrue(pending_ids.isdisjoint(set(cancelled_ids)))

                # Enqueue high-priority viewer video + display for an older asset.
                srv.handle_command({
                    "cmd": "fetch_assets",
                    "tier": "video",
                    "asset_ids": ["old-video-target"],
                    "priority": "high",
                })
                srv.handle_command({
                    "cmd": "fetch_assets",
                    "tier": "display",
                    "asset_ids": ["old-video-target"],
                    "priority": "high",
                })
                srv._auth_ready.set()

                deadline = time.monotonic() + 5.0
                ready_tiers: set[str] = set()
                while time.monotonic() < deadline and ready_tiers != {"video", "display"}:
                    for e in _parse_events(out):
                        if e.get("event") == "asset_ready" and e.get("asset_id") == "old-video-target":
                            ready_tiers.add(e["tier"])
                    if ready_tiers != {"video", "display"}:
                        time.sleep(0.02)

                self.assertEqual(ready_tiers, {"video", "display"})
                # Cancelled thumbnails must never have been looked up in CloudKit.
                looked_up = {
                    rn
                    for names, _ in lib.all._client.lookup_calls
                    for rn in names
                }
                self.assertTrue(looked_up.isdisjoint(set(cancelled_ids)))
            finally:
                srv.shutdown()

    def test_expired_download_url_retries_via_lookup_without_expiring_session(self) -> None:
        for status in (401, 403, 410):
            with self.subTest(status=status):
                self._check_expired_download_url(status)

    def _check_expired_download_url(self, status: int) -> None:
        now = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        mp4_payload = b"\x00\x00\x00\x18ftypmp42\x00\x00\x00\x00mp42isom" + b"\x00" * 64
        vid = _FakeAsset("asset-cdn-403", "EXPIRING.MOV", now, item_type="movie")
        vid.download_url = lambda _v: "https://cvws.icloud-content.com/signed-url"

        lib = _FakeLibrary("PrimarySync", [vid])
        fake_api = _FakeService({"root": lib})

        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "cache"
            out = io.StringIO()
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=cache_dir,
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
                # Wait briefly for any eager thumb fetch triggered by sync, then reset counters.
                time.sleep(0.1)
                lib.all._client.lookup_calls.clear()
                transport = FakeTransport((status, b"denied"), (200, mp4_payload))
                vid._service = SimpleNamespace(session=real_session(tmp, transport))

                srv._downloader.download_one("asset-cdn-403", "video")
                events = _parse_events(out)

                # Must NOT emit session_expired or clear _auth_ready!
                self.assertTrue(srv._auth_ready.is_set())
                self.assertFalse(
                    any(e.get("event") == "auth_state" and e.get("state") == "session_expired" for e in events)
                )
                # Must have refreshed URL via CloudKit records/lookup and succeeded on attempt 2.
                self.assertEqual([r.status_code for r in transport.responses], [status, 200])
                self.assertTrue(transport.responses[0].raw.closed)
                self.assertTrue(
                    any("asset-cdn-403" in names for names, _ in lib.all._client.lookup_calls)
                )
                ready = [
                    e for e in events
                    if e.get("event") == "asset_ready"
                    and e.get("asset_id") == "asset-cdn-403"
                    and e.get("tier") == "video"
                ]
                self.assertEqual(len(ready), 1)
                self.assertEqual((cache_dir / ready[0]["rel_path"]).read_bytes(), mp4_payload)
            finally:
                srv.shutdown()

    def test_download_network_errors_keep_the_session(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            session = real_session(tmp, FakeTransport(requests.ConnectionError("offline"), (503, b"")))
            srv = SyncServer.__new__(SyncServer)
            service = SimpleNamespace(session=session)
            with self.assertRaises(PyiCloudConnectionException) as offline:
                srv._open_url_download_service(service, "https://cvws.icloud-content.com/a")
            self.assertFalse(server_mod._is_auth_error(offline.exception))
            with self.assertRaisesRegex(RuntimeError, "HTTP 503"):
                srv._open_url_download_service(service, "https://cvws.icloud-content.com/a")
        cut_short = requests.exceptions.ChunkedEncodingError("IncompleteRead(4014 bytes read, 10 more expected)")
        self.assertFalse(server_mod._is_auth_error(cut_short))

    def test_asset_download_rejects_http_untrusted_hosts_and_unsafe_redirects(self) -> None:
        srv = SyncServer.__new__(SyncServer)
        called: list[str] = []

        class _StubSession:
            def __init__(self, responses):
                self._responses = list(responses)

            def request_raw(self, _method: str, url: str, **kwargs):
                called.append(url)
                self.last_kwargs = kwargs
                return self._responses.pop(0)

        for bad in (
            "http://cvws.icloud-content.com/plain.jpg",
            "https://evil.example.com/steal.jpg",
            "https://127.0.0.1/local.jpg",
            "https://user:pass@cvws.icloud-content.com/a.jpg",
            "file:///etc/passwd",
        ):
            self.assertFalse(records_mod._is_safe_asset_url(bad), bad)
            session = _StubSession([])
            with self.assertRaises(ValueError):
                srv._open_url_download_service(SimpleNamespace(session=session), bad)
            self.assertEqual(called, [])

        # Downgrade or cross-host redirect must be rejected without following.
        for target in (
            "http://cvws.icloud-content.com/downgrade.jpg",
            "https://attacker.example/exfil.jpg",
        ):
            called.clear()
            redir = SimpleNamespace(status_code=302, headers={"Location": target}, close=lambda: None)
            session = _StubSession([redir])
            with self.assertRaises(ValueError):
                srv._open_url_download_service(
                    SimpleNamespace(session=session), "https://cvws.icloud-content.com/start.jpg"
                )
            self.assertEqual(called, ["https://cvws.icloud-content.com/start.jpg"])
            self.assertFalse(session.last_kwargs.get("allow_redirects"))

        # Valid HTTPS redirect to another Apple CDN host succeeds.
        called.clear()
        redir = SimpleNamespace(
            status_code=302,
            headers={"Location": "https://p12-sharedstreams.icloud.com/final.jpg"},
            close=lambda: None,
        )
        ok = SimpleNamespace(status_code=200, headers={}, close=lambda: None)
        session = _StubSession([redir, ok])
        got = srv._open_url_download_service(
            SimpleNamespace(session=session), "https://cvws.icloud-content.com/start.jpg"
        )
        self.assertIs(got, ok)
        self.assertEqual(
            called,
            [
                "https://cvws.icloud-content.com/start.jpg",
                "https://p12-sharedstreams.icloud.com/final.jpg",
            ],
        )

    def test_location_extraction_from_fields_bplist_and_invalid_values(self) -> None:
        import base64
        import plistlib

        # Direct latitude/longitude fields
        rec_direct = {"fields": {"locationLatitude": {"value": 37.7749}, "locationLongitude": {"value": -122.4194}}}
        self.assertEqual(records_mod._extract_location(rec_direct, None), (37.7749, -122.4194))

        # Apple NSKeyedArchiver bplist00 CLLocation in locationEnc
        archived = {
            "$archiver": "NSKeyedArchiver",
            "$version": 100000,
            "$objects": [
                "$null",
                {
                    "kCLLocationCodingKeyCoordinateLatitude": 35.6762,
                    "kCLLocationCodingKeyCoordinateLongitude": 139.6503,
                },
            ],
        }
        bplist_b64 = base64.b64encode(plistlib.dumps(archived, fmt=plistlib.FMT_BINARY)).decode("ascii")
        rec_bplist = {"fields": {"locationEnc": {"value": bplist_b64}}}
        lat, lon = records_mod._extract_location(rec_bplist, None)
        assert lat is not None and lon is not None
        self.assertAlmostEqual(lat, 35.6762, places=4)
        self.assertAlmostEqual(lon, 139.6503, places=4)

        # Zero sentinel, out-of-range, and corrupt bytes return (None, None)
        self.assertEqual(
            records_mod._extract_location(
                {"fields": {"locationLatitude": {"value": 0.0}, "locationLongitude": {"value": 0.0}}}, None
            ),
            (None, None),
        )
        self.assertEqual(
            records_mod._extract_location(
                {"fields": {"locationLatitude": {"value": 999.0}, "locationLongitude": {"value": 10.0}}}, None
            ),
            (None, None),
        )
        self.assertEqual(
            records_mod._extract_location({"fields": {"locationEnc": {"value": "!!!not-valid-bplist!!!"}}}, None),
            (None, None),
        )

    def test_first_sync_publishes_all_album_titles_before_any_photo_crawl(self) -> None:
        import base64

        now = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
        personal = _FakeAsset("personal-photo", "PERSONAL.JPG", now)
        shared = _FakeAsset("shared-photo", "SHARED.JPG", now)
        stream = _FakeAsset("stream-photo", "STREAM.JPG", now)
        calls: list[str] = []
        discovery_phases: list[str | None] = []
        snapshots: list[tuple[list, int]] = []

        class UserLibrary(_FakeLibrary):
            def _fetch_album_records(self):
                calls.append("user-list")
                progress = [e for e in _parse_events(out) if e.get("event") == "sync_progress"]
                discovery_phases.append(progress[-1]["phase"] if progress else None)
                return [
                    {"recordName": aid, "fields": {
                        "albumNameEnc": {"value": base64.b64encode(title.encode()).decode()},
                        "albumType": {"value": kind}, "parentId": {"value": parent},
                    }}
                    for aid, title, kind, parent in (
                        ("folder", "Trips", reading_mod.AlbumTypeEnum.FOLDER.value, "----Root-Folder----"),
                        ("album", "Winter", reading_mod.AlbumTypeEnum.ALBUM.value, "folder"),
                    )
                ]

            def _convert_record_to_album(self, rec):
                if rec["recordName"] == "album":
                    return UserAlbum()
                return None

        class UserAlbum:
            def _get_photos_at(self, offset, direction, page_size):
                record_album_state()
                calls.append("user-members")
                return [personal][offset:offset + page_size]

        class StreamAlbum:
            id = "stream"
            name = "Friends"
            _album_ctag = "tag-1"
            sharing_type = "owned"

            def _get_photos_at(self, offset, direction, page_size):
                record_album_state()
                calls.append("stream-members")
                return [stream][offset:offset + page_size]

        class PhotoStreamLibrary:
            def refresh_albums(self):
                calls.append("shared-list")
                progress = [e for e in _parse_events(out) if e.get("event") == "sync_progress"]
                discovery_phases.append(progress[-1]["phase"] if progress else None)
                return [StreamAlbum()]

        primary = UserLibrary("PrimarySync", [personal])
        shared_lib = _FakeLibrary("SharedSync-fixture", [shared])
        shared_lib.scope = "shared-library"
        # Shared Library may be discovered before the personal library.
        api = _FakeService({"shared": shared_lib, "primary": primary})
        api.photos._shared_library = PhotoStreamLibrary()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = io.StringIO()
            srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                             session_dir=root / "session", out_stream=out, err_stream=io.StringIO(),
                             service_factory=lambda *a, **kw: api,
                             load_apple_id_fn=lambda: "fixture@example.com", save_apple_id_fn=lambda _: True)
            conn = sqlite3.connect(root / "catalog.db")

            def record_album_state():
                # Record intermediate state outside the sidecar's exception handlers.
                snapshots.append((conn.execute(
                    "SELECT source_id, album_id, title, parent_id, kind FROM albums "
                    "WHERE is_deleted = 0 ORDER BY source_id, album_id").fetchall(),
                    sum(e.get("event") == "albums_updated" for e in _parse_events(out))))

            def page_callback(original):
                def page(offset, direction, page_size):
                    record_album_state()
                    calls.append("photo-page")
                    return original(offset, direction, page_size)
                return page

            try:
                srv._do_auth_resume("fixture@example.com")
                with patch.object(primary.all, "_get_photos_at", page_callback(primary.all._get_photos_at)), \
                     patch.object(shared_lib.all, "_get_photos_at", page_callback(shared_lib.all._get_photos_at)), \
                     patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")
                self.assertEqual(discovery_phases, ["albums", "albums"])
                self.assertTrue(snapshots)
                for titles, notifications in snapshots:
                    self.assertEqual(titles, [
                        ("icloud", "album", "Winter", "folder", "album"),
                        ("icloud", "folder", "Trips", "", "folder"),
                        ("icloud_shared", "stream", "Friends", "", "shared"),
                    ])
                    self.assertGreaterEqual(notifications, 2)
                self.assertEqual(calls.count("user-list"), 1)
                self.assertEqual(calls.count("shared-list"), 1)
                self.assertLess(calls.index("shared-list"), calls.index("photo-page"))
                self.assertLess(calls.index("photo-page"), calls.index("user-members"))
                self.assertLess(calls.index("photo-page"), calls.index("stream-members"))
                self.assertEqual(conn.execute(
                    "SELECT source_id, asset_id FROM assets ORDER BY source_id, asset_id").fetchall(), [
                        ("icloud", "personal-photo"), ("icloud", "shared-photo"),
                        ("icloud_shared", "stream-photo"),
                    ])
                self.assertEqual(conn.execute(
                    "SELECT source_id, album_id, asset_id FROM album_assets ORDER BY source_id").fetchall(), [
                        ("icloud", "album", "personal-photo"),
                        ("icloud_shared", "stream", "stream-photo"),
                    ])
                self.assertEqual([e for e in _parse_events(out) if e.get("event") == "sync_progress"][-1]["phase"], "idle")
            finally:
                conn.close()
                srv.shutdown()

    def test_album_discovery_failure_or_pause_preserves_cache_and_recovers(self) -> None:
        import base64
        from chitra_sync.db import AlbumMemberRow, AlbumRow

        now = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
        photo = _FakeAsset("photo", "PHOTO.JPG", now)
        for shared in (False, True):
            for failure in ("network", "pause", "auth"):
                with self.subTest(shared=shared, failure=failure), tempfile.TemporaryDirectory() as tmp:
                    broken = True
                    listing_calls = []

                    def listing():
                        listing_calls.append(1)
                        yield SimpleNamespace(id="new", name="New album", photos=[photo], _album_ctag="new-tag",
                                              sharing_type="owned")
                        if broken:
                            if failure == "pause":
                                srv._sync_cancel.set()
                            elif failure == "auth":
                                raise reading_mod.PyiCloudAuthRequiredException("fixture@example.com", requests.Response())
                            else:
                                raise requests.ConnectionError("Synthetic listing failure")

                    class UserLibrary(_FakeLibrary):
                        def _fetch_album_records(self):
                            for album in listing():
                                yield {"recordName": album.id, "fields": {
                                    "albumNameEnc": {"value": base64.b64encode(album.name.encode()).decode()},
                                    "albumType": {"value": 0},
                                }}

                        def _convert_record_to_album(self, rec):
                            return SimpleNamespace(photos=[photo])

                    class PhotoStreamLibrary:
                        def refresh_albums(self):
                            return listing()

                    primary = _FakeLibrary("PrimarySync", [photo]) if shared else UserLibrary("PrimarySync", [photo])
                    api = _FakeService({"primary": primary})
                    if shared:
                        api.photos._shared_library = PhotoStreamLibrary()
                    root = Path(tmp)
                    out = io.StringIO()
                    srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                                     session_dir=root / "session", out_stream=out, err_stream=io.StringIO(),
                                     service_factory=lambda *a, **kw: api,
                                     load_apple_id_fn=lambda: "fixture@example.com", save_apple_id_fn=lambda _: True)
                    source = "icloud_shared" if shared else "icloud"
                    zone = "SharedStream:cached" if shared else "PrimarySync"
                    conn = sqlite3.connect(root / "catalog.db")
                    try:
                        srv._do_auth_resume("fixture@example.com")
                        if shared:
                            srv.db.ensure_shared_albums_source()
                        srv.db.sync_albums_metadata(source, [AlbumRow(
                            source_id=source, album_id="cached", zone_name=zone,
                            kind="shared" if shared else "album", title="Cached album", sync_tag="old-tag")])
                        srv.db.replace_album_members(source, "cached", [AlbumMemberRow(asset_id="cached-photo", position=0)])
                        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                            srv._run_sync("incremental")
                        self.assertEqual(len(listing_calls), 1)
                        self.assertEqual(conn.execute(
                            "SELECT album_id, title FROM albums WHERE source_id = ? AND is_deleted = 0", (source,)
                        ).fetchall(), [("cached", "Cached album")])
                        self.assertEqual(conn.execute(
                            "SELECT asset_id FROM album_assets WHERE source_id = ?", (source,)
                        ).fetchall(), [("cached-photo",)])
                        sentinel = reading_mod.SHARED_STREAM_SYNC_SENTINEL if shared else reading_mod.USER_ALBUMS_SYNC_SENTINEL
                        state = srv.db.get_zone_state(sentinel, source_id=source)
                        self.assertTrue(state is None or not state.initial_crawl_done)
                        self.assertEqual([e for e in _parse_events(out) if e.get("event") == "sync_progress"][-1]["phase"], "idle")
                        # Non-auth listing failures must not prevent library metadata loading.
                        if failure == "network":
                            self.assertIsNotNone(srv.db.lookup_asset_zone("photo"))
                        else:
                            self.assertEqual(primary.all.get_at_calls, [])
                        if failure == "auth":
                            self.assertFalse(srv._auth_ready.is_set())
                            self.assertTrue(any(e.get("state") == "session_expired" for e in _parse_events(out)))
                        broken = False
                        srv._sync_cancel.clear()
                        if failure == "auth":
                            srv._do_auth_resume("fixture@example.com")
                        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                            srv._run_sync("incremental")
                        self.assertEqual(len(listing_calls), 2)
                        self.assertEqual(conn.execute(
                            "SELECT album_id, title FROM albums WHERE source_id = ? AND is_deleted = 0", (source,)
                        ).fetchall(), [("new", "New album")])
                        self.assertEqual(conn.execute(
                            "SELECT album_id, asset_id FROM album_assets WHERE source_id = ?", (source,)
                        ).fetchall(), [("new", "photo")])
                        self.assertTrue(srv.db.get_zone_state(sentinel, source_id=source).initial_crawl_done)
                        self.assertEqual([e for e in _parse_events(out) if e.get("event") == "sync_progress"][-1]["phase"], "idle")
                    finally:
                        conn.close()
                        srv.shutdown()

    def test_sync_user_albums_folders_shared_albums_and_locations(self) -> None:
        import base64
        import sqlite3

        now = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        sf_photo = _FakeAsset("a-sf", "SF.JPG", now)
        sf_photo.asset_record["fields"]["locationLatitude"] = {"value": 37.7749}
        sf_photo.asset_record["fields"]["locationLongitude"] = {"value": -122.4194}
        kyoto_photo = _FakeAsset("a-kyoto", "KYOTO.JPG", now - dt.timedelta(days=1))
        kyoto_photo.asset_record["fields"]["locationLatitude"] = {"value": 35.0116}
        kyoto_photo.asset_record["fields"]["locationLongitude"] = {"value": 135.7681}

        class _FakeUserAlbum:
            def __init__(self, rec_id: str, name: str, assets: list[Any], parent_id: str | None = None) -> None:
                self.id = rec_id
                self.name = name
                self.parent_id = parent_id
                self.photos = list(assets)

            def _get_photos_at(self, offset: int, _direction: Any, page_size: int):
                return self.photos[offset : offset + page_size]

        class _FakeAlbumLibrary(_FakeLibrary):
            def __init__(self, zone_name: str, assets: list[Any]) -> None:
                super().__init__(zone_name, assets)
                self._album_records: list[dict[str, Any]] = []
                self._album_members: dict[str, list[Any]] = {}
                orig_lookup = self.all._client.lookup

                def _lookup_with_fields(*, record_names: list[str], zone_id: CKZoneIDReq, desired_keys=None):
                    resp = orig_lookup(record_names=record_names, zone_id=zone_id, desired_keys=desired_keys)
                    for rec in resp.records:
                        a = self.all._by_id.get(rec.recordName)
                        if a is not None and rec.recordType == "CPLAsset":
                            rec.fields = a.asset_record.get("fields", {})
                    return resp

                self.all._client.lookup = _lookup_with_fields

            def _fetch_album_records(self) -> list[dict[str, Any]]:
                return list(self._album_records)

            def _convert_record_to_album(self, rec: dict[str, Any]):
                rid = rec["recordName"]
                name = base64.b64decode(rec["fields"]["albumNameEnc"]["value"]).decode("utf-8")
                return _FakeUserAlbum(rid, name, self._album_members.get(rid, []), rec["fields"].get("parentId", {}).get("value"))

        class _FakeSharedAlbum:
            def __init__(self, guid: str, name: str, ctag: str, assets: list[Any]) -> None:
                self.id = guid
                self.name = name
                self._album_ctag = ctag
                self.sharing_type = "owned"
                self.assets = list(assets)
                self.crawl_calls = 0

            def _get_photos_at(self, offset: int, _direction: Any, page_size: int):
                if offset == 0:
                    self.crawl_calls += 1
                return self.assets[offset : offset + page_size]

        class PhotoStreamLibrary:
            def __init__(self, albums: list[_FakeSharedAlbum]) -> None:
                self.albums = list(albums)

            def refresh_albums(self):
                return list(self.albums)

        def _make_album_rec(rec_id: str, title: str, atype: int = 0, parent_id: str | None = None, pos: int = 0):
            fields: dict[str, Any] = {
                "albumNameEnc": {"value": base64.b64encode(title.encode("utf-8")).decode("ascii")},
                "albumType": {"value": atype},
                "position": {"value": pos},
                "sortAscending": {"value": 1},
            }
            if parent_id:
                fields["parentId"] = {"value": parent_id}
            return {"recordName": rec_id, "recordChangeTag": "t1", "fields": fields}

        lib = _FakeAlbumLibrary("PrimarySync", [sf_photo, kyoto_photo])
        lib._album_records = [
            _make_album_rec("----Root-Folder----", "Root", atype=3, pos=0),
            _make_album_rec("folder-trips", "Trips", atype=3, parent_id="----Root-Folder----", pos=1),
            _make_album_rec("alb-japan", "Japan 2025", atype=0, parent_id="folder-trips", pos=2),
            _make_album_rec("alb-favs-smart", "Smart", atype=6, pos=3),
        ]
        lib._album_members["alb-japan"] = [kyoto_photo]

        shared_asset = _FakeAsset("shared-p1", "HIKE.JPG", now - dt.timedelta(days=2), payload_override=b"\xff\xd8\xff\xe0SHAREDJPG")
        shared_alb = _FakeSharedAlbum("guid-hike", "Weekend Hike", "ctag-v1", [shared_asset])
        shared_lib = PhotoStreamLibrary([shared_alb])

        fake_api = _FakeService({"root": lib})
        fake_api.photos._shared_library = shared_lib

        with tempfile.TemporaryDirectory() as tmp:
            db_path = Path(tmp) / "catalog.db"
            cache_dir = Path(tmp) / "cache"
            out = io.StringIO()
            srv = SyncServer(
                db_path=db_path,
                cache_dir=cache_dir,
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")

                conn = sqlite3.connect(str(db_path))
                # 1. GPS coordinates saved on assets
                coords = dict(
                    conn.execute("SELECT asset_id, latitude || ',' || longitude FROM assets WHERE source_id = 'icloud'").fetchall()
                )
                self.assertEqual(coords["a-sf"], "37.7749,-122.4194")
                self.assertEqual(coords["a-kyoto"], "35.0116,135.7681")

                # 2. User albums & folder synced (smart album & root sentinel excluded)
                user_albums = conn.execute(
                    "SELECT album_id, kind, title, parent_id, item_count, cover_asset_id "
                    "FROM albums WHERE source_id = 'icloud' AND is_deleted = 0 ORDER BY album_id"
                ).fetchall()
                self.assertEqual(
                    user_albums,
                    [
                        ("alb-japan", "album", "Japan 2025", "folder-trips", 1, "a-kyoto"),
                        ("folder-trips", "folder", "Trips", "", 0, ""),
                    ],
                )
                members = conn.execute(
                    "SELECT asset_id FROM album_assets WHERE source_id = 'icloud' AND album_id = 'alb-japan'"
                ).fetchall()
                self.assertEqual(members, [("a-kyoto",)])

                # 3. Shared Album synced into icloud_shared (isolated from icloud library)
                shared_rows = conn.execute(
                    "SELECT album_id, kind, title, item_count, cover_asset_id, sync_tag "
                    "FROM albums WHERE source_id = 'icloud_shared' AND is_deleted = 0"
                ).fetchall()
                self.assertEqual(shared_rows, [("guid-hike", "shared", "Weekend Hike", 1, "shared-p1", "ctag-v1")])
                self.assertEqual(shared_alb.crawl_calls, 1)

                # 4. Shared Album asset downloads cleanly via PhotoStreamLibrary with source_id='icloud_shared'
                srv._downloader.download_one("shared-p1", "thumb")
                events = _parse_events(out)
                self.assertTrue(any(e.get("event") == "albums_updated" for e in events))
                shared_ready = [
                    e for e in events
                    if e.get("event") == "asset_ready" and e.get("asset_id") == "shared-p1"
                ]
                self.assertGreaterEqual(len(shared_ready), 1)
                self.assertEqual(shared_ready[0]["source_id"], "icloud_shared")
                self.assertEqual((cache_dir / shared_ready[0]["rel_path"]).read_bytes(), b"\xff\xd8\xff\xe0SHAREDJPG")

                # 5. Incremental sync skips unchanged shared album (same ctag), and handles
                #    CPLAlbum change events without creating asset tombstones.
                lib._album_records.append(_make_album_rec("alb-sf", "San Francisco", atype=0, pos=4))
                lib._album_members["alb-sf"] = [sf_photo]
                lib._changes = [
                    {"recordName": "alb-sf", "recordType": "CPLAlbum"},
                ]
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")
                self.assertEqual(shared_alb.crawl_calls, 1)  # unchanged ctag skipped!

                def active_albums() -> set[str]:
                    return {r[0] for r in conn.execute(
                        "SELECT album_id FROM albums WHERE source_id = 'icloud' AND is_deleted = 0")}

                def photos() -> list[tuple[str, int]]:
                    return conn.execute(
                        "SELECT asset_id, is_deleted FROM assets WHERE source_id = 'icloud' ORDER BY asset_id").fetchall()

                self.assertEqual(active_albums(), {"folder-trips", "alb-japan", "alb-sf"})

                # 5b. A photo removed from an album, then an album deleted: pyicloud reports both
                #     as deletions without a record type. The photos themselves stay.
                for gone, remove in (
                    ("a-kyoto-IN-alb-japan", lambda: lib._album_members["alb-japan"].clear()),
                    ("alb-sf", lambda: lib._album_records.pop()),
                ):
                    with self.subTest(gone=gone):
                        remove()
                        lib._changes = [{"recordName": gone, "deleted": True}]
                        srv._run_sync("incremental")
                        self.assertEqual(photos(), [("a-kyoto", 0), ("a-sf", 0)])
                        self.assertEqual(conn.execute(
                            "SELECT COUNT(*) FROM album_assets WHERE album_id = 'alb-japan'").fetchone()[0], 0)
                self.assertEqual(active_albums(), {"folder-trips", "alb-japan"})

                # 6. The crawl stored the asset's coordinates.
                lat_after, lon_after = conn.execute(
                    "SELECT latitude, longitude FROM assets WHERE source_id = 'icloud' AND asset_id = 'a-sf'"
                ).fetchone()
                self.assertAlmostEqual(lat_after, 37.7749, places=4)
                self.assertAlmostEqual(lon_after, -122.4194, places=4)
                conn.close()
            finally:
                srv.shutdown()

    def test_replacing_an_albums_members_does_not_read_the_whole_shared_library(self) -> None:
        """SQLite's own steps, not time: every album listed every Shared Library photo (#820)."""
        from chitra_sync.db import AlbumMemberRow, AssetRow, SyncDatabase

        def photo(asset_id: str, zone_name: str) -> AssetRow:
            return AssetRow(
                source_id="icloud", asset_id=asset_id, zone_name=zone_name, master_id=f"m-{asset_id}",
                filename="A.JPG", item_type="image", width=1, height=1, capture_epoch_ms=1, tz_offset_sec=0,
                local_day=20250101, added_epoch_ms=1, is_favorite=False, is_hidden=False, is_deleted=False,
                is_live_photo=False, has_adjustments=False, original_checksum="", thumb_checksum="",
                medium_checksum="", edited_checksum="", resources_meta={},
            )

        with tempfile.TemporaryDirectory() as tmp:
            db = SyncDatabase(Path(tmp) / "catalog.db")
            try:
                db.claim_library("", "alice@example.com")
                db.upsert_asset_batch([photo(f"s{n}", "SharedSync-1") for n in range(3000)]
                                      + [photo(i, "PrimarySync") for i in ("p-stays", "p-goes")])
                # "unknown" has no row in the catalog yet; "added" is one Chitra added that no listing has yet.
                db.merge_album_relations("icloud", upserts=[
                    ("alb", AlbumMemberRow(asset_id=i, position=n))
                    for n, i in enumerate(("s1", "s2999", "p-stays", "p-goes", "unknown"))], deletes=[])
                db.add_album_member("alb", "added")
                steps = 0

                def count() -> int:
                    nonlocal steps
                    steps += 100
                    return 0

                db._conn.set_progress_handler(count, 100)
                db.replace_album_members("icloud", "alb", [AlbumMemberRow(asset_id="p-stays", position=2)],
                                         only_replace_zone="PrimarySync")
                db._conn.set_progress_handler(None, 0)
                self.assertGreater(steps, 0)
                self.assertLess(steps, 2000)
                self.assertEqual(
                    [r[0] for r in db._conn.execute(
                        "SELECT asset_id FROM album_assets WHERE album_id = 'alb' ORDER BY asset_id")],
                    ["added", "p-stays", "s1", "s2999", "unknown"])
            finally:
                db.close()

    def test_album_relations_only_replace_zone_merge_and_cover_selection(self) -> None:
        from chitra_sync.db import AlbumMemberRow, AlbumRow, AssetRow, SyncDatabase

        with tempfile.TemporaryDirectory() as tmp:
            db = SyncDatabase(Path(tmp) / "catalog.db")
            try:
                db.claim_library("", "alice@example.com")
                db.upsert_asset_batch([
                    AssetRow(
                        source_id="icloud", asset_id="p-old", zone_name="PrimarySync", master_id="m1",
                        filename="OLD.JPG", item_type="image", width=100, height=100,
                        capture_epoch_ms=1_700_000_000_000, tz_offset_sec=0, local_day=20231114,
                        added_epoch_ms=1_700_000_000_000, is_favorite=False, is_hidden=False,
                        is_deleted=False, is_live_photo=False, has_adjustments=False,
                        original_checksum="o1", thumb_checksum="t1", medium_checksum="med1",
                        edited_checksum="", resources_meta={},
                    ),
                    AssetRow(
                        source_id="icloud", asset_id="s-new", zone_name="SharedSync-1", master_id="m2",
                        filename="NEW.JPG", item_type="image", width=100, height=100,
                        capture_epoch_ms=1_750_000_000_000, tz_offset_sec=0, local_day=20250615,
                        added_epoch_ms=1_750_000_000_000, is_favorite=False, is_hidden=False,
                        is_deleted=False, is_live_photo=False, has_adjustments=False,
                        original_checksum="o2", thumb_checksum="t2", medium_checksum="med2",
                        edited_checksum="", resources_meta={},
                    ),
                    AssetRow(
                        source_id="icloud", asset_id="s-key", zone_name="SharedSync-1", master_id="m3",
                        filename="KEY.JPG", item_type="image", width=100, height=100,
                        capture_epoch_ms=1_710_000_000_000, tz_offset_sec=0, local_day=20240309,
                        added_epoch_ms=1_710_000_000_000, is_favorite=False, is_hidden=False,
                        is_deleted=False, is_live_photo=False, has_adjustments=False,
                        original_checksum="o3", thumb_checksum="t3", medium_checksum="med3",
                        edited_checksum="", resources_meta={},
                    ),
                ])

                # Real modification timestamp preserved (not overwritten by 0 on subsequent sync).
                db.sync_albums_metadata("icloud", [
                    AlbumRow(
                        source_id="icloud", album_id="alb-1", zone_name="PrimarySync",
                        kind="album", title="Family", updated_epoch_ms=1_720_000_000_000,
                    )
                ])
                db.sync_albums_metadata("icloud", [
                    AlbumRow(
                        source_id="icloud", album_id="alb-1", zone_name="PrimarySync",
                        kind="album", title="Family", updated_epoch_ms=0,
                    )
                ])
                row_ts = db._conn.execute(
                    "SELECT updated_epoch_ms FROM albums WHERE source_id = 'icloud' AND album_id = 'alb-1'"
                ).fetchone()[0]
                self.assertEqual(row_ts, 1_720_000_000_000)

                # Merge SharedSync relations, then replace PrimarySync only -> SharedSync members survive!
                chg, covers = db.merge_album_relations(
                    "icloud",
                    upserts=[
                        ("alb-1", AlbumMemberRow(asset_id="s-new", position=1)),
                        ("alb-1", AlbumMemberRow(asset_id="s-key", position=2, is_key_asset=True)),
                    ],
                )
                self.assertGreater(chg, 0)
                self.assertEqual(covers["alb-1"], "s-key")  # is_key_asset wins over newer capture_epoch_ms

                _, cover_after = db.replace_album_members(
                    "icloud",
                    "alb-1",
                    [AlbumMemberRow(asset_id="p-old", position=0)],
                    only_replace_zone="PrimarySync",
                )
                self.assertEqual(cover_after, "s-key")
                self.assertEqual(db.get_album_counts("icloud")["alb-1"], 3)

                # Removing s-key promotes newest capture_epoch_ms (s-new) as album cover.
                _, covers2 = db.merge_album_relations("icloud", upserts=[], deletes=[("alb-1", "s-key")])
                self.assertEqual(covers2["alb-1"], "s-new")
                self.assertEqual(db.get_album_counts("icloud")["alb-1"], 2)

                cover_infos = db.list_album_cover_assets("icloud")
                self.assertEqual([c["asset_id"] for c in cover_infos], ["s-new"])
            finally:
                db.close()

    def test_primary_album_relations_backfill_stale_token_and_cover_recovery(self) -> None:
        from chitra_sync.db import AlbumRow

        now = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        shared_photo = _FakeAsset("sh-1", "SHARED.JPG", now)
        shared_photo2 = _FakeAsset("sh-2", "SHARED2.JPG", now - dt.timedelta(days=1))
        shared_lib = _FakeLibrary("SharedSync-1", [shared_photo, shared_photo2])
        primary_lib = _FakeLibrary("PrimarySync", [])

        post_calls: list[dict[str, Any]] = []
        responses: list[dict[str, Any]] = [
            # Page 1: upserts sh-1 and sh-2 into alb-mix
            {
                "zones": [{
                    "syncToken": "rel-tok-1",
                    "moreComing": True,
                    "records": [
                        {
                            "recordName": "sh-1-IN-alb-mix",
                            "recordType": "CPLContainerRelation",
                            "fields": {
                                "containerId": {"value": "alb-mix"},
                                "itemId": {"value": "sh-1"},
                                "position": {"value": 10},
                                "isKeyAsset": {"value": 0},
                            },
                        },
                        {
                            "recordName": "sh-2-IN-alb-mix",
                            "recordType": "CPLContainerRelation",
                            "fields": {
                                "containerId": {"value": "alb-mix"},
                                "itemId": {"value": "sh-2"},
                                "position": {"value": 20},
                                "isKeyAsset": {"value": 1},
                            },
                        },
                    ],
                }]
            },
            # Page 2: deletes sh-2 via recordName tombstone and completes
            {
                "zones": [{
                    "syncToken": "rel-tok-2",
                    "moreComing": False,
                    "records": [
                        {"recordName": "sh-2-IN-alb-mix", "deleted": True},
                    ],
                }]
            },
            # Next incremental run: stale token error -> should reset token and re-fetch cleanly
            {"zones": [{"serverErrorCode": "CHANGE_TOKEN_EXPIRED"}]},
            {
                "zones": [{
                    "syncToken": "rel-tok-3",
                    "moreComing": False,
                    "records": [
                        {
                            "recordName": "sh-1-IN-alb-mix",
                            "recordType": "CPLContainerRelation",
                            "fields": {
                                "containerId": {"value": "alb-mix"},
                                "itemId": {"value": "sh-1"},
                                "position": {"value": 10},
                            },
                        },
                    ],
                }]
            },
        ]

        class _FakeResp:
            def __init__(self, data: dict[str, Any]) -> None:
                self._data = data

            def json(self) -> dict[str, Any]:
                return self._data

        class _FakeSession:
            def post(self, url: str, *, json: dict[str, Any], headers: dict[str, str], **_kwargs: Any):
                post_calls.append(json["zones"][0])
                return _FakeResp(responses.pop(0))

        primary_lib.service = SimpleNamespace(
            session=_FakeSession(),
            service_endpoint="https://ck.example.invalid/database/1/private",
            params={"dsid": "1"},
        )
        fake_api = _FakeService({"root": primary_lib, "shared": shared_lib})

        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "cache"
            out = io.StringIO()
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=cache_dir,
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            # Relation sync itself queues new covers (sh-1) for download. Record those
            # requests instead of handing them to the background download worker; otherwise
            # the worker can cache sh-1 before the recovery check below, which then
            # correctly finds nothing missing (issue #61).
            sync_queued: list[str] = []

            def _record_sync_fetches(**kw: Any) -> None:
                sync_queued.extend(kw["asset_ids"])

            try:
                srv._do_auth_resume("alice@example.com")
                with patch.object(srv._downloader, "queue_fetches", side_effect=_record_sync_fetches):
                    with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                        srv._run_sync("incremental")

                    srv.db.sync_albums_metadata("icloud", [
                        AlbumRow(source_id="icloud", album_id="alb-mix", zone_name="PrimarySync", kind="album", title="Mixed")
                    ])
                    srv._sync_primary_album_relations("PrimarySync", primary_lib, active_album_ids={"alb-mix"})

                # Only sh-1 remains after page 2 tombstone; relation token checkpointed & done.
                self.assertEqual(srv.db.get_album_counts("icloud")["alb-mix"], 1)
                rel_state = srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY)
                self.assertIsNotNone(rel_state)
                self.assertEqual(rel_state.sync_token, "rel-tok-2")
                self.assertTrue(rel_state.initial_crawl_done)

                # Incremental sync hits CHANGE_TOKEN_EXPIRED -> retries with no syncToken and saves rel-tok-3.
                with patch.object(srv._downloader, "queue_fetches", side_effect=_record_sync_fetches):
                    srv._sync_primary_album_relations("PrimarySync", primary_lib, active_album_ids={"alb-mix"})
                self.assertEqual(post_calls[2].get("syncToken"), "rel-tok-2")
                self.assertNotIn("syncToken", post_calls[3])
                self.assertEqual(srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).sync_token, "rel-tok-3")

                # The relation sync asked for the new cover; nothing has downloaded it.
                self.assertIn("sh-1", sync_queued)
                covers = srv.db.list_album_cover_assets()
                self.assertEqual([str(c.get("asset_id")) for c in covers], ["sh-1"])
                cache_key, ext, _ = records_mod._cache_plan_for_info("sh-1", "thumb", covers[0])
                cover_path = cache_dir / sharded_rel_path("thumb", cache_key, ext)
                self.assertFalse(cover_path.exists())

                # _queue_missing_album_covers queues uncached cover and skips once cached on disk.
                queued: list[list[str]] = []
                with patch.object(srv._downloader, "queue_fetches", side_effect=lambda **kw: queued.append(list(kw["asset_ids"]))):
                    srv._queue_missing_album_covers()
                self.assertEqual(queued, [["sh-1"]])

                cover_path.parent.mkdir(parents=True, exist_ok=True)
                cover_path.write_bytes(b"\xff\xd8\xff\xd9")
                queued.clear()
                with patch.object(srv._downloader, "queue_fetches", side_effect=lambda **kw: queued.append(list(kw["asset_ids"]))):
                    srv._queue_missing_album_covers()
                self.assertEqual(queued, [])
            finally:
                srv.shutdown()

    def test_shared_album_pagination_v2_count_verify_and_cached_url_expiry_retry(self) -> None:
        from chitra_sync.db import AlbumMemberRow, AlbumRow

        now = dt.datetime(2026, 12, 9, 16, 0, tzinfo=dt.timezone.utc)
        # 5 assets where _get_photos_at returns short 2-item pages + duplicate master entry
        # to verify unique-ID offset progression and no premature truncation.
        assets = []
        for i in range(5):
            a = _FakeAsset(
                f"sa-{i}",
                f"SA_{i}.JPG",
                now - dt.timedelta(minutes=i),
                versions={
                    "thumb": {
                        "checksum": f"cs_sa_{i}",
                        "size": 100,
                        "url": f"https://cvws.icloud-content.com/stale/sa-{i}.jpg",
                    }
                },
            )
            assets.append(a)

        # Stale URLs are rejected like a lost session would be; fresh ones return a JPEG.
        transport = FakeTransport(
            lambda request: (401, b"") if "/stale/" in request.url else (200, b"\xff\xd8\xff\xe0FRESH_SHARED_JPEG"))
        cookies = tempfile.TemporaryDirectory()
        self.addCleanup(cookies.cleanup)
        fake_http_svc = SimpleNamespace(session=real_session(cookies.name, transport))
        for a in assets:
            a._service = fake_http_svc
            a.download_url = lambda v, _a=a: _a.versions.get(v, {}).get("url")

        requested_offsets: list[int] = []

        class _PagedSharedAlbum:
            def __init__(self) -> None:
                self.id = "guid-big"
                self.name = "Big Trip"
                self._album_ctag = "ctag-same"
                self.sharing_type = "owned"
                self.creation_date = now
                self.refreshed_urls = False

            def _get_len(self) -> int:
                return len(assets)

            def _get_photos_at(self, offset: int, _direction: Any, page_size: int):
                requested_offsets.append(offset)
                # Return at most 2 unique items per page (plus a duplicate of the first item)
                # so len(page) << page_size (50), exercising unique-ID offset advancement.
                chunk = assets[offset : offset + 2]
                if not chunk:
                    return []
                if self.refreshed_urls:
                    for item in chunk:
                        item.versions["thumb"]["url"] = f"https://cvws.icloud-content.com/fresh/{item.id}.jpg"
                return [chunk[0], *chunk]

        class PhotoStreamLibrary:
            def __init__(self, alb: _PagedSharedAlbum) -> None:
                self.albums = [alb]

            def refresh_albums(self):
                return list(self.albums)

        shared_alb = _PagedSharedAlbum()
        primary_lib = _FakeLibrary("PrimarySync", [])
        fake_api = _FakeService({"root": primary_lib})
        fake_api.photos._shared_library = PhotoStreamLibrary(shared_alb)

        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "cache"
            out = io.StringIO()
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=cache_dir,
                session_dir=Path(tmp) / "session",
                out_stream=out,
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                # Pre-seed truncated album (only 1 of 5 items) with matching ctag!
                srv.db.ensure_shared_albums_source()
                srv.db.sync_albums_metadata("icloud_shared", [
                    AlbumRow(source_id="icloud_shared", album_id="guid-big", zone_name="SharedStream:guid-big",
                             kind="shared", title="Big Trip", sync_tag="ctag-same")
                ])
                srv.db.replace_album_members(
                    "icloud_shared", "guid-big", [AlbumMemberRow(asset_id="sa-0", position=0)], sync_tag="ctag-same"
                )

                # SharedStream:v2 count verification detects 1 != 5 and crawls ALL 5 despite identical ctag!
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._sync_shared_albums(fake_api.photos._shared_library, mode="incremental")
                self.assertEqual(srv.db.get_album_counts("icloud_shared")["guid-big"], 5)
                self.assertEqual(srv.db.lookup_shared_album_positions("guid-big", ["sa-4"]), {"sa-4": 4})

                # Cached stale URL for sa-4 hits 401 -> evicts -> refreshes via targeted lookup -> downloads fresh JPEG!
                shared_alb.refreshed_urls = True
                requested_offsets.clear()
                srv._downloader.download_one("sa-4", "thumb")

                fetched_urls = [str(r.url) for r in transport.requests]
                self.assertTrue(srv._auth_ready.is_set())
                self.assertTrue(any("/stale/sa-4.jpg" in u for u in fetched_urls))
                self.assertTrue(any("/fresh/sa-4.jpg" in u for u in fetched_urls))
                events = _parse_events(out)
                ready = [e for e in events if e.get("event") == "asset_ready" and e.get("asset_id") == "sa-4"]
                self.assertEqual(len(ready), 1)
                self.assertEqual((cache_dir / ready[0]["rel_path"]).read_bytes(), b"\xff\xd8\xff\xe0FRESH_SHARED_JPEG")
            finally:
                srv.shutdown()

    def test_interrupted_album_crawl_preserves_members_and_resumes(self) -> None:
        from chitra_sync.db import AlbumMemberRow, AlbumRow

        base = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
        assets = [_FakeAsset(f"photo-{i}", f"{i}.JPG", base) for i in range(3)]
        for shared in (False, True):
            with self.subTest(shared=shared), tempfile.TemporaryDirectory() as tmp:
                primary = _FakeLibrary("PrimarySync", assets)
                api = _FakeService({"root": primary})
                def make_server():
                    return SyncServer(
                        db_path=Path(tmp) / "catalog.db", cache_dir=Path(tmp) / "cache",
                        session_dir=Path(tmp) / "session", out_stream=io.StringIO(), err_stream=io.StringIO(),
                        service_factory=lambda *a, **kw: api,
                        load_apple_id_fn=lambda: "alice@example.com", save_apple_id_fn=lambda _: True,
                    )
                srv = make_server()
                source = "icloud_shared" if shared else "icloud"
                zone = "SharedStream:album" if shared else "PrimarySync"

                class InterruptedAlbum:
                    id = "album"
                    name = "Trip"
                    _album_ctag = "current"
                    sharing_type = "owned"
                    creation_date = base
                    interrupt = True

                    def _get_len(self):
                        return len(assets)

                    def _get_photos_at(self, offset, _direction, _page_size):
                        if self.interrupt:
                            srv._stop_event.set()
                        return assets[offset : offset + 1]

                album = InterruptedAlbum()
                library = SimpleNamespace(albums={"album": album})
                primary.albums = library.albums
                try:
                    if shared:
                        srv.db.ensure_shared_albums_source()
                        srv.db.upsert_zone_state(
                            reading_mod.SHARED_STREAM_SYNC_SENTINEL, sync_token=None,
                            total_remote_count=1, initial_crawl_done=True, source_id=source,
                        )
                    else:
                        srv._do_auth_resume("alice@example.com")
                    srv.db.upsert_asset_batch([records_mod._asset_to_row(a, zone, source_id=source) for a in assets])
                    srv.db.sync_albums_metadata(source, [AlbumRow(
                        source_id=source, album_id="album", zone_name=zone,
                        kind="shared" if shared else "album", title="Trip",
                    )])
                    srv.db.replace_album_members(source, "album", [
                        AlbumMemberRow(asset_id="photo-2", position=0),
                    ], sync_tag="previous")

                    def sync():
                        if shared:
                            srv._sync_shared_albums(library)
                        else:
                            srv._run_sync("full" if album.interrupt else "incremental")

                    with patch.object(srv._downloader, "queue_fetches"), patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                        sync()
                        with srv.db._lock:
                            stored = srv.db._conn.execute(
                                "SELECT asset_id FROM album_assets WHERE source_id = ? AND album_id = 'album'", (source,),
                            ).fetchall()
                        self.assertEqual([r[0] for r in stored], ["photo-2"])
                        if shared:
                            self.assertEqual(srv.db.get_album_sync_tags(source)["album"], "previous")
                        srv._stop_event.clear()
                        album.interrupt = False
                        if not shared:
                            # Restart with the already-advanced library token and no
                            # new remote changes: the durable pending marker must retry.
                            srv.shutdown()
                            srv = make_server()
                            srv._do_auth_resume("alice@example.com")
                        with patch.object(srv._downloader, "queue_fetches"):
                            sync()
                    self.assertEqual(srv.db.get_album_counts(source)["album"], 3)
                    if shared:
                        self.assertEqual(srv.db.get_album_sync_tags(source)["album"], "current")
                finally:
                    srv.shutdown()

    def test_cancelled_cross_zone_album_scan_stays_pending(self) -> None:
        from chitra_sync.db import AlbumRow

        photo = _FakeAsset("primary-photo", "p.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
        with tempfile.TemporaryDirectory() as tmp:
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db", cache_dir=Path(tmp) / "cache",
                session_dir=Path(tmp) / "session", out_stream=io.StringIO(), err_stream=io.StringIO(),
            )

            class Session:
                def post(self, *args, **kwargs):
                    srv._stop_event.set()
                    return SimpleNamespace(json=lambda: {"zones": [{
                        "records": [{
                            "recordName": "shared-photo-IN-album", "recordType": "CPLContainerRelation",
                            "fields": {"itemId": {"value": "shared-photo"}, "containerId": {"value": "album"}},
                        }],
                        "syncToken": "relation-next", "moreComing": True,
                    }]})

            lib = SimpleNamespace(
                albums={"album": SimpleNamespace(id="album", name="Album", photos=[photo])},
                service=SimpleNamespace(session=Session(), service_endpoint="https://example.invalid", params={}),
                zone_id={"zoneName": "PrimarySync", "ownerRecordName": "_defaultOwner"},
            )
            try:
                srv.db.claim_library("", "alice@example.com")
                # This cursor belongs to an already known album. Discovering a
                # new album deliberately rewinds its previously unseen relations.
                srv.db.sync_albums_metadata("icloud", [AlbumRow(
                    source_id="icloud", album_id="album", zone_name="PrimarySync",
                    kind="album", title="Album",
                )])
                srv.db.upsert_zone_state(
                    reading_mod.ALBUM_RELATIONS_ZONE_KEY, sync_token="relation-old",
                    total_remote_count=1, initial_crawl_done=True,
                )
                with patch.object(srv._downloader, "queue_fetches"):
                    srv._sync_user_albums("PrimarySync", lib, has_shared_library=True)
                self.assertTrue(srv._stop_event.is_set())
                self.assertFalse(srv.db.get_zone_state(reading_mod.USER_ALBUMS_SYNC_SENTINEL).initial_crawl_done)
                self.assertEqual(srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY).sync_token, "relation-old")
            finally:
                srv.shutdown()

    def test_shared_album_cold_tail_lookup_uses_position_window_and_caches_siblings(self) -> None:
        base = dt.datetime(2026, 1, 1, 12, 0, tzinfo=dt.timezone.utc)
        fetched_urls: list[str] = []

        class _FakeResp:
            status_code = 200
            headers = {"Content-Type": "image/jpeg"}

            def iter_content(self, _chunk: int = 65536):
                yield b"\xff\xd8\xff\xe0TAIL_JPEG"

            def close(self) -> None:
                pass

        class _FakeSession:
            def request_raw(self, _method: str, url: str, **_kwargs):
                fetched_urls.append(url)
                return _FakeResp()

        svc = SimpleNamespace(session=_FakeSession())

        def _mk(i: int):
            a = _FakeAsset(
                f"sh-{i:03d}",
                f"SH{i:03d}.JPG",
                base + dt.timedelta(hours=i),
                versions={"thumb": {"checksum": f"cs_{i:03d}", "size": 20, "url": f"https://cvws.icloud-content.com/sh-{i:03d}.jpg"}},
            )
            a._service = svc
            a.download_url = lambda v, _a=a: _a.versions.get(v, {}).get("url")
            return a

        all_assets = [_mk(i) for i in range(400)]
        requested_offsets: list[int] = []

        class _LargeSharedAlbum:
            id = "guid-tail"
            name = "Tail Album"
            _album_ctag = "ctag-tail"
            sharing_type = "owned"
            creation_date = base

            def _get_len(self) -> int:
                return len(all_assets)

            def _get_photos_at(self, offset: int, _direction: Any, page_size: int):
                requested_offsets.append(offset)
                return all_assets[offset : offset + page_size * 2]

        class PhotoStreamLibrary:
            def __init__(self, alb) -> None:
                self.albums = [alb]

            def refresh_albums(self):
                return list(self.albums)

        alb = _LargeSharedAlbum()
        fake_api = _FakeService({"root": _FakeLibrary("PrimarySync", [])})
        fake_api.photos._shared_library = PhotoStreamLibrary(alb)

        with tempfile.TemporaryDirectory() as tmp:
            srv = SyncServer(
                db_path=Path(tmp) / "catalog.db",
                cache_dir=Path(tmp) / "cache",
                session_dir=Path(tmp) / "session",
                out_stream=io.StringIO(),
                err_stream=io.StringIO(),
                service_factory=lambda *a, **kw: fake_api,
                load_apple_id_fn=lambda: "alice@example.com",
                save_apple_id_fn=lambda _: True,
            )
            try:
                srv._do_auth_resume("alice@example.com")
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv._run_sync("incremental")

                # Warm URL cache from sync -> downloading newest item sh-399 needs 0 webgetassets calls.
                requested_offsets.clear()
                srv._downloader.download_one("sh-399", "thumb")
                self.assertEqual(requested_offsets, [])

                # Cold URL cache (simulated restart) -> sh-398 resolves via a single tail window
                # near offset ~388 (never offset=0), and caches sibling sh-397 for 0-call follow-up.
                with srv._state_lock:
                    srv._shared_stream_urls.clear()
                    srv._live_assets.clear()
                requested_offsets.clear()
                srv._downloader.download_one("sh-398", "thumb")
                self.assertEqual(len(requested_offsets), 1)
                self.assertGreater(requested_offsets[0], 350)

                requested_offsets.clear()
                srv._downloader.download_one("sh-397", "thumb")
                self.assertEqual(requested_offsets, [])
                self.assertTrue(any("sh-397.jpg" in u for u in fetched_urls))
            finally:
                srv.shutdown()


class SyncPauseTests(unittest.TestCase):
    """`sync_stop` (Pause Sync) ends a crawl at a checkpoint; the next `sync_start` resumes it."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        root = Path(self._tmp.name)
        base_dt = dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc)
        self.assets = [
            _FakeAsset(f"p-{i:02d}", f"IMG_{i:04d}.HEIC", base_dt - dt.timedelta(minutes=i))
            for i in range(10)
        ]
        self.lib = _FakeLibrary("PrimarySync", self.assets)
        self.out = io.StringIO()
        self.srv = SyncServer(
            db_path=root / "catalog.db",
            cache_dir=root / "cache",
            session_dir=root / "sess",
            out_stream=self.out,
            err_stream=io.StringIO(),
            service_factory=lambda *a, **kw: _FakeService({"root": self.lib}),
            load_apple_id_fn=lambda: "alice@example.com",
            save_apple_id_fn=lambda _: True,
        )
        self.srv._do_auth_resume("alice@example.com")
        self._patches = [patch.object(reading_mod, "CRAWL_PAGE_SIZE", 2),
                         patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 2)]
        for p in self._patches:
            p.start()

    def tearDown(self) -> None:
        for p in self._patches:
            p.stop()
        self.srv.shutdown()
        self._tmp.cleanup()

    def _on_page(self, at_offset: int, action) -> None:
        """Runs `action` (once) on the sync thread when the crawl fetches `at_offset`."""
        fetch = self.lib.all._get_photos_at
        fired = []

        def hooked(offset, direction, page_size):
            if offset >= at_offset and not fired:
                fired.append(offset)
                action()
            yield from fetch(offset, direction, page_size)

        self.lib.all._get_photos_at = hooked

    def _sync(self, mode: str = "incremental") -> None:
        self.srv.handle_command({"id": 2, "cmd": "sync_start", "mode": mode})
        self._join()

    def _join(self) -> None:
        thread = self.srv._sync_thread
        assert thread is not None
        thread.join(timeout=10)
        self.assertFalse(thread.is_alive())

    def _idle_count(self) -> int:
        return sum(1 for e in _parse_events(self.out)
                   if e.get("event") == "sync_progress" and e.get("phase") == "idle")

    def test_stop_pauses_the_crawl_at_a_checkpoint_and_start_resumes_it(self) -> None:
        self._on_page(4, lambda: self.srv.handle_command({"id": 3, "cmd": "sync_stop"}))
        self._sync()

        state = self.srv.db.get_zone_state("PrimarySync")
        assert state is not None
        self.assertFalse(state.initial_crawl_done)
        paused_at = self.srv.db.count_zone_assets("PrimarySync")
        self.assertGreater(paused_at, 0)
        self.assertLess(paused_at, 10)
        self.assertEqual(self._idle_count(), 1)

        # Pausing leaves downloads alone: the grid keeps loading thumbnails.
        self.srv._downloader.download_one("p-00", "thumb")
        self.assertTrue(any(e.get("event") == "asset_ready" and e.get("asset_id") == "p-00"
                            for e in _parse_events(self.out)))

        self.lib.all.get_at_calls.clear()
        self._sync()
        state = self.srv.db.get_zone_state("PrimarySync")
        assert state is not None
        self.assertTrue(state.initial_crawl_done)
        self.assertEqual(self.srv.db.count_zone_assets("PrimarySync"), 10)
        # Resumed from the checkpoint: after page 0 it never walks the paused-over pages again.
        resumed = [off for off, _ in self.lib.all.get_at_calls]
        self.assertEqual(resumed[0], 0)
        self.assertGreaterEqual(min(resumed[1:]), paused_at - 1)

    def test_start_while_a_paused_sync_winds_down_runs_right_after_it(self) -> None:
        def pause_then_resume() -> None:
            self.srv.handle_command({"id": 3, "cmd": "sync_stop"})
            self.srv.handle_command({"id": 4, "cmd": "sync_start", "mode": "incremental"})

        self._on_page(4, pause_then_resume)
        self._sync()

        state = self.srv.db.get_zone_state("PrimarySync")
        assert state is not None
        self.assertTrue(state.initial_crawl_done)
        self.assertEqual(self.srv.db.count_zone_assets("PrimarySync"), 10)
        # One for each run, and one before the new library's people are read.
        self.assertEqual(self._idle_count(), 3)

    def test_stop_drops_a_start_queued_behind_an_earlier_stop(self) -> None:
        def pause_resume_pause() -> None:
            for i, cmd in enumerate(("sync_stop", "sync_start", "sync_stop")):
                self.srv.handle_command({"id": 3 + i, "cmd": cmd})

        self._on_page(4, pause_resume_pause)
        self._sync()

        state = self.srv.db.get_zone_state("PrimarySync")
        assert state is not None
        self.assertFalse(state.initial_crawl_done)
        self.assertEqual(self._idle_count(), 1)
        self.assertFalse(self.srv._sync_running)

    def test_stop_when_idle_does_not_block_the_next_sync(self) -> None:
        self.srv.handle_command({"id": 3, "cmd": "sync_stop"})
        self._sync()
        self.assertEqual(self.srv.db.count_zone_assets("PrimarySync"), 10)


class SyncProtocolV2Tests(unittest.TestCase):
    """Sync Protocol v2 contract (docs/sync-protocol.md): hello and the capabilities event."""

    KEYS = ["canFavorite", "canHide", "canDelete", "canUpload", "canAlbums", "canSharedAlbums"]

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        root = Path(self._tmp.name)
        self.out = io.StringIO()
        # pyicloud's PhotoLibrary answers this for the real library (test_libraries.py).
        self.personal = _FakeLibrary("PrimarySync", [])
        self.personal.correlated_album_creation_available = True
        self.srv = SyncServer(
            db_path=root / "catalog.db",
            cache_dir=root / "cache",
            session_dir=root / "sess",
            out_stream=self.out,
            err_stream=io.StringIO(),
            service_factory=self._service,
            load_apple_id_fn=lambda: "alice@example.com",
            save_apple_id_fn=lambda _: True,
            clear_apple_id_fn=lambda: True,
        )

    def _service(self, *_: Any, **__: Any) -> _FakeService:
        """An account with a Personal library and Shared Albums."""
        service = _FakeService({"root": self.personal})
        service.photos._shared_library = SimpleNamespace(albums=[])
        return service

    def tearDown(self) -> None:
        self.srv.shutdown()
        self._tmp.cleanup()

    def _events(self, name: str) -> list[dict]:
        return [e for e in _parse_events(self.out) if e.get("event") == name]

    def _last_caps(self) -> dict:
        caps = self._events("capabilities")
        self.assertTrue(caps, "no capabilities event")
        return caps[-1]

    def _all(self, value: bool) -> dict:
        return {"event": "capabilities", **{k: value for k in self.KEYS}}

    def _resume(self) -> None:
        """Sign in, and let the libraries open as they do straight after."""
        self.srv._do_auth_resume("alice@example.com")
        self._discovered()

    def _discovered(self) -> None:
        thread = getattr(self.srv, "_discovery_thread", None)
        if thread is not None:
            thread.join(timeout=10)
            self.assertFalse(thread.is_alive())

    def test_hello_announces_its_version_and_a_baseline_with_everything_off(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        events = _parse_events(self.out)
        self.assertEqual(events[0], {"event": "hello", "id": 1, "protocol": 32, "ok": True,
                                     "video_streaming": True, "asset_links": True, "upload_posts": True})
        # Not signed in yet: nothing may be offered, whatever the switch says.
        self.assertEqual(events[1], self._all(False))
        self.assertEqual(list(events[1].keys())[1:], self.KEYS)

    def test_capabilities_follow_authentication_after_every_auth_state(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        self.srv._do_auth_resume("alice@example.com")
        self._discovered()  # no sync: a paused library never starts one
        events = _parse_events(self.out)
        auth = [i for i, e in enumerate(events) if e.get("event") == "auth_state"]
        self.assertEqual([events[i]["state"] for i in auth], ["authenticated"])
        # Favorites, single-asset delete and upload are implemented; hide remains off. Albums
        # wait for the Personal library to open: only it can say whether it takes a new album.
        # Shared Albums wait for the same discovery.
        self.assertEqual(events[auth[0] + 1], {**self._all(True), "canHide": False, "canAlbums": False,
                                                       "canSharedAlbums": False})
        self.assertEqual(self._last_caps(), {**self._all(True), "canHide": False})
        self.assertFalse(self.srv._sync_running)
        # Opening them again changes nothing, so says nothing.
        count = len(self._events("capabilities"))
        self.srv._ensure_libraries(force_refresh=True)
        self.assertEqual(len(self._events("capabilities")), count)

    def test_a_discovery_failure_after_sign_in_ends_the_session_as_a_sync_would(self) -> None:
        from pyicloud.exceptions import PyiCloudPCSTimeoutException

        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        for exc, state in ((PyiCloudPCSTimeoutException("adp"), "adp_blocked"),
                           (PhotosAuthError("401 Unauthorized"), "session_expired"),
                           (requests.ConnectionError("offline"), "authenticated")):
            with self.subTest(state), patch("chitra_sync.server._discover_libraries", side_effect=exc):
                self._resume()
                self.assertEqual(self._events("auth_state")[-1]["state"], state)
                caps = self._last_caps()
                self.assertFalse(caps["canAlbums"])
                self.assertEqual(caps["canFavorite"], state == "authenticated")

    def _paused_after_a_failed_discovery(self) -> None:
        """#269: syncing paused, and the libraries failed to open after sign-in."""
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 9, "icloud_writes": True})
        self.srv.handle_command({"id": 2, "cmd": "sync_stop"})
        with patch("chitra_sync.server._discover_libraries", side_effect=requests.ConnectionError("offline")):
            self._resume()
        self.assertEqual(self._events("auth_state")[-1]["state"], "authenticated")
        self.assertFalse(self._last_caps()["canAlbums"])
        self.assertEqual(_parse_events(self.out)[-1], {"event": "libraries_failed"})

    def _discovery_that_waits(self, result: Any = None) -> tuple[threading.Event, threading.Event, list[Any]]:
        """A _discover_libraries that holds until released: (started, release, calls)."""
        started, release, calls = threading.Event(), threading.Event(), []

        def discover(photos: Any, previous: Any = None, *_) -> dict[str, Any]:
            calls.append(photos)
            started.set()
            release.wait(10)  # a guard against a hang, not a timing assertion
            if isinstance(result, Exception):
                raise result
            return {"root": self.personal}
        self._patch_discovery = patch("chitra_sync.server._discover_libraries", side_effect=discover)
        self._patch_discovery.start()
        self.addCleanup(self._patch_discovery.stop)
        return started, release, calls

    def test_libraries_open_while_paused_turns_albums_on_and_does_nothing_else(self) -> None:
        self._paused_after_a_failed_discovery()
        before = len(_parse_events(self.out))
        # Back online, window focus or R opens them: no sync, no progress, still paused.
        with patch.object(self.srv, "_start_sync") as start_sync:
            self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
            self._discovered()
        start_sync.assert_not_called()
        self.assertEqual(_parse_events(self.out)[before:], [{**self._all(True), "canHide": False}])
        self.assertTrue(self.srv._user_paused)
        self.assertFalse(self.srv._sync_running)
        with self.srv.db._lock:  # no zone was synced, so no position was saved
            self.assertEqual(self.srv.db._conn.execute("SELECT COUNT(*) FROM sync_zones").fetchone()[0], 0)

        # Once they are open it makes no request, and says nothing.
        with patch("chitra_sync.server._discover_libraries") as discover:
            self.srv.handle_command({"id": 4, "cmd": "libraries_open"})
            self._discovered()
        discover.assert_not_called()
        self.assertEqual(len(_parse_events(self.out)), before + 1)

    def test_libraries_open_after_a_listing_that_opened_only_the_shared_library(self) -> None:
        # A failed private listing is skipped, so discovery can open a Shared Library alone.
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 9, "icloud_writes": True})
        self.srv.handle_command({"id": 2, "cmd": "sync_stop"})
        shared = _FakeLibrary("SharedSync-0001", [])
        with patch("chitra_sync.server._discover_libraries", return_value={"shared:SharedSync-0001": shared}):
            self._resume()
        self.assertFalse(self._last_caps()["canAlbums"])
        self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        self._discovered()
        self.assertTrue(self._last_caps()["canAlbums"])

    def test_focus_just_as_sign_in_opens_starts_one_discovery(self) -> None:
        # The UI hears "authenticated" before the sidecar starts its own discovery.
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 9, "icloud_writes": True})
        self.srv.handle_command({"id": 2, "cmd": "sync_stop"})
        started, release, calls = self._discovery_that_waits(requests.ConnectionError("offline"))
        real_emit = self.srv._emit_auth_state

        def focus_meanwhile(payload: dict) -> None:
            real_emit(payload)
            if payload.get("state") == "authenticated":
                self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        with patch.object(self.srv, "_emit_auth_state", side_effect=focus_meanwhile):
            self.srv._do_auth_resume("alice@example.com")
        self.assertTrue(started.wait(10))
        release.set()
        self._discovered()
        self.assertEqual(len(calls), 1)  # a failure waits for the next focus, not a second try

    def test_libraries_open_needs_a_usable_session(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 9, "icloud_writes": True})
        with patch("chitra_sync.server._discover_libraries") as discover:
            self.srv.handle_command({"id": 2, "cmd": "libraries_open"})  # signed out
            self.assertIsNone(self.srv._discovery_thread)
            with patch("chitra_sync.server._discover_libraries", side_effect=requests.ConnectionError("offline")):
                self._resume()
            self.srv._auth_ready.clear()  # refused, while a newer sign-in is under way
            self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
            self._discovered()
        discover.assert_not_called()
        self.assertEqual(self._events("error"), [])

    def test_libraries_open_twice_in_a_row_opens_them_once(self) -> None:
        self._paused_after_a_failed_discovery()
        started, release, calls = self._discovery_that_waits()
        self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        self.assertTrue(started.wait(10))
        self.srv.handle_command({"id": 4, "cmd": "libraries_open"})  # focus again meanwhile
        release.set()
        self._discovered()
        self.assertEqual(len(calls), 1)
        self.assertTrue(self._last_caps()["canAlbums"])

    def test_libraries_open_during_a_downloads_discovery_leaves_it_to_that_one(self) -> None:
        self._paused_after_a_failed_discovery()
        started, release, calls = self._discovery_that_waits(requests.ConnectionError("offline"))
        failed: list[Exception] = []

        def download() -> None:  # a thumbnail fetch looks for its zone's library
            try:
                self.srv._ensure_libraries()
            except Exception as exc:
                failed.append(exc)
        fetching = threading.Thread(target=download)
        fetching.start()
        self.assertTrue(started.wait(10))
        self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        self._discovered()
        release.set()
        fetching.join(timeout=10)
        self.assertEqual(len(failed), 1)
        self.assertEqual(len(calls), 1)  # the next focus tries again, not this one at once

    def test_a_session_refused_while_opening_the_libraries_ends_as_a_syncs_would(self) -> None:
        self._paused_after_a_failed_discovery()
        with patch("chitra_sync.server._discover_libraries", side_effect=PhotosAuthError("401 Unauthorized")), \
                patch.object(self.srv, "_report_refused", wraps=self.srv._report_refused) as report:
            self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
            self._discovered()
        report.assert_called_once()
        self.assertEqual(self._events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(self._last_caps(), self._all(False))
        self.assertTrue(self.srv._user_paused)

    def test_resuming_while_the_libraries_open_syncs_with_them(self) -> None:
        self._paused_after_a_failed_discovery()
        started, release, calls = self._discovery_that_waits()
        self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        self.assertTrue(started.wait(10))
        self.srv.handle_command({"id": 4, "cmd": "sync_start", "mode": "incremental"})  # resumed
        release.set()
        self._discovered()
        sync = self.srv._sync_thread
        assert sync is not None
        sync.join(timeout=10)
        self.assertFalse(sync.is_alive())
        self.assertEqual(len(calls), 2)  # the sync waited its turn, then looked again as every sync does
        self.assertFalse(self.srv._user_paused)
        self.assertEqual(self._events("sync_progress")[-1]["phase"], "idle")
        self.assertTrue(self._last_caps()["canAlbums"])

    def test_signing_out_while_the_libraries_open_leaves_them_closed(self) -> None:
        self._paused_after_a_failed_discovery()
        started, release, _ = self._discovery_that_waits()
        self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        self.assertTrue(started.wait(10))
        old = self.srv
        self.srv = old.handle_command({"id": 4, "cmd": "sign_out"})
        self.addCleanup(old.shutdown)
        signed_out = len(_parse_events(self.out))
        release.set()
        discovery = old._discovery_thread
        assert discovery is not None
        discovery.join(timeout=10)
        self.assertFalse(discovery.is_alive())
        self.assertEqual(len(_parse_events(self.out)), signed_out)  # nothing after the sign-out
        self.assertEqual(self._events("auth_state")[-1]["state"], "needs_login")
        self.assertEqual(self._last_caps(), self._all(False))
        self.assertEqual(old._libraries, {})

    def test_a_sign_in_while_the_libraries_open_opens_the_new_sessions(self) -> None:
        self._paused_after_a_failed_discovery()
        old_api = self.srv._api
        started, release, calls = self._discovery_that_waits(PhotosAuthError("401 Unauthorized"))
        self.srv.handle_command({"id": 3, "cmd": "libraries_open"})
        self.assertTrue(started.wait(10))
        opening = self.srv._discovery_thread
        self._patch_discovery.stop()
        newer = _FakeService({"root": self.personal})

        def discover(photos: Any, previous: Any = None, *_) -> dict[str, Any]:
            calls.append(photos)
            if photos is old_api.photos:  # the old session's request, refused after the sign-in
                release.wait(10)
                raise PhotosAuthError("401 Unauthorized")
            return {"root": self.personal}
        with patch("chitra_sync.server._discover_libraries", side_effect=discover):
            self.srv._open_session(newer, self.srv._claim_session(newer))
            release.set()
            assert opening is not None
            opening.join(timeout=10)
            self._discovered()
        self.assertIs(self.srv._api, newer)
        self.assertIn(newer.photos, calls)
        self.assertNotIn("session_expired", [e["state"] for e in self._events("auth_state")])
        self.assertEqual(self._events("auth_state")[-1]["state"], "authenticated")
        self.assertTrue(self._last_caps()["canAlbums"])

    def test_a_discovery_outlived_by_its_session_changes_nothing(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        self._resume()
        old_api, newer = self.srv._api, _FakeService({"root": self.personal})
        old_personal = _FakeLibrary("PrimarySync", [])
        searched: list[Any] = []

        def signed_in_again(result):
            def discover(photos, previous=None, *_):
                searched.append(photos)
                with self.srv._state_lock:  # what _open_session does, minus its own discovery
                    self.srv._api = newer
                    self.srv._libraries.clear()
                if isinstance(result, Exception) and photos is old_api.photos:
                    raise result
                return {"root": old_personal if photos is old_api.photos else self.personal}
            return discover

        # Libraries an old session found are never handed to the new one: they are looked
        # for again, for the new session, so a sync running meanwhile still syncs it.
        self.srv._libraries.clear()
        with patch("chitra_sync.server._discover_libraries", side_effect=signed_in_again(None)):
            self.assertEqual(self.srv._ensure_libraries(), {"root": self.personal})
        self.assertEqual(searched, [old_api.photos, newer.photos])
        self.assertEqual(self.srv._libraries, {"root": self.personal})

        # Nor does the old session's failure end the new one.
        self.srv._api = old_api
        self.srv._libraries.clear()
        with patch("chitra_sync.server._discover_libraries",
                   side_effect=signed_in_again(PhotosAuthError("401 Unauthorized"))):
            self.srv._discover_after_sign_in()
        self.assertIs(self.srv._api, newer)
        self.assertEqual(self._events("auth_state")[-1]["state"], "authenticated")
        self.assertTrue(self._last_caps()["canFavorite"])

    def test_a_sync_whose_session_was_replaced_syncs_the_new_one_and_never_ends_it(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        self._resume()
        newer_library = _FakeLibrary("PrimarySync", [_FakeAsset("A1", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))])
        old_api, newer = self.srv._api, _FakeService({"root": newer_library})
        searched: list[Any] = []

        def discover(photos: Any, previous: Any = None, *_) -> dict[str, Any]:
            searched.append(photos)
            if photos is old_api.photos:  # a sign-in completes while the old session's listing fails
                self.srv._open_session(newer, self.srv._claim_session(newer))
                raise PhotosAuthError("401 Unauthorized")
            return {"root": newer_library}

        with patch("chitra_sync.server._discover_libraries", side_effect=discover), \
                patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv._run_sync("incremental")
            self._discovered()
        self.assertIs(searched[0], old_api.photos)
        self.assertNotIn("session_expired", [e["state"] for e in self._events("auth_state")])
        self.assertIs(self.srv._api, newer)
        self.assertIsNotNone(self.srv.db.lookup_asset_zone("A1"))  # this sync went on, for the new session

    def test_a_sync_never_reports_over_a_sign_in_waiting_for_its_code(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        self._resume()
        self.srv._claim_session(_FakeService({"root": self.personal}))  # signing in again, not open yet
        with patch("chitra_sync.server._discover_libraries", side_effect=PhotosAuthError("401 Unauthorized")):
            self.srv._run_sync("incremental")
        self.assertNotIn("session_expired", [e["state"] for e in self._events("auth_state")])

    def test_a_sign_in_claimed_during_an_older_open_waits_for_it(self) -> None:
        # The older sign-in checked it is current; a newer one claims the session before the
        # older one records its account. The catalog's owner and the open session must agree.
        old_api, newer = _FakeService({"root": self.personal}), _FakeService({"root": self.personal})
        old_api.data = {"dsInfo": {"dsid": "1"}}
        old_guard = self.srv._claim_session(old_api)
        done, waiting = threading.Event(), threading.Event()
        real_lock, real_claim = self.srv._session_lock, self.srv.db.claim_library
        claiming: list[threading.Thread] = []

        class TurnLock:
            def __enter__(self) -> None:
                if not real_lock.acquire(blocking=False):
                    waiting.set()
                    real_lock.acquire()

            def __exit__(self, *exc: Any) -> None:
                real_lock.release()
        self.srv._session_lock = TurnLock()

        def claim_newer() -> None:
            self.srv._claim_session(newer)
            done.set()

        def claim_library(*args: Any, **kwargs: Any) -> bool:
            claiming.append(threading.Thread(target=claim_newer))
            claiming[0].start()
            deadline = time.monotonic() + 10  # a guard against a hang, not a timing assertion
            while not (done.is_set() or waiting.is_set()) and time.monotonic() < deadline:
                time.sleep(0.001)
            return real_claim(*args, **kwargs)

        with patch.object(self.srv.db, "claim_library", side_effect=claim_library):
            self.srv._open_session(old_api, old_guard)
            claiming[0].join(timeout=10)
        with self.srv.db._lock:
            owner = self.srv.db._conn.execute("SELECT account_id FROM sources WHERE source_id = 'icloud'").fetchone()
        self.assertEqual(owner[0], server_mod._account_id(old_api))
        self.assertEqual([e["state"] for e in self._events("auth_state")], ["authenticated"])  # it opened

    def test_a_login_overtaken_before_its_code_never_asks_for_it(self) -> None:
        older, newer = _FakeService({"root": self.personal}), _FakeService({"root": self.personal})
        older.requires_2fa = True
        older.authenticate = lambda: self.srv._claim_session(newer)  # a newer sign-in starts meanwhile
        self.srv._factory = lambda *a, **kw: older
        self.srv._do_auth_login("alice@example.com", "synthetic-password")
        self.assertIsNone(self.srv._unverified_api)
        self.assertNotIn("needs_2fa", [e["state"] for e in self._events("auth_state")])

    def test_an_overtaken_sign_in_opens_nothing(self) -> None:
        # An older resume passed its own check; a newer sign-in claimed the session since.
        old_api, newer = _FakeService({"root": self.personal}), _FakeService({"root": self.personal})
        old_guard = self.srv._claim_session(old_api)
        self.srv._claim_session(newer)
        self.srv._open_session(old_api, old_guard)
        self.assertIsNone(self.srv._api)
        self.assertEqual(self._events("auth_state"), [])

    def _sign_in_while_an_old_discovery_reports(self, old_api: Any, old_guard: Any,
                                                sign_in: Callable[[], None]) -> None:
        """Fail ``old_api``'s discovery as a refused session, and run ``sign_in`` just as the
        failure is about to be reported: it either completes first or waits for the report."""
        done, waiting = threading.Event(), threading.Event()
        real_lock = self.srv._session_lock
        real_report = self.srv._emit_session_expired
        signing_in: list[threading.Thread] = []

        class TurnLock:
            """The session lock, saying when someone has to wait for it."""
            def __enter__(self) -> None:
                if not real_lock.acquire(blocking=False):
                    waiting.set()
                    real_lock.acquire()

            def __exit__(self, *exc: Any) -> None:
                real_lock.release()
        self.srv._session_lock = TurnLock()

        def run_sign_in() -> None:
            sign_in()
            done.set()

        def sign_in_then_report() -> None:
            signing_in.append(threading.Thread(target=run_sign_in))
            signing_in[0].start()
            deadline = time.monotonic() + 10  # a guard against a hang, not a timing assertion
            while not (done.is_set() or waiting.is_set()) and time.monotonic() < deadline:
                time.sleep(0.001)
            real_report()

        discoveries = iter([PhotosAuthError("401 Unauthorized")])

        def discover(photos: Any, previous: Any = None, *_) -> dict[str, Any]:
            failure = next(discoveries, None)
            if failure is not None:
                raise failure
            return {"root": self.personal}

        with patch("chitra_sync.server._discover_libraries", side_effect=discover), \
                patch.object(self.srv, "_emit_session_expired", side_effect=sign_in_then_report):
            self.srv._api, self.srv._api_guard = old_api, old_guard
            self.srv._auth_ready.set()
            self.srv._discover_after_sign_in()
            signing_in[0].join(timeout=10)

    def test_a_sign_in_during_a_failed_discovery_ends_up_signed_in(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        old_api, newer = _FakeService({"root": self.personal}), _FakeService({"root": self.personal})
        old_guard = self.srv._claim_session(old_api)
        self._sign_in_while_an_old_discovery_reports(
            old_api, old_guard, lambda: self.srv._open_session(newer, self.srv._claim_session(newer)))
        self._discovered()
        self.assertIs(self.srv._api, newer)
        self.assertEqual([e["state"] for e in self._events("auth_state")], ["session_expired", "authenticated"])
        self.assertTrue(self.srv._auth_ready.is_set())
        self.assertTrue(self._last_caps()["canFavorite"])

    def test_a_sign_in_started_during_a_failed_discovery_keeps_its_own_state(self) -> None:
        # The new sign-in has claimed the session but not opened it (here: offline while it
        # checks the saved session; equally waiting for a code). The old session's failed
        # discovery is reported before that state, or not at all, never over it.
        from pyicloud.exceptions import PyiCloudConnectionException
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        old_api = _FakeService({"root": self.personal})
        old_guard = self.srv._claim_session(old_api)
        offline = _FakeService({"root": self.personal})

        def unreachable() -> dict:
            raise PyiCloudConnectionException("no network")
        offline._validate_token = unreachable
        self.srv._factory = lambda *a, **kw: offline
        self._sign_in_while_an_old_discovery_reports(old_api, old_guard, lambda: self.srv._do_auth_resume(""))
        self.assertEqual([e["state"] for e in self._events("auth_state")][-1], "offline")

    def test_albums_are_offered_only_when_the_personal_library_can_take_one(self) -> None:
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
        self.personal.correlated_album_creation_available = False
        shared = _FakeLibrary("SharedSync-synthetic", [])
        shared.correlated_album_creation_available = True  # not the Personal library: never enough
        photo = Path(self._tmp.name) / "a.jpg"
        photo.write_bytes(b"synthetic")
        for name, libs in (("pyicloud refuses", {"root": self.personal}),
                           ("only a shared library", {"shared:SharedSync-synthetic": shared}),
                           ("a library that can't say", {"root": _FakeLibrary("PrimarySync", [])})):
            with self.subTest(name):
                self.srv._factory = lambda *a, libs=libs, **kw: _FakeService(libs)
                self._resume()
                caps = self._last_caps()
                self.assertFalse(caps["canAlbums"])
                self.assertTrue(caps["canUpload"])
                self.out.seek(0)
                self.out.truncate()
                self.srv.handle_command({"id": 2, "cmd": "album_create", "title": "Trip"})
                self.assertEqual(self._events("album_created"),
                                 [{"event": "album_created", "id": 2, "title": "Trip", "ok": False,
                                   "code": "writes_unavailable"}])
                self.srv.handle_command({"id": 4, "cmd": "album_delete", "album_id": "A"})
                self.assertEqual(self._events("album_deleted"),
                                 [{"event": "album_deleted", "id": 4, "album_id": "A", "ok": False,
                                   "code": "writes_unavailable"}])
                # Uploading into an album needs the same.
                self.srv.handle_command({"id": 3, "cmd": "upload", "album_id": "A", "files": [{"path": str(photo)}]})
                self.assertEqual(self._events("upload_queued"),
                                 [{"event": "upload_queued", "id": 3, "ok": False, "code": "writes_unavailable"}])

    def test_writes_switch_session_and_support_all_gate_a_capability(self) -> None:
        with patch.dict(server_mod.WRITE_SUPPORT, {"canFavorite": True, "canHide": True, "canDelete": True,
                                                   "canUpload": False, "canAlbums": False,
                                                   "canSharedAlbums": False}):
            self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
            self._resume()
            caps = self._last_caps()
            self.assertEqual({k for k in self.KEYS if caps[k]}, {"canFavorite", "canHide", "canDelete"})

            # The session expiring takes every write away.
            self.srv._emit_session_expired()
            self.assertEqual(self._last_caps(), self._all(False))
            self.srv._do_auth_resume("alice@example.com")
            self.assertTrue(self._last_caps()["canFavorite"])

            # Signing out does too.
            self.srv = self.srv.handle_command({"id": 2, "cmd": "sign_out"})
            self.assertEqual(self._last_caps(), self._all(False))

    def test_writes_switch_off_or_missing_disables_everything(self) -> None:
        with patch.dict(server_mod.WRITE_SUPPORT, {k: True for k in self.KEYS}):
            for hello in ({"icloud_writes": False}, {}, {"icloud_writes": "yes"}):
                self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 1, **hello})
                self._resume()
                self.assertEqual(self._last_caps(), self._all(False), hello)
            # Turning the switch on with a fresh hello re-evaluates at once.
            self.srv.handle_command({"id": 3, "cmd": "hello", "protocol": 2, "icloud_writes": True})
            self.assertEqual(self._last_caps(), self._all(True))

    def test_offline_or_adp_blocked_resume_offers_nothing(self) -> None:
        from pyicloud.exceptions import PyiCloudConnectionException, PyiCloudPCSTimeoutException

        with patch.dict(server_mod.WRITE_SUPPORT, {k: True for k in self.KEYS}):
            self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 2, "icloud_writes": True})
            self._resume()
            self.assertEqual(self._last_caps(), self._all(True))
            for exc in (PyiCloudConnectionException("down"), PyiCloudPCSTimeoutException("adp")):
                def _raise(*a, exc=exc, **kw):
                    raise exc
                self.srv._factory = _raise
                self.srv._do_auth_resume("alice@example.com")
                self.assertIn(self._events("auth_state")[-1]["state"], ("offline", "adp_blocked"))
                self.assertEqual(self._last_caps(), self._all(False))


if __name__ == "__main__":
    unittest.main()
