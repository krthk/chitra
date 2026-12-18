"""The read-write upload probe (#235) against a fake iCloud library: never the network."""

import base64
import datetime as dt
import hashlib
import inspect
import io
import json
import os
from pathlib import Path
import stat
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

import requests

from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError
from pyicloud.services.photos.models import PhotosPutAssetResult, PhotosPutAssetStatus
from pyicloud.services.photos.service import BasePhotoAlbum, PhotoAlbum, PhotoLibrary

from chitra_sync import upload_probe as probe
from chitra_sync.probe import _discover_libraries
from test_libraries import PERSONAL as PERSONAL_ZONE, CloudKitHosts

MEDIA = probe.REPO_MEDIA_DIR
EMBEDDED_SUFFIXES = (".jpg", ".heic", ".mov", ".mp4")  # files that carry the embedded date
# No reply at all: the album or file may be stored. (A reply lacking fields is writes' to settle, #263.)
NO_REPLY = PhotosApiError("Request failed to iCloud")


def busy():
    """What pyicloud raises for CloudKit's 409 TRY_AGAIN_LATER, reason rewritten (#267)."""
    return PhotosApiError("Authentication required for Account. (409)", status=409, payload={
        "serverErrorCode": "TRY_AGAIN_LATER", "reason": "Sync zone CAS Op-Lock failed."})


def atomic_error(record_name):
    """What pyicloud raises for the album add of the third live run (#274): a 200 whose only
    record failed with ATOMIC_ERROR."""
    return PhotosApiError(f"CloudKit rejected 1 record(s) -- {record_name}: ATOMIC_ERROR (atomic batch failed)",
                          payload={"records": [{"recordName": record_name, "serverErrorCode": "ATOMIC_ERROR",
                                                "reason": "atomic batch failed"}]})


def _record(name, kind, tag, **fields):
    return CKRecord(recordName=name, recordType=kind, recordChangeTag=str(tag),
                    fields={k: {"type": "INT64", "value": v} for k, v in fields.items()})


class FakeAlbum:
    def __init__(self, icloud, album_id):
        self.icloud, self.id = icloud, album_id
        self.name = icloud.albums[album_id]["title"]

    def _get_photos_at(self, offset, direction, count):
        del offset, direction
        members = [a for (a, alb) in self.icloud.relations if alb == self.id and not self.icloud.assets[a]["deleted"]
                   and a not in self.icloud.unlisted]
        return [SimpleNamespace(id=a) for a in members[:count]]

    def _get_len(self):
        return sum(alb == self.id for _, alb in self.icloud.relations)

    def delete(self):
        self.icloud.log.append(("album_delete", self.id))
        if self.icloud.album_delete_fails:
            return False
        self.icloud.albums[self.id]["deleted"] = True
        return True


