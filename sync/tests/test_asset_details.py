"""Asset details (camera, keywords, usage; asset_details, migration 017): read from CPLMaster and
CPLAsset fields, stored with the asset, and backfilled once for catalogs synced before them."""

from __future__ import annotations

import base64
import contextlib
import datetime as dt
import json
import plistlib
import sqlite3
import tempfile
import unittest
from dataclasses import asdict
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone
from pyicloud.services.photos.exceptions import PhotosAuthError
from scale_harness import EventSink, make_server

from chitra_sync import server as S
from chitra_sync.db import AssetDetails, SyncDatabase

NONE = AssetDetails()


def _plist(value: Any) -> str:
    return base64.b64encode(plistlib.dumps(value, fmt=plistlib.FMT_BINARY)).decode()


def _rec(**fields: object) -> dict:
    return {"fields": {k: {"value": v} for k, v in fields.items()}}


def _meta(model: str = "Synthetic One", **exif: Any) -> dict[str, Any]:
    """CPLMaster fields of a photo."""
    return {"mediaMetaDataType": "CGImageProperties", "mediaMetaDataEnc": _plist({
        "{Exif}": {"FNumber": 1.5, "ExposureTime": 0.008, "ISOSpeedRatings": [64], "ExposureBiasValue": -0.5,
                   "FocalLength": 6.75, "FocalLenIn35mmFilm": 26, "LensModel": "Synthetic Lens", "LensMake": "Acme",
                   **exif},
        "{TIFF}": {"Make": "Acme", "Model": model},
        "{GPS}": {"Altitude": 12.5, "AltitudeRef": 1, "ImgDirection": 271.25},
    })}


# plistlib writes and reads naive datetimes as UTC.
VIEWED_MS = 1_780_000_000_000
VIEWED = dt.datetime.fromtimestamp(VIEWED_MS / 1000, dt.timezone.utc).replace(tzinfo=None)
USAGE = {"keywordsEnc": _plist(["Beach", "été"]), "burstFlags": 20, "viewCount": 7, "playCount": 3,
         "shareCount": 2, "lastViewedDateEnc": _plist(VIEWED), "lastSharedDate": 1_770_000_000_000}
CAMERA = dict(camera_make="Acme", camera_model="Synthetic One", lens_model="Synthetic Lens", focal_length=6.75,
              focal_length_35mm=26, f_number=1.5, exposure_time=0.008, iso=64, exposure_bias=-0.5, altitude=-12.5,
              direction=271.25)
FULL = AssetDetails(**CAMERA, view_count=7, play_count=3, share_count=2, last_viewed_epoch_ms=VIEWED_MS,
                    last_shared_epoch_ms=1_770_000_000_000, burst_flags=20, keywords='["Beach", "été"]')


