"""Favorite writes exercise production code against a mocked CloudKit boundary."""

import dataclasses
import datetime as dt
import io
from pathlib import Path
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.constants import PRIMARY_ZONE
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError

from chitra_sync.records import _asset_to_row
from chitra_sync.reading import _is_auth_error, _is_transient_error
from chitra_sync.server import SyncServer
from chitra_sync import writes
from chitra_sync.writes import busy_code
from test_libraries import BUSY, CloudKitHosts
from test_server import _FakeAsset, _parse_events

# The zones as chitra_sync.probe._discover_libraries opens them.
ZONE_IDS = {"PrimarySync": dict(PRIMARY_ZONE),
            "SharedSync-synthetic": {"zoneName": "SharedSync-synthetic", "ownerRecordName": "_synthetic_owner"}}


class CloudKit:
    def __init__(self):
        self.favorite = False
        self.tag = 1
        self.deleted = False
        self.calls = []
        self.conflicts = 0
        self.failure = None
        self.empty_reply = False
        self.omit_fields_in_modify = False
        self.lookup_failures = []  # raised by the next lookups, in order
        self.before_modify = lambda: None

    def record(self):
        return CKRecord(recordName="photo", recordType="CPLAsset", recordChangeTag=str(self.tag), fields={
            "isFavorite": {"type": "INT64", "value": int(self.favorite)}, "isDeleted": {"type": "INT64", "value": int(self.deleted)},
        })

    def lookup(self, *, record_names, zone_id):
        self.calls.append(("lookup", record_names, zone_id))
        if self.lookup_failures:
            raise self.lookup_failures.pop(0)
        return SimpleNamespace(records=[self.record()])

    def modify(self, *, operations, zone_id, atomic):
        self.calls.append(("modify", operations, zone_id, atomic))
        self.before_modify()
        if self.failure:
            raise self.failure
        if self.conflicts:
            self.conflicts -= 1
            self.tag += 1
            raise PhotosApiError("conflict", payload={"records": [{"recordName": "photo", "serverErrorCode": "CONFLICT"}]})
        operation, = operations
        assert operation.record.recordChangeTag == str(self.tag)
        assert operation.operationType == "update"
        fav = operation.record.fields.get_value("isFavorite")
        if fav is not None:
            self.favorite = bool(fav)
        deleted = operation.record.fields.get_value("isDeleted")
        if deleted is not None:
            self.deleted = bool(deleted)
        self.tag += 1
        if self.empty_reply:
            return SimpleNamespace(records=[])
        if self.omit_fields_in_modify:
            return SimpleNamespace(records=[CKRecord(recordName="photo", recordType="CPLAsset",
                                                     recordChangeTag=str(self.tag), fields={})])
        return SimpleNamespace(records=[self.record()])


class BusyCodeTests(unittest.TestCase):
    def test_an_atomic_batch_with_no_record_at_fault_counts_as_busy_and_never_as_a_sign_out(self):
        def rejected(*records, **top):
            detail = "; ".join(f"{r.get('recordName')}: {r.get('serverErrorCode')}" for r in records)
            return PhotosApiError(f"CloudKit rejected -- {detail}", payload={"records": list(records), **top})
        atomic = {"recordName": "A401-IN-B", "serverErrorCode": "ATOMIC_ERROR"}  # "401" in the message
        cases = [  # (error, busy_code)
            (rejected(atomic), "ATOMIC_ERROR"),
            (rejected(atomic, {"recordName": "C", "serverErrorCode": "ATOMIC_ERROR"}), "ATOMIC_ERROR"),
            (rejected(atomic, {"recordName": "C"}), "ATOMIC_ERROR"),  # a record without an error
            (rejected(atomic, {"recordName": "C", "serverErrorCode": "ZONE_BUSY"}), "ZONE_BUSY"),
            (rejected(atomic, {"recordName": "C", "serverErrorCode": "BAD_REQUEST"}), None),  # C is at fault
            (rejected(), None),
            (rejected({"recordName": "C"}), None),
            (PhotosApiError("no payload"), None),
        ]
        for exc, code in cases:
            with self.subTest(exc=str(exc)):
                self.assertEqual(busy_code(exc), code)
                if code:
                    self.assertFalse(_is_auth_error(exc))
                    self.assertTrue(_is_transient_error(exc))


class FavoriteWritesTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.out = io.StringIO()
        self.server = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                                 session_dir=root / "session", out_stream=self.out, err_stream=io.StringIO())
        self.server.db.claim_library("", "synthetic")
        self.asset = _FakeAsset("photo", "synthetic.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
        self.row = _asset_to_row(self.asset, "PrimarySync")
        self.server.db.upsert_asset_batch([self.row])
        self.cloud = CloudKit()
        self.library = SimpleNamespace(zone_id=dict(PRIMARY_ZONE), _client=self.cloud)
        self.server._libraries = {"primary": self.library}
        self.server._auth_ready.set()
        self.server.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})

    def tearDown(self):
        self.server.shutdown()
        self.tmp.cleanup()

    def send(self, **fields):
        self.server.handle_command({"cmd": "set_favorite", "id": 2, "source_id": "icloud",
                                    "asset_ids": ["photo"], "favorite": True, **fields})
        if self.server._asset_write_thread:
            self.server._asset_write_thread.join(timeout=3)
            self.assertFalse(self.server._asset_write_thread.is_alive())
        return [e for e in _parse_events(self.out) if e.get("event") == "favorite_result"][-1]

    def local_favorite(self):
        with self.server.db._lock:
            return bool(self.server.db._conn.execute(
                "SELECT is_favorite FROM assets WHERE source_id='icloud' AND asset_id='photo'").fetchone()[0])

    def test_photo_and_video_primary_and_shared_library_round_trip(self):
        for zone, video in (("PrimarySync", False), ("SharedSync-synthetic", True)):
            with self.subTest(zone=zone):
                self.library.zone_id = ZONE_IDS[zone]
                self.server.db.upsert_asset_batch([dataclasses.replace(self.row, zone_name=zone,
                                                                      item_type="video" if video else "image")])
                self.assertTrue(self.send()["ok"])
                self.assertTrue(self.local_favorite())
                self.assertTrue(self.send(favorite=False)["ok"])
                self.assertFalse(self.local_favorite())
                _, operations, zid, atomic = [c for c in self.cloud.calls if c[0] == "modify"][-1]
                op, = operations
                # Exactly the zone the library was opened with: Personal without an owner, as
                # pyicloud addresses it, a shared library with its owner.
                self.assertEqual(zid.model_dump(exclude_none=True), ZONE_IDS[zone])
                self.assertEqual(op.record.zoneID.model_dump(exclude_none=True), ZONE_IDS[zone])
                self.assertTrue(atomic)
                record = op.record.model_dump(exclude_none=True)
                self.assertEqual(record["recordName"], "photo")
                self.assertEqual(record["recordType"], "CPLAsset")
                self.assertEqual(set(record["fields"]), {"isFavorite"})
                self.assertEqual(record["fields"]["isFavorite"]["value"], 0)
        self.assertTrue(any(e.get("event") == "catalog_batch" for e in _parse_events(self.out)))

    def test_cloudkit_fields_without_type_wrappers_are_supported(self):
        self.cloud.record = lambda: CKRecord(
            recordName="photo", recordType="CPLAsset", recordChangeTag=str(self.cloud.tag),
            fields={"isFavorite": {"value": int(self.cloud.favorite)}, "isDeleted": {"value": 0}})
        self.assertTrue(self.send()["ok"])
        self.assertTrue(self.local_favorite())
        self.assertTrue(self.send(favorite=False)["ok"])
        self.assertFalse(self.local_favorite())

    def test_record_conflict_refetches_and_retries_once(self):
        self.cloud.conflicts = 1
        self.assertTrue(self.send()["ok"])
        self.assertEqual([c[0] for c in self.cloud.calls], ["lookup", "modify", "lookup", "modify"])
        self.assertTrue(self.local_favorite())

    def test_second_conflict_and_network_failure_leave_catalog_unchanged_then_recover(self):
        for conflict in (True, False):
            with self.subTest(conflict=conflict):
                self.cloud.calls.clear()
                self.cloud.conflicts = 2 if conflict else 0
                self.cloud.failure = None if conflict else ConnectionError("offline")
                self.assertFalse(self.send()["ok"])
                self.assertFalse(self.local_favorite())
                self.assertEqual(len([c for c in self.cloud.calls if c[0] == "modify"]), 2 if conflict else 1)
        self.cloud.failure = None
        self.assertTrue(self.send()["ok"])
        self.assertTrue(self.local_favorite())

    def test_unavailable_malformed_shared_album_and_unknown_targets_never_write(self):
        cases = [{"source_id": "icloud_shared"}, {"source_id": "local:test"}, {"asset_ids": ["missing"]},
                 {"favorite": 1}, {"favorite": "true"}, {"asset_ids": "photo"}, {"asset_ids": [["photo"]]}, {"asset_ids": []}]
        for fields in cases:
            self.assertFalse(self.send(**fields)["ok"])
        self.server._icloud_writes = False
        self.assertFalse(self.send()["ok"])
        self.server._icloud_writes = True
        self.server._auth_ready.clear()
        self.assertFalse(self.send()["ok"])
        self.assertFalse(self.cloud.calls)
        self.assertFalse(self.local_favorite())

    def test_deleted_record_and_empty_acknowledgement_are_failures(self):
        self.cloud.deleted = True
        self.assertFalse(self.send()["ok"])
        self.assertFalse(any(c[0] == "modify" for c in self.cloud.calls))
        self.cloud.deleted = False
        self.cloud.empty_reply = True
        self.assertFalse(self.send()["ok"])
        self.assertFalse(self.local_favorite())

    def test_inflight_sync_cannot_overwrite_a_confirmed_heart(self):
        self.server._favorite_sync_active = True
        self.assertTrue(self.send()["ok"])
        self.server._upsert_asset_batch([dataclasses.replace(self.row, is_favorite=False)])
        self.assertTrue(self.local_favorite())
        # The next sync uses fresh CloudKit state; changes from another device still win.
        with patch.object(self.server, "_ensure_libraries", return_value={}):
            self.server._run_sync("incremental")
        self.server._upsert_asset_batch([dataclasses.replace(self.row, is_favorite=False)])
        self.assertFalse(self.local_favorite())

    def test_next_write_is_accepted_as_soon_as_previous_result_arrives(self):
        finished = threading.Event()
        emit = self.server._emit
        def reply_then_write(message):
            emit(message)
            if message.get("event") == "favorite_result":
                if message["id"] == 2:
                    self.server.handle_command({"cmd": "set_favorite", "id": 3, "source_id": "icloud",
                                                "asset_ids": ["photo"], "favorite": False})
                elif message["id"] == 3:
                    finished.set()
        with patch.object(self.server, "_emit", side_effect=reply_then_write):
            self.server.handle_command({"cmd": "set_favorite", "id": 2, "source_id": "icloud",
                                        "asset_ids": ["photo"], "favorite": True})
            self.assertTrue(finished.wait(timeout=3))
            self.server._asset_write_thread.join(timeout=3)
        replies = [e for e in _parse_events(self.out) if e.get("event") == "favorite_result"]
        self.assertEqual([(e["id"], e["ok"]) for e in replies], [(2, True), (3, True)])
        self.assertFalse(self.local_favorite())

    def test_expired_auth_revokes_capability_and_retains_local_data(self):
        self.cloud.failure = PhotosAuthError("forbidden")
        self.assertFalse(self.send()["ok"])
        self.assertFalse(self.server.capabilities()["canFavorite"])
        self.assertFalse(self.local_favorite())
        self.assertIsNotNone(self.server.db.lookup_asset_zone("photo", "icloud"))

    def test_sign_out_during_lookup_prevents_the_modify_call(self):
        original = self.cloud.lookup
        def expire(**kwargs):
            result = original(**kwargs)
            self.server._auth_ready.clear()
            return result
        self.cloud.lookup = expire
        self.assertFalse(self.send()["ok"])
        self.assertFalse(any(c[0] == "modify" for c in self.cloud.calls))
        self.assertFalse(self.local_favorite())

    def test_while_writing_second_request_is_rejected_without_spawning_work(self):
        entered, release = threading.Event(), threading.Event()
        def hold():
            entered.set()
            release.wait(timeout=3)
        self.cloud.before_modify = hold
        try:
            self.server.handle_command({"cmd": "set_favorite", "id": 7, "source_id": "icloud",
                                        "asset_ids": ["photo"], "favorite": True})
            self.assertTrue(entered.wait(timeout=3))
            self.server.handle_command({"cmd": "set_favorite", "id": 8, "source_id": "icloud",
                                        "asset_ids": ["photo"], "favorite": False})
            result = [e for e in _parse_events(self.out) if e.get("id") == 8][-1]
            self.assertEqual(result["code"], "write_busy")
        finally:
            release.set()
        self.server._asset_write_thread.join(timeout=3)
        self.assertTrue(self.local_favorite())


class DeleteWritesTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.out = io.StringIO()
        self.server = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                                 session_dir=root / "session", out_stream=self.out, err_stream=io.StringIO())
        self.server.db.claim_library("", "synthetic")
        self.asset = _FakeAsset("photo", "synthetic.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
        self.row = _asset_to_row(self.asset, "PrimarySync")
        self.server.db.upsert_asset_batch([self.row])
        self.cloud = CloudKit()
        self.library = SimpleNamespace(zone_id=dict(PRIMARY_ZONE), _client=self.cloud)
        self.server._libraries = {"primary": self.library}
        self.server._auth_ready.set()
        self.server.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})

    def tearDown(self):
        self.server.shutdown()
        self.tmp.cleanup()

    def send(self, **fields):
        self.server.handle_command({"cmd": "delete_asset", "id": 2, "source_id": "icloud",
                                    "asset_ids": ["photo"], **fields})
        if self.server._asset_write_thread:
            self.server._asset_write_thread.join(timeout=3)
            self.assertFalse(self.server._asset_write_thread.is_alive())
        return [e for e in _parse_events(self.out) if e.get("event") == "delete_result"][-1]

    def local_deleted(self):
        with self.server.db._lock:
            return bool(self.server.db._conn.execute(
                "SELECT is_deleted FROM assets WHERE source_id='icloud' AND asset_id='photo'").fetchone()[0])

    def test_photo_and_video_primary_and_shared_library_soft_delete(self):
        for zone, video in (("PrimarySync", False), ("SharedSync-synthetic", True)):
            with self.subTest(zone=zone):
                self.cloud.deleted = False
                self.library.zone_id = ZONE_IDS[zone]
                self.server.db.upsert_asset_batch([dataclasses.replace(self.row, zone_name=zone,
                                                                      is_deleted=False,
                                                                      item_type="video" if video else "image")])
                self.assertTrue(self.send()["ok"])
                self.assertTrue(self.local_deleted())
                _, operations, zid, atomic = [c for c in self.cloud.calls if c[0] == "modify"][-1]
                op, = operations
                # Exactly the zone the library was opened with: Personal without an owner, as
                # pyicloud addresses it, a shared library with its owner.
                self.assertEqual(zid.model_dump(exclude_none=True), ZONE_IDS[zone])
                self.assertEqual(op.record.zoneID.model_dump(exclude_none=True), ZONE_IDS[zone])
                self.assertTrue(atomic)
                self.assertEqual(op.operationType, "update")
                record = op.record.model_dump(exclude_none=True)
                self.assertEqual(record["recordName"], "photo")
                self.assertEqual(record["recordType"], "CPLAsset")
                # Only sets isDeleted=1 (Recently Deleted), never expunges or mutates other fields.
                self.assertEqual(set(record["fields"]), {"isDeleted"})
                self.assertEqual(record["fields"]["isDeleted"]["value"], 1)
        self.assertTrue(any(e.get("event") == "catalog_batch" and e.get("deleted") == 1
                            for e in _parse_events(self.out)))

    def test_confirmation_fallback_lookup_handles_deleted_record_when_modify_omits_fields(self):
        self.cloud.omit_fields_in_modify = True
        self.assertTrue(self.send()["ok"])
        self.assertTrue(self.local_deleted())
        self.assertEqual([c[0] for c in self.cloud.calls], ["lookup", "modify", "lookup"])

    def test_a_busy_confirmation_lookup_is_sent_again_not_the_delete(self):
        self.cloud.omit_fields_in_modify = True
        busy = PhotosApiError("Authentication required for Account. (409)", status=409,
                              payload={"serverErrorCode": "TRY_AGAIN_LATER"})
        self.cloud.before_modify = lambda: self.cloud.lookup_failures.append(busy)  # the lookup after it is busy
        with patch("chitra_sync.writes.BUSY_BACKOFF_S", (0, 0, 0)):
            self.assertTrue(self.send()["ok"])
        self.assertTrue(self.local_deleted())
        self.assertEqual([c[0] for c in self.cloud.calls], ["lookup", "modify", "lookup", "lookup"])

    def test_record_conflict_refetches_and_retries_once(self):
        self.cloud.conflicts = 1
        self.assertTrue(self.send()["ok"])
        self.assertEqual([c[0] for c in self.cloud.calls], ["lookup", "modify", "lookup", "modify"])
        self.assertTrue(self.local_deleted())

    def test_second_conflict_and_network_failure_leave_catalog_unchanged_then_recover(self):
        for conflict in (True, False):
            with self.subTest(conflict=conflict):
                self.cloud.calls.clear()
                self.cloud.conflicts = 2 if conflict else 0
                self.cloud.failure = None if conflict else ConnectionError("offline")
                self.assertFalse(self.send()["ok"])
                self.assertFalse(self.local_deleted())
                self.assertEqual(len([c for c in self.cloud.calls if c[0] == "modify"]), 2 if conflict else 1)
        self.cloud.failure = None
        self.assertTrue(self.send()["ok"])
        self.assertTrue(self.local_deleted())

    def test_unavailable_malformed_shared_album_and_unknown_targets_never_delete(self):
        cases = [{"source_id": "icloud_shared"}, {"source_id": "local:test"}, {"asset_ids": ["missing"]},
                 {"asset_ids": [""]}, {"asset_ids": "photo"}, {"asset_ids": [["photo"]]}, {"asset_ids": []}]
        for fields in cases:
            self.assertFalse(self.send(**fields)["ok"])
        self.server._icloud_writes = False
        self.assertFalse(self.send()["ok"])
        self.server._icloud_writes = True
        self.server._auth_ready.clear()
        self.assertFalse(self.send()["ok"])
        self.assertFalse(self.cloud.calls)
        self.assertFalse(self.local_deleted())

    def test_already_deleted_and_empty_acknowledgement_fail(self):
        self.cloud.deleted = True
        self.assertFalse(self.send()["ok"])
        self.assertFalse(any(c[0] == "modify" for c in self.cloud.calls))
        self.cloud.deleted = False
        self.cloud.empty_reply = True
        self.assertFalse(self.send()["ok"])
        self.assertFalse(self.local_deleted())

    def test_inflight_sync_cannot_resurrect_a_confirmed_delete(self):
        self.server._favorite_sync_active = True
        self.assertTrue(self.send()["ok"])
        self.server._upsert_asset_batch([dataclasses.replace(self.row, is_deleted=False)])
        self.assertTrue(self.local_deleted())
        # Next sync reads fresh server state: a photo restored on another device returns.
        with patch.object(self.server, "_ensure_libraries", return_value={}):
            self.server._run_sync("incremental")
        self.server._upsert_asset_batch([dataclasses.replace(self.row, is_deleted=False)])
        self.assertFalse(self.local_deleted())

    def test_expired_auth_revokes_capabilities_and_preserves_local_data(self):
        self.cloud.failure = PhotosAuthError("forbidden")
        self.assertFalse(self.send()["ok"])
        self.assertFalse(self.server.capabilities()["canDelete"])
        self.assertFalse(self.server.capabilities()["canFavorite"])
        self.assertFalse(self.local_deleted())

    def test_sign_out_during_lookup_prevents_the_modify_call(self):
        original = self.cloud.lookup
        def expire(**kwargs):
            result = original(**kwargs)
            self.server._auth_ready.clear()
            return result
        self.cloud.lookup = expire
        self.assertFalse(self.send()["ok"])
        self.assertFalse(any(c[0] == "modify" for c in self.cloud.calls))
        self.assertFalse(self.local_deleted())

    def test_concurrent_delete_or_favorite_rejected_with_write_busy(self):
        entered, release = threading.Event(), threading.Event()
        def hold():
            entered.set()
            release.wait(timeout=3)
        self.cloud.before_modify = hold
        try:
            self.server.handle_command({"cmd": "delete_asset", "id": 7, "source_id": "icloud", "asset_ids": ["photo"]})
            self.assertTrue(entered.wait(timeout=3))
            self.server.handle_command({"cmd": "delete_asset", "id": 8, "source_id": "icloud", "asset_ids": ["photo"]})
            self.server.handle_command({"cmd": "set_favorite", "id": 9, "source_id": "icloud",
                                        "asset_ids": ["photo"], "favorite": True})
            res8 = [e for e in _parse_events(self.out) if e.get("id") == 8][-1]
            res9 = [e for e in _parse_events(self.out) if e.get("id") == 9][-1]
            self.assertEqual(res8["code"], "write_busy")
            self.assertEqual(res9["code"], "write_busy")
        finally:
            release.set()
        self.server._asset_write_thread.join(timeout=3)
        self.assertTrue(self.local_deleted())