class FakeICloud:
    """The Personal library as the probe reaches it: pyicloud's upload client, CloudKit
    records/lookup and records/modify, and the album listing. Holds one album and one
    photo of the owner's that the probe must never touch."""

    zone_id = {"zoneName": "PrimarySync"}
    correlated_album_creation_available = True

    def __init__(self):
        self._client = self
        self._uploader = object()
        self.all = SimpleNamespace(_client=self)
        self.assets = {"OWNER_A": {"name": "IMG_0001.HEIC", "deleted": False, "tag": 1, "master": "OWNER_M",
                                   "suffix": ".heic", "live": False, "mtime": 0}}
        self.by_checksum = {}
        self.albums = {"OWNER_ALBUM": {"title": "Holiday", "deleted": False}}
        self.relations = {("OWNER_A", "OWNER_ALBUM")}
        self.log = []  # every write and read-back, in order
        self.reject = {}  # suffix -> Apple's error message
        self.fail_on = {}  # (call, suffix or record) -> exception, or a list of them raised one per call
        self.duplicate_of = {}  # suffix -> an asset iCloud claims it already holds
        self.pair_live = False
        self.album_listing_lag = 0  # listings that still miss a new album
        self.album_lookup_errors: list[str] = []  # serverErrorCodes for the album in the next lookups ("": none)
        self.album_delete_fails = False
        self.delete_fails = set()
        # As on real accounts: album records, in replies and listings, come without isDeleted (#263).
        self.albums_without_is_deleted = False
        self.fail_after_storing = {}  # suffix or "album" -> raised once iCloud has stored it
        self.store_again_then_fail = None  # a re-upload is stored as a second copy, then this is raised
        self.lookups_fail = None  # raised by the album listing and Recently Added, once something was written
        self.written = False
        self.malformed_read_back = set()  # suffixes whose read-back the probe can't parse
        self.unlisted = set()  # assets album listings leave out, though their relation is stored (#303)
        self.relation_rule = None  # (record, atomic) -> an exception to refuse the album add with, or None
        self.relation_requests = []  # (zoneID in the record, atomic) of each album add that reached the rule

    # --- pyicloud's PhotosCloudKitClient.upload_file ---
    def upload_file(self, path, *, zone_name, import_group=None):
        del import_group
        assert zone_name == "PrimarySync"
        p = Path(path)
        suffix = p.suffix.lower()
        self.log.append(("upload", p.name))
        if ("upload", suffix) in self.fail_on:
            raise self.fail_on[("upload", suffix)]
        if suffix in self.reject:
            raise PhotosApiError("Photos putAsset rejected the file", payload={
                "cplAsset": None, "response": {"status": 400, "errorMessage": self.reject[suffix]}})
        if suffix in self.duplicate_of:
            existing = self.duplicate_of[suffix]
            return self._result(existing, self.assets[existing]["master"], 409)
        checksum = hashlib.sha256(p.read_bytes()).hexdigest()
        if checksum in self.by_checksum and self.store_again_then_fail:
            n = len(self.assets)
            self.assets[f"NEWASSET{n:04d}"] = {"name": p.name, "deleted": False, "tag": 1, "master": f"NEWMASTER{n:04d}",
                                               "suffix": suffix, "live": False, "mtime": int(p.stat().st_mtime * 1000)}
            raise self.store_again_then_fail
        if checksum in self.by_checksum:
            existing = self.by_checksum[checksum]
            return self._result(existing, self.assets[existing]["master"], 409)
        if self.pair_live and suffix == ".mov":
            heic = next((a for a, rec in self.assets.items() if rec["name"] == p.with_suffix(".HEIC").name), None)
            if heic:
                self.assets[heic]["live"] = True
                self.by_checksum[checksum] = heic
                return self._result(heic, self.assets[heic]["master"], 200)
        n = len(self.assets)
        asset_id, master = f"NEWASSET{n:04d}", f"NEWMASTER{n:04d}"
        self.assets[asset_id] = {"name": p.name, "deleted": False, "tag": 1, "master": master, "suffix": suffix,
                                 "live": False, "mtime": int(p.stat().st_mtime * 1000)}
        self.by_checksum[checksum] = asset_id
        self.written = True
        if suffix in self.fail_after_storing:
            raise self.fail_after_storing[suffix]
        return self._result(asset_id, master, 200)

    # --- PhotoLibrary.recently_added(), newest first ---
    def recently_added(self):
        if self.lookups_fail and self.written:
            raise self.lookups_fail
        self.log.append(("recently_added",))
        return SimpleNamespace(photos=(SimpleNamespace(id=a, filename=rec["name"])
                                       for a, rec in reversed(self.assets.items()) if not rec["deleted"]))

    @staticmethod
    def _result(asset_id, master, status):
        return PhotosPutAssetResult(cplAsset=asset_id, cplMaster=master,
                                    response=PhotosPutAssetStatus(status=status))

    # --- PhotoLibrary._hydrate_uploaded_asset ---
    def _hydrate_uploaded_asset(self, result):
        rec = self.assets[result.cplAsset]
        self.log.append(("read_back", rec["name"]))
        video = rec["suffix"] in (".mov", ".mp4")
        embedded = rec["suffix"] in EMBEDDED_SUFFIXES
        when_ms = probe.EMBEDDED_MS if embedded else rec["mtime"]
        uti = {".jpg": "public.jpeg", ".png": "public.png", ".heic": "public.heic", ".gif": "com.compuserve.gif",
               ".tiff": "public.tiff", ".webp": "org.webmproject.webp", ".mov": "com.apple.quicktime-movie",
               ".mp4": "public.mpeg-4"}.get(rec["suffix"])
        return SimpleNamespace(
            id=result.cplAsset, asset_id=result.cplAsset, master_id=rec["master"], filename=rec["name"],
            item_type="movie" if video else "image", dimensions=(96, 64), is_live_photo=rec["live"],
            created=dt.datetime.fromtimestamp(when_ms / 1000, dt.timezone.utc), added_date=None,
            # Typed records, as pyicloud hands them over.
            asset_record=_record(result.cplAsset, "CPLAsset", rec["tag"],
                                 timeZoneOffset=probe.EMBEDDED_TZ_SEC if embedded else 0, isDeleted=int(rec["deleted"]),
                                 **({"duration": 1000} if video else {})),
            master_record=["not a record"] if rec["suffix"] in self.malformed_read_back else CKRecord(
                recordName=rec["master"], recordType="CPLMaster", fields={"itemType": {"type": "STRING", "value": uti}}),
            versions={})

    # --- CloudKit records/lookup and records/modify ---
    def lookup(self, *, record_names, zone_id, desired_keys=None):
        del zone_id, desired_keys
        records = []
        for name in record_names:
            if name in self.assets:
                rec = self.assets[name]
                records.append(_record(name, "CPLAsset", rec["tag"], isDeleted=int(rec["deleted"])))
            elif any(f"{a}-IN-{alb}" == name for a, alb in self.relations):
                records.append(_record(name, "CPLContainerRelation", 1))
            elif name in self.albums:
                error = self.album_lookup_errors.pop(0) if self.album_lookup_errors else ""
                records.append(SimpleNamespace(recordName=name, serverErrorCode=error) if error
                               else self._album_record(name))
            else:
                records.append(SimpleNamespace(recordName=name, serverErrorCode="NOT_FOUND"))
        return SimpleNamespace(records=records)

    def query(self, *, query, zone_id, results_limit):
        del zone_id, results_limit
        if query.recordType == "CheckIndexingState":
            return SimpleNamespace(records=[])
        assert query.recordType in ("CPLContainerRelationLiveByAssetDate", "CPLContainerRelationLiveByPosition")
        album_id = next(f.fieldValue.value for f in query.filterBy if f.fieldName == "parentId")
        return SimpleNamespace(records=[_record(f"{a}-IN-{alb}", "CPLContainerRelation", 1)
                                        for a, alb in self.relations if alb == album_id])

    def modify(self, *, operations, zone_id, atomic):
        assert zone_id.zoneName == "PrimarySync"
        assert atomic or operations[0].record.recordType == "CPLContainerRelation"
        (op,) = operations
        record = op.record
        if record.recordType == "CPLAlbum":
            return SimpleNamespace(records=[self._create_album(record)])
        key = ("modify", record.recordName.split("-IN-")[0])
        failure = self.fail_on.get(key)
        if isinstance(failure, list):
            failure = failure.pop(0) if failure else None
        if failure is not None:
            raise failure
        if record.recordType == "CPLContainerRelation":
            asset_id = record.fields.get_value("itemId")
            album_id = record.fields.get_value("containerId")
            self.relation_requests.append((record.zoneID is not None, atomic))
            if (asset_id, album_id) in self.relations:
                raise PhotosApiError("CloudKit rejected 1 record(s)", payload={"records": [
                    {"recordName": record.recordName, "serverErrorCode": "CONFLICT", "reason": "record exists"}]})
            refused = self.relation_rule(record, atomic) if self.relation_rule else None
            if refused is not None:
                raise refused
            self.log.append(("album_add", asset_id, album_id))
            self.relations.add((asset_id, album_id))
            return SimpleNamespace(records=[SimpleNamespace(recordName=record.recordName)])
        assert record.recordType == "CPLAsset" and op.operationType == "update"
        rec = self.assets[record.recordName]
        assert record.recordChangeTag == str(rec["tag"])
        if record.recordName in self.delete_fails:
            raise PhotosApiError("modify refused")
        if record.fields.get_value("isDeleted") is not None:
            self.log.append(("delete", record.recordName))
            rec["deleted"] = bool(record.fields.get_value("isDeleted"))
        rec["tag"] += 1
        return SimpleNamespace(records=[_record(record.recordName, "CPLAsset", rec["tag"],
                                                isDeleted=int(rec["deleted"]))])

    # --- albums ---
    def next_album_id(self):
        return f"NEWALBUM{len(self.albums)}"

    def _create_album(self, record):
        sent = record.model_dump(mode="json")
        album_id, title = sent["recordName"], base64.b64decode(sent["fields"]["albumNameEnc"]["value"]).decode()
        assert sent["fields"]["albumType"]["value"] == 0 and sent["fields"]["isDeleted"]["value"] == 0
        self.albums[album_id] = {"title": title, "deleted": False, "listed_after": self.album_listing_lag}
        self.log.append(("album_create", album_id))
        self.written = True
        if "album" in self.fail_after_storing:
            raise self.fail_after_storing["album"]
        return self._album_record(album_id)

    def _album_record(self, album_id):
        """As iCloud answers and lists it: without isDeleted on real accounts (#263)."""
        alb = self.albums[album_id]
        fields = {"albumNameEnc": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(alb["title"].encode()).decode()},
                  "albumType": {"type": "INT64", "value": 0}}
        if alb["deleted"] or not self.albums_without_is_deleted:
            fields["isDeleted"] = {"type": "INT64", "value": int(alb["deleted"])}
        return CKRecord(recordName=album_id, recordType="CPLAlbum", recordChangeTag="1", fields=fields)

    def _fetch_album_records(self):
        if self.lookups_fail and self.written:
            raise self.lookups_fail
        records = []
        for album_id, alb in self.albums.items():
            if alb.get("listed_after", 0) > 0:
                alb["listed_after"] -= 1
                continue
            records.append(self._album_record(album_id))
        return records

    def _convert_record_to_album(self, record):
        if record.fields.get_value("isDeleted"):
            return None
        return FakeAlbum(self, record.recordName)

    # --- what the probe did ---
    def deleted(self):
        return {a for a, rec in self.assets.items() if rec["deleted"]}

    def new_assets(self):
        return {a for a in self.assets if a.startswith("NEWASSET")}


class Clock:
    """Time that moves only when the probe sleeps."""

    def __init__(self):
        self.now = 0.0
        self.sleeps = []

    def __call__(self):
        return self.now

    def sleep(self, seconds):
        self.sleeps.append(seconds)
        self.now += seconds


class UploadProbeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.icloud = FakeICloud()
        album_ids = patch("chitra_sync.writes._new_album_id", self.icloud.next_album_id)
        album_ids.start()
        self.addCleanup(album_ids.stop)
        self.clock = Clock()
        self.lines = []

    def run_probe(self, nonce="0a1b2c3d"):
        files = probe.prepare_files(MEDIA, Path(self.tmp.name), nonce)
        runner = probe.UploadProbe(self.icloud, files, nonce, clock=self.clock, sleep=self.clock.sleep,
                                   wall_ms=lambda: 1_900_000_000_000, poll_timeout=10, poll_interval=2,
                                   member_poll_timeout=10,
                                   log=self.lines.append)
        return runner.run()

    @staticmethod
    def steps(report, name):
        return [e for e in report["steps"] if e["step"] == name]

    def step(self, report, name):
        (entry,) = self.steps(report, name)
        return entry

    def test_a_full_run_checks_every_assumption_and_leaves_the_library_as_it_found_it(self):
        report = self.run_probe()
        self.assertTrue(report["ok"], report)
        self.assertTrue(report["expectations_met"], [e for e in report["steps"] if not e["ok"]])
        self.assertEqual(report["formats"], {"jpg": "accepted", "png": "accepted", "heic": "accepted",
                                             "mov": "accepted", "gif": "accepted", "tiff": "accepted",
                                             "webp": "accepted", "mp4": "accepted", "dng": "not_tested"})
        jpeg = self.step(report, "read_back:jpeg")
        self.assertEqual((jpeg["date_source"], jpeg["tz_offset_source"], jpeg["dimensions"], jpeg["item_type"]),
                         ("embedded", "embedded", [96, 64], "image"))
        self.assertTrue(jpeg["filename_kept"] and jpeg["same_asset"])
        png = self.step(report, "read_back:png")
        self.assertEqual((png["date_source"], png["expected_date_source"]), ("file_mtime", "file_mtime"))
        mov = self.step(report, "read_back:mov")
        self.assertEqual((mov["item_type"], mov["uti"], mov["duration_ms"]),
                         ("video", "com.apple.quicktime-movie", 1000))
        duplicate = self.step(report, "duplicate:jpeg")
        self.assertTrue(duplicate["duplicate"] and duplicate["same_asset"] and duplicate["same_master"])
        self.assertEqual(self.step(report, "live_pair")["pairing"], "two_items")
        for name in ("album_create", "album_listed", "album_add:jpeg:before_read_back", "album_relation_record:jpeg",
                     "album_member_listed:jpeg", "cleanup:album"):
            self.assertTrue(self.step(report, name)["ok"], name)

        # Everything it made went to Recently Deleted; the album is gone; nothing else changed.
        self.assertEqual(len(self.icloud.new_assets()), 8)
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets())
        self.assertFalse(self.icloud.assets["OWNER_A"]["deleted"])
        self.assertEqual({a for a, alb in self.icloud.albums.items() if alb["deleted"]}, {"NEWALBUM1"})
        self.assertEqual(report["cleanup"], {"assets_created": 8, "assets_moved_to_recently_deleted": 8,
                                             "assets_left": [], "album_created": True, "album_deleted": True,
                                             "manual": []})

    def test_an_album_whose_reply_lacks_isdeleted_is_confirmed_used_and_deleted_and_says_what_it_lacked(self):
        self.icloud.albums_without_is_deleted = True
        report = self.run_probe()
        self.assertTrue(report["ok"], report)
        self.assertEqual(self.step(report, "album_create")["ack_gaps"], ["isDeleted"])
        self.assertTrue(self.step(report, "album_member_listed:jpeg")["ok"])
        self.assertEqual([e for e in self.icloud.log if e[0] == "album_create"], [("album_create", "NEWALBUM1")])
        self.assertTrue(report["cleanup"]["album_created"] and report["cleanup"]["album_deleted"])

    def test_a_step_that_hits_something_unexpected_fails_alone_with_its_traceback_logged(self):
        self.icloud.malformed_read_back = {".png"}
        report = self.run_probe()
        self.assertIsNone(report["stopped"])
        failed = self.step(report, "read_back:png")
        self.assertFalse(failed["ok"])
        self.assertTrue(failed["unexpected"])
        self.assertTrue(failed["error"].startswith("AttributeError"))
        self.assertTrue(self.step(report, "read_back:gif")["ok"])  # the run went on
        log = "\n".join(self.lines)
        self.assertIn("Traceback in read_back:png (messages left out):\nbuiltins.AttributeError, raised at:", log)
        self.assertIn(", in read_back\n", log)
        self.assertNotIn("NEWASSET", log)  # record names scrubbed, as in the report
        self.assertNotIn(os.path.expanduser("~") + os.sep, log)
        self.assertTrue(report["ok"], report["cleanup"])

    def test_an_album_made_despite_an_error_is_found_and_deleted(self):
        self.icloud.fail_after_storing["album"] = NO_REPLY
        report = self.run_probe()
        create = self.step(report, "album_create")
        self.assertFalse(create["ok"])
        self.assertEqual(create["found_after_error"], 1)
        self.assertTrue(self.icloud.albums["NEWALBUM1"]["deleted"])
        self.assertTrue(report["cleanup"]["album_created"] and report["cleanup"]["album_deleted"])
        self.assertEqual(report["cleanup"]["manual"], [])
        self.assertIn("Traceback in album_create", "\n".join(self.lines))

    def test_an_album_listed_late_after_an_error_is_waited_for_and_one_never_listed_left_to_the_owner(self):
        self.icloud.fail_after_storing["album"] = NO_REPLY
        self.icloud.album_listing_lag = 2
        report = self.run_probe()
        self.assertEqual(self.step(report, "album_create")["found_after_error"], 1)
        self.assertTrue(report["cleanup"]["album_deleted"])
        self.assertEqual(report["cleanup"]["manual"], [])

        self.setUp()
        self.icloud.fail_after_storing["album"] = NO_REPLY
        self.icloud.album_listing_lag = 99
        report = self.run_probe()
        self.assertEqual(self.step(report, "album_create")["found_after_error"], 0)
        self.assertIn("Look for an album “Chitra upload probe 0a1b2c3d”", " ".join(report["cleanup"]["manual"]))
        self.assertFalse(report["ok"])
        self.assertLessEqual(sum(self.clock.sleeps), 200)  # bounded

    def test_an_upload_not_found_after_an_unclear_error_is_left_to_the_owner(self):
        self.icloud.fail_on[("upload", ".png")] = PhotosApiError("putAsset reply unreadable")  # nothing stored
        report = self.run_probe()
        self.assertIs(self.step(report, "upload:png")["found_after_error"], False)
        self.assertEqual(report["formats"]["png"], "unclear")
        self.assertIn("“chitra-probe-0a1b2c3d-no-exif.png”", " ".join(report["cleanup"]["manual"]))
        self.assertFalse(report["ok"])

    def test_an_album_that_cant_be_looked_for_after_an_error_is_left_to_the_owner(self):
        self.icloud.fail_after_storing["album"] = NO_REPLY
        self.icloud.lookups_fail = PhotosApiError("listing unavailable")
        report = self.run_probe()
        self.assertIsNone(self.step(report, "album_create")["found_after_error"])
        self.assertFalse(report["cleanup"]["album_created"])
        self.assertIn("Look for an album “Chitra upload probe 0a1b2c3d”", " ".join(report["cleanup"]["manual"]))
        self.assertFalse(report["ok"])

    def test_an_upload_with_an_unclear_outcome_is_found_and_deleted(self):
        self.icloud.fail_after_storing[".png"] = requests.Timeout("read timed out")
        report = self.run_probe()
        upload = self.step(report, "upload:png")
        self.assertFalse(upload["ok"])
        self.assertTrue(upload["found_after_error"])
        self.assertEqual(report["formats"]["png"], "accepted")  # stored, whatever the reply said
        self.assertIn("upload:png", report["stopped"])  # no network: the run stops, cleanup runs
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets())
        self.assertEqual(report["cleanup"]["assets_left"], [])
        self.assertEqual(report["cleanup"]["manual"], [])

    def test_an_upload_that_cant_be_looked_for_is_left_to_the_owner(self):
        self.icloud.fail_after_storing[".png"] = PhotosApiError("putAsset reply unreadable")
        self.icloud.lookups_fail = PhotosApiError("index unavailable")
        report = self.run_probe()
        self.assertIsNone(self.step(report, "upload:png")["found_after_error"])
        self.assertIn("“chitra-probe-0a1b2c3d-no-exif.png”", " ".join(report["cleanup"]["manual"]))
        self.assertFalse(report["ok"])

    def test_an_unreadable_reply_is_not_taken_as_a_refusal(self):
        self.icloud.fail_after_storing[".png"] = PhotosApiError("putAsset reply unreadable", payload={"response": {}})
        report = self.run_probe()
        self.assertTrue(self.step(report, "upload:png")["found_after_error"])
        self.assertEqual(report["formats"]["png"], "accepted")
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets())
        self.assertTrue(report["ok"], report["cleanup"])

    def test_a_second_copy_stored_by_an_unclear_re_upload_is_found_and_deleted(self):
        self.icloud.store_again_then_fail = PhotosApiError("putAsset reply unreadable")
        report = self.run_probe()
        dup = self.step(report, "duplicate:jpeg")
        self.assertFalse(dup["ok"])
        self.assertTrue(dup["found_after_error"])
        copies = {a for a, rec in self.icloud.assets.items() if rec["name"].endswith("-photo.jpg")}
        self.assertEqual(len(copies), 2)
        self.assertLessEqual(copies, self.icloud.deleted())
        self.assertEqual(report["cleanup"]["manual"], [])
        self.assertTrue(report["ok"], report["cleanup"])

    def test_a_recovered_jpeg_is_not_checked_for_an_album_it_never_joined(self):
        self.icloud.fail_after_storing[".jpg"] = PhotosApiError("putAsset reply unreadable")
        report = self.run_probe()
        self.assertTrue(self.step(report, "upload:jpeg")["found_after_error"])
        self.assertEqual(self.steps(report, "album_relation_record:jpeg") + self.steps(report, "album_member_listed:jpeg"), [])
        self.assertEqual([e[1] for e in self.icloud.log if e[0] == "album_add"], ["NEWASSET0002"])  # only the PNG
        self.assertTrue(report["ok"], report["cleanup"])

    def test_the_log_leaves_exception_messages_out_of_tracebacks(self):
        self.icloud.fail_after_storing["album"] = NO_REPLY
        self.icloud.lookups_fail = PhotosApiError("no zone UNLABELLED0001 at https://ck.invalid/zones/UNLABELLED0002")
        self.run_probe()
        log = "\n".join(self.lines)
        self.assertIn("Traceback in album lookup after error (messages left out):", log)
        self.assertNotIn("UNLABELLED", log)

    def test_a_server_failure_is_looked_for_and_a_refused_session_is_no_verdict_on_the_format(self):
        self.icloud.fail_on[("upload", ".png")] = PhotosApiError("putAsset failed", payload={"response": {"status": 503}})
        signed_out = PhotosAuthError("401 Unauthorized")
        signed_out.payload = {"response": {"status": 401}}
        self.icloud.fail_on[("upload", ".mp4")] = signed_out
        report = self.run_probe()
        self.assertIs(self.step(report, "upload:png")["found_after_error"], False)  # looked for: not stored
        self.assertEqual(self.step(report, "upload:png")["outcome"], "unclear")
        self.assertEqual(self.step(report, "upload:mp4")["outcome"], "signed_out")
        self.assertEqual((report["formats"]["png"], report["formats"]["mp4"]), ("unclear", "unclear"))

    def test_an_upload_failure_is_read_by_its_status_before_pyicloud_wording(self):
        # pyicloud says "Authentication required for Account." for a 409 and a 500 too.
        wording = "Authentication required for Account. (409)"
        cases = [
            (PhotosApiError(wording, status=409), "unclear", False),
            (PhotosApiError(wording, payload={"response": {"status": 500}}), "unclear", False),
            (PhotosApiError("putAsset failed", payload={"response": {"status": 401}}), "signed_out", True),
            (PhotosApiError("putAsset failed", status=421), "signed_out", True),
            (PhotosApiError("putAsset failed", status=400), "refused", False),
            (PhotosAuthError("401 Unauthorized"), "signed_out", True),
            (PhotosApiError("Authentication required for Account."), "signed_out", True),  # no status: the text
            (PhotosApiError("reply unreadable"), "unclear", False),
        ]
        for exc, outcome, fatal in cases:
            with self.subTest(exc=str(exc), status=probe._status(exc)):
                self.assertEqual(probe._upload_outcome(exc), outcome)
                self.assertIs(probe._is_fatal(exc), fatal)

        self.icloud.fail_on[("upload", ".png")] = PhotosApiError(wording, payload={"response": {"status": 500}})
        report = self.run_probe()
        self.assertIs(self.step(report, "upload:png")["found_after_error"], False)  # looked for, run went on
        self.assertIn("upload:mp4", [s["step"] for s in report["steps"]])

    def test_a_second_copy_left_behind_is_named_by_its_file(self):
        self.icloud.store_again_then_fail = PhotosApiError("putAsset reply unreadable")
        self.icloud.delete_fails = type("Every", (), {"__contains__": lambda self, name: True})()
        report = self.run_probe()
        manual = " ".join(report["cleanup"]["manual"])
        self.assertIn("-photo.jpg (the second copy)", manual)
        self.assertNotIn("again", manual)

    def test_a_refused_upload_is_not_looked_for(self):
        self.icloud.reject[".webp"] = "Unsupported"
        self.icloud.fail_on[("upload", ".mp4")] = PhotosAuthError("401 Unauthorized")
        report = self.run_probe()
        self.assertNotIn("found_after_error", self.step(report, "upload:webp"))
        self.assertNotIn("found_after_error", self.step(report, "upload:mp4"))
        self.assertEqual((report["formats"]["webp"], report["formats"]["mp4"]), ("rejected", "unclear"))
        self.assertNotIn(("recently_added",), self.icloud.log)

    def album_adds(self, report):
        return [e for e in report["steps"] if e["step"].startswith("album_add:jpeg")]

    def test_the_photo_is_added_straight_after_putasset_and_nothing_more_is_sent_once_it_joins(self):
        report = self.run_probe()
        first = [entry[0] for entry in self.icloud.log[:4]]
        self.assertEqual(first, ["album_create", "upload", "album_add", "read_back"])
        self.assertEqual([e["step"] for e in self.album_adds(report)], ["album_add:jpeg:before_read_back"])
        self.assertEqual(report["album_add"]["joined_by"], "album_add:jpeg:before_read_back")
        self.assertEqual(len(self.icloud.relation_requests), 1 + 1)  # and the PNG's, below

    def test_the_second_photo_is_only_added_after_its_read_back_as_the_upload_queue_does(self):
        # Where the order decides whether the listing shows a photo (#303), the report tells them apart.
        self.icloud.unlisted = {"NEWASSET0001"}
        report = self.run_probe()
        log = [entry[:2] for entry in self.icloud.log]
        self.assertLess(log.index(("read_back", "chitra-probe-0a1b2c3d-no-exif.png")),
                        log.index(("album_add", "NEWASSET0002")))
        self.assertTrue(self.step(report, "album_add:png")["ok"])
        self.assertFalse(self.step(report, "album_member_listed:jpeg")["ok"])
        self.assertTrue(self.step(report, "album_member_listed:png")["ok"])
        self.assertEqual(report["album_add"]["joined_by"], "album_add:jpeg:before_read_back")
        self.assertEqual(report["cleanup"]["manual"], [])

    def test_a_photo_never_sent_to_the_album_is_not_waited_for(self):
        self.icloud.malformed_read_back = {".png"}
        report = self.run_probe()
        self.assertFalse(self.step(report, "album_add:png")["ok"])
        self.assertEqual(self.steps(report, "album_member_listed:png"), [])
        self.assertTrue(self.step(report, "album_member_listed:jpeg")["ok"])
        self.assertEqual(self.clock.sleeps, [])

    def test_waiting_for_the_photo_lists_the_owner_s_albums_once(self):
        self.icloud.unlisted = {"NEWASSET0001", "NEWASSET0002"}
        listings = []
        fetch = self.icloud._fetch_album_records
        self.icloud._fetch_album_records = lambda: listings.append(self.clock.now) or fetch()
        self.run_probe()
        self.assertEqual(sum(self.clock.sleeps), 10)  # polled to the end
        self.assertEqual(len([at for at in listings if 0 < at < 10]), 0)

    def test_a_listing_that_shows_the_photo_late_is_waited_for_within_the_budget(self):
        self.icloud.unlisted = {"NEWASSET0001", "NEWASSET0002"}
        sleep = self.clock.sleep

        def catch_up(seconds):
            sleep(seconds)
            if self.clock.now >= 6:
                self.icloud.unlisted.clear()
        self.clock.sleep = catch_up
        report = self.run_probe()
        self.assertEqual([self.step(report, f"album_member_listed:{label}")["ms"] for label in ("jpeg", "png")],
                         [6000, 6000])

    def test_refused_straight_after_putasset_it_is_added_after_the_read_back_as_the_upload_queue_does(self):
        for refusal in (busy(), atomic_error("NEWASSET0001-IN-NEWALBUM1")):  # #267, #274
            with self.subTest(refusal=str(refusal)):
                self.setUp()
                # Refused straight after putAsset, and once more as the queue sends it.
                self.icloud.fail_on[("modify", "NEWASSET0001")] = [refusal, refusal]
                with patch("chitra_sync.writes.BUSY_BACKOFF_S", (0, 0, 0)):
                    report = self.run_probe()
                code = refusal.payload.get("serverErrorCode") or "ATOMIC_ERROR"
                early, queue = self.album_adds(report)  # nothing else sent
                self.assertEqual((early["step"], early["ok"], early["code"], early["since_upload_ms"]),
                                 ("album_add:jpeg:before_read_back", False, code, 0))
                self.assertEqual((queue["step"], queue["ok"]), ("album_add:jpeg", True))
                self.assertEqual([b["code"] for b in queue["busy"]], [code])
                log = [entry[0] for entry in self.icloud.log]
                self.assertLess(log.index("read_back"), log.index("album_add"))  # the queue's order
                self.assertEqual(report["album_add"]["joined_by"], "album_add:jpeg")
                self.assertEqual(report["album_add"]["attempts"][1]["busy"][0]["code"], code)  # with its timing
                self.assertIn("since_upload_ms", report["album_add"]["attempts"][1]["busy"][0])
                self.assertTrue(self.step(report, "album_member_listed:jpeg")["ok"])
                self.assertFalse(report["expectations_met"])  # the early refusal is a finding
                self.assertTrue(report["ok"], report["cleanup"])
                self.assertNotIn("NEWASSET", json.dumps(report))

    def test_the_queue_adds_only_a_photo_it_read_back(self):
        self.icloud.fail_on[("modify", "NEWASSET0001")] = [busy()]
        self.icloud.malformed_read_back = {".jpg"}
        report = self.run_probe()
        queue = self.step(report, "album_add:jpeg")
        self.assertEqual((queue["ok"], queue["error"]), (False, "not read back, so the upload queue wouldn't add it"))
        self.assertEqual(report["album_add"]["joined_by"], "album_add:jpeg:after_read_back:without_zone_id")

    def test_an_album_add_icloud_stays_too_busy_for_fails_alone_and_the_run_goes_on(self):
        self.icloud.fail_on[("modify", "NEWASSET0001")] = [busy() for _ in range(5)]
        with patch("chitra_sync.writes.BUSY_BACKOFF_S", (0, 0, 0)):
            report = self.run_probe()
        add = self.step(report, "album_add:jpeg")
        self.assertFalse(add["ok"])
        self.assertEqual([b["code"] for b in add["busy"]], ["TRY_AGAIN_LATER"] * 3)
        self.assertEqual((add["code"], add["status"]), ("TRY_AGAIN_LATER", 409))
        self.assertIsNone(report["stopped"])
        self.assertTrue(self.step(report, "read_back:mp4")["ok"])
        self.assertEqual(report["cleanup"]["assets_left"], [])
        self.assertTrue(report["cleanup"]["album_deleted"])

    def test_the_first_change_that_lets_the_photo_join_is_the_one_recorded(self):
        def refuse_with_zone_id(record, atomic):
            return atomic_error(record.recordName) if record.zoneID is not None else None
        self.icloud.relation_rule = refuse_with_zone_id
        with patch("chitra_sync.writes.BUSY_BACKOFF_S", (0, 0, 0)):
            report = self.run_probe()
        self.assertEqual([(e["step"], e["ok"]) for e in self.album_adds(report)],
                         [("album_add:jpeg:before_read_back", False), ("album_add:jpeg", False),
                          ("album_add:jpeg:after_read_back:without_zone_id", True)])
        self.assertEqual(report["album_add"]["joined_by"], "album_add:jpeg:after_read_back:without_zone_id")
        self.assertTrue(self.step(report, "album_member_listed:jpeg")["ok"])

    def test_an_album_add_that_never_works_says_why_without_atomic_and_stays_bounded(self):
        def refuse(record, atomic):
            if atomic:
                return atomic_error(record.recordName)
            return PhotosApiError("CloudKit rejected 1 record(s)", payload={"records": [
                {"recordName": record.recordName, "serverErrorCode": "BAD_REQUEST",
                 "reason": f"invalid containerId for {record.recordName}"}]})
        self.icloud.relation_rule = refuse
        with patch("chitra_sync.writes.BUSY_BACKOFF_S", (0, 0, 0)):
            report = self.run_probe()
        adds = self.album_adds(report)
        self.assertEqual([e["step"] for e in adds],
                         ["album_add:jpeg:before_read_back", "album_add:jpeg",
                          "album_add:jpeg:after_read_back:without_zone_id", "album_add:jpeg:after_read_back:non_atomic",
                          "album_add:jpeg:end_of_run"])
        self.assertFalse(any(e["ok"] for e in adds))
        non_atomic = adds[3]
        self.assertEqual((non_atomic["code"], non_atomic["reason"]),
                         ("BAD_REQUEST", "invalid containerId for <jpeg-asset>-IN-<album>"))
        self.assertIsNone(report["album_add"]["joined_by"])
        self.assertEqual(len(self.icloud.relation_requests), 1 + 4 + 2 + 1 + 4)  # the queue's four tries, one each else; the PNG's four
        self.assertEqual(self.icloud.relations, {("OWNER_A", "OWNER_ALBUM")})
        self.assertFalse(self.step(report, "album_member_listed:jpeg")["ok"])
        self.assertIsNone(report["stopped"])
        self.assertEqual(report["cleanup"]["manual"], [])
        self.assertTrue(report["ok"], report["cleanup"])

    def test_an_album_add_refused_but_stored_anyway_is_found_already_there_and_credited_to_none(self):
        def store_then_refuse(record, atomic):
            self.icloud.relations.add((record.fields.get_value("itemId"), record.fields.get_value("containerId")))
            return atomic_error(record.recordName)
        self.icloud.relation_rule = store_then_refuse
        report = self.run_probe()
        early, queue = self.album_adds(report)
        self.assertFalse(early["ok"])
        self.assertEqual((queue["ok"], queue["already_there"]), (True, True))
        self.assertEqual((report["album_add"]["joined_by"], report["album_add"]["found_already_there"]), (None, True))
        self.assertTrue(self.step(report, "album_member_listed:jpeg")["ok"])

    def test_report_holds_no_record_names_tokens_or_account(self):
        self.icloud.fail_on[("modify", "NEWASSET0001")] = PhotosApiError(
            "CONFLICT on NEWASSET0001-IN-NEWALBUM1 for someone@example.com dsid=12345 "
            "https://p01-ckdatabasews.icloud.com/database/1/x?ckjsBuildVersion=1&dsid=12345")
        report = self.run_probe()
        text = json.dumps(report)
        for secret in ("NEWASSET", "NEWMASTER", "NEWALBUM", "OWNER", "someone@example.com", "12345"):
            self.assertNotIn(secret, text)
        self.assertIn("<jpeg-asset>", self.step(report, "album_add:jpeg")["error"])
        self.assertNotIn("NEWASSET", "\n".join(self.lines))

    def test_a_rejected_format_is_a_finding_and_the_run_goes_on(self):
        self.icloud.reject[".webp"] = "Unsupported file type"
        report = self.run_probe()
        self.assertTrue(report["ok"])
        self.assertFalse(report["expectations_met"])
        self.assertEqual(report["formats"]["webp"], "rejected")
        self.assertEqual(report["formats"]["mp4"], "accepted")
        upload = self.step(report, "upload:webp")
        self.assertEqual((upload["status"], upload["apple_message"]), (400, "Unsupported file type"))
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets())

    def test_a_live_photo_pair_is_reported_and_deleted_once(self):
        self.icloud.pair_live = True
        report = self.run_probe()
        pair = self.step(report, "live_pair")
        self.assertEqual((pair["pairing"], pair["same_asset"], pair["heic_is_live_photo"]),
                         ("one_live_photo", True, True))
        deletes = [entry[1] for entry in self.icloud.log if entry[0] == "delete"]
        self.assertEqual(len(deletes), len(set(deletes)))
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets())
        self.assertEqual(report["cleanup"]["assets_created"], 7)

    def test_it_never_deletes_or_files_a_photo_it_did_not_create(self):
        # Bytes iCloud claims to hold already: the owner's photo, which must stay untouched.
        self.icloud.duplicate_of[".jpg"] = "OWNER_A"
        report = self.run_probe()
        self.assertEqual(self.step(report, "upload:jpeg")["duplicate"], True)
        self.assertEqual(report["formats"]["jpg"], "duplicate")
        self.assertFalse(self.icloud.assets["OWNER_A"]["deleted"])
        self.assertNotIn(("OWNER_A", "NEWALBUM1"), self.icloud.relations)
        self.assertFalse(any(entry[0] == "read_back" and entry[1] == "IMG_0001.HEIC" for entry in self.icloud.log))
        self.assertFalse(self.icloud.albums["OWNER_ALBUM"]["deleted"])

    def test_cleanup_still_runs_when_the_session_expires_mid_run(self):
        self.icloud.fail_on[("upload", ".gif")] = PhotosAuthError("401 Unauthorized")
        report = self.run_probe()
        self.assertFalse(report["ok"])
        self.assertIn("upload:gif", report["stopped"])
        self.assertEqual(self.steps(report, "upload:tiff"), [])  # nothing after the stop
        self.assertEqual(len(self.icloud.new_assets()), 4)
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets())
        self.assertTrue(report["cleanup"]["album_deleted"])

    def test_what_it_could_not_clean_up_is_named_for_the_owner(self):
        self.icloud.delete_fails = {"NEWASSET0002"}  # the PNG
        self.icloud.album_delete_fails = True
        report = self.run_probe()
        self.assertFalse(report["ok"])
        cleanup = report["cleanup"]
        self.assertEqual((cleanup["assets_left"], cleanup["album_deleted"]), (["png"], False))
        self.assertEqual(len(cleanup["manual"]), 2)
        self.assertIn("chitra-probe-0a1b2c3d-no-exif.png", cleanup["manual"][0])
        self.assertIn("Chitra upload probe 0a1b2c3d", cleanup["manual"][1])
        self.assertEqual(self.icloud.deleted(), self.icloud.new_assets() - {"NEWASSET0002"})

    def test_a_busy_album_lookup_at_cleanup_is_never_taken_for_a_deleted_album(self):
        # Before the delete, and while confirming it.
        for errors, deleted in ((["THROTTLED"], False), (["", "ZONE_BUSY"], True)):
            with self.subTest(errors=errors):
                self.setUp()
                self.icloud.album_lookup_errors = ["", "", *errors]  # photos_fields reads both albums first
                report = self.run_probe()
                self.assertIs(self.icloud.albums["NEWALBUM1"]["deleted"], deleted)
                self.assertFalse(report["cleanup"]["album_deleted"])
                self.assertFalse(report["ok"])
                self.assertIn(errors[-1], self.step(report, "cleanup:album")["error"])
                self.assertIn("Chitra upload probe 0a1b2c3d", report["cleanup"]["manual"][-1])

    def test_a_slow_album_listing_is_waited_for_and_timed_and_a_missing_one_is_reported(self):
        self.icloud.album_listing_lag = 2
        report = self.run_probe()
        listed = self.step(report, "album_listed")
        self.assertTrue(listed["ok"])
        self.assertEqual(listed["ms"], 4000)  # two 2 s waits on the fake clock

        self.setUp()
        self.icloud.album_listing_lag = 99
        report = self.run_probe()
        self.assertFalse(self.step(report, "album_listed")["ok"])
        self.assertLessEqual(sum(self.clock.sleeps), 200)  # bounded, never waits forever
        # Never listed, still deleted: cleanup finds the album by its record name.
        self.assertTrue(self.icloud.albums["NEWALBUM1"]["deleted"])
        self.assertTrue(report["cleanup"]["album_deleted"])

    def test_preflight_stops_before_any_write(self):
        self.icloud.correlated_album_creation_available = False
        self.icloud._uploader = None
        report = self.run_probe()
        self.assertFalse(report["ok"])
        self.assertIn("uploads are not configured", report["stopped"])
        self.assertEqual(self.icloud.log, [])
        self.assertEqual(report["cleanup"]["assets_created"], 0)

    def test_running_out_of_time_skips_to_cleanup(self):
        files = probe.prepare_files(MEDIA, Path(self.tmp.name), "0a1b2c3d")
        runner = probe.UploadProbe(self.icloud, files, "0a1b2c3d", clock=self.clock, sleep=self.clock.sleep,
                                   budget_sec=0, poll_timeout=0, log=self.lines.append)
        self.clock.now = 1
        report = runner.run()
        self.assertEqual(report["stopped"], "out of time")
        self.assertEqual(self.icloud.new_assets(), set())
        self.assertTrue(report["cleanup"]["album_deleted"])

    def test_date_and_offset_sources_are_classified_without_printing_them(self):
        classify = probe.UploadProbe.date_source
        uploaded = 1_900_000_000_000
        self.assertEqual(classify(probe.EMBEDDED_MS, uploaded), "embedded")
        self.assertEqual(classify(probe.EMBEDDED_MS + probe.EMBEDDED_TZ_SEC * 1000, uploaded), "embedded_read_as_utc")
        self.assertEqual(classify(probe.MTIME_MS, uploaded), "file_mtime")
        self.assertEqual(classify(uploaded + 5000, uploaded), "upload_time")
        self.assertEqual(classify(0, uploaded), "none")
        self.assertEqual(classify(1_000_000_000_000, uploaded), "other")
        with patch.object(probe, "_local_offset_sec", return_value=-8 * 3600):
            self.assertEqual(classify(probe.EMBEDDED_MS + (probe.EMBEDDED_TZ_SEC + 8 * 3600) * 1000, uploaded),
                             "embedded_read_as_uploader_local")
            self.assertEqual(probe.UploadProbe.tz_source(-8 * 3600), "uploader_local")
            self.assertEqual(probe.UploadProbe.tz_source(probe.EMBEDDED_TZ_SEC), "embedded")
            self.assertEqual(probe.UploadProbe.tz_source(0), "zero")