class DetailParsingTests(unittest.TestCase):
    def test_known_records_give_every_column(self) -> None:
        self.assertEqual(S._asset_details(_rec(**USAGE), _rec(**_meta())), FULL)
        self.assertFalse([k for k, v in asdict(FULL).items() if v == getattr(NONE, k)], "a column the case leaves out")

    def test_values_pyicloud_already_decoded(self) -> None:
        # Its typed records hold ENCRYPTED_BYTES as bytes and TIMESTAMPs as datetimes.
        asset = USAGE | {k: base64.b64decode(USAGE[k]) for k in ("keywordsEnc", "lastViewedDateEnc")}
        asset["lastSharedDate"] = dt.datetime.fromtimestamp(1_770_000_000, dt.timezone.utc)
        master = {"mediaMetaDataEnc": base64.b64decode(_meta()["mediaMetaDataEnc"])}
        self.assertEqual(S._asset_details(_rec(**asset), _rec(**master)), FULL)

    def test_fields_that_are_missing_or_not_as_expected_count_as_not_sent(self) -> None:
        for name in ("mediaMetaDataEnc", "keywordsEnc", "lastViewedDateEnc"):
            for raw in (None, "", b"", "not base64!", base64.b64encode(b"not a plist").decode(), b"bplist00", 7, [],
                        _plist([]), _plist({}), _plist("text"), _plist(5), _plist([1, "a"]), _plist({"a": VIEWED})):
                with self.subTest(name, raw=raw):
                    rec = _rec(**{name: raw})
                    self.assertEqual(S._asset_details(rec, rec), NONE)
        for name in ("burstFlags", "viewCount", "playCount", "shareCount", "lastSharedDate"):
            for raw in (None, "", "junk", True, -4, 2**63, 10**400, float("inf"), float("nan"), [3], {"a": 1}):
                with self.subTest(name, raw=str(raw)[:20]):
                    if name == "lastSharedDate" and raw in (True, 10**400):
                        continue  # not values a TIMESTAMP can carry
                    self.assertEqual(S._asset_details(_rec(**{name: raw}), {}), NONE)
        self.assertEqual(S._asset_details({}, {}), NONE)
        self.assertEqual(S._asset_details({}, None), NONE)

    def test_one_bad_value_keeps_the_others(self) -> None:
        def details(**groups: Any) -> AssetDetails:
            return S._asset_details({}, _rec(mediaMetaDataEnc=_plist(groups)))

        self.assertEqual(details(**{"{Exif}": "junk", "{TIFF}": {"Make": 5, "Model": "M"}, "{GPS}": []}),
                         AssetDetails(camera_model="M"))
        self.assertEqual(details(**{"{Exif}": {"FNumber": "2.8", "ISOSpeedRatings": [], "FocalLength": -1,
                                               "ExposureTime": float("nan"), "ExposureBiasValue": 0}}),
                         AssetDetails(exposure_bias=0.0))  # a recorded 0 EV isn't "not recorded"
        self.assertEqual(details(**{"{Exif}": {"ISOSpeedRatings": 400}}), AssetDetails(iso=400))
        self.assertEqual(details(**{"{GPS}": {"Altitude": 5, "AltitudeRef": 0, "ImgDirection": 900}}),
                         AssetDetails(altitude=5.0))

    def test_text_loses_nuls_and_is_capped(self) -> None:
        got = S._asset_details(_rec(keywordsEnc=_plist(["a\0b", "", "k" * 5000])),
                               _rec(mediaMetaDataEnc=_plist({"{TIFF}": {"Make": "Ac\0me\0", "Model": "m" * 5000}})))
        self.assertEqual((got.camera_make, got.camera_model), ("Acme", "m" * S.MAX_DETAIL_TEXT))
        self.assertEqual(json.loads(got.keywords), ["ab", "k" * S.MAX_DETAIL_TEXT])

    def test_shared_albums_have_no_details(self) -> None:
        asset = SimpleNamespace(asset_id="S1", asset_record=_rec(**USAGE), master_record=_rec(**_meta()))
        self.assertIsNone(S._asset_to_row(asset, "SharedStream:x", source_id="icloud_shared").details)
        self.assertEqual(S._asset_to_row(asset, "PrimarySync").details, FULL)