class BatchWritesTests(unittest.TestCase):
    """Favorite and Delete for a selection (#501), with pyicloud's own library and client under
    the sidecar: it raises for a whole batch when one record in it failed."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        root = Path(self.tmp.name)
        self.hosts = CloudKitHosts(str(root / "cookies"))
        self.out = io.StringIO()
        self.server = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                                 session_dir=root / "session", out_stream=self.out, err_stream=io.StringIO())
        self.addCleanup(self.server.shutdown)
        self.server.db.claim_library("", "synthetic")
        self.server._api = SimpleNamespace(photos=self.hosts.photos)
        self.server._auth_ready.set()
        self.server.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})
        self.server._ensure_libraries()
        self.enterContext(patch("chitra_sync.writes.BUSY_BACKOFF_S", (0, 0, 0)))

    def photos(self, *names, zone="PrimarySync"):
        for name in names:
            self.hosts.asset(name, zone)
        self.server.db.upsert_asset_batch([_asset_to_row(
            _FakeAsset(n, f"{n}.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), zone) for n in names])
        return list(names)

    def write(self, ids, cmd="set_favorite", **fields):
        self.hosts.requests.clear()
        self.server.handle_command({"cmd": cmd, "id": 9, "source_id": "icloud", "asset_ids": ids,
                                    **({"favorite": True} if cmd == "set_favorite" else {}), **fields})
        if self.server._asset_write_thread:
            self.server._asset_write_thread.join(timeout=10)
        return [e for e in _parse_events(self.out) if e["event"] in ("favorite_result", "delete_result")][-1]

    def sent(self):
        """The photos of each modify request."""
        return [[op["record"]["recordName"] for op in body["operations"]]
                for _, body in self.hosts.sent("/records/modify")]

    def catalog(self, column):
        with self.server.db._lock:
            return {r[0] for r in self.server.db._conn.execute(f"SELECT asset_id FROM assets WHERE {column} = 1")}

    def fail_second_batch(self, *answer):
        lookups = []

        def on_lookup():
            lookups.append(1)
            if len(lookups) == 2:
                self.hosts.modify_answers = [answer]
        self.hosts.on_lookup = on_lookup

    def test_a_batch_sets_one_field_on_exactly_the_photos_named(self):
        mine = self.photos(*(f"P{n:03}" for n in range(250)))
        shared = self.photos("S1", "S2", zone="SharedSync-A")
        self.photos("BYSTANDER")
        for cmd, field, column in (("set_favorite", "isFavorite", "is_favorite"), ("delete_asset", "isDeleted", "is_deleted")):
            with self.subTest(cmd):
                result = self.write([*mine, "S1", *mine[:5]], cmd)  # a repeated name is written once
                self.assertTrue(result["ok"], result)
                self.assertEqual((set(result["done"]), result["failed"]), ({*mine, "S1"}, []))
                self.assertEqual(self.sent(), [mine[:100], mine[100:200], mine[200:], ["S1"]])
                self.assertEqual([body["zoneID"]["zoneName"] for _, body in self.hosts.sent("/records/modify")],
                                 ["PrimarySync"] * 3 + ["SharedSync-A"])
                for _, body in self.hosts.sent("/records/modify"):
                    for op in body["operations"]:
                        self.assertEqual(op["operationType"], "update")
                        self.assertEqual(op["record"]["recordType"], "CPLAsset")
                        # Never isExpunged, never another field.
                        self.assertEqual({k: v["value"] for k, v in op["record"]["fields"].items()}, {field: 1})
                self.assertEqual(self.catalog(column), {*mine, "S1"})
                untouched = [self.hosts.assets_in[zone][n]["fields"][field]["value"]
                             for zone, n in (("PrimarySync", "BYSTANDER"), ("SharedSync-A", shared[1]))]
                self.assertEqual(untouched, [0, 0])
        self.assertEqual(self.catalog("in_recently_deleted"), {*mine, "S1"})

    def test_each_photo_gets_its_own_result_and_only_conflicts_and_busy_ones_are_sent_again(self):
        ids = self.photos("GOOD", "CHANGED", "CONTESTED", "BUSY", "REFUSED", "GONE")
        del self.hosts.assets_in["PrimarySync"]["GONE"]
        self.hosts.record_errors = {"CHANGED": ["CONFLICT"], "CONTESTED": ["CONFLICT", "CONFLICT"],
                                    "BUSY": ["ZONE_BUSY"], "REFUSED": ["BAD_REQUEST"]}
        result = self.write([*ids, "UNKNOWN"])
        self.assertEqual((result["ok"], result["code"]), (False, "favorite_failed"))
        self.assertEqual(set(result["done"]), {"GOOD", "CHANGED", "BUSY"})
        self.assertEqual({f["asset_id"]: f["code"] for f in result["failed"]},
                         {"CONTESTED": "refused", "REFUSED": "refused", "GONE": "unavailable", "UNKNOWN": "unavailable"})
        self.assertEqual([set(batch) for batch in self.sent()],
                         [{"GOOD", "CHANGED", "CONTESTED", "BUSY", "REFUSED"}, {"CHANGED", "CONTESTED", "BUSY"}])
        looked_up = [{r["recordName"] for r in body["records"]} for _, body in self.hosts.sent("/records/lookup")]
        self.assertEqual(looked_up, [set(ids), {"CHANGED", "CONTESTED"}])  # a fresh change tag for the conflicts
        self.assertEqual(self.catalog("is_favorite"), {"GOOD", "CHANGED", "BUSY"})

    def test_a_photo_gone_by_the_second_look_is_not_sent_again(self):
        ids = self.photos("GOOD", "VANISHED")
        self.hosts.record_errors = {"VANISHED": ["CONFLICT"]}
        lookups = []

        def on_lookup():
            lookups.append(1)
            if len(lookups) == 2:  # the look for a fresh change tag, after the conflict
                del self.hosts.assets_in["PrimarySync"]["VANISHED"]
        self.hosts.on_lookup = on_lookup
        result = self.write(ids)
        self.assertEqual(result["done"], ["GOOD"])
        self.assertEqual({f["asset_id"]: f["code"] for f in result["failed"]}, {"VANISHED": "unavailable"})
        self.assertEqual([set(batch) for batch in self.sent()], [{"GOOD", "VANISHED"}])

    def an_answer_leaves_a_photo_out_while_another_is(self, error):
        ids = self.photos("GOOD", "SILENT", "LATER")
        self.hosts.left_out_of_answers = {"SILENT"}
        self.hosts.record_errors = {"LATER": [error]}
        result = self.write(ids)
        self.assertEqual(result["done"], ["GOOD"])
        self.assertEqual({f["asset_id"]: f["code"] for f in result["failed"]},
                         {"SILENT": "not_confirmed", "LATER": "not_confirmed"})
        self.assertEqual([set(batch) for batch in self.sent()], [{"GOOD", "SILENT", "LATER"}])

    def test_an_answer_that_leaves_a_photo_out_ends_the_run_for_a_busy_one_too(self):
        self.an_answer_leaves_a_photo_out_while_another_is("ZONE_BUSY")

    def test_an_answer_that_leaves_a_photo_out_ends_the_run_for_a_changed_one_too(self):
        self.an_answer_leaves_a_photo_out_while_another_is("CONFLICT")

    def test_a_failure_partway_sends_nothing_again_and_says_what_was_stored(self):
        ids = self.photos(*(f"P{n:03}" for n in range(300)))
        partial = {"records": [{"recordName": n, "recordType": "CPLAsset", "recordChangeTag": "t",
                                "fields": {"isDeleted": {"type": "INT64", "value": 1}}} for n in ids[100:199]]}
        for name, answer, stored, state in (
                ("ambiguous", (500, {"serverErrorCode": "INTERNAL_ERROR"}), 100, []),
                ("left out of the answer", (200, partial), 199, []),
                ("expired", (401, {"reason": "Unauthorized"}), 100, ["session_expired"])):
            with self.subTest(name):
                self.photos(*ids)  # live again
                with self.server.db._write() as cur:
                    cur.execute("UPDATE assets SET is_deleted = 0, in_recently_deleted = 0")
                self.fail_second_batch(*answer)
                self.out.seek(0)
                self.out.truncate()
                result = self.write(ids, "delete_asset")
                self.assertEqual(self.sent(), [ids[:100], ids[100:200]])  # each once, and no third
                self.assertEqual(set(result["done"]), set(ids[:stored]))
                self.assertEqual({f["asset_id"]: f["code"] for f in result["failed"]},
                                 dict.fromkeys(ids[stored:], "not_confirmed"))
                self.assertEqual(self.catalog("is_deleted"), set(ids[:stored]))
                # The answer comes first: the UI drops a write that is open when the session ends.
                ends = [e.get("state") or e["event"] for e in _parse_events(self.out)
                        if e["event"] in ("auth_state", "delete_result")]
                self.assertEqual(ends, ["delete_result", *state])

    def test_a_timeout_is_not_sent_again(self):
        ids = self.photos("A", "B")
        client = self.server._ensure_libraries()["root"]._client
        with patch.object(client, "modify", side_effect=TimeoutError("read timed out")) as modify:
            result = self.write(ids)
        self.assertEqual(modify.call_count, 1)
        self.assertEqual({f["asset_id"]: f["code"] for f in result["failed"]}, dict.fromkeys(ids, "not_confirmed"))
        self.assertEqual(self.catalog("is_favorite"), set())

    def test_photos_accepted_without_their_field_are_read_again_not_sent_again(self):
        ids = self.photos("A", "B")
        self.hosts.asset_reply_omits_fields = True
        self.assertEqual(set(self.write(ids, "delete_asset")["done"]), set(ids))
        self.assertEqual(self.sent(), [ids])

    def test_no_request_goes_out_once_writes_are_not_allowed(self):
        """Lookups, those of a busy, a changed or an unclear photo or album included (#784)."""
        self.photos("P")
        lib = self.server._ensure_libraries()["root"]
        conflict = (200, {"records": [{"recordName": name, "serverErrorCode": "CONFLICT"} for name in ("P", "AL")]})
        look, change = "/records/lookup", "/records/modify"
        cases = {  # what is asked, the answers to the first changes, and all the requests
            "update_assets": (lambda allowed: writes.update_assets(
                lib, ["P"], "isFavorite", 1, on_done=lambda _: None, authorize=allowed),
                [conflict], [look, look, change, look, change, look]),
            "add_batch_to_album": (lambda allowed: writes.add_batch_to_album(
                lib, ["P"], "AL", on_added=lambda _: None, on_unavailable=lambda _: None, authorize=allowed),
                [BUSY], [look, look, change, change]),
            "remove_batch_from_album": (lambda allowed: writes.remove_batch_from_album(
                lib, ["P"], "AL", on_removed=lambda _: None, authorize=allowed), [BUSY], [change, change]),
            "create_album": (lambda allowed: writes.create_album(lib, "Trip", authorize=allowed),
                             [], [change, look, look]),
            "delete_album": (lambda allowed: writes.delete_album(lib, "AL", authorize=allowed),
                             [conflict, (200, {"records": []})], [look, look, change, look, change, look]),
        }
        for name, (run, answers, requests) in cases.items():
            for allowed in range(len(requests) + 1):
                with self.subTest(name, allowed=allowed):
                    self.photos("P")
                    self.hosts.album("AL", "Album")
                    self.hosts.asset_reply_omits_fields = True
                    self.hosts.album_fields_omitted = {"isDeleted"} if name == "create_album" else set()
                    self.hosts.lookup_errors = ["ZONE_BUSY"]
                    self.hosts.modify_answers = list(answers)
                    self.hosts.requests.clear()
                    may = lambda: len(self.hosts.requests) < allowed  # noqa: E731
                    if allowed < len(requests):
                        with self.assertRaises((ValueError, writes.NotConfirmed)):
                            run(may)
                    elif name == "delete_album":  # which this iCloud never confirms
                        with self.assertRaises(writes.NotConfirmed):
                            run(may)
                    else:
                        run(may)
                    self.assertEqual([endpoint for _, endpoint, _ in self.hosts.requests], requests[:allowed])

    def test_too_many_photos_are_refused_before_anything_is_sent(self):
        ids = self.photos(*(f"P{n:03}" for n in range(501)))
        for cmd in ("set_favorite", "delete_asset"):
            self.assertEqual(self.write(ids, cmd)["code"], "invalid_request")
            self.assertEqual(self.hosts.requests, [])
        self.assertTrue(self.write(ids[:500])["ok"])

    def test_a_sync_that_read_the_photos_before_cannot_undo_the_batch(self):
        ids = self.photos("A", "B")
        rows = [_asset_to_row(_FakeAsset(n, f"{n}.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), "PrimarySync")
                for n in ids]
        self.server._favorite_sync_active = True
        self.assertTrue(self.write(ids)["ok"])
        self.assertTrue(self.write(ids, "delete_asset")["ok"])
        self.server._upsert_asset_batch(rows)
        self.assertEqual((self.catalog("is_favorite"), self.catalog("is_deleted")), (set(ids), set(ids)))


if __name__ == "__main__":
    unittest.main()