class SyntheticFileTests(unittest.TestCase):
    """The files it uploads: the fixtures, still well-formed, different bytes every run."""

    def test_each_run_uploads_new_bytes_with_known_dates(self):
        with tempfile.TemporaryDirectory() as a, tempfile.TemporaryDirectory() as b:
            first = probe.prepare_files(MEDIA, Path(a), "11111111")
            second = probe.prepare_files(MEDIA, Path(b), "22222222")
            self.assertEqual(set(first), {s.label for s in probe.SAMPLES})
            for label, path in first.items():
                self.assertNotEqual(path.read_bytes(), second[label].read_bytes(), label)
                self.assertEqual(path.stat().st_mtime_ns, probe.MTIME_MS * 1_000_000, label)
                self.assertTrue(path.name.startswith("chitra-probe-11111111-"), path.name)
            self.assertEqual(first["heic"].stem, first["mov"].stem)  # named as a Live Photo pair
            jpeg = first["jpeg"].read_bytes()
            self.assertIn(b"Exif\0\0MM", jpeg[:16])
            self.assertIn(b"2001:02:03 04:05:06\0", jpeg)
            self.assertIn(b"+05:30\0", jpeg)
            self.assertIn(b"2001:02:03 04:05:06\0", first["heic"].read_bytes())  # from the fixture
            self.assertNotIn(b"Exif", first["png"].read_bytes())

    def test_marked_files_keep_their_container_structure(self):
        with tempfile.TemporaryDirectory() as tmp:
            files = probe.prepare_files(MEDIA, Path(tmp), "0a1b2c3d")
            for label in ("heic", "mov", "mp4"):  # top-level boxes cover the file exactly
                data, pos = files[label].read_bytes(), 0
                while pos < len(data):
                    (size,) = struct.unpack(">I", data[pos:pos + 4])
                    self.assertGreaterEqual(size, 8, label)
                    pos += size
                self.assertEqual(pos, len(data), label)
                self.assertEqual(data[-len(b"0a1b2c3d (synthetic test image, #235)"):],
                                 b"0a1b2c3d (synthetic test image, #235)")
            png, pos = files["png"].read_bytes(), 8
            while pos < len(png):  # every chunk's CRC holds
                (length,) = struct.unpack(">I", png[pos:pos + 4])
                body = png[pos + 4:pos + 8 + length]
                self.assertEqual(struct.unpack(">I", png[pos + 8 + length:pos + 12 + length])[0], zlib.crc32(body))
                pos += 12 + length
            self.assertEqual(png[-8:-4], b"IEND")
            webp = files["webp"].read_bytes()
            self.assertEqual(struct.unpack("<I", webp[4:8])[0], len(webp) - 8)
            self.assertEqual(webp[12:16], b"VP8X")
            gif = files["gif"].read_bytes()
            self.assertEqual((gif[:6], gif[-1:]), (b"GIF89a", b"\x3b"))
            jpeg = files["jpeg"].read_bytes()
            (app1_len,) = struct.unpack(">H", jpeg[4:6])
            self.assertEqual(jpeg[4 + app1_len:4 + app1_len + 2], b"\xff\xfe")  # comment follows the EXIF

    def test_fixtures_are_tiny_and_synthetic(self):
        for sample in probe.SAMPLES:
            path = MEDIA / sample.fixture
            self.assertLess(path.stat().st_size, 4096, sample.fixture)