class DetailSyncTests(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.addCleanup(self._td.cleanup)
        self.tmp = Path(self._td.name)
        self.db = self.tmp / "catalog.db"

    def sync_once(self, zone: FakeZone) -> EventSink:
        srv, sink, _ = make_server(self.tmp, [zone])
        try:
            with patch.object(S, "EAGER_THUMB_PREFETCH", 0):
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.db)) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def stored(self) -> dict[str, AssetDetails]:
        columns = ", ".join(asdict(NONE))
        return {r[0]: AssetDetails(*r[1:]) for r in self.sql(f"SELECT asset_id, {columns} FROM asset_details")}

    def flags(self) -> tuple[int, int]:
        return self.sql("SELECT details_backfilled, details_backfill_rowid FROM sync_zones "
                        "WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'")[0]

    def make_pre_017(self) -> None:
        """The catalog as migration 017 leaves one synced before it."""
        self.sql("DELETE FROM asset_details")
        self.sql("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")

    def zone(self, count: int) -> FakeZone:
        """Every photo has its own camera model and view count, so a mix-up shows."""
        zone = FakeZone(count=count)
        for k in range(count):
            zone.asset_details[k] = {"viewCount": k}
            zone.master_details[k] = _meta(f"Model {k}")
        return zone

    def expected(self, zone: FakeZone) -> dict[str, AssetDetails]:
        return {zone.asset_name(k): AssetDetails(**CAMERA | {"camera_model": f"Model {zone.master_key(k)}"},
                                                 view_count=k, burst_flags=zone.subtype_fields(k).get("burstFlags", 0))
                for k in zone.live}

    def test_a_fresh_crawl_stores_details_and_needs_no_backfill(self) -> None:
        zone = self.zone(250)
        zone.asset_details[5] = USAGE
        zone.master_details[5] = _meta()
        zone.shared_masters[8] = 9  # a duplicated photo: its own asset, the other's master
        self.sync_once(zone)
        self.assertEqual(self.stored(), self.expected(zone) | {zone.asset_name(5): FULL})
        self.assertEqual(self.stored()[zone.asset_name(8)].camera_model, "Model 9")
        self.assertEqual(self.flags()[0], 1)
        before = zone.lookup_names
        self.sync_once(zone)
        self.assertEqual(zone.lookup_names, before)

    def test_records_that_hold_nothing_usable_sync_with_the_defaults(self) -> None:
        zone = FakeZone(count=40)
        junk = base64.b64encode(b"\0\1junk").decode()
        self.assertTrue(zone.is_video(12))
        zone.master_details = {1: {"mediaMetaDataEnc": ""}, 2: {"mediaMetaDataEnc": junk},
                               12: {"mediaMetaDataType": "AVMetadata", "mediaMetaDataEnc": _plist([{"key": "make"}])}}
        zone.asset_details = {3: {"keywordsEnc": _plist({"a": 1}), "lastViewedDateEnc": junk, "viewCount": 10**30}}
        sink = self.sync_once(zone)
        burst = {k: AssetDetails(burst_flags=f) for k in zone.live if (f := zone.subtype_fields(k).get("burstFlags"))}
        self.assertEqual(self.stored(), {zone.asset_name(k): burst.get(k, NONE) for k in range(40)})
        self.assertEqual([e for name, e in sink.order if name == "error"], [])

    def test_a_zone_change_updates_the_row_without_telling_the_ui(self) -> None:
        zone = self.zone(60)
        self.sync_once(zone)
        key = 4  # a burst photo already, so its media types stay the same
        self.assertTrue(zone.subtype_fields(key).get("burstFlags"))
        zone.asset_details[key] = USAGE
        zone.master_details[key] = _meta()
        zone._log_asset(key, with_master=True)
        sink = self.sync_once(zone)
        self.assertEqual(self.stored(), self.expected(zone) | {zone.asset_name(key): FULL})
        self.assertEqual(sink.batches, [], "nothing on screen depends on details")
        zone.set_favorite([key])  # the same path does tell it about a change that shows
        self.assertEqual(sum(b["inserted"] for b in self.sync_once(zone).batches), 1)
        # Values iCloud no longer has go too.
        del zone.asset_details[key], zone.master_details[key]
        zone._log_asset(key, with_master=True)
        self.sync_once(zone)
        self.assertEqual(self.stored()[zone.asset_name(key)], AssetDetails(burst_flags=16))

    def test_a_deleted_photo_keeps_its_row_like_its_asset_row(self) -> None:
        zone = self.zone(60)
        self.sync_once(zone)
        before = self.stored()
        zone.soft_delete([8])
        zone.remove_permanently([9])
        self.sync_once(zone)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE is_deleted = 1"), [(2,)])
        self.assertEqual(self.stored(), before)

    def test_an_upgraded_catalog_is_backfilled_once_and_resumes(self) -> None:
        zone = self.zone(600)
        zone.shared_masters[8] = 9
        self.sync_once(zone)
        self.make_pre_017()
        order = [r[0] for r in self.sql("SELECT asset_id FROM assets ORDER BY rowid")]
        self.assertEqual(self.stored(), {})
        lookups = {"n": 0}

        def drop_third_lookup(kind: str, _offset: int) -> None:
            if kind == "lookup":
                lookups["n"] += 1
                if lookups["n"] == 3:
                    raise Fault("network down")

        with patch.object(S, "LOOKUP_BATCH_ASSETS", 100):
            zone.fault_hook = drop_third_lookup
            sink = self.sync_once(zone)
            expected = self.expected(zone)
            self.assertEqual(self.stored(), {a: expected[a] for a in order[:200]})
            cursor = self.sql("SELECT rowid FROM assets WHERE asset_id = ?", order[199])[0][0]
            self.assertEqual(self.flags(), (0, cursor))
            self.assertEqual(sink.batches, [])

            zone.fault_hook = None
            before = zone.lookup_names
            sink = self.sync_once(zone)
            # The other 400 assets and their masters, the shared one asked for once.
            self.assertEqual(zone.lookup_names - before, 799)
            self.assertEqual(self.stored(), expected)
            self.assertEqual(self.flags()[0], 1)
            self.assertEqual(sink.batches, [])
            before = zone.lookup_names
            self.sync_once(zone)
            self.assertEqual(zone.lookup_names, before)

    def test_backfill_asks_only_for_the_fields_it_reads(self) -> None:
        zone = self.zone(30)
        self.sync_once(zone)
        self.make_pre_017()
        asked = []
        srv, _, service = make_server(self.tmp, [zone])
        self.addCleanup(srv.shutdown)
        client = service.library("PrimarySync").all._client
        lookup = client.lookup
        client.lookup = lambda **kw: asked.append(kw.get("desired_keys")) or lookup(**kw)
        with patch.object(S, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        self.assertEqual(asked, [S.DETAIL_KEYS] * 2)  # 25 assets, then 5
        self.assertEqual(self.stored(), self.expected(zone))

    def test_backfill_retries_throttled_records_and_skips_failed_ones(self) -> None:
        zone = self.zone(300)
        self.sync_once(zone)
        self.make_pre_017()
        order = [r[0] for r in self.sql("SELECT asset_id FROM assets ORDER BY rowid")]
        expected = self.expected(zone)
        with patch.object(S, "LOOKUP_BATCH_ASSETS", 100):
            for name in (order[150], order[150].replace("A", "M")):  # the asset's record, or its master's
                with self.subTest(name):
                    zone.record_errors = {name: "THROTTLED"}
                    self.sync_once(zone)
                    self.assertEqual(self.stored(), {a: expected[a] for a in order[:100]})
                    cursor = self.sql("SELECT rowid FROM assets WHERE asset_id = ?", order[99])[0][0]
                    self.assertEqual(self.flags(), (0, cursor))
            # A record that fails for good is passed over; it doesn't hold the rest up.
            zone.record_errors = {order[250]: "NOT_FOUND"}
            self.sync_once(zone)
        self.assertEqual(self.stored(), {a: d for a, d in expected.items() if a != order[250]})
        self.assertEqual(self.flags()[0], 1)

    def test_backfill_passes_over_assets_whose_record_or_master_did_not_come_back(self) -> None:
        zone = self.zone(60)
        self.sync_once(zone)
        expected = self.expected(zone)
        kept, bare = zone.asset_name(20), zone.asset_name(21)  # one a delta has stored already, one not
        for case in ("tombstone", "missing", "NOT_FOUND"):
            for part in ("A", "M"):  # the asset's record, or its master's
                with self.subTest(case, part=part):
                    self.make_pre_017()
                    self.sql("INSERT INTO asset_details (source_id, asset_id, camera_model) VALUES ('icloud', ?, 'Kept')",
                             kept)
                    names = {name.replace("A", part) for name in (kept, bare)}
                    zone.lookup_tombstones = names if case == "tombstone" else set()
                    zone.lookup_missing = names if case == "missing" else set()
                    zone.record_errors = dict.fromkeys(names, case) if case == "NOT_FOUND" else {}
                    self.sync_once(zone)
                    self.assertEqual(self.stored(), {a: d for a, d in expected.items() if a not in (kept, bare)}
                                     | {kept: AssetDetails(camera_model="Kept")})
                    self.assertEqual(self.flags()[0], 1)  # they don't hold the rest up

    def run_sync_thread(self, zone: FakeZone, on_rpc: Any) -> SimpleNamespace:
        """One sync_start on the sidecar's own sync thread, until that thread ends.
        ``on_rpc(run, kind)`` is called on it for every request."""
        srv, sink, service = make_server(self.tmp, [zone])
        self.addCleanup(srv.shutdown)
        run = SimpleNamespace(srv=srv, sink=sink, syncs=[], asked=[], backfills=0)
        client, run_sync = service.library("PrimarySync").all._client, srv._run_sync
        lookup = client.lookup

        def count_lookup(**kw: Any) -> Any:
            if kw.get("desired_keys") is not None:
                run.backfills += 1
                run.asked += [n for n in kw["record_names"] if n.startswith("A")]
                on_rpc(run, "backfill")
            return lookup(**kw)

        def count_sync(mode: str) -> None:
            run.syncs.append((mode, run.backfills))
            run_sync(mode)

        for target, name, stand_in in ((client, "lookup", count_lookup), (srv, "_run_sync", count_sync)):
            patcher = patch.object(target, name, stand_in)
            patcher.start()
            self.addCleanup(patcher.stop)
        zone.fault_hook = lambda kind, _offset: on_rpc(run, kind)
        run.start = lambda: self.start_and_join(srv)
        run.start()
        return run

    def start_and_join(self, srv: Any) -> None:
        with patch.object(S, "EAGER_THUMB_PREFETCH", 0):
            srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
            srv._sync_thread.join(timeout=30)  # a guard against a hang
        self.assertFalse(srv._sync_thread.is_alive())
        self.assertFalse(srv._sync_running)

    def test_a_sync_requested_during_the_backfill_runs_next_and_the_backfill_goes_on_after_it(self) -> None:
        requests = {
            "incremental": lambda srv: srv.handle_command({"cmd": "sync_start", "mode": "incremental"}),
            "full": lambda srv: srv.handle_command({"cmd": "sync_start", "mode": "full"}),
            "after an upload": lambda srv: srv._sync_after_upload(),
        }
        for label, request in requests.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                self.tmp, self.db = Path(tmp), Path(tmp) / "catalog.db"
                zone = self.zone(150)
                self.sync_once(zone)
                self.make_pre_017()
                phases = []

                def on_rpc(run: Any, kind: str) -> None:
                    if kind == "backfill":
                        phases.append(run.sink.progress[-1]["phase"])
                        if run.backfills == 2:
                            (new,) = zone.add_new(1)
                            zone.asset_details[new], zone.master_details[new] = {"viewCount": new}, _meta(f"Model {new}")
                            request(run.srv)

                run = self.run_sync_thread(zone, on_rpc)
                # The batch in flight is kept, and no other starts before the requested sync.
                self.assertEqual(run.syncs, [("incremental", 0), ("full" if label == "full" else "incremental", 2)])
                self.assertEqual(self.stored(), self.expected(zone))  # the new photo included
                self.assertEqual(self.flags()[0], 1)
                self.assertEqual(len(run.asked), len(set(run.asked)), "a finished batch was looked up again")
                self.assertGreaterEqual(len(run.asked), 150)
                self.assertEqual(set(phases), {"idle"}, "the UI must not show a library sync meanwhile")
                run.srv.shutdown()

    def test_a_sync_requested_during_a_delta_is_dropped_as_ever(self) -> None:
        zone = self.zone(60)
        self.sync_once(zone)
        self.make_pre_017()

        def on_rpc(run: Any, kind: str) -> None:
            if kind == "changes":
                run.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})

        run = self.run_sync_thread(zone, on_rpc)
        self.assertEqual(run.syncs, [("incremental", 0)])
        self.assertEqual(self.stored(), self.expected(zone))

        # Also in the sync a backfill gave way to: that one is a sync like any other.
        self.make_pre_017()

        def also_on_first_batch(run: Any, kind: str) -> None:
            if kind == "changes" or run.backfills == 1:
                run.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})

        run.srv.shutdown()
        run = self.run_sync_thread(zone, also_on_first_batch)
        self.assertEqual(run.syncs, [("incremental", 0), ("incremental", 1)])
        self.assertEqual(self.stored(), self.expected(zone))

    def test_a_pause_or_a_refused_session_drops_the_sync_the_backfill_gave_way_to(self) -> None:
        for label in ("pause", "refused"):
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                self.tmp, self.db = Path(tmp), Path(tmp) / "catalog.db"
                zone = self.zone(100)
                self.sync_once(zone)
                self.make_pre_017()

                def on_rpc(run: Any, kind: str) -> None:
                    if kind == "backfill" and run.backfills == 2:
                        run.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
                        if label == "refused":
                            raise PhotosAuthError("401 Unauthorized")
                        run.srv.handle_command({"cmd": "sync_stop"})

                run = self.run_sync_thread(zone, on_rpc)
                self.assertEqual(run.syncs, [("incremental", 0)])
                self.assertEqual(run.backfills, 2)
                # A batch that was answered is kept, one that was refused is not.
                self.assertEqual(len(self.stored()), 50 if label == "pause" else 25)
                self.assertEqual(self.flags()[0], 0)
                run.srv._auth_ready.set()  # signed in again
                run.start()
                self.assertEqual(self.stored(), self.expected(zone))
                self.assertEqual(self.flags()[0], 1)
                run.srv.shutdown()

    def test_a_crawl_begun_before_the_upgrade_still_gets_its_backfill(self) -> None:
        zone = self.zone(600)
        queries = {"n": 0}

        def drop_third_page(kind: str, _offset: int) -> None:
            if kind == "query":
                queries["n"] += 1
                if queries["n"] == 3:
                    raise Fault("network down")

        zone.fault_hook = drop_third_page
        self.sync_once(zone)
        self.assertEqual(self.sql("SELECT initial_crawl_done FROM sync_zones WHERE zone_name = 'PrimarySync'"), [(0,)])
        self.assertEqual(self.flags()[0], 1)  # begun by this version, it needs none
        self.make_pre_017()
        zone.fault_hook = None
        self.sync_once(zone)
        self.assertEqual(self.stored(), self.expected(zone))
        self.assertEqual(self.flags()[0], 1)

    def test_queries_seek_their_keys(self) -> None:
        # Per batch and per chunk, a scan or a sort of the table would cost minutes at 300k assets.
        self.sync_once(self.zone(30))
        db = SyncDatabase(self.db)
        self.addCleanup(db.close)
        traced: list[str] = []
        db._conn.set_trace_callback(traced.append)  # statements with their values bound
        db.list_assets_for_details("PrimarySync", 0, 25)
        db.clear_icloud_library()
        db._conn.set_trace_callback(None)
        listing = next(t for t in traced if "FROM assets NOT INDEXED" in t)
        clearing = next(t for t in traced if t.startswith("DELETE FROM asset_details"))
        for sql in (listing, clearing):
            plan = " ".join(str(r[3]) for r in db._conn.execute("EXPLAIN QUERY PLAN " + sql))
            with self.subTest(sql):
                self.assertIn("PRIMARY KEY", plan)
                self.assertNotIn("SCAN asset", plan)
                self.assertNotIn("TEMP B-TREE", plan)
        self.assertEqual(self.stored(), {})


if __name__ == "__main__":
    unittest.main()