class OptInTests(unittest.TestCase):
    def test_refuses_without_the_flag_in_ci_and_offline(self):
        self.assertIn("--yes-write-to-icloud", probe.refusal(False, {}))
        self.assertIn("CI", probe.refusal(True, {"CI": "true"}))
        self.assertIn("GITHUB_ACTIONS", probe.refusal(True, {"GITHUB_ACTIONS": "true"}))
        self.assertIn("CHITRA_QA_IN_CONTAINER", probe.refusal(True, {"CHITRA_QA_IN_CONTAINER": "1"}))
        self.assertIn("offline", probe.refusal(True, {"CHITRA_OFFLINE": "1"}))
        self.assertIsNone(probe.refusal(True, {"HOME": "/nowhere"}))

    def test_main_never_opens_the_session_when_refused(self):
        def forbidden(_session_dir):
            raise AssertionError("opened the session")

        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp) / "report.json"
            for argv, env in ((["--report", str(report)], {}),
                              (["--yes-write-to-icloud", "--report", str(report)], {"CI": "true"})):
                with patch("sys.stderr", io.StringIO()):
                    self.assertEqual(probe.main(argv, env=env, open_library_fn=forbidden), 2)
                self.assertFalse(report.exists())

    def test_main_writes_a_private_report_and_prints_a_summary(self):
        icloud = FakeICloud()
        with tempfile.TemporaryDirectory() as tmp:
            report_path = Path(tmp) / "upload-probe.json"
            out, err = io.StringIO(), io.StringIO()
            with patch("sys.stdout", out), patch("sys.stderr", err):
                code = probe.main(["--yes-write-to-icloud", "--report", str(report_path),
                                   "--session-dir", str(Path(tmp) / "session")],
                                  env={}, open_library_fn=lambda _dir: icloud)
            self.assertEqual(code, 0, err.getvalue())
            self.assertEqual(stat.S_IMODE(report_path.stat().st_mode), 0o600)
            report = json.loads(report_path.read_text())
            self.assertTrue(report["ok"])
            summary = json.loads(out.getvalue())
            self.assertEqual(set(summary), {"ok", "stopped", "formats", "expectations_met", "failed_steps", "cleanup",
                                            "album_add", "album_listing"})
            self.assertEqual([e["step"] for e in summary["album_listing"]],
                             ["album_member_listed:jpeg", "album_member_listed:png", "album_indexes", "photos_fields"])
            self.assertEqual(summary["album_add"]["joined_by"], "album_add:jpeg:before_read_back")
            self.assertEqual([a["step"] for a in summary["album_add"]["attempts"]], ["album_add:jpeg:before_read_back", "album_add:png"])
            self.assertEqual(icloud.deleted(), icloud.new_assets())
            # Refuses to overwrite evidence from an earlier run.
            with patch("sys.stdout", io.StringIO()), patch("sys.stderr", io.StringIO()):
                with self.assertRaises(FileExistsError):
                    probe.main(["--yes-write-to-icloud", "--report", str(report_path)], env={},
                               open_library_fn=lambda _dir: FakeICloud())

    def test_without_a_cached_session_it_stops_without_prompting(self):
        calls = []

        class Service:
            def __init__(self, apple_id, **kwargs):
                calls.append((apple_id, kwargs))
                self.session = SimpleNamespace(data={})  # no session token

        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(probe.ProbeStop, "No valid cached"):
                probe.open_library(Path(tmp), service_factory=Service, load_apple_id=lambda _d: "a@example.com")
            self.assertEqual(calls, [("a@example.com", {"password": None, "cookie_directory": tmp,
                                                        "authenticate": False})])
            with self.assertRaisesRegex(probe.ProbeStop, "No saved Apple ID"):
                probe.open_library(Path(tmp), service_factory=Service, load_apple_id=lambda _d: None)
            self.assertEqual(len(calls), 1)


class AddedIndexHosts(CloudKitHosts):
    """CloudKit with photos in the recently-added index, as pyicloud's real library reads it."""

    def __init__(self, cookie_dir, added):
        super().__init__(cookie_dir)
        self.added = added  # (asset, filename), newest first

    def answer(self, request):
        body = json.loads(request.body or b"{}")
        query = body.get("query", {})
        if query.get("recordType") != "CPLAssetAndMasterByAddedDate":
            return super().answer(request)
        self.requests.append(("private", "/records/query", body))
        rank = next(f["fieldValue"]["value"] for f in query["filterBy"] if f["fieldName"] == "startRank")
        # The newest up to that rank, oldest of them first.
        window = range(min(rank, len(self.added) - 1), max(rank - body["resultsLimit"] // 2, -1), -1)
        records = []
        for i in window:
            asset, filename = self.added[i]
            master = f"M_{asset}"
            records += [
                {"recordName": master, "recordType": "CPLMaster", "recordChangeTag": "1", "fields": {
                    "filenameEnc": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(filename.encode()).decode()}}},
                {"recordName": asset, "recordType": "CPLAsset", "recordChangeTag": "1", "fields": {
                    "masterRef": {"type": "REFERENCE", "value": {"recordName": master, "action": "DELETE_SELF"}}}}]
        return 200, json.dumps({"records": records}).encode()


class RecentlyAddedThroughPyiCloudTests(unittest.TestCase):
    """The lookup after an unclear upload, through pyicloud's real library and client."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.files = probe.prepare_files(MEDIA, Path(self.tmp.name), "0a1b2c3d")
        self.png = next(s for s in probe.SAMPLES if s.label == "png")

    def find(self, added, **kwargs):
        hosts = AddedIndexHosts(str(Path(self.tmp.name) / "cookies"), added)
        lib = _discover_libraries(hosts.photos)["root"]
        clock = Clock()
        runner = probe.UploadProbe(lib, self.files, "0a1b2c3d", clock=clock, sleep=clock.sleep, poll_timeout=2,
                                   poll_interval=2, log=lambda line: None)
        return runner, runner.find_upload_after_error(self.png, **kwargs), hosts

    def others(self, n):
        return [(f"OTHER{i:03d}", f"IMG_{i:04d}.JPG") for i in range(n)]

    def test_the_newest_with_the_run_s_file_name_is_the_upload(self):
        name = self.files["png"].name
        added = self.others(120)
        added[3] = ("A_NEW", name)
        added[30] = ("A_OLDER", name)  # e.g. the copy an earlier duplicate check found
        runner, found, hosts = self.find(added, known={"A_OLDER"})
        self.assertTrue(found)
        self.assertEqual(runner.created, {"png": "A_NEW"})
        self.assertEqual(runner.manual, [])
        query = hosts.sent("/records/query")[0][1]["query"]
        filters = {f["fieldName"]: f["fieldValue"]["value"] for f in query["filterBy"]}
        self.assertEqual((filters["direction"], filters["startRank"]), ("DESCENDING", 99))  # newest first

        runner, found, _ = self.find(added)  # without the known copy, the newer one still wins
        self.assertEqual(runner.created, {"png": "A_NEW"})

    def test_only_the_newest_fifty_are_looked_at(self):
        added = self.others(120)
        added[probe.RECENT_LOOKUP] = ("A_TOO_OLD", self.files["png"].name)
        runner, found, _ = self.find(added)
        self.assertIs(found, False)
        self.assertEqual(runner.created, {})
        self.assertEqual(len(runner.manual), 1)


class AlbumAddThroughPyiCloudTests(unittest.TestCase):
    """The album add variants as pyicloud's real client puts them on the wire (#274)."""

    def test_each_variant_sends_the_queue_request_with_only_its_one_change(self):
        with tempfile.TemporaryDirectory() as tmp:
            files = probe.prepare_files(MEDIA, Path(tmp), "0a1b2c3d")
            hosts = CloudKitHosts(str(Path(tmp) / "cookies"))
            lib = _discover_libraries(hosts.photos)["root"]
            runner = probe.UploadProbe(lib, files, "0a1b2c3d", log=lambda line: None)
            runner.album_id, runner.created["jpeg"], runner.results["jpeg"] = "ALBUM", "A_NEW", object()
            refused = (200, {"records": [{"recordName": "A_NEW-IN-ALBUM", "serverErrorCode": "ATOMIC_ERROR",
                                          "reason": "atomic batch failed"}]})
            hosts.modify_answers = [refused, refused, refused]
            runner.send_relation("jpeg", ":before_read_back", (probe.ALBUM_ADD_AS_QUEUE,))
            runner.send_relation("jpeg", ":after_read_back", probe.ALBUM_ADD_VARIANTS)
            runner.send_relation("jpeg", ":end_of_run", (probe.ALBUM_ADD_AS_QUEUE,))  # taken
            sent = [body for _, body in hosts.sent("/records/modify")]
            self.assertEqual(len(sent), 4)
            (queue_op,) = sent[0]["operations"]
            self.assertEqual((sent[0]["atomic"], queue_op["record"]["zoneID"]), (True, PERSONAL_ZONE))
            self.assertEqual(sent[3], sent[0])
            for body, atomic, zone_in_record in ((sent[1], True, False), (sent[2], False, True)):
                (op,) = body["operations"]
                self.assertIs(body["atomic"], atomic)
                self.assertEqual("zoneID" in op["record"], zone_in_record)
                self.assertEqual(body["zoneID"], PERSONAL_ZONE)
                rest = {k: v for k, v in op["record"].items() if k != "zoneID"}
                self.assertEqual(rest, {k: v for k, v in queue_op["record"].items() if k != "zoneID"})
            self.assertEqual(runner.joined, {"jpeg": "album_add:jpeg:end_of_run"})
            self.assertEqual([e.get("code") for e in runner.steps], ["ATOMIC_ERROR"] * 3 + [None])


class OwnerAlbumHosts(CloudKitHosts):
    """CloudKit with one album Photos filled and one the probe did, answering album indexes too."""

    def __init__(self, cookie_dir):
        super().__init__(cookie_dir)
        self.album("OWNER_ALBUM", "Secret holiday")
        self.album("PROBE_ALBUM", "Chitra upload probe 0a1b2c3d")
        self.album("OWNER_FOLDER", "Secret folder")
        self.albums["OWNER_FOLDER"]["fields"]["albumType"]["value"] = 3
        for i in range(3):
            self.member(f"OWNER_{i}", "OWNER_ALBUM")
            self.members[f"OWNER_{i}-IN-OWNER_ALBUM"]["fields"] |= {
                "position": {"type": "INT64", "value": 1024 * (i + 1)},
                **({"secretField": {"type": "STRING", "value": "Secret value"}} if i else {})}
            self.members[f"OWNER_{i}-IN-OWNER_ALBUM"]["parent"] = {"recordName": "Secret parent"}
            self.asset(f"OWNER_{i}")
        self.member("A_NEW", "PROBE_ALBUM")
        self.asset("A_NEW")

    def answer(self, request):
        endpoint = str(request.url).split("?")[0].split(".invalid/")[1].split("/", 1)[1]
        body = json.loads(request.body or b"{}")
        if endpoint == "internal/records/query/batch":
            self.requests.append(("private", "/" + endpoint, body))
            return 200, json.dumps({"batch": [{"records": [{"recordName": "count", "recordType": "IndexCountResult",
                                                            "fields": {"itemCount": {"type": "INT64", "value": 1}}}]}]}).encode()
        if body.get("query", {}).get("recordType") == "CheckIndexingState":
            return 200, json.dumps({"records": [{"recordName": "state", "recordType": "CheckIndexingState", "fields": {
                "state": {"type": "STRING", "value": "FAILED"}}}]}).encode()
        if body.get("query", {}).get("recordType") == "CPLAlbumByPositionLive" and body["query"].get("filterBy"):
            return 200, b'{"records": []}'  # the folder holds no album
        if body.get("query", {}).get("recordType") == "CPLContainerRelationLiveByPosition":
            self.requests.append(("private", "/" + endpoint, body))
            return 200, json.dumps({"records": [self.members["A_NEW-IN-PROBE_ALBUM"]]}).encode()
        return super().answer(request)


class PhotosFieldsThroughPyiCloudTests(unittest.TestCase):
    """The read-only comparison with records Photos wrote (#303), through pyicloud's real library and client."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.lines = []
        self.hosts = OwnerAlbumHosts(str(Path(self.tmp.name) / "cookies"))
        lib = _discover_libraries(self.hosts.photos)["root"]
        self.runner = probe.UploadProbe(lib, {}, "0a1b2c3d", log=self.lines.append)
        self.runner.album_id = "PROBE_ALBUM"
        self.runner.created["png"], self.runner.joined["png"] = "A_NEW", "album_add:png"
        self.hosts.requests.clear()

    def assert_nothing_of_the_owner_is_told(self):
        told = json.dumps(self.runner.steps) + "\n".join(self.lines)
        for secret in ("Secret", "OWNER", "A_NEW", "PROBE_ALBUM", "1024", "2048"):
            self.assertNotIn(secret, told)

    def test_it_names_the_fields_only_photos_wrote_and_never_a_value(self):
        self.runner.photos_fields()
        (step,) = self.runner.steps
        self.assertTrue(step["ok"])
        relation = step["relation"]
        self.assertEqual((relation["ours"], relation["photos"]), (1, 3))
        self.assertEqual(relation["only_photos"],
                         {"(parent)": "3/3", "position:INT64": "3/3", "secretField:STRING": "2/3"})
        self.assertEqual(relation["only_ours"], {})
        self.assertIn("itemId:STRING", relation["both"])
        self.assertEqual((step["album"]["photos"], step["asset"]["photos"]), (1, 3))  # never the folder
        self.assert_nothing_of_the_owner_is_told()
        # Reads only, and a bounded few of them.
        self.assertEqual({endpoint for _, endpoint, _ in self.hosts.requests}, {"/records/query", "/records/lookup"})
        self.assertLessEqual(len(self.hosts.requests), 2 + probe.SAMPLE_ALBUMS + 6)

    def test_empty_albums_count_towards_the_albums_it_lists(self):
        self.hosts.albums = {}
        for i in range(30):
            self.hosts.album(f"OWNER_EMPTY_{i}", "Secret")
        self.runner.photos_fields()
        listed = [b for _, b in self.hosts.sent("/records/query")
                  if b["query"]["recordType"] == "CPLContainerRelationLiveByAssetDate"]
        self.assertEqual(len(listed), probe.SAMPLE_ALBUMS)
        self.assert_nothing_of_the_owner_is_told()

    def test_a_failure_tells_only_its_kind(self):
        self.hosts.lookup_answers = [(400, {"serverErrorCode": "BAD_REQUEST", "reason": "Secret OWNER_0-IN-OWNER_ALBUM"})]
        self.runner.photos_fields()
        (step,) = self.runner.steps
        self.assertEqual((step["ok"], step["error"]), (False, "PhotosApiError"))
        self.assert_nothing_of_the_owner_is_told()

        self.hosts.lookup_answers = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED", "reason": "Secret OWNER_0"})]
        with self.assertRaises(probe.ProbeStop) as stop:
            self.runner.photos_fields()
        self.assertNotIn("OWNER", str(stop.exception))
        self.assert_nothing_of_the_owner_is_told()

    def test_the_album_indexes_are_counted_by_record_type(self):
        self.hosts.unlisted_members.add("A_NEW-IN-PROBE_ALBUM")  # in the count and by position, not by date
        self.runner.album_indexes()
        (step,) = self.runner.steps
        self.assertEqual((step["indexing_state"], step["count"], step["by_date"], step["by_position"]),
                         ("FAILED", 1, {}, {"CPLContainerRelation": 1}))
        self.assert_nothing_of_the_owner_is_told()


class PyiCloudProbeContractTests(unittest.TestCase):
    """The probe calls pyicloud internals; pin them so an update can't silently break it."""

    def test_library_album_and_client_internals_exist(self):
        for name in ("_fetch_album_records", "_convert_record_to_album", "_hydrate_uploaded_asset"):
            self.assertTrue(callable(getattr(PhotoLibrary, name, None)), name)
        self.assertIsInstance(inspect.getattr_static(PhotoLibrary, "correlated_album_creation_available"), property)
        self.assertTrue(callable(getattr(PhotoAlbum, "delete", None)))
        self.assertIsNot(PhotoAlbum.delete, BasePhotoAlbum.delete)  # the base one raises
        self.assertIn("direction", inspect.signature(BasePhotoAlbum._get_photos_at).parameters)
        self.assertIn("zone_name", inspect.signature(PhotosCloudKitClient.upload_file).parameters)
        self.assertTrue({"record_names", "zone_id"} <= set(inspect.signature(PhotosCloudKitClient.lookup).parameters))
        self.assertTrue(hasattr(PhotosCloudKitClient(base_url="https://ck.invalid", session=None, base_params={}),
                                "_uploader"))


if __name__ == "__main__":
    unittest.main()
