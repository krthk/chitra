"""Opening the iCloud libraries (#258): pyicloud's real PhotoLibrary and CloudKit client,
with only the transport fake.

The New Album tests elsewhere stand in for the library, so pyicloud's own checks never ran
there and a zone id pyicloud refuses went unnoticed. These run them.
"""

import base64
import copy
import dataclasses
import datetime as dt
import io
import itertools
import json
from pathlib import Path
import plistlib
import sqlite3
import tempfile
import threading
import time
from types import SimpleNamespace
from typing import Any, Callable
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit

from fake_cloudkit import FakeTransport, real_session
from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.constants import DirectionEnum, SmartAlbumEnum
from pyicloud.services.photos.exceptions import PhotosApiError
from pyicloud.services.photos.service import PhotoLibrary

from chitra_sync import records as records_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync import writes as writes_mod
from chitra_sync.db import SyncDatabase
from chitra_sync.downloader import ExportsHeldError
from chitra_sync.probe import _discover_libraries
from chitra_sync.server import SyncServer
from test_server import _FakeAsset, _parse_events

# Apple names the zone's owner in every zones/list answer, the account's own zones too.
OWNER = "_synthetic_owner"
OTHER_OWNER = "_synthetic_other_owner"
PERSONAL = {"zoneName": "PrimarySync", "zoneType": "REGULAR_CUSTOM_ZONE"}
# What CloudKit answered the live probe's album add straight after its upload (#267).
BUSY = (409, {"serverErrorCode": "TRY_AGAIN_LATER", "reason": "Sync zone CAS Op-Lock failed. There was a "
              "concurrent write and this operation was rejected. Retry request..."})


def atomic_error(record_name: str) -> tuple[int, dict[str, Any]]:
    """What CloudKit answered the third live probe's album add straight after its upload (#274):
    a 200 whose only record failed with ATOMIC_ERROR, nothing else at fault."""
    return (200, {"records": [{"recordName": record_name, "serverErrorCode": "ATOMIC_ERROR",
                               "reason": "atomic batch failed"}]})


def _zone(name: str, owner: str, token: str) -> dict[str, Any]:
    return {"zoneID": {"zoneName": name, "ownerRecordName": owner, "zoneType": "REGULAR_CUSTOM_ZONE"},
            "syncToken": token}


def _photo(name: str, **asset_fields: Any) -> list[dict[str, Any]]:
    """A listing page's records for one photo: its master, then its asset."""
    master = f"M_{name}"
    return [{"recordName": master, "recordType": "CPLMaster", "recordChangeTag": "1", "fields": {
                "filenameEnc": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(f"{name}.JPG".encode()).decode()},
                "itemType": {"type": "STRING", "value": "public.jpeg"}}},
            {"recordName": name, "recordType": "CPLAsset", "recordChangeTag": "1", "fields": {
                "assetDate": {"type": "TIMESTAMP", "value": 1_700_000_000_000},
                "masterRef": {"type": "REFERENCE", "value": {"recordName": master, "action": "DELETE_SELF"}},
                **asset_fields}}]


ALL_PHOTOS_INDEX = "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"
DELETED_INDEX = "CPLAssetAndMasterDeletedByExpungedDate"


class CloudKitHosts:
    """The private and shared Photos databases, answered the way CloudKit answers them."""

    def __init__(self, cookie_dir: str) -> None:
        self.private_zones = [_zone("PrimarySync", OWNER, "tok-primary"),
                              _zone("SharedSync-A", OWNER, "tok-shared-a")]
        self.shared_zones = [_zone("SharedSync-B", OTHER_OWNER, "tok-shared-b")]
        self._lock = threading.RLock()
        self.requests: list[tuple[str, str, dict[str, Any]]] = []  # (database, endpoint, body)
        self.albums: dict[str, dict[str, Any]] = {}  # CPLAlbum records, by name
        # Fields iCloud leaves out of album records, in replies and listings alike.
        self.album_fields_omitted: set[str] = set()
        self.on_album_create = lambda: None  # e.g. another device makes an album meanwhile
        self.album_create_lost = False  # the reply comes back, but the album never lists
        self.album_create_error = ""  # a serverErrorCode for the create
        self.unlisted: set[str] = set()  # stored albums the listing's index doesn't show yet (#272)
        self.lookup_answers: list[tuple[int, dict[str, Any]]] = []  # for the next lookups, instead of the records
        self.members: dict[str, dict[str, Any]] = {}  # stored CPLContainerRelation records, by name
        self.unlisted_members: set[str] = set()  # those the album's photo listing leaves out (#303)
        # By record name: answers for the next lookups that ask for it. Unlike lookup_answers, a
        # thumbnail's lookup on a worker thread can't take one meant for the sync.
        self.lookup_answers_for: dict[str, list[tuple[int, dict[str, Any]]]] = {}
        self.relations: list[dict[str, Any]] = []  # CPLContainerRelation changes, for the album relation feed
        self.zone_changes: list[dict[str, Any]] = []  # for the next photo-zone changes/zone, then none
        self.on_lookup = lambda: None  # e.g. an album create lands while a lookup is in flight
        # With each answer that is ready but not sent yet: what happens in it is news to the answer.
        self.on_answered: Callable[[str, dict[str, Any]], None] = lambda endpoint, body: None
        self.listed_as: dict[str, dict[str, Any]] = {}  # album records the listing's index still shows, by name
        # serverErrorCodes for the next requests that write this record (by name), then it is taken.
        self.record_errors: dict[str, list[str]] = {}
        self.left_out_of_answers: set[str] = set()  # record names records/modify stores and doesn't answer for
        self.modify_answers: list[tuple[int, dict[str, Any]]] = []  # for the next modifies, instead of taking them
        # Each zone's CPLAsset records, by name. A Shared Library photo has one in PrimarySync too
        # only if a test puts it there: iCloud has none for many of them (#684).
        self.assets_in: dict[str, dict[str, dict[str, Any]]] = {}
        self.lookup_errors: list[str] = []  # serverErrorCodes for the records of the next lookups
        self.asset_reply_omits_fields = False  # an accepted asset change comes back without its fields
        self.after_asset_change = lambda: None
        self.zones_list_refused: set[str] = set()  # databases that answer zones/list 401
        self.zones_list_failing: set[str] = set()  # databases that answer zones/list 500
        self.album_listing_error: tuple[int, dict[str, Any]] | None = None  # answers every album listing
        self.photos_in: dict[str, list[str]] = {}  # each zone's photos (asset record names), newest first
        self.photo_fields: dict[str, dict[str, Any]] = {}  # more fields of the listed records, by record name
        self.deleted_in: dict[str, list[str]] = {}  # each zone's Recently Deleted (asset record names)
        self.deleted_listing_answers: list[tuple[int, dict[str, Any]]] = []  # for the next listings of it
        self.failures: dict[str, list[tuple[int, dict[str, Any]]]] = {}  # by endpoint: answers for the next requests
        session = real_session(cookie_dir, FakeTransport(self.answered))
        self.photos = SimpleNamespace(
            session=session, service_endpoint="https://ck.invalid/private", params={}, _shared_library=None,
            _private_client=PhotosCloudKitClient(base_url="https://ck.invalid/private", session=session,
                                                 base_params={}),
            _shared_client=PhotosCloudKitClient(base_url="https://ck.invalid/shared", session=session,
                                                base_params={}))

    def personal_only(self) -> None:
        """An account without a Shared Library."""
        self.private_zones, self.shared_zones = self.private_zones[:1], []

    def answered(self, request: Any) -> tuple[int, bytes]:
        answer = self.answer(request)
        self.on_answered(urlsplit(str(request.url)).path.split("/", 2)[2], json.loads(request.body or b"{}"))
        return answer

    def answer(self, request: Any) -> tuple[int, bytes]:
        with self._lock:
            return self._answer_locked(request)

    def _answer_locked(self, request: Any) -> tuple[int, bytes]:
        _, database, endpoint = urlsplit(str(request.url)).path.split("/", 2)
        body = json.loads(request.body or b"{}")
        self.requests.append((database, "/" + endpoint, body))
        if self.failures.get(endpoint):
            status, reply = self.failures[endpoint].pop(0)
            return status, json.dumps(reply).encode(), {"Content-Type": "application/json"}
        if endpoint == "zones/list" and database in self.zones_list_refused:
            return 401, json.dumps({"serverErrorCode": "AUTHENTICATION_FAILED"}).encode()
        if endpoint == "zones/list" and database in self.zones_list_failing:
            return 500, json.dumps({"serverErrorCode": "INTERNAL_ERROR"}).encode()
        if endpoint == "zones/list":
            reply: dict[str, Any] = {"zones": self.private_zones if database == "private" else self.shared_zones}
        elif endpoint == "records/modify" and self.modify_answers:
            status, reply = self.modify_answers.pop(0)
            return status, json.dumps(reply).encode(), {"Content-Type": "application/json"}
        elif endpoint == "records/lookup" and self.on_lookup() is None and self.lookup_answers:
            status, reply = self.lookup_answers.pop(0)
            return status, json.dumps(reply).encode(), {"Content-Type": "application/json"}
        elif endpoint == "records/lookup" and (answers := next(
                (a for r in body["records"] if (a := self.lookup_answers_for.get(r["recordName"]))), None)):
            status, reply = answers.pop(0)
            return status, json.dumps(reply).encode(), {"Content-Type": "application/json"}
        elif endpoint == "records/lookup":
            # By name in the zone asked, as stored: never behind, unlike the album listing's index.
            zone = body["zoneID"]["zoneName"]
            stored = {**self.assets_in.get(zone, {}), **(self.albums | self.members if zone == "PrimarySync" else {})}
            error = self.lookup_errors.pop(0) if self.lookup_errors else None
            reply = {"records": [{"recordName": r["recordName"], "serverErrorCode": error} if error else
                                 stored.get(r["recordName"]) or {"recordName": r["recordName"],
                                                                 "serverErrorCode": "NOT_FOUND"}
                                 for r in body["records"]]}
            if (wanted := body.get("desiredKeys")) is not None:
                reply["records"] = [r | {"fields": {k: v for k, v in r["fields"].items() if k in wanted}}
                                    if "fields" in r else r for r in reply["records"]]
        elif endpoint == "records/modify":
            # Accepted as sent, with the change tag CloudKit gives a saved record.
            records = []
            for op in body["operations"]:
                record = {**op["record"], "recordChangeTag": "tag-1"}
                if self.record_errors.get(record["recordName"]):
                    record = {"recordName": record["recordName"],
                              "serverErrorCode": self.record_errors[record["recordName"]].pop(0)}
                elif op["operationType"] == "forceDelete":  # answered alike if there was none (2026-12-26)
                    self.members.pop(record["recordName"], None)
                    record = {"recordName": record["recordName"], "deleted": True}
                elif op["operationType"] == "update" and record["recordType"] == "CPLAlbum":
                    stored = self.albums[record["recordName"]]
                    if op["record"].get("recordChangeTag") != stored["recordChangeTag"]:
                        record = {"recordName": record["recordName"], "serverErrorCode": "SERVER_RECORD_CHANGED"}
                    else:
                        record = self.add_album(stored | {"recordChangeTag": "tag-2",
                                                          "fields": stored["fields"] | record["fields"]})
                elif record["recordType"] == "CPLAlbum":
                    self.on_album_create()
                    if self.album_create_error:
                        record = {"recordName": record["recordName"], "serverErrorCode": self.album_create_error}
                    elif self.album_create_lost:
                        record = {**record, "fields": {}}
                    else:
                        record = self.add_album(record)
                elif record["recordType"] == "CPLContainerRelation":
                    self.members[record["recordName"]] = record
                elif record["recordType"] == "CPLAsset":
                    assets = self.assets_in[body["zoneID"]["zoneName"]]
                    stored = assets[record["recordName"]]
                    record = stored | {"recordChangeTag": "tag-1", "fields": stored["fields"] | record["fields"]}
                    assets[record["recordName"]] = record
                    self.after_asset_change()
                    if self.asset_reply_omits_fields:
                        record = {**record, "fields": {}}
                if record["recordName"] not in self.left_out_of_answers:
                    records.append(record)
            reply = {"records": records}
        elif endpoint == "changes/zone":
            reply = {"zones": [{"zoneID": z["zoneID"], "syncToken": "tok-next", "moreComing": False,
                                "records": self.relations if "containerId" in z.get("desiredKeys", ())
                                else self.zone_changes} for z in body["zones"]]}
            if not any("containerId" in z.get("desiredKeys", ()) for z in body["zones"]):
                self.zone_changes = []
        elif endpoint == "records/query":
            listing = body["query"]["recordType"] == "CPLAlbumByPositionLive"
            if listing and self.album_listing_error:
                status, reply = self.album_listing_error
                return status, json.dumps(reply).encode()
            if body["query"]["recordType"] == "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted":  # All Photos
                start = next(f["fieldValue"]["value"] for f in body["query"]["filterBy"] if f["fieldName"] == "startRank")
                names = self.photos_in.get(body["zoneID"]["zoneName"], [])[start:start + body["resultsLimit"] // 2]
                return self.listed([r for name in names for r in _photo(name)], body)
            if body["query"]["recordType"] == "CPLContainerRelationLiveByAssetDate":  # an album's photos
                wanted = {f["fieldName"]: f["fieldValue"]["value"] for f in body["query"]["filterBy"]}
                names = [name.split("-IN-")[0] for name in self.members
                         if name.endswith(f"-IN-{wanted['parentId']}") and name not in self.unlisted_members]
                names = names[wanted["startRank"]:][:body["resultsLimit"] // 2]
                return self.listed([r for name in names for r in _photo(name)], body)
            if body["query"]["recordType"] == DELETED_INDEX:
                if self.deleted_listing_answers:
                    status, reply = self.deleted_listing_answers.pop(0)
                    return status, json.dumps(reply).encode(), {"Content-Type": "application/json"}
                start = next(f["fieldValue"]["value"] for f in body["query"]["filterBy"] if f["fieldName"] == "startRank")
                names = self.deleted_in.get(body["zoneID"]["zoneName"], [])[start:start + body["resultsLimit"] // 2]
                return self.listed([r for name in names for r in _photo(
                    name, isDeleted={"type": "INT64", "value": 1},
                    dateExpunged={"type": "TIMESTAMP", "value": 1_800_000_000_000})], body)
            reply = {"records": [self.listed_as.get(name, r) for name, r in self.albums.items()
                                 if name not in self.unlisted] if listing else []}
        else:
            return 404, b"{}"
        return 200, json.dumps(reply).encode()

    def listed(self, records: list[dict[str, Any]], body: dict[str, Any]) -> tuple[int, bytes]:
        """A photo listing's page: of each record, only the fields the query asked for, if it named any."""
        wanted = body.get("desiredKeys")
        return 200, json.dumps({"records": [
            r | {"fields": {k: v for k, v in (r["fields"] | self.photo_fields.get(r["recordName"], {})).items()
                            if wanted is None or k in wanted}} for r in records]}).encode()

    def add_album(self, record: dict[str, Any]) -> dict[str, Any]:
        record = {**record, "fields": {k: v for k, v in record["fields"].items()
                                       if k not in self.album_fields_omitted}}
        self.albums[record["recordName"]] = record
        return record

    def album(self, name: str, title: str) -> None:
        """An album made elsewhere (another device, or a create whose reply was lost)."""
        self.add_album({"recordName": name, "recordType": "CPLAlbum", "recordChangeTag": "tag-0", "fields": {
            "albumNameEnc": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(title.encode()).decode()},
            "albumType": {"type": "INT64", "value": 0}, "isDeleted": {"type": "INT64", "value": 0}}})

    def member(self, asset_id: str, album_id: str) -> None:
        """A photo in an album, as another device put it there."""
        name = f"{asset_id}-IN-{album_id}"
        self.members[name] = {"recordName": name, "recordType": "CPLContainerRelation", "recordChangeTag": "tag-0",
                              "fields": {"itemId": {"type": "STRING", "value": asset_id},
                                         "containerId": {"type": "STRING", "value": album_id}}}

    def asset(self, name: str, zone: str = "PrimarySync", *, deleted: bool = False) -> None:
        self.assets_in.setdefault(zone, {})[name] = {
            "recordName": name, "recordType": "CPLAsset", "recordChangeTag": "tag-0", "fields": {
                "isFavorite": {"type": "INT64", "value": 0}, "isDeleted": {"type": "INT64", "value": int(deleted)}}}

    def sent(self, endpoint: str) -> list[tuple[str, dict[str, Any]]]:
        return [(db, body) for db, ep, body in self.requests if ep == endpoint]

    def album_listings(self) -> int:
        return sum(b["query"]["recordType"] == "CPLAlbumByPositionLive" for _, b in self.sent("/records/query"))


class CommitFails:
    """A catalog connection whose commits fail."""

    def __init__(self, conn: Any) -> None:
        self._conn = conn

    def commit(self) -> None:
        raise OSError("disk full")

    def __getattr__(self, name: str) -> Any:
        return getattr(self._conn, name)


class HostsCase(unittest.TestCase):
    """A signed-in sidecar with pyicloud's own libraries and session under it, over fake hosts."""

    HOSTS = CloudKitHosts

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.hosts = self.HOSTS(str(self.root / "cookies"))
        self.out, self.err = io.StringIO(), io.StringIO()

    def start_server(self, *, icloud_writes: bool = True) -> SyncServer:
        srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                         session_dir=self.root / "session", out_stream=self.out, err_stream=self.err)
        self.addCleanup(srv.shutdown)
        srv.db.claim_library("", "synthetic")
        srv._api = SimpleNamespace(photos=self.hosts.photos)
        srv._auth_ready.set()
        srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": icloud_writes})
        return srv

    def start_sidecar(self) -> None:
        """A sidecar on this catalog that has said nothing yet, as the app starts one."""
        self.out, self.err = io.StringIO(), io.StringIO()
        self.srv = self.start_server()

    def forget(self) -> None:
        self.out.seek(0)
        self.out.truncate()

    def events(self, *names: str) -> list[dict[str, Any]]:
        return [e for e in _parse_events(self.out) if not names or e.get("event") in names]


class LibraryDiscoveryTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.hosts = CloudKitHosts(self._tmp.name)

    def test_the_personal_library_opens_as_pyicloud_opens_it(self) -> None:
        libs = _discover_libraries(self.hosts.photos)
        self.assertEqual(set(libs), {"root", "shared:SharedSync-A", "shared:SharedSync-B"})
        root = libs["root"]
        self.assertIsInstance(root, PhotoLibrary)
        self.assertEqual((root.zone_id, root.scope), (PERSONAL, "private"))
        self.assertEqual(root.current_sync_token, "tok-primary")
        self.assertTrue(root.correlated_album_creation_available)
        # Shared libraries keep their owner, and never take a new album.
        for key, owner in (("shared:SharedSync-A", OWNER), ("shared:SharedSync-B", OTHER_OWNER)):
            with self.subTest(key):
                lib = libs[key]
                self.assertEqual(lib.zone_id["ownerRecordName"], owner)
                self.assertEqual(lib.scope, "shared-library")
                self.assertFalse(lib.correlated_album_creation_available)

    def test_a_primary_zone_in_the_shared_database_keeps_its_owner(self) -> None:
        self.hosts.private_zones = []
        self.hosts.shared_zones = [_zone("PrimarySync", OTHER_OWNER, "tok-other")]
        lib = _discover_libraries(self.hosts.photos)["root"]
        self.assertEqual(lib.zone_id["ownerRecordName"], OTHER_OWNER)
        self.assertFalse(lib.correlated_album_creation_available)

    def test_a_scope_that_fails_to_list_keeps_its_previous_libraries_of_this_session_only(self) -> None:
        previous = _discover_libraries(self.hosts.photos)
        self.hosts.zones_list_failing = {"private", "shared"}
        # Both failing: no listing at all, so what was open stays.
        self.assertEqual(_discover_libraries(self.hosts.photos, previous), previous)
        # pyicloud's own map, with only the root library opening, must not stand in for them.
        self.hosts.photos.libraries = {"root": previous["root"]}
        self.assertEqual(_discover_libraries(self.hosts.photos, previous), previous)
        # Another session's libraries are not this one's to keep.
        with tempfile.TemporaryDirectory() as other_dir:
            other = CloudKitHosts(other_dir)
            other.zones_list_failing = {"private", "shared"}
            self.assertEqual(_discover_libraries(other.photos, previous), {})


class NewAlbumThroughPyiCloudTests(HostsCase):
    """The sidecar, signed in, with pyicloud's own library and client under it."""

    def setUp(self) -> None:
        super().setUp()
        self.start_sidecar()

    def test_a_throttled_record_in_an_exports_lookup_holds_the_lookup_after_it(self) -> None:
        """CloudKit throttles one record inside a 200 answer, through pyicloud's own session and client:
        exports wait from then on, so the lookup of a photo's new master record (the catalog has an old
        one) waits too. A throttle of the photo's own master is its own (review of #850). So it is beside a
        record that makes pyicloud refuse the answer (#974)."""
        names = ["ASKED", "STALE", "BUSY"]
        stamp = dt.datetime(2026, 12, 9, tzinfo=dt.timezone.utc)
        for throttled, own, bad in (("BUSY", False, ""), ("M_ASKED", True, ""), ("BUSY", False, "M_BUSY"), ("M_ASKED", True, "BUSY")):
            with self.subTest(throttled=throttled, bad=bad):
                if own or bad:  # afresh
                    self.doCleanups()
                    self.setUp()
                self.srv.db.upsert_asset_batch([dataclasses.replace(
                    records_mod._asset_to_row(_FakeAsset(name, f"{name}.JPG", stamp), "PrimarySync"),
                    master_id=f"M_old_{name}" if name == "STALE" else f"M_{name}") for name in names])
                self.hosts.assets_in["PrimarySync"] = {r["recordName"]: r for name in names for r in _photo(name)}
                self.srv._ensure_libraries()
                self.srv._auth_ready.clear()  # the download workers take nothing: the lookup runs here
                answer = self.hosts.answer

                def throttle(request: Any, throttled: str = throttled, bad: str = bad, answer: Any = answer) -> tuple[int, bytes]:
                    status, body, *headers = answer(request)
                    if str(request.url).endswith("/records/lookup"):
                        reply = json.loads(body)
                        reply["records"] = [{"recordName": r["recordName"], "serverErrorCode": "THROTTLED"}
                                            if r["recordName"] == throttled else
                                            r | {"fields": "not fields"} if r["recordName"] == bad else r
                                            for r in reply["records"]]
                        body = json.dumps(reply).encode()
                    return status, body, *headers

                self.hosts.answer = throttle
                downloads = self.srv._downloader
                self.srv.handle_command({"cmd": "fetch_assets", "tier": "display", "asset_ids": ["ASKED"],
                                         "priority": "export"}, "command")
                with downloads._cond:
                    name, tier, gen = downloads._pop_fetch_locked(viewer_only=True)
                self.assertEqual(name, "ASKED")
                self.srv.handle_command({"cmd": "fetch_assets", "tier": "display", "asset_ids": ["STALE", "BUSY"],
                                         "priority": "export"}, "command")
                self.hosts.requests.clear()
                if own:
                    with self.assertRaises(ExportsHeldError) as caught:
                        self.srv._lookup_for_export(name, force_refresh=False, tier=tier, gen=gen)
                    self.assertTrue(caught.exception.own)
                else:
                    self.assertIsNotNone(self.srv._lookup_for_export(name, force_refresh=False, tier=tier, gen=gen))
                self.assertGreater(downloads._exports_from, time.monotonic(), "no wait after the throttled record")
                lookups = [body for _, endpoint, body in self.hosts.requests if endpoint == "/records/lookup"]
                self.assertEqual(len(lookups), 1, f"a request went out during the wait: {lookups}")
                self.assertEqual({r["recordName"] for r in lookups[0]["records"]},
                                 {"ASKED", "M_ASKED", "STALE", "M_old_STALE", "BUSY", "M_BUSY"})

    def test_a_refused_private_zones_list_ends_the_session_though_the_shared_one_answers(self) -> None:
        self.hosts.zones_list_refused = {"private"}
        self.srv._discover_after_sign_in()
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertFalse(self.events("capabilities")[-1]["canAlbums"])
        # The shared database alone may refuse (no Shared Library to list): the account's
        # own library still opens.
        self.hosts.zones_list_refused = {"shared"}
        self.assertEqual(sorted(_discover_libraries(self.hosts.photos)), ["root", "shared:SharedSync-A"])

    def test_a_failed_shared_listing_keeps_the_shared_libraries_and_the_next_one_applies(self) -> None:
        before = self.srv._ensure_libraries()
        self.assertEqual(set(before), {"root", "shared:SharedSync-A", "shared:SharedSync-B"})
        self.hosts.zones_list_failing = {"shared"}
        self.hosts.shared_zones = []  # gone, but this listing cannot say so
        after = self.srv._session_libraries(force_refresh=True)[0]
        self.assertEqual(set(after), set(before))
        self.assertIs(after["shared:SharedSync-B"], before["shared:SharedSync-B"])
        self.assertTrue(self.events("capabilities")[-1]["canAlbums"])
        self.hosts.zones_list_failing = set()  # recovery: the listing answers, and applies
        self.assertEqual(set(self.srv._session_libraries(force_refresh=True)[0]), {"root", "shared:SharedSync-A"})

    def test_a_failed_private_listing_keeps_the_personal_library_and_albums(self) -> None:
        before = self.srv._ensure_libraries()
        self.hosts.zones_list_failing = {"private"}
        after = self.srv._session_libraries(force_refresh=True)[0]
        self.assertEqual(set(after), set(before))
        self.assertIs(after["root"], before["root"])
        self.assertIs(after["shared:SharedSync-A"], before["shared:SharedSync-A"])
        self.assertTrue(self.srv.capabilities()["canAlbums"])
        self.hosts.zones_list_failing = set()
        self.assertEqual(set(self.srv._session_libraries(force_refresh=True)[0]), set(before))

    def test_a_failed_private_listing_is_not_overwritten_by_a_primary_zone_the_shared_database_lists(self) -> None:
        before = self.srv._ensure_libraries()
        self.hosts.zones_list_failing = {"private"}
        self.hosts.shared_zones = [_zone("PrimarySync", OTHER_OWNER, "tok-other")]
        after = self.srv._session_libraries(force_refresh=True)[0]
        self.assertIs(after["root"], before["root"])
        self.assertTrue(self.srv.capabilities()["canAlbums"])

    def test_a_zone_removed_in_a_scope_that_lists_is_dropped_while_the_other_scope_fails(self) -> None:
        self.srv._ensure_libraries()
        self.hosts.zones_list_failing = {"shared"}
        self.hosts.private_zones = [z for z in self.hosts.private_zones if z["zoneID"]["zoneName"] != "SharedSync-A"]
        self.assertEqual(set(self.srv._session_libraries(force_refresh=True)[0]), {"root", "shared:SharedSync-B"})

    def test_the_personal_library_really_gone_turns_albums_off(self) -> None:
        self.srv._ensure_libraries()
        self.hosts.private_zones = [z for z in self.hosts.private_zones if z["zoneID"]["zoneName"] != "PrimarySync"]
        libs = self.srv._session_libraries(force_refresh=True)[0]
        self.assertNotIn("root", libs)
        self.assertFalse(self.events("capabilities")[-1]["canAlbums"])

    def create_album(self, title: str) -> dict[str, Any]:
        self.srv.handle_command({"cmd": "album_create", "id": 2, "title": title})
        deadline = time.monotonic() + 5  # a guard against a hang, not a timing assertion
        while not self.events("album_created") and time.monotonic() < deadline:
            time.sleep(0.01)
        (reply,) = self.events("album_created")
        return reply

    def album_titles(self) -> list[tuple[str, str]]:
        with self.srv.db._lock:
            return [tuple(r) for r in self.srv.db._conn.execute(
                "SELECT album_id, title FROM albums ORDER BY album_id")]

    def test_new_album_is_offered_and_created_in_the_personal_library(self) -> None:
        self.assertFalse(self.events("capabilities")[-1]["canAlbums"])  # not opened yet
        self.srv._ensure_libraries()
        self.assertTrue(self.events("capabilities")[-1]["canAlbums"])

        reply = self.create_album("Trip")
        self.assertTrue(reply["ok"], reply)
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual(database, "private")
        self.assertEqual(body["zoneID"], PERSONAL)
        (op,) = body["operations"]
        self.assertEqual((op["operationType"], op["record"]["recordType"]), ("create", "CPLAlbum"))
        self.assertEqual(reply["album_id"], op["record"]["recordName"])
        with self.srv.db._lock:
            row = self.srv.db._conn.execute("SELECT zone_name, title FROM albums WHERE album_id = ?",
                                            (reply["album_id"],)).fetchone()
        self.assertEqual(tuple(row), ("PrimarySync", "Trip"))

    def test_an_album_icloud_lists_without_isdeleted_is_created_and_takes_the_files(self) -> None:
        # As on real accounts (#263): pyicloud requires isDeleted == 0 in the reply, iCloud omits it.
        self.hosts.album_fields_omitted = {"isDeleted"}
        self.hosts.album("EARLIER", "Trip")  # an album of the same name from before
        self.srv._ensure_libraries()
        reply = self.create_album("Trip")
        self.assertTrue(reply["ok"], reply)
        creates = [b for _, b in self.hosts.sent("/records/modify")]
        self.assertEqual(len(creates), 1)  # never retried
        (op,) = creates[0]["operations"]
        self.assertEqual(reply["album_id"], op["record"]["recordName"])
        self.assertEqual(self.album_titles(), [(reply["album_id"], "Trip")])
        self.assertTrue(self.events("albums_updated"))
        # What the reply lacked, by field name and nothing else.
        self.assertIn("reply lacked or differed in isDeleted; found the album stored as sent", self.err.getvalue())
        self.assertNotIn(reply["album_id"], self.err.getvalue())

        # Files dropped on it join it in iCloud. Only the upload itself is stood in for.
        lib = self.srv._libraries["root"]
        lib._client.upload_file = lambda path, *, zone_name, **kw: SimpleNamespace(
            cplAsset="A_new", cplMaster="M_new", is_duplicate=False)
        lib._hydrate_uploaded_asset = lambda result: _FakeAsset(
            "A_new", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
        photo = self.root / "a.jpg"
        photo.write_bytes(b"synthetic")
        self.srv.handle_command({"cmd": "upload", "id": 3, "album_id": reply["album_id"],
                                 "files": [{"path": str(photo)}]})
        self.assertTrue(self.events("upload_queued")[-1]["ok"])
        self.srv._uploader.join(timeout=10)
        self.assertIsNone(self.srv._uploader._thread)
        self.assertEqual((self.events("upload_state")[-1]["state"], self.events("upload_state")[-1].get("code")),
                         ("done", None))
        _, relation = self.hosts.sent("/records/modify")[-1]
        self.assertEqual(relation["zoneID"], PERSONAL)
        (op,) = relation["operations"]
        self.assertEqual((op["record"]["recordType"], op["record"]["fields"]["containerId"]["value"]),
                         ("CPLContainerRelation", reply["album_id"]))
        with self.srv.db._lock:
            members = self.srv.db._conn.execute("SELECT asset_id FROM album_assets WHERE album_id = ?",
                                                (reply["album_id"],)).fetchall()
        self.assertEqual([tuple(m) for m in members], [("A_new",)])

    def wait_for(self, event: str) -> dict[str, Any]:
        deadline = time.monotonic() + 10  # a guard against a hang, not a timing assertion
        while not self.events(event) and time.monotonic() < deadline:
            time.sleep(0.01)
        return self.events(event)[-1]

    def upload_into_new_album(self, answers: Callable[[str], list[tuple[int, dict[str, Any]]]]
                              ) -> tuple[dict[str, Any], int, list[str]]:
        """Upload one photo into a new album while CloudKit gives ``answers(relation name)`` to
        the album adds. Returns the upload's last state, how many adds were sent, and the
        album's members in the catalog."""
        self.srv._ensure_libraries()
        album = self.create_album("Trip")
        lib = self.srv._libraries["root"]
        lib._client.upload_file = lambda path, *, zone_name, **kw: SimpleNamespace(
            cplAsset="A_new", cplMaster="M_new", is_duplicate=False)
        lib._hydrate_uploaded_asset = lambda result: _FakeAsset(
            "A_new", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
        photo = self.root / "a.jpg"
        photo.write_bytes(b"synthetic")
        self.hosts.modify_answers = answers(f"A_new-IN-{album['album_id']}")
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.srv.handle_command({"cmd": "upload", "id": 3, "album_id": album["album_id"],
                                     "files": [{"path": str(photo)}]})
            self.srv._uploader.join(timeout=10)
        self.assertIsNone(self.srv._uploader._thread)
        self.assertEqual(self.hosts.modify_answers, [])  # every answer was used
        relations = [b for _, b in self.hosts.sent("/records/modify")
                     if b["operations"][0]["record"]["recordType"] == "CPLContainerRelation"]
        with self.srv.db._lock:
            members = self.srv.db._conn.execute("SELECT asset_id FROM album_assets WHERE album_id = ?",
                                                (album["album_id"],)).fetchall()
        return self.events("upload_state")[-1], len(relations), [m[0] for m in members]

    def test_an_album_add_icloud_turns_down_as_busy_is_sent_again_and_the_photo_joins(self) -> None:
        # Straight after the upload, as the live probe saw.
        state, sent, members = self.upload_into_new_album(lambda relation: [BUSY])
        self.assertEqual((state["state"], state.get("code")), ("done", None))
        self.assertEqual(sent, 2)  # turned down once, then taken
        self.assertEqual(members, ["A_new"])
        self.assertEqual(self.events("auth_state"), [])
        self.assertIn("iCloud was busy (TRY_AGAIN_LATER)", self.err.getvalue())

    def test_an_album_add_turned_down_only_as_an_atomic_batch_is_sent_again_and_the_photo_joins(self) -> None:
        # The live probe's third run (#274): the lone relation came back with nothing but
        # ATOMIC_ERROR, and the photo never joined the album.
        state, sent, members = self.upload_into_new_album(lambda relation: [atomic_error(relation)])
        self.assertEqual((state["state"], state.get("code")), ("done", None))
        self.assertEqual(sent, 2)
        self.assertEqual(members, ["A_new"])
        self.assertEqual(self.events("auth_state"), [])
        self.assertIn("iCloud was busy (ATOMIC_ERROR)", self.err.getvalue())

    def test_an_album_add_icloud_keeps_turning_down_leaves_the_photo_uploaded_outside_it(self) -> None:
        state, sent, members = self.upload_into_new_album(lambda relation: [atomic_error(relation)] * 4)
        self.assertEqual((state["state"], state.get("code")), ("done", "album_failed"))
        self.assertEqual(sent, 4)  # bounded
        self.assertEqual(members, [])
        with self.srv.db._lock:
            kept = self.srv.db._conn.execute("SELECT COUNT(*) FROM assets WHERE asset_id = 'A_new'").fetchone()[0]
        self.assertEqual(kept, 1)

    def test_an_atomic_error_beside_a_record_at_fault_is_not_sent_again(self) -> None:
        # The record at fault says why; sending the batch again can't change that.
        def answers(relation: str) -> list[tuple[int, dict[str, Any]]]:
            return [(200, {"records": [{"recordName": relation, "serverErrorCode": "ATOMIC_ERROR"},
                                       {"recordName": "OTHER", "serverErrorCode": "BAD_REQUEST"}]})]
        state, sent, members = self.upload_into_new_album(answers)
        self.assertEqual((state.get("code"), sent, members), ("album_failed", 1, []))

    def test_favorite_and_delete_icloud_turns_down_as_busy_never_end_the_session(self) -> None:
        self.srv._ensure_libraries()
        self.srv._upsert_asset_batch([records_mod._asset_to_row(
            _FakeAsset("A1", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), "PrimarySync")])
        per_record = (200, {"records": [{"recordName": "A1", "serverErrorCode": "ZONE_BUSY"}]})
        cases = [  # (what CloudKit answers the writes, whether the write goes through)
            ([BUSY], True), ([per_record], True), ([BUSY] * 4, False),
            ([atomic_error("A1")], True), ([atomic_error("A1")] * 4, False)]  # #274
        for answers, taken in cases:
            for cmd, event in (("set_favorite", "favorite_result"), ("delete_asset", "delete_result")):
                with self.subTest(cmd=cmd, answers=len(answers), taken=taken):
                    self.hosts.asset("A1")
                    self.hosts.modify_answers = list(answers)
                    self.forget()
                    with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
                        self.srv.handle_command({"cmd": cmd, "id": 4, "asset_ids": ["A1"], "source_id": "icloud",
                                                 "favorite": True})
                        result = self.wait_for(event)
                    self.assertEqual(result["ok"], taken, result)
                    self.assertEqual(self.hosts.modify_answers, [])
                    self.assertEqual(self.events("auth_state"), [])
                    self.assertTrue(self.srv._auth_ready.is_set())
        self.assertEqual(self.hosts.album_listings(), 0)  # a write lists no albums first (#266)

    def test_a_lookup_busy_for_its_record_is_sent_again(self) -> None:
        self.srv._ensure_libraries()
        self.srv._upsert_asset_batch([records_mod._asset_to_row(
            _FakeAsset("A1", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), "PrimarySync")])
        self.hosts.asset("A1")
        self.hosts.requests.clear()
        # Busy (in a 200 reply) before the delete; then the reply leaves isDeleted out, and the
        # read confirming it is busy too.
        self.hosts.lookup_errors = ["ZONE_BUSY"]
        self.hosts.asset_reply_omits_fields = True
        self.hosts.after_asset_change = lambda: self.hosts.lookup_errors.append("THROTTLED")
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.srv.handle_command({"cmd": "delete_asset", "id": 5, "asset_ids": ["A1"], "source_id": "icloud"})
            result = self.wait_for("delete_result")
        self.assertTrue(result["ok"], result)
        self.assertEqual([ep for _, ep, _ in self.hosts.requests],
                         ["/records/lookup", "/records/lookup", "/records/modify", "/records/lookup", "/records/lookup"])
        with self.srv.db._lock:
            deleted = self.srv.db._conn.execute("SELECT is_deleted FROM assets WHERE asset_id = 'A1'").fetchone()[0]
        self.assertEqual(deleted, 1)

    def test_pyicloud_calls_a_busy_zone_an_authentication_error_and_the_sidecar_does_not(self) -> None:
        self.srv._ensure_libraries()
        self.hosts.modify_answers = [BUSY]
        with patch.object(writes_mod, "BUSY_BACKOFF_S", ()), self.assertRaises(Exception) as caught:
            writes_mod.add_to_album(self.srv._libraries["root"], "A1", "ALBUM")
        exc = caught.exception
        self.assertIn("Authentication required for Account.", str(exc))  # pyicloud's rewrite
        self.assertFalse(server_mod._is_auth_error(exc))
        # A sync that meets it tries again next time, rather than recrawling or signing out.
        self.assertTrue(reading_mod._is_transient_error(exc))

    def test_a_refused_session_still_ends_it(self) -> None:
        self.srv._ensure_libraries()
        self.srv._upsert_asset_batch([records_mod._asset_to_row(
            _FakeAsset("A1", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), "PrimarySync")])
        for status in (401, 421):
            with self.subTest(status):
                self.hosts.asset("A1")
                self.hosts.modify_answers = [(status, {"reason": "Unauthorized"})]
                self.srv._auth_ready.set()
                self.forget()
                self.srv.handle_command({"cmd": "set_favorite", "id": 4, "asset_ids": ["A1"], "source_id": "icloud",
                                         "favorite": True})
                self.assertFalse(self.wait_for("favorite_result")["ok"])
                self.srv._asset_write_thread.join(10)  # the session ends after the answer
                self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
                self.assertEqual(self.hosts.modify_answers, [])  # sent once: never retried

    def synced_catalog(self, *names: str) -> SyncDatabase:
        """The catalog of a personal library that was synced to its end, with these photos."""
        self.hosts.personal_only()
        db = self.srv.db
        db.upsert_zone_state("PrimarySync", sync_token="tok-stored", total_remote_count=len(names),
                             initial_crawl_done=True, media_kinds_backfilled=True)
        db.upsert_zone_state(reading_mod.USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                             initial_crawl_done=True)
        when = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
        self.srv._upsert_asset_batch([records_mod._asset_to_row(_FakeAsset(a, f"{a}.jpg", when), "PrimarySync")
                                      for a in names])
        return db

    def test_a_server_error_keeps_the_session_and_the_next_sync_retries(self) -> None:
        # pyicloud words a 500 as it words an expired session (#314); CloudKit means it failed.
        db = self.synced_catalog("A1")
        failed = (500, {"serverErrorCode": "INTERNAL_ERROR", "reason": "Internal Server Error"})

        # Through pyicloud's own session and Photos client, as a sync meets it.
        self.srv._ensure_libraries()
        self.hosts.failures["changes/zone"] = [failed]
        with self.assertRaises(Exception) as caught:
            list(reading_mod._zone_changes(self.srv._libraries["root"], "tok-stored"))
        exc = caught.exception
        self.assertIn("Authentication required for Account.", str(exc))  # pyicloud's rewrite
        self.assertEqual(getattr(exc, "status", None), 500)
        self.assertFalse(server_mod._is_refusal(exc))
        self.assertTrue(reading_mod._is_transient_error(exc))

        self.hosts.failures["changes/zone"] = [failed]
        self.srv._run_sync("incremental")
        self.assertEqual(self.events("auth_state"), [])
        self.assertTrue(self.srv._auth_ready.is_set())
        self.assertEqual([e["code"] for e in self.events("error")], ["network"])
        self.assertNotIn("Authentication", self.events("error")[-1]["message"])  # the user sees our wording (#337)
        self.assertEqual(db.get_zone_state("PrimarySync").sync_token, "tok-stored")
        with db._lock:
            rows = [tuple(r) for r in db._conn.execute("SELECT asset_id, is_deleted FROM assets")]
        self.assertEqual(rows, [("A1", 0)])
        # No crawl in place of the delta: a server error says nothing about the token.
        self.assertEqual([b for _, b in self.hosts.sent("/records/query")
                          if b["query"]["recordType"] == ALL_PHOTOS_INDEX], [])

        self.srv._run_sync("incremental")  # iCloud is back
        self.assertEqual(db.get_zone_state("PrimarySync").sync_token, "tok-next")
        self.assertEqual(self.events("auth_state"), [])

    def test_a_value_pyicloud_cannot_parse_does_not_hold_the_backfills_up(self) -> None:
        # pyicloud rejects a whole lookup over one bad value, and the next sync would ask for
        # the same batch again, for good.
        db = self.synced_catalog("A1", "A2")
        with db._write() as cur:
            cur.execute("UPDATE assets SET media_kinds = 0")
            cur.execute("UPDATE sync_zones SET media_kinds_backfilled = 0, details_backfilled = 0")
        for name in ("A1", "A2"):
            self.hosts.asset(name)
        self.hosts.assets_in["PrimarySync"]["A1"]["fields"]["someCount"] = {"type": "INT64", "value": "not a number"}
        self.hosts.assets_in["PrimarySync"]["A2"]["fields"]["assetSubtypeV2"] = {"type": "INT64", "value": 3}
        client = reading_mod._all_photos(self.srv._ensure_libraries()["root"])._client
        with self.assertRaises(PhotosApiError):
            client.lookup(record_names=["A1", "A2"], zone_id=CKZoneIDReq(zoneName="PrimarySync"))

        self.srv._run_sync("incremental")
        state = db.get_zone_state("PrimarySync")
        self.assertEqual((state.media_kinds_backfilled, state.details_backfilled), (True, True))
        with db._lock:
            kinds = dict(db._conn.execute("SELECT asset_id, media_kinds FROM assets").fetchall())
        self.assertEqual(kinds, {"A1": 0, "A2": records_mod.MEDIA_SCREENSHOT})

    def test_a_server_error_is_reported_as_icloud_s_problem_on_each_sync_path(self) -> None:
        # pyicloud words a 409 and a 500 as "Authentication required"; the user sees our wording.
        db = self.synced_catalog("A1")
        self.srv._ensure_libraries()

        def server_says(status: int) -> str:
            return f"iCloud had a server problem ({status}). Chitra will try again at the next sync."

        for status in (409, 500):
            with self.subTest("sync", status=status):
                self.forget()
                self.hosts.failures["changes/zone"] = [(status, {"serverErrorCode": "INTERNAL_ERROR"})]
                self.srv._run_sync("incremental")
                self.assertEqual([e["message"] for e in self.events("error")], [f"Sync error: {server_says(status)}"])
                self.assertEqual(self.events("auth_state"), [])

        for status in (409, 500):
            with self.subTest("discovery", status=status):
                self.forget()
                # Discovery passes on a zones list that fails generically, so the error is the one it raises.
                refused_text = f"Authentication required for Account. ({status})"
                with patch.object(server_mod, "_discover_libraries",
                                  side_effect=PhotosApiError(refused_text, status=status)):
                    self.srv._run_sync("incremental")
                self.assertEqual([e["message"] for e in self.events("error")],
                                 [f"Sync discovery failed: {server_says(status)}"])
                self.assertEqual(self.events("auth_state"), [])

        for status in (409, 500):
            with self.subTest("crawl", status=status):
                self.forget()
                db.upsert_zone_state("PrimarySync", sync_token=None, total_remote_count=1, initial_crawl_done=False,
                                     media_kinds_backfilled=True)
                # The album listing answers first, then the crawl's first page meets the server error.
                self.hosts.failures["records/query"] = [(200, {"records": []}),
                                                        (status, {"serverErrorCode": "INTERNAL_ERROR"})]
                self.srv._run_sync("full")
                self.assertEqual([e["message"] for e in self.events("error")], [f"Crawl error: {server_says(status)}"])
                self.assertEqual(self.events("auth_state"), [])

    def test_a_server_error_to_the_album_listing_keeps_the_session_and_the_albums(self) -> None:
        # The path #315 found: a sync's listing of the personal library's albums.
        self.hosts.personal_only()
        self.hosts.album("OLD", "Old")
        self.srv._run_sync("full")
        self.assertEqual(self.live_albums(), {"OLD": []})
        self.hosts.failures["records/query"] = [(500, {"serverErrorCode": "INTERNAL_ERROR"})]
        self.srv._run_sync("full")
        self.assertEqual(self.hosts.failures["records/query"], [])  # the listing met it
        self.assertEqual([e["message"] for e in self.events("error")], [
            "Album sync error: iCloud had a server problem (500). Chitra will try again at the next sync."])
        self.assertEqual(self.events("auth_state"), [])
        self.assertTrue(self.srv._auth_ready.is_set())
        self.assertEqual(self.live_albums(), {"OLD": []})

    def test_a_download_that_meets_a_server_error_fails_alone(self) -> None:
        self.srv._upsert_asset_batch([records_mod._asset_to_row(
            _FakeAsset("A1", "a.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), "PrimarySync")])
        self.srv._ensure_libraries()
        self.hosts.asset("A1")
        self.hosts.failures["records/lookup"] = [(500, {"serverErrorCode": "INTERNAL_ERROR"})]
        self.srv.handle_command({"cmd": "fetch_assets", "tier": "display", "priority": "high", "asset_ids": ["A1"]})
        deadline = time.monotonic() + 5  # a guard against a hang, not a timing assertion
        while not self.events("asset_failed") and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertEqual([e["asset_id"] for e in self.events("asset_failed")], ["A1"])
        # The session stays open, so the photos waiting behind it download, and A1 can be asked for again.
        self.assertEqual(self.events("auth_state"), [])
        self.assertTrue(self.srv._auth_ready.is_set())

    def test_a_server_error_outside_the_photos_client_is_not_a_refused_session(self) -> None:
        # Shared albums and other requests meet the session's own error, which has no status.
        session = self.hosts.photos.session
        for status, refused in ((500, False), (503, False), (421, True), (401, True)):
            with self.subTest(status):
                self.hosts.failures["records/lookup"] = [(status, {"reason": "Server says no"})]
                with self.assertRaises(Exception) as caught:
                    session.post("https://ck.invalid/private/records/lookup", json={})
                self.assertEqual(server_mod._is_refusal(caught.exception), refused, caught.exception)

    def test_a_refused_session_ends_it_when_a_sync_meets_it(self) -> None:
        self.hosts.personal_only()
        self.srv.db.upsert_zone_state("PrimarySync", sync_token="tok-stored", total_remote_count=0,
                                      initial_crawl_done=True, media_kinds_backfilled=True)
        for status in (401, 421):
            with self.subTest(status):
                self.srv._auth_ready.set()
                self.srv._sync_cancel.clear()  # as _start_sync does: the last refusal stopped that sync
                self.forget()
                self.hosts.failures["changes/zone"] = [(status, {"reason": "Unauthorized"})]
                self.srv._run_sync("incremental")
                self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
                self.assertEqual(self.srv.db.get_zone_state("PrimarySync").sync_token, "tok-stored")

    def test_a_refused_zones_list_ends_the_session_when_a_sync_opens_the_libraries(self) -> None:
        # A sync opens the libraries afresh with zones/list, the only request discovery makes
        # (the sign-in's discovery: test_a_refused_private_zones_list_ends_the_session_...).
        self.srv.db.upsert_zone_state("PrimarySync", sync_token="tok-stored", total_remote_count=0,
                                      initial_crawl_done=True, media_kinds_backfilled=True)
        self.hosts.zones_list_refused = {"private"}
        sent = len(self.hosts.requests)
        self.srv._run_sync("incremental")
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(self.events("error"), [])
        # Nothing else went out under the refused session, and the zone kept its token.
        self.assertEqual({ep for _, ep, _ in self.hosts.requests[sent:]}, {"/zones/list"})
        self.assertEqual(self.srv.db.get_zone_state("PrimarySync").sync_token, "tok-stored")

    def test_an_unclear_reply_is_settled_by_the_record_name_sent(self) -> None:
        cases = {  # name: (arrange, created)
            # Same title, made elsewhere meanwhile: the listing can't tell the two apart; the name can.
            "another album with the title": (lambda h: setattr(h, "on_album_create", lambda: h.album("OTHER", "Trip")),
                                             True),
            "not stored": (lambda h: setattr(h, "album_create_lost", True), False),
            "not stored, another with the title": (lambda h: (setattr(h, "album_create_lost", True), setattr(
                h, "on_album_create", lambda: h.album("OTHER", "Trip"))), False),
        }
        for name, (arrange, created) in cases.items():
            with self.subTest(name):
                self.hosts.albums.clear()
                self.hosts.album_create_lost = False
                self.hosts.on_album_create = lambda: None
                self.hosts.album_fields_omitted = {"isDeleted"}
                arrange(self.hosts)
                self.srv._ensure_libraries()
                self.hosts.requests.clear()
                self.forget()
                with self.srv.db._lock:
                    self.srv.db._conn.execute("DELETE FROM albums")
                    self.srv.db._conn.commit()
                reply = self.create_album("Trip")
                (sent,) = [b["operations"][0]["record"]["recordName"] for _, b in self.hosts.sent("/records/modify")]
                if created:
                    self.assertEqual((reply["ok"], reply["album_id"]), (True, sent))
                    self.assertEqual(self.album_titles(), [(sent, "Trip")])
                else:
                    self.assertEqual((reply["ok"], reply["code"]), (False, "album_create_failed"))
                    self.assertEqual(self.album_titles(), [])
                    self.assertFalse(self.events("albums_updated"))
                lookups = [[r["recordName"] for r in b["records"]] for _, b in self.hosts.sent("/records/lookup")]
                self.assertEqual(lookups, [[sent]])
                self.assertEqual(self.hosts.album_listings(), 0)

    def test_a_busy_lookup_settling_an_unclear_create_is_sent_again(self) -> None:
        # The album is stored; the reply lacks isDeleted, and the lookup settling it is busy.
        for busy, created in ((["ZONE_BUSY"], True), (["THROTTLED"] * 4, False)):
            with self.subTest(busy=busy):
                self.hosts.albums.clear()
                self.hosts.album_fields_omitted = {"isDeleted"}
                self.srv._ensure_libraries()
                self.hosts.requests.clear()
                self.forget()
                self.hosts.lookup_errors = list(busy)
                with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
                    reply = self.create_album("Trip")
                self.assertEqual(reply["ok"], created, reply)
                self.assertEqual(len(self.hosts.sent("/records/modify")), 1)  # the create, once
                self.assertEqual(len(self.hosts.sent("/records/lookup")), 2 if created else 4)  # busy, then found; or every try

    def test_the_create_is_the_one_pyicloud_sends(self) -> None:
        # The sidecar sends it itself, to know the record name (#263); an update to pyicloud's
        # request must show up here, not as albums a newer iCloud refuses.
        lib = _discover_libraries(self.hosts.photos)["root"]
        with patch("os.urandom", return_value=bytes(range(16))), \
                patch("pyicloud.services.photos.service._new_album_position", return_value=1_900_000_000_000), \
                patch.object(writes_mod, "_new_album_position", return_value=1_900_000_000_000):
            lib.create_album_correlated("Trip")
            writes_mod.create_album(lib, "Trip")
        pyicloud_sent, chitra_sent = [body for _, body in self.hosts.sent("/records/modify")]
        self.assertEqual(chitra_sent, pyicloud_sent)

    def test_a_rejected_create_is_not_looked_for(self) -> None:
        self.hosts.album_create_error = "BAD_REQUEST"
        self.srv._ensure_libraries()
        self.hosts.requests.clear()
        reply = self.create_album("Trip")
        self.assertEqual((reply["ok"], reply["code"]), (False, "album_create_failed"))
        self.assertEqual([ep for _, ep, _ in self.hosts.requests], ["/records/modify"])
        self.assertEqual(self.album_titles(), [])

    # album_add: photos already in iCloud join a user album (#436).

    def seed_photos(self, *names: str, zone: str = "PrimarySync", **fields: Any) -> None:
        """Photos in the catalog, each with a record in its own zone and in no other."""
        rows = []
        for name in names:
            self.hosts.asset(name, zone)
            row = records_mod._asset_to_row(_FakeAsset(name, f"{name}.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)),
                                           zone)
            for key, value in fields.items():
                setattr(row, key, value)
            rows.append(row)
        self.srv.db.upsert_asset_batch(rows)

    def new_album(self) -> str:
        self.srv._ensure_libraries()
        album_id = self.create_album("Trip")["album_id"]
        self.hosts.requests.clear()
        self.forget()
        return album_id

    def add(self, album_id: str, *names: str) -> dict[str, Any]:
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.srv.handle_command({"cmd": "album_add", "id": 4, "album_id": album_id, "asset_ids": list(names)})
            self.wait_for("album_added")
        (reply,) = self.events("album_added")
        return reply

    def members(self, album_id: str) -> list[str]:
        with self.srv.db._lock:
            return [r[0] for r in self.srv.db._conn.execute(
                "SELECT asset_id FROM album_assets WHERE album_id = ? ORDER BY asset_id", (album_id,))]

    def added_requests(self) -> list[list[str]]:
        return [[op["record"]["recordName"].split("-IN-")[0] for op in body["operations"]]
                for _, body in self.hosts.sent("/records/modify")]

    def test_photos_join_a_new_album_once_each_with_the_upload_queues_record(self) -> None:
        self.seed_photos("P1", "P2", "P3")
        album = self.new_album()
        reply = self.add(album, "P2", "P1", "P2")
        self.assertEqual(reply, {"event": "album_added", "id": 4, "album_id": album, "ok": True,
                                 "added": ["P2", "P1"], "waiting": [], "failed": []})
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual((database, body["zoneID"], body["atomic"]), ("private", PERSONAL, False))
        lib = self.srv._libraries["root"]
        for sent, name in zip(body["operations"], ("P2", "P1"), strict=True):
            self.assertEqual(sent, writes_mod.album_relation(lib, name, album).model_dump(mode="json", exclude_none=True))
        self.assertEqual(self.members(album), ["P1", "P2"])
        names = [e["event"] for e in _parse_events(self.out)]
        self.assertLess(names.index("albums_updated"), names.index("album_added"))
        with self.srv.db._lock:
            count = self.srv.db._conn.execute("SELECT item_count FROM albums WHERE album_id = ?", (album,)).fetchone()[0]
        self.assertEqual(count, 2)

    def test_many_photos_go_in_batches(self) -> None:
        names = [f"P{n:03}" for n in range(250)]
        self.seed_photos(*names)
        album = self.new_album()
        self.assertTrue(self.add(album, *names)["ok"])
        self.assertEqual([len(sent) for sent in self.added_requests()], [100, 100, 50])
        self.assertEqual(self.members(album), names)

    def test_only_live_photos_of_the_personal_and_the_shared_library_are_sent(self) -> None:
        self.seed_photos("mine")
        self.seed_photos("shared-library", zone="SharedSync-A")
        self.hosts.asset("shared-library")
        self.seed_photos("hidden", is_hidden=True)
        self.seed_photos("hidden-shared", zone="SharedSync-A", is_hidden=True)
        self.seed_photos("deleted", is_deleted=True)
        self.seed_photos("another-zone", zone="SharedCollection-A")
        self.seed_photos("shared-album", source_id="icloud_shared")
        album = self.new_album()
        rest = ["hidden", "hidden-shared", "deleted", "another-zone", "shared-album", "unknown"]
        reply = self.add(album, "mine", "shared-library", *rest)
        self.assertEqual((reply["ok"], reply["code"], reply["added"]),
                         (False, "album_add_failed", ["mine", "shared-library"]))
        self.assertEqual(reply["failed"], [{"asset_id": name, "code": "not_addable"} for name in rest])
        self.assertEqual(self.added_requests(), [["mine", "shared-library"]])

    def test_a_shared_library_photo_joins_an_album_as_photos_puts_it_there(self) -> None:
        """Photos keeps the relation of a Shared Library photo in the Personal zone, under the
        photo's own record name, if the photo has a record there (#627). No listing shows such a member, so it awaits none: an
        album sync keeps it without asking, and the relation feed takes it out."""
        self.seed_photos("mine")
        self.seed_photos("ours", zone="SharedSync-A")
        self.hosts.asset("ours")
        album = self.new_album()
        reply = self.add(album, "ours", "mine")
        self.assertEqual((reply["ok"], reply["added"]), (True, ["ours", "mine"]))
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual((database, body["zoneID"]), ("private", PERSONAL))
        lib = self.srv._libraries["root"]
        self.assertEqual(body["operations"][0],
                         writes_mod.album_relation(lib, "ours", album).model_dump(mode="json", exclude_none=True))
        self.assertEqual(self.srv.db.members_awaiting_listing(), [(album, "mine")])

        ours = f"ours-IN-{album}"
        self.hosts.unlisted_members.add(ours)  # as iCloud's listing leaves Shared Library members out
        for _ in range(2):
            self.album_sync()
            self.assertEqual(self.live_albums()[album], ["mine", "ours"])
        self.assertEqual(self.album_lookups(ours), [])
        self.assertEqual(self.srv.db.members_awaiting_listing(), [])
        self.assertEqual(self.srv.db.albums_with_members_pending(), set())

        self.hosts.relations = [{"recordName": ours, "deleted": True}]  # taken out on another device
        self.album_sync()
        self.assertEqual(self.live_albums()[album], ["mine"])

    def test_a_photo_without_a_live_personal_record_is_not_sent_and_the_others_join(self) -> None:
        """iCloud takes a relation to such a photo, and Apple's devices then delete it (#684). A
        Shared Library photo waits for its record (#686); a Personal one without it was deleted."""
        self.seed_photos("mine", "deleted-elsewhere", "gone-elsewhere")
        self.seed_photos("ours", "ours-only", zone="SharedSync-A")
        self.hosts.asset("ours")
        self.hosts.asset("deleted-elsewhere", deleted=True)  # no sync has told the catalog yet
        del self.hosts.assets_in["PrimarySync"]["gone-elsewhere"]
        album = self.new_album()
        reply = self.add(album, "ours-only", "mine", "deleted-elsewhere", "ours", "gone-elsewhere")
        self.assertEqual(self.added_requests(), [["mine", "ours"]])
        self.assertEqual((reply["ok"], reply["code"], reply["added"], reply["waiting"]),
                         (False, "album_add_failed", ["mine", "ours"], ["ours-only"]))
        self.assertEqual(reply["failed"], [{"asset_id": "deleted-elsewhere", "code": "not_addable"},
                                           {"asset_id": "gone-elsewhere", "code": "not_addable"}])
        self.assertEqual(self.members(album), ["mine", "ours"])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["ours-only"]})
        ((database, body),) = self.hosts.sent("/records/lookup")  # in the zone the relation goes to
        self.assertEqual((database, body["zoneID"]), ("private", PERSONAL))

    def test_shared_library_photos_without_a_personal_record_wait_and_nothing_is_sent(self) -> None:
        self.seed_photos("S1", "S2", zone="SharedSync-A")
        album = self.new_album()
        reply = self.add(album, "S2", "S1")
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(reply, {"event": "album_added", "id": 4, "album_id": album, "ok": True,
                                 "added": [], "waiting": ["S2", "S1"], "failed": []})
        self.assertEqual(self.members(album), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S2", "S1"]})
        names = [e["event"] for e in _parse_events(self.out)]
        self.assertLess(names.index("album_waiting"), names.index("album_added"))
        self.assertEqual(self.events("album_waiting")[-1],
                         {"event": "album_waiting", "count": 2, "albums": [{"album_id": album, "count": 2}]})
        # Adding them again, while they wait, changes nothing.
        self.fresh()
        self.assertEqual(self.add(album, "S1")["waiting"], ["S1"])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S2", "S1"]})
        self.assertEqual(self.events("album_waiting"), [])  # nothing new to tell

    # Photos that wait for their record in the Personal zone (#686).

    def synced(self, *, media_kinds_owed: bool = False) -> None:
        """A sync of the whole library in which iCloud reports no change, as each focus starts one."""
        self.synced_before(media_kinds_owed=media_kinds_owed)
        self.srv._run_sync("incremental")

    def synced_before(self, *, media_kinds_owed: bool = False) -> None:
        """The library was synced before: the next sync reads only changes, and owes no backfill."""
        db = self.srv.db
        for zone in ("PrimarySync", "SharedSync-A", "SharedSync-B"):
            db.upsert_zone_state(zone, sync_token="tok-stored", total_remote_count=0, initial_crawl_done=True,
                                 media_kinds_backfilled=not media_kinds_owed, details_backfilled=True)
        with db._write() as cur:
            cur.execute("UPDATE sync_zones SET people_backfilled = 1, faces_backfilled = 1")

    def waiting_album(self, *names: str) -> str:
        """A new album, with these Shared Library photos waiting for it."""
        self.seed_photos(*names, zone="SharedSync-A")
        album = self.new_album()
        self.assertEqual(self.add(album, *names)["waiting"], list(names))
        self.fresh()
        return album

    def add_waiting(self) -> None:
        """The pass of a sync that read every photo and album, under the open session."""
        self.srv._sync_session = self.srv._current_session()
        self.srv._add_waiting()

    def stored(self) -> dict[str, Any]:
        """All that the fake iCloud holds of the Personal zone but its album relations."""
        return copy.deepcopy({"albums": self.hosts.albums, "assets": self.hosts.assets_in})

    def test_a_waiting_photo_is_added_by_the_first_sync_after_its_record_appears(self) -> None:
        album = self.waiting_album("S1", "S2")
        self.synced()  # no record yet: asked about, nothing sent
        self.assertEqual(self.added_requests(), [])
        self.assertEqual([r["recordName"] for _, b in self.hosts.sent("/records/lookup") for r in b["records"]
                          if r["recordName"] in ("S1", "S2")], ["S1", "S2"])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1", "S2"]})
        self.assertEqual(self.events("album_waiting"), [])  # nothing changed

        self.fresh()
        self.hosts.asset("S1")  # an Apple device made it
        before = self.stored()
        relations = dict(self.hosts.members)
        self.synced()
        self.assertEqual(self.added_requests(), [["S1"]])
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual((database, body["zoneID"], body["atomic"]), ("private", PERSONAL, False))
        lib = self.srv._libraries["root"]
        self.assertEqual(body["operations"],
                         [writes_mod.album_relation(lib, "S1", album).model_dump(mode="json", exclude_none=True)])
        self.assertEqual(self.stored(), before)  # nothing else in the zone changed
        self.assertEqual(set(self.hosts.members) - set(relations), {f"S1-IN-{album}"})
        self.assertEqual(self.members(album), ["S1"])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S2"]})
        names = [e["event"] for e in _parse_events(self.out)]
        self.assertIn("albums_updated", names)
        self.assertEqual(self.events("album_waiting")[-1],
                         {"event": "album_waiting", "count": 1, "albums": [{"album_id": album, "count": 1}]})
        with self.srv.db._lock:
            count = self.srv.db._conn.execute("SELECT item_count FROM albums WHERE album_id = ?", (album,)).fetchone()[0]
        self.assertEqual(count, 1)

        self.fresh()
        self.hosts.asset("S2")
        self.synced()
        self.assertEqual(self.added_requests(), [["S2"]])  # S1 isn't sent again
        self.assertEqual(self.srv.db.waiting_adds(), {})
        self.assertEqual(self.events("album_waiting")[-1], {"event": "album_waiting", "count": 0, "albums": []})

    def test_adding_a_waiting_photo_again_decides_for_it(self) -> None:
        album = self.waiting_album("S1", "S2", "S3")
        for name in ("S1", "S2"):
            self.hosts.asset(name)
        self.hosts.left_out_of_answers = {f"S2-IN-{album}"}  # iCloud may have taken it
        reply = self.add(album, "S1", "S2", "S3")
        self.assertEqual((reply["added"], reply["waiting"]), (["S1"], ["S3"]))
        self.assertEqual(reply["failed"], [{"asset_id": "S2", "code": "not_confirmed"}])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S3"]})
        self.assertEqual(self.events("album_waiting")[-1],
                         {"event": "album_waiting", "count": 1, "albums": [{"album_id": album, "count": 1}]})
        self.fresh()
        self.add_waiting()  # S3 still has no record, and S2 is never sent again
        self.assertEqual(self.added_requests(), [])

    def test_a_sync_that_did_not_read_every_photo_adds_none(self) -> None:
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        self.hosts.failures["changes/zone"] = [(500, {"serverErrorCode": "INTERNAL_ERROR"})]
        self.synced()
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})
        self.synced()  # iCloud is back
        self.assertEqual(self.added_requests(), [["S1"]])

    def test_waiting_photos_that_cannot_be_added_any_more_wait_no_more_and_are_not_sent(self) -> None:
        album = self.waiting_album("deleted", "hidden", "fine")
        other = self.new_album()
        self.assertEqual(self.add(other, "fine")["waiting"], ["fine"])
        for name in ("deleted", "hidden", "fine"):
            self.hosts.asset(name)
        with self.srv.db._write() as cur:
            cur.execute("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
            cur.execute("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.srv.db.delete_album(other)  # deleted here: its photos wait no more at once
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["deleted", "hidden", "fine"]})
        with self.srv.db._write() as cur:  # deleted elsewhere, as a listing found
            cur.execute("UPDATE albums SET is_deleted = 1 WHERE album_id = ?", (album,))
        self.fresh()
        self.add_waiting()
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(self.srv.db.waiting_adds(), {})
        self.assertEqual(self.events("album_waiting")[-1], {"event": "album_waiting", "count": 0, "albums": []})

        album = self.waiting_album("deleted2", "hidden2", "fine2")  # the album takes photos, two of them don't
        for name in ("deleted2", "hidden2", "fine2"):
            self.hosts.asset(name)
        with self.srv.db._write() as cur:
            cur.execute("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted2'")
            cur.execute("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden2'")
        self.add_waiting()
        self.assertEqual(self.added_requests(), [["fine2"]])
        self.assertEqual(self.members(album), ["fine2"])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_a_waiting_photo_that_icloud_refuses_or_may_have_taken_is_never_sent_again(self) -> None:
        album = self.waiting_album("refused", "unanswered", "busy", "fine")
        for name in ("refused", "unanswered", "busy", "fine"):
            self.hosts.asset(name)
        self.hosts.record_errors = {f"refused-IN-{album}": ["BAD_REQUEST"], f"busy-IN-{album}": ["THROTTLED"]}
        self.hosts.left_out_of_answers = {f"unanswered-IN-{album}"}
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.add_waiting()
        self.assertEqual(self.added_requests(), [["refused", "unanswered", "busy", "fine"], ["busy"]])
        self.assertEqual(self.members(album), ["busy", "fine"])
        self.assertEqual(self.srv.db.waiting_adds(), {})
        self.fresh()
        self.add_waiting()
        self.assertEqual(self.hosts.requests, [])

    def test_a_request_that_fails_ends_the_pass_and_only_what_was_sent_waits_no_more(self) -> None:
        album = self.waiting_album(*[f"S{n:03}" for n in range(150)])
        names = [f"S{n:03}" for n in range(150)]
        for name in names[1:]:
            self.hosts.asset(name)
        lib = self.srv._libraries["root"]

        def timeout(**kwargs: Any) -> Any:
            raise reading_mod.requests.Timeout("read timed out")

        with patch.object(lib._client, "modify", timeout):
            self.add_waiting()
        # The first batch was sent: iCloud may have taken it. The one without a record and the
        # second batch, never sent, wait.
        self.assertEqual(self.srv.db.waiting_adds(), {album: [names[0], *names[100:]]})
        self.assertFalse(self.srv._album_add_busy)
        self.hosts.lookup_answers = [(400, {"serverErrorCode": "BAD_REQUEST"})]  # nothing is sent then
        self.add_waiting()
        self.assertEqual(self.srv.db.waiting_adds(), {album: [names[0], *names[100:]]})
        self.add_waiting()
        self.assertEqual(self.added_requests(), [names[100:]])
        self.assertEqual(self.srv.db.waiting_adds(), {album: [names[0]]})

    def test_waiting_photos_take_turns_with_adds_and_deletes(self) -> None:
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        for busy in ("_album_add_busy", "_album_delete_busy"):
            with self.subTest(busy), patch.object(self.srv, busy, True):
                self.add_waiting()
                self.assertEqual(self.hosts.requests, [])  # the next sync tries again
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})
        # While the pass runs, an add is turned down.
        ready, go = self.held_at("records/lookup")
        worker = threading.Thread(target=self.add_waiting)
        worker.start()
        self.assertTrue(ready.wait(10))
        self.srv.handle_command({"cmd": "album_add", "id": 8, "album_id": album, "asset_ids": ["S1"]})
        self.assertEqual(self.events("album_added")[-1]["code"], "write_busy")
        go.set()
        worker.join(10)
        self.assertEqual(self.members(album), ["S1"])
        self.assertFalse(self.srv._album_add_busy)

    def test_cancelling_clears_what_waits_and_says_so(self) -> None:
        album = self.waiting_album("S1", "S2")
        other = self.new_album()
        self.add(other, "S1")
        self.fresh()
        self.srv.handle_command({"cmd": "album_waiting_cancel", "id": 9})
        self.assertEqual(self.srv.db.waiting_adds(), {})
        self.assertEqual(self.events("album_waiting"), [{"event": "album_waiting", "count": 0, "albums": []}])
        self.hosts.asset("S1")
        self.add_waiting()
        self.assertEqual(self.hosts.requests, [])
        self.assertEqual(self.members(album), [])

    def test_an_add_settles_the_photos_that_waited_before_a_pass_may_run(self) -> None:
        """Else a pass that takes the slot in between sends a photo this add has just sent."""
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        real = self.srv.db.stop_waiting
        passes: list[None] = []

        def stop_waiting(album_id: str, ids: Any) -> None:
            if not passes:
                passes.append(None)
                self.add_waiting()  # a sync's pass, as soon as it may run
            real(album_id, ids)

        with patch.object(self.srv.db, "stop_waiting", stop_waiting):
            self.assertEqual(self.add(album, "S1")["added"], ["S1"])
        self.assertEqual(passes, [None])
        self.assertEqual(self.added_requests(), [["S1"]])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_an_add_still_refreshes_the_album_and_answers_when_settling_what_waited_fails(self) -> None:
        self.seed_photos("P1")
        album = self.new_album()

        def broken(album_id: str, ids: Any) -> None:
            raise server_mod.sqlite3.OperationalError("database is locked")

        with patch.object(self.srv.db, "stop_waiting", broken):
            self.assertEqual(self.add(album, "P1")["added"], ["P1"])
        self.assertTrue(self.events("albums_updated"))
        self.assertFalse(self.srv._album_add_busy)
        with self.srv.db._lock:
            count = self.srv.db._conn.execute("SELECT item_count FROM albums WHERE album_id = ?", (album,)).fetchone()[0]
        self.assertEqual(count, 1)

    def test_cancelling_stops_a_pass_under_way_after_its_lookup_and_before_a_busy_photo_goes_again(self) -> None:
        album = self.waiting_album("S1", "S2")
        for name in ("S1", "S2"):
            self.hosts.asset(name)
        ready, go = self.held_at("records/lookup")
        worker = threading.Thread(target=self.add_waiting)
        worker.start()
        self.assertTrue(ready.wait(10))
        self.srv.handle_command({"cmd": "album_waiting_cancel", "id": 9})
        go.set()
        worker.join(10)
        self.assertEqual(self.added_requests(), [])
        self.assertEqual((self.members(album), self.srv.db.waiting_adds()), ([], {}))

        album = self.waiting_album("S3", "S4")
        for name in ("S3", "S4"):
            self.hosts.asset(name)
        self.hosts.record_errors = {f"S4-IN-{album}": ["THROTTLED"]}

        def cancel(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify":
                self.srv.handle_command({"cmd": "album_waiting_cancel", "id": 10})

        self.hosts.on_answered = cancel
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.add_waiting()
        self.assertEqual(self.added_requests(), [["S3", "S4"]])  # S4 isn't sent again
        self.assertEqual((self.members(album), self.srv.db.waiting_adds()), (["S3"], {}))
        self.assertFalse(self.srv._album_add_busy)

    def test_a_pause_stops_a_pass_under_way_and_its_photos_wait_for_the_next(self) -> None:
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        ready, go = self.held_at("records/lookup")
        worker = threading.Thread(target=self.add_waiting)
        worker.start()
        self.assertTrue(ready.wait(10))
        self.srv._sync_cancel.set()  # as Pause Sync, or `chitra stop`, does to the running sync
        go.set()
        worker.join(10)
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})
        self.srv._sync_cancel.clear()  # the next sync
        self.add_waiting()
        self.assertEqual(self.added_requests(), [["S1"]])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_a_photo_a_stopped_pass_never_got_to_send_again_waits_and_a_refused_one_does_not(self) -> None:
        album = self.waiting_album("refused", "busy", "fine")
        for name in ("refused", "busy", "fine"):
            self.hosts.asset(name)
        self.hosts.record_errors = {f"refused-IN-{album}": ["BAD_REQUEST"], f"busy-IN-{album}": ["THROTTLED"]}

        def pause(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify":
                self.srv._sync_cancel.set()  # before the busy photo goes again

        self.hosts.on_answered = pause
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.add_waiting()
        self.assertEqual(self.added_requests(), [["refused", "busy", "fine"]])
        self.assertEqual(self.members(album), ["fine"])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["busy"]})  # iCloud turned it down as busy
        self.hosts.on_answered = lambda endpoint, body: None
        self.srv._sync_cancel.clear()
        self.fresh()
        self.add_waiting()
        self.assertEqual(self.added_requests(), [["busy"]])
        self.assertEqual(self.members(album), ["busy", "fine"])

    def test_a_pass_that_starts_during_cancel_adding_sends_nothing(self) -> None:
        """Cancel Adding counts and clears in one step: a pass in between can't see the new count
        with the old queue."""
        album = self.waiting_album("S1")
        self.hosts.asset("S1")

        class Watched:  # the lock, and word that a thread waits for it
            def __init__(self) -> None:
                self.lock, self.contended = threading.Lock(), threading.Event()

            def __enter__(self) -> None:
                if not self.lock.acquire(blocking=False):
                    self.contended.set()
                    self.lock.acquire()

            def __exit__(self, *exc: Any) -> None:
                self.lock.release()

        self.srv._waiting_lock = watched = Watched()  # type: ignore[assignment]
        real = self.srv.db.clear_waiting_adds
        worker = threading.Thread(target=self.add_waiting)

        def clear() -> None:
            worker.start()  # a sync's pass starts now: it runs to its end, or waits for Cancel Adding
            while worker.is_alive() and not watched.contended.wait(0.01):
                pass
            real()

        with patch.object(self.srv.db, "clear_waiting_adds", clear):
            self.srv.handle_command({"cmd": "album_waiting_cancel", "id": 9})
        worker.join(10)
        self.assertEqual(self.added_requests(), [])
        self.assertEqual((self.members(album), self.srv.db.waiting_adds()), ([], {}))

    def test_cancel_adding_during_an_add_queues_none_of_its_photos(self) -> None:
        """The reply says what the queue holds: the photo can't wait, so it can't be added."""
        self.seed_photos("P1")
        self.seed_photos("S1", zone="SharedSync-A")
        album = self.new_album()

        def cancel(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/lookup":
                self.srv.handle_command({"cmd": "album_waiting_cancel", "id": 9})

        self.hosts.on_answered = cancel
        reply = self.add(album, "P1", "S1")
        self.assertEqual((reply["added"], reply["waiting"]), (["P1"], []))
        self.assertEqual(reply["failed"], [{"asset_id": "S1", "code": "not_addable"}])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_cancel_adding_before_an_accepted_add_has_started_covers_it(self) -> None:
        """A Cancel Adding between accepting the add and its worker's first step counts too."""
        self.seed_photos("S1", zone="SharedSync-A")
        album = self.new_album()
        real = self.srv._current_session

        def cancel_first():
            self.srv.handle_command({"cmd": "album_waiting_cancel", "id": 9})
            return real()

        with patch.object(self.srv, "_current_session", cancel_first):
            reply = self.add(album, "S1")
        self.assertEqual(reply["waiting"], [])
        self.assertEqual(reply["failed"], [{"asset_id": "S1", "code": "not_addable"}])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_a_pass_writes_nothing_once_the_app_has_left_unless_its_work_goes_on(self) -> None:
        """As uploads: a guest's sync, queued meanwhile, keeps this one from stopping when the app
        leaves, but its pass mustn't write while the setting says to stop."""
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        real = self.srv._albums_read

        def read_then_leave() -> None:
            real()
            self.srv.client_left(None)

        with self.srv._state_lock:  # a guest asked for the next sync
            self.srv._sync_owed, self.srv._sync_next_mode = True, "incremental"
        with patch.object(self.srv, "_albums_read", read_then_leave):
            self.synced()
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})

        self.srv.handle_command({"cmd": "hello", "id": 2, "icloud_writes": True, "work_after_close": True})
        with self.srv._state_lock:
            self.srv._sync_owed, self.srv._sync_next_mode = True, "incremental"
        with patch.object(self.srv, "_albums_read", read_then_leave), \
                patch.object(self.srv, "_has_work", lambda: True):  # this sync runs
            self.synced()
        self.assertTrue(self.srv._app_work_goes_on)
        self.assertEqual(self.added_requests(), [["S1"]])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_a_refusal_in_the_pass_ends_the_session_the_pass_asked_under(self) -> None:
        self.waiting_album("S1")
        self.hosts.asset("S1")
        self.hosts.failures["records/modify"] = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})]
        self.srv._sync_session = (SimpleNamespace(), None)  # the sync began before a sign-in
        self.srv._add_waiting()
        self.assertEqual(self.added_requests(), [["S1"]])
        self.assertEqual([e["state"] for e in self.events("auth_state")], ["session_expired"])

    def test_photos_still_busy_after_the_last_try_wait_and_the_pass_ends(self) -> None:
        """Busy means nothing was written: they go again at the next sync. A refused one doesn't."""
        names = ["busy", "refused", *[f"S{n:03}" for n in range(100)]]
        album = self.waiting_album(*names)
        for name in names:
            self.hosts.asset(name)
        self.hosts.record_errors = {f"refused-IN-{album}": ["BAD_REQUEST"], f"busy-IN-{album}": ["THROTTLED"] * 4}
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.add_waiting()
        self.assertEqual(self.added_requests(), [names[:100], ["busy"], ["busy"], ["busy"]])  # not the next batch
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["busy", *names[100:]]})

        self.fresh()
        self.hosts.failures["records/modify"] = [BUSY] * 4  # the whole request, every time
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.add_waiting()
        self.assertEqual(self.added_requests(), [["busy", *names[100:]]] * 4)
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["busy", *names[100:]]})

        self.fresh()
        self.add_waiting()
        self.assertEqual(self.added_requests(), [["busy", *names[100:]]])
        self.assertEqual(self.srv.db.waiting_adds(), {})
        self.assertEqual(self.members(album), sorted(n for n in names if n != "refused"))

    def test_a_sync_whose_discovery_left_a_library_out_adds_none(self) -> None:
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        self.hosts.zones_list_failing = {"shared"}
        self.synced()
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})
        self.hosts.zones_list_failing = set()
        self.synced()
        self.assertEqual(self.added_requests(), [["S1"]])

    def test_a_refusal_in_the_pass_ends_the_sync(self) -> None:
        """What would come after it (the backfills) asks a refused session nothing."""
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        self.hosts.failures["records/modify"] = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})]
        backfilled: list[str] = []
        with patch.object(self.srv, "_backfill_zone_media_kinds", lambda zone, *rest: backfilled.append(zone)):
            self.synced(media_kinds_owed=True)
        self.assertEqual(self.added_requests(), [["S1"]])
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(backfilled, [])
        self.assertEqual(self.srv.db.waiting_adds(), {})  # iCloud may have taken it
        self.assertEqual(self.members(album), [])

    def test_each_batch_leaves_out_what_was_deleted_or_hidden_or_lost_its_album_meanwhile(self) -> None:
        names = [f"S{n:03}" for n in range(150)]
        album = self.waiting_album(*names)
        for name in names:
            self.hosts.asset(name)

        def meanwhile(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify" and len(self.added_requests()) == 1:
                with self.srv.db._write() as cur:
                    cur.execute("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'S120'")
                    cur.execute("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'S130'")

        self.hosts.on_answered = meanwhile
        self.add_waiting()
        self.assertEqual(self.added_requests(), [names[:100], [n for n in names[100:] if n not in ("S120", "S130")]])
        self.assertEqual(self.srv.db.waiting_adds(), {})

        others = [f"T{n:03}" for n in range(150)]
        album = self.waiting_album(*others)
        for name in others:
            self.hosts.asset(name)

        def album_gone(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify":
                with self.srv.db._write() as cur:  # deleted elsewhere, as a listing found
                    cur.execute("UPDATE albums SET is_deleted = 1 WHERE album_id = ?", (album,))

        self.hosts.on_answered = album_gone
        self.add_waiting()
        self.assertEqual(self.added_requests(), [others[:100]])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_a_pass_reads_the_whole_queue_only_once(self) -> None:
        names = [f"S{n:03}" for n in range(250)]
        album = self.waiting_album(*names)
        for name in names:
            self.hosts.asset(name)
        with patch.object(self.srv.db, "waiting_adds", wraps=self.srv.db.waiting_adds) as reads:
            self.add_waiting()
        self.assertEqual(len(self.added_requests()), 3)
        self.assertEqual(reads.call_count, 2)  # what to send, and what still waits to tell the app
        self.assertEqual(self.members(album), names)

    def test_a_sync_whose_album_listing_failed_adds_none(self) -> None:
        """The albums aren't current: one deleted elsewhere could still be in the catalog."""
        album = self.waiting_album("S1")
        self.hosts.asset("S1")
        self.hosts.album_listing_error = (503, {"serverErrorCode": "SERVICE_UNAVAILABLE"})
        self.synced()
        self.assertTrue(self.hosts.album_listings())
        self.assertEqual(self.added_requests(), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})
        self.hosts.album_listing_error = None
        self.synced()
        self.assertEqual(self.added_requests(), [["S1"]])

    def test_a_sync_asked_for_during_the_pass_runs_after_it(self) -> None:
        self.waiting_album("S1")
        self.hosts.asset("S1")
        self.synced_before()
        ready, go = self.held_at("records/modify")
        self.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
        self.assertTrue(ready.wait(10))
        listed = len(self.hosts.sent("/zones/list"))
        self.srv.handle_command({"cmd": "sync_start", "mode": "incremental"})  # the window was focused
        go.set()
        self.srv._sync_thread.join(10)
        self.assertFalse(self.srv._sync_thread.is_alive())
        self.assertGreater(len(self.hosts.sent("/zones/list")), listed)  # the next sync's discovery

    def test_deleting_an_album_tells_that_its_photos_wait_no_more(self) -> None:
        album = self.waiting_album("S1", "S2")
        self.assertTrue(self.delete(album)["ok"])
        self.assertEqual(self.srv.db.waiting_adds(), {})
        self.assertEqual(self.events("album_waiting"), [{"event": "album_waiting", "count": 0, "albums": []}])

    def test_what_waits_is_told_at_hello_and_kept_over_a_restart(self) -> None:
        album = self.waiting_album("S2", "S1")
        self.srv.shutdown()
        self.start_sidecar()
        self.assertEqual(self.events("album_waiting"),
                         [{"event": "album_waiting", "count": 2, "albums": [{"album_id": album, "count": 2}]}])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S2", "S1"]})
        self.srv._ensure_libraries()
        self.hosts.asset("S1")
        self.hosts.asset("S2")
        self.add_waiting()
        self.assertEqual(self.added_requests(), [["S2", "S1"]])
        self.assertEqual(self.members(album), ["S1", "S2"])

    def test_removing_the_library_clears_what_waits(self) -> None:
        self.waiting_album("S1")
        self.srv.db.clear_icloud_library()
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_photos_left_out_in_one_batch_do_not_end_the_next(self) -> None:
        names = [f"S{n:03}" for n in range(250)]
        self.seed_photos(*names, zone="SharedSync-A")
        missing = [*names[:100], names[150], names[249]]  # the whole first batch, and one in each other
        there = [name for name in names if name not in missing]
        for name in there:
            self.hosts.asset(name)
        album = self.new_album()
        reply = self.add(album, *names)
        self.assertEqual(self.added_requests(), [there[:99], there[99:]])
        self.assertEqual((reply["added"], reply["waiting"], reply["failed"]), (there, missing, []))
        self.assertEqual(self.members(album), there)

    def test_writes_turned_off_before_the_lookup_send_nothing(self) -> None:
        self.seed_photos("P1")
        album = self.new_album()
        real = self.srv.db.album_candidates

        def candidates(ids: list[str]) -> set[str]:
            self.srv._auth_ready.clear()
            return real(ids)

        with patch.object(self.srv.db, "album_candidates", candidates):
            reply = self.add(album, "P1")
        self.assertEqual(self.hosts.requests, [])
        self.assertEqual((reply["added"], reply["failed"]), ([], [{"asset_id": "P1", "code": "not_confirmed"}]))

    def test_a_photo_the_lookup_ruled_out_still_waits_when_the_write_fails(self) -> None:
        """Nothing was sent for it, so it can't be in the album; the other one may be."""
        self.seed_photos("P1")
        self.seed_photos("S1", zone="SharedSync-A")
        album = self.new_album()
        lib = self.srv._libraries["root"]
        sent: list[list[str]] = []

        def timeout(*, operations: list[Any], **kwargs: Any) -> Any:
            sent.append([op.record.recordName for op in operations])
            raise reading_mod.requests.Timeout("read timed out")

        with patch.object(lib._client, "modify", timeout):
            reply = self.add(album, "P1", "S1")
        self.assertEqual(sent, [[f"P1-IN-{album}"]])
        self.assertEqual((reply["added"], reply["waiting"]), ([], ["S1"]))
        self.assertEqual({f["asset_id"]: f["code"] for f in reply["failed"]}, {"P1": "not_confirmed"})
        self.assertEqual(self.members(album), [])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S1"]})

    def test_a_failed_lookup_sends_no_photo_and_none_waits(self) -> None:
        self.seed_photos("P1")
        self.seed_photos("S1", zone="SharedSync-A")
        album = self.new_album()
        self.hosts.lookup_answers = [(400, {"serverErrorCode": "BAD_REQUEST"})]
        reply = self.add(album, "P1", "S1")
        self.assertEqual(self.added_requests(), [])
        self.assertEqual((reply["added"], reply["waiting"], reply["failed"]),
                         ([], [], [{"asset_id": "P1", "code": "not_confirmed"}, {"asset_id": "S1", "code": "not_confirmed"}]))
        self.assertEqual(self.members(album), [])
        self.assertEqual(self.srv.db.waiting_adds(), {})

    def test_a_refused_photo_leaves_the_others_in_and_only_busy_ones_are_sent_again(self) -> None:
        self.seed_photos("P1", "P2", "P3", "P4")
        album = self.new_album()
        self.hosts.record_errors = {f"P1-IN-{album}": ["BAD_REQUEST"], f"P2-IN-{album}": ["THROTTLED"],
                                    f"P3-IN-{album}": ["SERVER_RECORD_CHANGED"]}  # P3 was in it already
        reply = self.add(album, "P1", "P2", "P3", "P4")
        self.assertEqual((reply["ok"], sorted(reply["added"])), (False, ["P2", "P3", "P4"]))
        self.assertEqual(reply["failed"], [{"asset_id": "P1", "code": "refused"}])
        self.assertEqual(self.added_requests(), [["P1", "P2", "P3", "P4"], ["P2"]])
        self.assertEqual(self.members(album), ["P2", "P3", "P4"])

    def test_a_busy_zone_is_tried_again_a_few_times_only(self) -> None:
        self.seed_photos("P1")
        album = self.new_album()
        for answers, ok in (([BUSY], True), ([BUSY] * 4, False)):
            with self.subTest(answers=len(answers)):
                self.hosts.requests.clear()
                self.forget()
                self.hosts.modify_answers = list(answers)
                reply = self.add(album, "P1")
                self.assertEqual(reply["ok"], ok)
                self.assertEqual(len(self.added_requests()), 2 if ok else 4)
                self.assertFalse(self.events("auth_state"))  # busy never ends the session

    def test_a_session_lost_midway_keeps_what_was_added_and_sends_nothing_more(self) -> None:
        names = [f"P{n:03}" for n in range(250)]
        self.seed_photos(*names)
        album = self.new_album()
        lib = self.srv._libraries["root"]
        real = lib._client.modify

        def modify(**kwargs: Any) -> Any:
            if len(self.added_requests()) == 1:
                self.hosts.failures["records/modify"] = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})]
            return real(**kwargs)

        with patch.object(lib._client, "modify", modify):
            reply = self.add(album, *names)
        self.assertEqual((reply["ok"], reply["added"]), (False, names[:100]))
        self.assertEqual({f["code"] for f in reply["failed"]}, {"not_confirmed"})
        self.assertEqual([f["asset_id"] for f in reply["failed"]], names[100:])
        self.assertEqual(self.members(album), names[:100])
        self.assertNotIn(names[200:], self.added_requests())  # the third batch never left
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertFalse(self.events("capabilities")[-1]["canAlbums"])

    def test_a_photo_missing_from_the_answer_is_not_confirmed_whatever_the_others_got(self) -> None:
        """iCloud may have taken it, so it is neither sent again nor called refused; the busy one,
        which iCloud named, is sent again alone. No later batch leaves."""
        names = [f"P{n:03}" for n in range(1, 151)]
        self.seed_photos(*names)
        for busy, silent in (("P001", "P002"), ("P002", "P001")):
            with self.subTest(busy=busy):
                album = self.new_album()
                self.hosts.modify_answers = [(200, {"records": [
                    {"recordName": f"{name}-IN-{album}", "serverErrorCode": "THROTTLED"} if name == busy else
                    {"recordName": f"{name}-IN-{album}", "recordType": "CPLContainerRelation", "fields": {},
                     "recordChangeTag": "tag-1"} for name in names[:100] if name != silent]})]
                reply = self.add(album, *names)
                self.assertEqual(self.added_requests(), [names[:100], [busy]])
                self.assertEqual(sorted(reply["added"]), [n for n in names[:100] if n != silent])
                self.assertEqual({f["asset_id"]: f["code"] for f in reply["failed"]},
                                 dict.fromkeys([silent, *names[100:]], "not_confirmed"))
                self.assertEqual(self.members(album), [n for n in names[:100] if n != silent])

    def test_a_photo_missing_from_a_good_answer_is_not_confirmed(self) -> None:
        self.seed_photos("P1", "P2")
        album = self.new_album()
        self.hosts.modify_answers = [(200, {"records": [
            {"recordName": f"P1-IN-{album}", "recordType": "CPLContainerRelation", "fields": {}, "recordChangeTag": "t"}]})]
        reply = self.add(album, "P1", "P2")
        self.assertEqual((reply["added"], reply["failed"]), (["P1"], [{"asset_id": "P2", "code": "not_confirmed"}]))
        self.assertEqual(len(self.added_requests()), 1)

    def test_a_photo_whose_deletion_arrives_while_the_user_decides_is_not_sent(self) -> None:
        self.seed_photos("stays", "counting", "held")
        album = self.new_album()
        with self.srv.db._write() as cur:  # a sync still counting (0), and the mass-delete guard (1)
            cur.executemany("INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', ?, ?)",
                            [("counting", 0), ("held", 1)])
        reply = self.add(album, "counting", "stays", "held")
        self.assertEqual(self.added_requests(), [["stays"]])
        self.assertEqual(reply["failed"], [{"asset_id": "counting", "code": "not_addable"},
                                           {"asset_id": "held", "code": "not_addable"}])

    def test_libraries_that_did_not_open_are_announced_once_the_try_is_over(self) -> None:
        self.assertEqual(self.events("libraries_failed"), [])
        self.hosts.zones_list_failing = {"private"}
        try:
            self.srv._ensure_libraries()
        except Exception:
            pass
        self.assertEqual(len(self.events("libraries_failed")), 1)
        self.hosts.zones_list_failing = set()
        self.srv._ensure_libraries(force_refresh=True)
        self.assertEqual(len(self.events("libraries_failed")), 1)
        self.assertTrue(self.events("capabilities")[-1]["canAlbums"])

    def test_an_unclear_failure_is_not_sent_again(self) -> None:
        self.seed_photos("P1")
        album = self.new_album()
        lib = self.srv._libraries["root"]
        sent: list[int] = []

        def timeout(**kwargs: Any) -> Any:
            sent.append(1)
            raise reading_mod.requests.Timeout("read timed out")

        with patch.object(lib._client, "modify", timeout):
            reply = self.add(album, "P1")
        self.assertEqual((sent, reply["added"]), ([1], []))
        self.assertEqual(reply["failed"], [{"asset_id": "P1", "code": "not_confirmed"}])
        self.assertEqual(self.members(album), [])

    def test_adding_photos_is_refused_without_a_request(self) -> None:
        self.seed_photos("P1")
        album = self.new_album()
        with self.srv.db._lock:
            self.srv.db._conn.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                                      " ('icloud_shared', 'THEIRS', '', 'shared', 'Family')")
            self.srv.db._conn.commit()
        ready = self.srv._auth_ready
        for command, code in (({"album_id": album, "asset_ids": []}, "invalid_request"),
                              ({"album_id": album, "asset_ids": ["P"] * 501}, "invalid_request"),
                              ({"album_id": album, "asset_ids": [1]}, "invalid_request"),
                              ({"asset_ids": ["P1"]}, "invalid_request"),
                              ({"album_id": "THEIRS", "asset_ids": ["P1"]}, "album_unavailable"),
                              ({"album_id": album, "asset_ids": ["P1"]}, "writes_unavailable")):
            with self.subTest(code=code, command=str(command)[:60]):
                if code == "writes_unavailable":
                    ready.clear()  # signed out
                self.srv.handle_command({"cmd": "album_add", "id": 9, **command})
                reply = self.events("album_added")[-1]
                self.assertEqual((reply["ok"], reply["code"], reply["added"], reply["failed"]), (False, code, [], []))
        self.assertEqual(self.hosts.requests, [])

    # album_delete: a user album goes, its photos stay (#672).

    def start_delete(self, album_id: Any) -> None:
        self.srv.handle_command({"cmd": "album_delete", "id": 6, "album_id": album_id})

    def delete(self, album_id: str) -> dict[str, Any]:
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.start_delete(album_id)
            return self.wait_for("album_deleted")

    def fresh(self) -> None:
        self.hosts.requests.clear()
        self.forget()

    def album_with_photos(self) -> str:
        """The album TRIP with P1 and P2, as a sync brought it."""
        self.srv._ensure_libraries()
        self.seed_photos("P1", "P2")
        self.hosts.album("TRIP", "Trip")
        for name in ("P1", "P2"):
            self.hosts.member(name, "TRIP")
        self.album_sync()
        self.assertEqual(self.live_albums(), {"TRIP": ["P1", "P2"]})
        self.fresh()
        return "TRIP"

    def rows(self, sql: str) -> list[tuple[Any, ...]]:
        with self.srv.db._lock:
            return [tuple(r) for r in self.srv.db._conn.execute(sql)]

    def deletes(self) -> list[dict[str, Any]]:
        return [body for _, body in self.hosts.sent("/records/modify")]

    def test_deleting_an_album_sets_only_its_isdeleted_and_leaves_the_photos(self) -> None:
        album = self.album_with_photos()
        self.hosts.album("OTHER", "Other")
        self.hosts.member("P1", "OTHER")
        self.album_sync()
        photos = self.rows("SELECT * FROM assets ORDER BY asset_id")
        self.assertEqual(len(photos), 2)
        self.hosts.albums[album]["recordChangeTag"] = "tag-newer"  # another device touched it since
        self.fresh()

        reply = self.delete(album)
        self.assertEqual(reply, {"event": "album_deleted", "id": 6, "album_id": album, "ok": True})
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual((database, body["zoneID"], body["atomic"]), ("private", PERSONAL, True))
        self.assertEqual(body["operations"], [{"operationType": "update", "record": {
            "recordName": album, "recordType": "CPLAlbum", "recordChangeTag": "tag-newer", "pluginFields": {},
            "fields": {"isDeleted": {"type": "INT64", "value": 1}}}}])
        self.assertEqual(self.live_albums(), {"OTHER": ["P1"]})
        self.assertEqual(self.members(album), [])
        self.assertEqual(self.rows("SELECT * FROM assets ORDER BY asset_id"), photos)
        self.assertEqual(self.rows("SELECT * FROM pending_deletions"), [])
        names = [e["event"] for e in _parse_events(self.out) if e["event"] != "asset_failed"]  # the sync's covers
        self.assertEqual(names, ["albums_updated", "album_deleted"])

    def test_the_delete_is_the_one_pyicloud_sends(self) -> None:
        album = self.album_with_photos()
        lib = self.srv._libraries["root"]
        listed = lib._convert_record_to_album(next(r for r in lib._fetch_album_records() if r.recordName == album))
        self.fresh()
        self.assertTrue(listed.delete())
        self.hosts.album(album, "Trip")  # back, with the tag it had
        writes_mod.delete_album(lib, album)
        pyicloud_sent, chitra_sent = self.deletes()
        self.assertEqual(chitra_sent, pyicloud_sent)

    def test_an_album_already_gone_counts_as_deleted(self) -> None:
        for how in ("marked deleted", "gone from the zone", "a tombstone"):
            with self.subTest(how):
                self.setUp()
                album = self.album_with_photos()
                if how == "marked deleted":
                    self.hosts.albums[album]["fields"]["isDeleted"]["value"] = 1
                elif how == "gone from the zone":
                    del self.hosts.albums[album]
                else:
                    self.hosts.lookup_answers_for[album] = [(200, {"records": [{"recordName": album, "deleted": True}]})]
                self.assertTrue(self.delete(album)["ok"])
                self.assertEqual(self.deletes(), [])
                self.assertEqual(self.live_albums(), {})

    def test_a_conflict_is_looked_up_and_sent_once_more(self) -> None:
        for conflicts, ok in ((1, True), (2, False)):
            with self.subTest(conflicts=conflicts):
                self.setUp()
                album = self.album_with_photos()

                def changed_elsewhere(endpoint: str, body: dict[str, Any]) -> None:
                    # Renamed on another device after each lookup, so its tag is old when it is sent.
                    # A thumbnail's lookup on a worker thread is none of them.
                    if (endpoint == "records/lookup" and album in [r["recordName"] for r in body["records"]]
                            and len(self.deletes()) < conflicts):
                        self.hosts.albums[album] = self.hosts.albums[album] | {
                            "recordChangeTag": f"renamed-{len(self.deletes())}"}
                self.hosts.on_answered = changed_elsewhere
                reply = self.delete(album)
                self.assertEqual((reply["ok"], reply.get("code")), (ok, None if ok else "album_delete_failed"))
                self.assertEqual([b["operations"][0]["record"]["recordChangeTag"] for b in self.deletes()],
                                 ["tag-0", "renamed-0"])
                self.assertEqual(len(self.album_lookups(album)), 2)
                self.assertEqual(set(self.live_albums()), set() if ok else {album})

    def test_a_delete_icloud_is_too_busy_for_is_sent_again_a_few_times_only(self) -> None:
        for answers, ok in (([BUSY], True), ([atomic_error("TRIP")], True), ([BUSY] * 4, False)):
            with self.subTest(answers=answers[:1], times=len(answers)):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.modify_answers = list(answers)
                reply = self.delete(album)
                self.assertEqual((reply["ok"], reply.get("code")), (ok, None if ok else "album_delete_failed"))
                self.assertEqual(len(self.deletes()), 2 if ok else 4)
                self.assertEqual(self.events("auth_state"), [])
                self.assertEqual(set(self.live_albums()), set() if ok else {album})

    def test_a_delete_icloud_may_have_taken_is_never_sent_again(self) -> None:
        for how, answer in (("no answer", {}), ("server error", (500, {"serverErrorCode": "INTERNAL_ERROR"})),
                            ("unavailable", (503, {"serverErrorCode": "SERVICE_UNAVAILABLE"}))):
            with self.subTest(how):
                self.setUp()
                album = self.album_with_photos()
                lib = self.srv._libraries["root"]
                real, sent = lib._client.modify, []

                def modify(**kwargs: Any) -> Any:
                    sent.append(kwargs)
                    if how == "no answer":
                        raise reading_mod.requests.Timeout("read timed out")
                    return real(**kwargs)
                self.hosts.modify_answers = [answer]
                with patch.object(lib._client, "modify", modify):
                    reply = self.delete(album)
                self.assertEqual((reply["ok"], reply["code"]), (False, "not_confirmed"))
                self.assertEqual(len(sent), 1)
                self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})  # the next sync settles it
                self.assertEqual(self.events("albums_updated"), [])
                self.assertEqual(self.events("auth_state"), [])

    def test_a_refused_delete_changes_nothing(self) -> None:
        for status, answer, expired in ((401, {"serverErrorCode": "AUTHENTICATION_FAILED"}, True),
                                        (200, {"records": [{"recordName": "TRIP", "serverErrorCode": "ACCESS_DENIED"}]},
                                         False)):
            with self.subTest(status):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.modify_answers = [(status, answer)]
                reply = self.delete(album)
                self.assertEqual((reply["ok"], reply["code"]), (False, "album_delete_failed"))
                self.assertEqual(len(self.deletes()), 1)
                self.assertEqual([e["state"] for e in self.events("auth_state")], ["session_expired"] * expired)
                self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})

    def test_a_lookup_that_fails_sends_no_delete(self) -> None:
        for status, answer in ((500, {"serverErrorCode": "INTERNAL_ERROR"}), (200, {"records": []}),
                               (200, {"records": [{"recordName": "TRIP", "serverErrorCode": "ACCESS_DENIED"}]})):
            with self.subTest(status=status, answer=answer):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.lookup_answers_for[album] = [(status, answer)]
                reply = self.delete(album)
                self.assertEqual((reply["ok"], reply["code"]), (False, "album_delete_failed"))
                self.assertEqual(self.deletes(), [])
                self.assertEqual(set(self.live_albums()), {album})

    def test_an_answer_that_does_not_confirm_is_settled_by_a_lookup_alone(self) -> None:
        unclear = {"recordName": "TRIP", "recordType": "CPLAlbum", "recordChangeTag": "tag-2", "fields": {}}
        cases = {  # name: (the answer, whether iCloud took it, the lookup's answer, the code)
            "taken, isDeleted left out": ([unclear], True, None, None),
            "taken, no record": ([], True, None, None),
            "not taken": ([unclear], False, None, "not_confirmed"),
            "taken, the lookup fails": ([unclear], True, (500, {"serverErrorCode": "INTERNAL_ERROR"}), "not_confirmed"),
        }
        for name, (records, taken, lookup, code) in cases.items():
            with self.subTest(name):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.modify_answers = [(200, {"records": records})]

                def on_answered(endpoint: str, body: dict[str, Any]) -> None:
                    if endpoint == "records/modify":
                        self.hosts.albums[album]["fields"]["isDeleted"]["value"] = int(taken)
                        self.hosts.lookup_answers_for[album] = [lookup] if lookup else []
                self.hosts.on_answered = on_answered
                reply = self.delete(album)
                self.assertEqual((reply["ok"], reply.get("code")), (code is None, code))
                self.assertEqual((len(self.deletes()), len(self.album_lookups(album))), (1, 2))
                self.assertEqual(set(self.live_albums()), {album} if code else set())

    def test_a_folder_is_never_deleted(self) -> None:
        # The catalog knows it as an album; iCloud's record decides. One without a type is an album.
        for kind, ok in ((3, False), (None, True)):
            with self.subTest(kind):
                self.setUp()
                album = self.album_with_photos()
                fields = self.hosts.albums[album]["fields"]
                fields["albumType"]["value"] = kind
                if kind is None:
                    del fields["albumType"]
                self.assertEqual(self.delete(album)["ok"], ok)
                self.assertEqual(len(self.deletes()), int(ok))

    def test_deleting_an_album_is_refused_without_a_request(self) -> None:
        album = self.album_with_photos()
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title, is_deleted) VALUES"
                        " ('icloud', 'FOLD', 'PrimarySync', 'folder', 'Travels', 0),"
                        " ('icloud', 'OLD', 'PrimarySync', 'album', 'Old', 1),"
                        " ('icloud_shared', 'THEIRS', '', 'shared', 'Family', 0)")
        before = self.live_albums()
        for album_id, code in ((None, "invalid_request"), ("", "invalid_request"), (7, "invalid_request"),
                               ("FOLD", "album_unavailable"), ("OLD", "album_unavailable"),
                               ("THEIRS", "album_unavailable"), ("UNKNOWN", "album_unavailable"),
                               (album, "writes_unavailable")):
            with self.subTest(album_id=album_id):
                if code == "writes_unavailable":
                    self.srv._auth_ready.clear()  # signed out
                self.start_delete(album_id)
                self.assertEqual(self.events("album_deleted")[-1], {"event": "album_deleted", "id": 6,
                                                                    "album_id": album_id, "ok": False, "code": code})
        # The photos' own lookups (for thumbnails) may run beside these; nothing else goes out.
        self.assertEqual([ep for _, ep, _ in self.hosts.requests if ep != "/records/lookup"], [])
        self.assertEqual([self.album_lookups(a) for a in (album, "FOLD", "OLD", "UNKNOWN")], [[]] * 4)
        self.assertEqual(self.live_albums(), before)

    def held_at(self, endpoint: str) -> tuple[threading.Event, threading.Event]:
        """The next answer of this endpoint waits: (it is ready, let it go)."""
        ready, go = threading.Event(), threading.Event()
        self.addCleanup(go.set)

        def on_answered(answered: str, body: dict[str, Any]) -> None:
            if answered == endpoint:
                ready.set()
                go.wait(10)
        self.hosts.on_answered = on_answered
        return ready, go

    def test_adds_removals_and_deletes_take_turns(self) -> None:
        album = self.album_with_photos()
        self.seed_photos("P3")
        answers = {"album_add": "album_added", "album_remove": "album_removed", "album_delete": "album_deleted"}
        for first, second in itertools.product(answers, answers):
            with self.subTest(first=first, second=second):
                self.fresh()
                self.hosts.modify_answers = [(200, {"records": [{"recordName": album, "serverErrorCode": "BAD_REQUEST"}]})]
                ready, go = self.held_at("records/modify")
                self.srv.handle_command({"cmd": first, "id": 1, "album_id": album, "asset_ids": ["P3"]})
                self.assertTrue(ready.wait(10))
                self.srv.handle_command({"cmd": second, "id": 2, "album_id": album, "asset_ids": ["P3"]})
                refused = self.events(answers[second])[-1]
                self.assertEqual((refused["id"], refused["code"]), (2, "write_busy"))
                go.set()
                answer = answers[first]
                deadline = time.monotonic() + 10
                while not any(e["id"] == 1 for e in self.events(answer)) and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertTrue(any(e["id"] == 1 for e in self.events(answer)))
                self.assertEqual(len(self.deletes()), 1)
        self.hosts.on_answered = lambda endpoint, body: None
        self.fresh()
        self.assertTrue(self.delete(album)["ok"])  # free again

    def test_signing_out_during_a_delete_leaves_the_catalog_alone(self) -> None:
        for endpoint, sent in (("records/lookup", 0), ("records/modify", 1)):
            with self.subTest(endpoint):
                self.setUp()
                album = self.album_with_photos()
                ready, go = self.held_at(endpoint)
                old = self.srv
                self.start_delete(album)
                self.assertTrue(ready.wait(10))
                self.srv = old.handle_command({"cmd": "sign_out", "id": 7})
                self.addCleanup(self.srv.shutdown)
                go.set()
                deadline = time.monotonic() + 10
                while old._album_delete_busy and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertFalse(old._album_delete_busy)
                self.assertEqual(len(self.deletes()), sent)  # nothing goes out once signed out
                self.assertEqual(self.events("album_deleted"), [])
                self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})

    def test_a_listing_older_than_the_delete_does_not_bring_the_album_back(self) -> None:
        """The delete lands while a sync waits for this answer, which still knows the album."""
        def listing(body: dict[str, Any]) -> bool:
            return body.get("query", {}).get("recordType") == "CPLAlbumByPositionLive"

        def members(body: dict[str, Any]) -> bool:
            return body.get("query", {}).get("recordType") == "CPLContainerRelationLiveByAssetDate"

        def relation_feed(body: dict[str, Any]) -> bool:
            return any("containerId" in z.get("desiredKeys", ()) for z in body.get("zones", ()))

        for during in (listing, members, relation_feed):
            with self.subTest(during=during.__name__):
                self.setUp()
                album = self.album_with_photos()
                self.srv.db.mark_album_members_pending([album])
                self.hosts.relations = [{"recordName": f"P2-IN-{album}", "recordType": "CPLContainerRelation", "fields": {
                    "itemId": {"type": "STRING", "value": "P2"}, "containerId": {"type": "STRING", "value": album}}}]
                deleted: list[dict[str, Any]] = []

                def on_answered(endpoint: str, body: dict[str, Any]) -> None:
                    if not deleted and during(body):
                        deleted.append({})  # the delete's own requests come by here too
                        deleted[0] = self.delete(album)
                self.hosts.on_answered = on_answered
                self.album_sync()
                self.assertTrue(deleted and deleted[0]["ok"])
                self.assertEqual(self.live_albums(), {})
                self.assertEqual(self.members(album), [])

    def test_a_listing_that_lags_the_delete_does_not_bring_the_album_back(self) -> None:
        album = self.album_with_photos()
        self.hosts.album("OTHER", "Other")
        self.album_sync()
        self.hosts.listed_as[album] = json.loads(json.dumps(self.hosts.albums[album]))
        self.assertTrue(self.delete(album)["ok"])
        self.fresh()
        self.album_sync()
        self.assertEqual(self.hosts.album_listings(), 1)  # which showed it
        self.assertEqual(self.live_albums(), {"OTHER": []})
        self.assertEqual(self.members(album), [])
        self.assertEqual(self.events("albums_updated"), [])
        # Nor is anything looked up or crawled for it.
        self.assertEqual(self.album_lookups(album), [])
        self.assertFalse(any(f'"{album}"' in json.dumps(b) for _, b in self.hosts.sent("/records/query")))
        # The same once the sidecar has started again.
        self.srv.db.close()
        self.srv.db = server_mod.SyncDatabase(self.srv.db.db_path)
        self.album_sync()
        self.assertEqual(self.hosts.album_listings(), 2)
        self.assertEqual(self.live_albums(), {"OTHER": []})

    def test_an_add_that_waits_for_a_delete_to_end_finds_the_album_gone(self) -> None:
        album = self.album_with_photos()
        self.seed_photos("P3")
        ready, go = self.held_at("records/modify")
        self.start_delete(album)
        self.assertTrue(ready.wait(10))
        lock = self.srv._favorite_lock

        class FinishFirst:
            """The add is let in only once the delete has ended: the order a busy machine can take."""
            hook: Callable[[], None] | None = None

            def __enter__(self) -> bool:
                if (hook := self.hook) is not None:
                    self.hook = None
                    hook()
                return lock.__enter__()

            def __exit__(self, *exc: Any) -> None:
                lock.__exit__(*exc)

        def delete_ends() -> None:
            go.set()
            self.assertTrue(self.wait_for("album_deleted")["ok"])
        self.srv._favorite_lock = FinishFirst()
        self.srv._favorite_lock.hook = delete_ends
        self.fresh()
        self.srv.handle_command({"cmd": "album_add", "id": 8, "album_id": album, "asset_ids": ["P3"]})
        added = self.wait_for("album_added")
        self.assertEqual((added["ok"], added.get("code")), (False, "album_unavailable"))
        self.assertEqual(self.hosts.sent("/records/modify"), [])
        self.assertEqual(self.members(album), [])

    def test_a_delete_the_catalog_could_not_keep_leaves_the_album_to_the_listing(self) -> None:
        album = self.album_with_photos()
        db = self.srv.db

        class Marks(set[str]):
            def discard(self, item: str) -> None:  # before the lock is let go, or a listing may skip it
                assert db._lock.locked()
                super().discard(item)

        for fails in ("write", "commit"):
            with self.subTest(fails), patch.object(db, "_deleted_albums", Marks()):
                with (patch.object(db, "_mark_albums_deleted_locked", side_effect=OSError("disk full"))
                      if fails == "write" else patch.object(db, "_conn", CommitFails(db._conn))):
                    with self.assertRaises(OSError):
                        db.delete_album(album)
                self.assertEqual(db._deleted_albums, set())
                self.assertFalse(db.deleted_here(album))
        self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})
        del self.hosts.albums[album]  # iCloud has deleted it
        self.album_sync()
        self.assertEqual(self.live_albums(), {})

    def test_a_write_whose_worker_cannot_start_leaves_the_next_one_free(self) -> None:
        album = self.album_with_photos()
        self.seed_photos("P3")
        for cmd in ("album_add", "album_remove", "album_delete", "album_rename", "album_create"):
            with self.subTest(cmd), patch.object(server_mod.threading.Thread, "start",
                                                 side_effect=RuntimeError("can't start new thread")):
                with self.assertRaises(RuntimeError):  # the hub answers it as command_failed
                    self.srv.handle_command({"cmd": cmd, "id": 9, "album_id": album, "asset_ids": ["P3"],
                                             "title": "Next", "old_title": "Trip"})
        self.assertEqual(self.add(album, "P3")["added"], ["P3"])
        self.assertTrue(self.rename(album)["ok"])
        self.assertTrue(self.delete(album)["ok"])
        self.assertTrue(self.create_album("Next")["ok"])

    def test_a_file_on_its_way_into_a_deleted_album_still_uploads(self) -> None:
        album = self.album_with_photos()

        def deleted_as_it_joins(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify" and body["operations"][0]["record"]["recordType"] == "CPLContainerRelation":
                self.assertTrue(self.delete(album)["ok"])
        self.hosts.on_answered = deleted_as_it_joins
        self.assertTrue(self.upload_into(album, "N1")["ok"])
        self.assertEqual((self.events("upload_state")[-1]["state"], len(self.events("album_deleted"))), ("done", 1))
        self.assertEqual(self.rows("SELECT is_deleted FROM assets WHERE asset_id = 'N1'"), [(0,)])
        self.assertEqual(self.live_albums(), {})
        self.assertEqual(self.members(album), [])
        self.assertEqual(self.srv.db.pending_uploads(), [])

    def test_a_file_queued_for_an_album_deleted_meanwhile_uploads_without_it(self) -> None:
        album = self.album_with_photos()
        self.assertTrue(self.upload_into(album, "N1", sent=lambda: self.assertTrue(self.delete(album)["ok"]))["ok"])
        self.assertEqual(self.events("upload_state")[-1]["state"], "done")
        self.assertEqual(self.relation_writes(), [])
        self.assertEqual(self.rows("SELECT is_deleted FROM assets WHERE asset_id = 'N1'"), [(0,)])
        self.assertEqual((self.live_albums(), self.members(album)), ({}, []))
        self.assertEqual(self.srv.db.pending_uploads(), [])

    def test_a_file_whose_album_is_deleted_while_icloud_is_busy_is_not_sent_into_it_again(self) -> None:
        album = self.album_with_photos()
        self.hosts.record_errors = {f"N1-IN-{album}": ["ZONE_BUSY"]}

        def deleted_while_busy(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify" and body["operations"][0]["record"]["recordType"] == "CPLContainerRelation":
                self.hosts.on_answered = lambda endpoint, body: None
                self.assertTrue(self.delete(album)["ok"])
        self.hosts.on_answered = deleted_while_busy
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.assertTrue(self.upload_into(album, "N1")["ok"])
        state = self.events("upload_state")[-1]
        self.assertEqual((state["state"], state.get("code")), ("done", None))
        self.assertEqual(len(self.relation_writes()), 1)  # the busy one, not again
        self.assertEqual((self.live_albums(), self.members(album), self.events("auth_state")), ({}, [], []))
        self.assertEqual(self.srv.db.pending_uploads(), [])

    def test_a_session_refused_as_its_album_is_deleted_still_ends(self) -> None:
        album = self.album_with_photos()
        self.hosts.failures["records/modify"] = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})]

        def deleted_as_it_is_refused(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify" and body["operations"][0]["record"]["recordType"] == "CPLContainerRelation":
                self.hosts.on_answered = lambda endpoint, body: None
                self.assertTrue(self.delete(album)["ok"])
        self.hosts.on_answered = deleted_as_it_is_refused
        self.assertTrue(self.upload_into(album, "N1")["ok"])
        self.assertEqual(self.events("upload_state")[-1]["state"], "done")  # the photo is in iCloud
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")  # nothing more under it

    # album_rename: a user album gets another name (#33).

    def start_rename(self, album_id: Any, title: Any = "Summer", old_title: Any = "Trip") -> None:
        self.srv.handle_command({"cmd": "album_rename", "id": 3, "album_id": album_id, "title": title,
                                 "old_title": old_title})

    def rename(self, album_id: str, title: str = "Summer", old_title: str = "Trip") -> dict[str, Any]:
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.start_rename(album_id, title, old_title)
            self.srv._album_rename_thread.join(10)
        return self.events("album_renamed")[-1]

    def name_in_icloud(self, album_id: str, title: str, tag: str = "theirs") -> None:
        """Another device's rename."""
        record = self.hosts.albums[album_id]
        name = {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(title.encode()).decode()}
        self.hosts.albums[album_id] = record | {"recordChangeTag": tag,
                                                "fields": record["fields"] | {"albumNameEnc": name}}

    def title_of(self, album_id: str) -> str:
        return dict(self.album_titles())[album_id]

    def sent_names(self) -> list[str]:
        return [base64.b64decode(b["operations"][0]["record"]["fields"]["albumNameEnc"]["value"]).decode()
                for b in self.deletes()]

    def test_renaming_an_album_sets_only_its_name(self) -> None:
        album = self.album_with_photos()
        self.hosts.album("OTHER", "Other")
        self.hosts.member("P1", "OTHER")
        self.album_sync()
        photos = self.rows("SELECT * FROM assets ORDER BY asset_id")
        members = self.live_albums()
        self.hosts.albums[album]["recordChangeTag"] = "tag-newer"  # another device touched it since
        self.fresh()

        title = "Été à 東京 🌸"
        reply = self.rename(album, title)
        self.assertEqual(reply, {"event": "album_renamed", "id": 3, "album_id": album, "title": title, "ok": True})
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual((database, body["zoneID"], body["atomic"]), ("private", PERSONAL, True))
        self.assertEqual(body["operations"], [{"operationType": "update", "record": {
            "recordName": album, "recordType": "CPLAlbum", "recordChangeTag": "tag-newer", "pluginFields": {},
            "fields": {"albumNameEnc": {"type": "ENCRYPTED_BYTES",
                                        "value": base64.b64encode(title.encode()).decode()}}}}])
        names = [e["event"] for e in _parse_events(self.out) if e["event"] != "asset_failed"]  # the sync's covers
        self.assertEqual(names, ["albums_updated", "album_renamed"])
        for _ in range(2):  # as renamed, and after the next sync has listed it
            self.assertEqual(self.album_titles(), [("OTHER", "Other"), (album, title)])
            self.assertEqual(self.live_albums(), members)
            self.assertEqual(self.rows("SELECT * FROM assets ORDER BY asset_id"), photos)
            self.album_sync()

    def test_the_rename_is_the_one_pyicloud_sends(self) -> None:
        album = self.album_with_photos()
        lib = self.srv._libraries["root"]
        listed = lib._convert_record_to_album(next(r for r in lib._fetch_album_records() if r.recordName == album))
        self.fresh()
        listed.rename("Summer")
        self.hosts.album(album, "Trip")  # as it was, with the tag it had
        writes_mod.rename_album(lib, album, "Summer", "Trip")
        pyicloud_sent, chitra_sent = self.deletes()
        self.assertEqual(chitra_sent, pyicloud_sent)

    def test_an_album_that_has_the_new_name_already_counts_as_renamed(self) -> None:
        album = self.album_with_photos()
        self.name_in_icloud(album, "Summer")
        self.assertTrue(self.rename(album)["ok"])
        self.assertEqual(self.deletes(), [])
        self.assertEqual(self.title_of(album), "Summer")
        self.assertEqual([e["event"] for e in self.events("albums_updated", "album_renamed")],
                         ["albums_updated", "album_renamed"])

    def test_a_rename_made_elsewhere_wins(self) -> None:
        # Seen by the first lookup, or only after the rename it was made for has turned ours down.
        for when, sent in (("before the lookup", []), ("after the lookup", ["Summer"])):
            with self.subTest(when):
                self.setUp()
                album = self.album_with_photos()
                if sent:
                    def renamed(endpoint: str, body: dict[str, Any]) -> None:
                        if endpoint == "records/lookup" and album in [r["recordName"] for r in body["records"]]:
                            self.hosts.on_answered = lambda endpoint, body: None
                            self.name_in_icloud(album, "Theirs")
                    self.hosts.on_answered = renamed
                else:
                    self.name_in_icloud(album, "Theirs")
                reply = self.rename(album)
                self.assertEqual(reply, {"event": "album_renamed", "id": 3, "album_id": album, "title": "Theirs",
                                         "ok": False, "code": "renamed_elsewhere"})
                self.assertEqual(self.sent_names(), sent)
                self.assertEqual(self.title_of(album), "Theirs")
                self.assertEqual([e["event"] for e in self.events("albums_updated", "album_renamed")],
                                 ["albums_updated", "album_renamed"])

    def test_a_rename_that_conflicts_with_another_change_is_sent_once_more(self) -> None:
        for conflicts, ok in ((1, True), (2, False)):
            with self.subTest(conflicts=conflicts):
                self.setUp()
                album = self.album_with_photos()

                def changed_elsewhere(endpoint: str, body: dict[str, Any]) -> None:
                    # Something else of the album changes after each lookup: its name stays, its tag doesn't.
                    if (endpoint == "records/lookup" and album in [r["recordName"] for r in body["records"]]
                            and len(self.deletes()) < conflicts):
                        self.hosts.albums[album] = self.hosts.albums[album] | {
                            "recordChangeTag": f"touched-{len(self.deletes())}"}
                self.hosts.on_answered = changed_elsewhere
                reply = self.rename(album)
                self.assertEqual((reply["ok"], reply.get("code")), (ok, None if ok else "album_rename_failed"))
                self.assertEqual([b["operations"][0]["record"]["recordChangeTag"] for b in self.deletes()],
                                 ["tag-0", "touched-0"])
                self.assertEqual(len(self.album_lookups(album)), 2)
                self.assertEqual(self.title_of(album), "Summer" if ok else "Trip")

    def test_a_rename_icloud_is_too_busy_for_is_sent_again_a_few_times_only(self) -> None:
        for answers, ok in (([BUSY], True), ([atomic_error("TRIP")], True), ([BUSY] * 4, False)):
            with self.subTest(answers=answers[:1], times=len(answers)):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.modify_answers = list(answers)
                reply = self.rename(album)
                self.assertEqual((reply["ok"], reply.get("code")), (ok, None if ok else "album_rename_failed"))
                self.assertEqual(len(self.deletes()), 2 if ok else 4)
                self.assertEqual(self.events("auth_state"), [])
                self.assertEqual(self.title_of(album), "Summer" if ok else "Trip")

    def test_a_rename_icloud_may_have_taken_is_never_sent_again(self) -> None:
        for how, answer in (("no answer", {}), ("server error", (500, {"serverErrorCode": "INTERNAL_ERROR"})),
                            ("unavailable", (503, {"serverErrorCode": "SERVICE_UNAVAILABLE"}))):
            with self.subTest(how):
                self.setUp()
                album = self.album_with_photos()
                lib = self.srv._libraries["root"]
                real, sent = lib._client.modify, []

                def modify(**kwargs: Any) -> Any:
                    sent.append(kwargs)
                    if how == "no answer":
                        raise reading_mod.requests.Timeout("read timed out")
                    return real(**kwargs)
                self.hosts.modify_answers = [answer]
                with patch.object(lib._client, "modify", modify):
                    reply = self.rename(album)
                self.assertEqual((reply["ok"], reply["code"]), (False, "not_confirmed"))
                self.assertEqual(len(sent), 1)
                self.assertEqual(self.title_of(album), "Trip")  # the next sync settles it
                self.assertEqual(self.events("albums_updated"), [])
                self.assertEqual(self.events("auth_state"), [])

    def test_a_refused_rename_changes_nothing(self) -> None:
        for status, answer, expired in ((401, {"serverErrorCode": "AUTHENTICATION_FAILED"}, True),
                                        (200, {"records": [{"recordName": "TRIP", "serverErrorCode": "ACCESS_DENIED"}]},
                                         False)):
            with self.subTest(status):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.modify_answers = [(status, answer)]
                reply = self.rename(album)
                self.assertEqual((reply["ok"], reply["code"]), (False, "album_rename_failed"))
                self.assertEqual(len(self.deletes()), 1)
                self.assertEqual([e["state"] for e in self.events("auth_state")], ["session_expired"] * expired)
                self.assertEqual(self.title_of(album), "Trip")

    def test_a_rename_answer_without_the_name_is_settled_by_a_lookup_alone(self) -> None:
        unclear = {"recordName": "TRIP", "recordType": "CPLAlbum", "recordChangeTag": "tag-2", "fields": {}}
        cases = {  # name: (the answer, whether iCloud took it, the lookup's answer, the code)
            "taken, name left out": ([unclear], True, None, None),
            "taken, no record": ([], True, None, None),
            "not taken": ([unclear], False, None, "not_confirmed"),
            "taken, the lookup fails": ([unclear], True, (500, {"serverErrorCode": "INTERNAL_ERROR"}), "not_confirmed"),
        }
        for name, (records, taken, lookup, code) in cases.items():
            with self.subTest(name):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.modify_answers = [(200, {"records": records})]

                def on_answered(endpoint: str, body: dict[str, Any]) -> None:
                    if endpoint == "records/modify":
                        if taken:
                            self.name_in_icloud(album, "Summer", "tag-2")
                        self.hosts.lookup_answers_for[album] = [lookup] if lookup else []
                self.hosts.on_answered = on_answered
                reply = self.rename(album)
                self.assertEqual((reply["ok"], reply.get("code")), (code is None, code))
                self.assertEqual((len(self.deletes()), len(self.album_lookups(album))), (1, 2))
                self.assertEqual(self.title_of(album), "Trip" if code else "Summer")

    def test_a_deleted_album_or_a_folder_is_never_renamed(self) -> None:
        # The catalog knows it as a live album; iCloud's record decides.
        for how in ("marked deleted", "gone from the zone", "a folder"):
            with self.subTest(how):
                self.setUp()
                album = self.album_with_photos()
                if how == "marked deleted":
                    self.hosts.albums[album]["fields"]["isDeleted"]["value"] = 1
                elif how == "gone from the zone":
                    del self.hosts.albums[album]
                else:
                    self.hosts.albums[album]["fields"]["albumType"]["value"] = 3
                reply = self.rename(album)
                self.assertEqual((reply["ok"], reply["code"]), (False, "album_rename_failed"))
                self.assertEqual(self.deletes(), [])
                self.assertEqual(self.title_of(album), "Trip")

    def test_renaming_an_album_is_refused_without_a_request(self) -> None:
        album = self.album_with_photos()
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title, is_deleted) VALUES"
                        " ('icloud', 'FOLD', 'PrimarySync', 'folder', 'Travels', 0),"
                        " ('icloud', 'OLD', 'PrimarySync', 'album', 'Old', 1),"
                        " ('icloud_shared', 'THEIRS', '', 'shared', 'Family', 0)")
        before = self.album_titles()
        cases = [(bad, "Summer", "Trip", "invalid_request") for bad in (None, "", 7)]
        cases += [(album, bad, "Trip", "invalid_request") for bad in (None, "", "   ", "Two\nlines", 7)]
        cases += [(album, "Summer", bad, "invalid_request") for bad in (None, 7)]
        cases += [(other, "Summer", "Trip", "album_unavailable") for other in ("FOLD", "OLD", "THEIRS", "UNKNOWN")]
        cases.append((album, "Summer", "Trip", "writes_unavailable"))
        for album_id, title, old_title, code in cases:
            with self.subTest(album_id=album_id, title=title, old_title=old_title):
                if code == "writes_unavailable":
                    self.srv._auth_ready.clear()  # signed out
                self.start_rename(album_id, title, old_title)
                self.assertEqual(self.events("album_renamed")[-1], {
                    "event": "album_renamed", "id": 3, "album_id": album_id, "title": title, "ok": False, "code": code})
        # The photos' own lookups (for thumbnails) may run beside these; nothing else goes out.
        self.assertEqual([ep for _, ep, _ in self.hosts.requests if ep != "/records/lookup"], [])
        self.assertEqual([self.album_lookups(a) for a in (album, "FOLD", "OLD", "UNKNOWN")], [[]] * 4)
        self.assertEqual(self.album_titles(), before)

    def test_renaming_an_album_without_a_name(self) -> None:
        album = self.album_with_photos()
        self.name_in_icloud(album, "")
        self.album_sync()
        self.assertEqual(self.title_of(album), "")
        self.fresh()
        self.assertTrue(self.rename(album, "Summer", "")["ok"])
        self.assertEqual((self.sent_names(), self.title_of(album)), (["Summer"], "Summer"))

    def test_renames_and_deletes_take_turns_and_photos_come_and_go_meanwhile(self) -> None:
        album = self.album_with_photos()
        self.seed_photos("P3")
        answers = {"album_rename": "album_renamed", "album_delete": "album_deleted", "album_add": "album_added",
                   "album_remove": "album_removed"}
        msg = {"album_id": album, "asset_ids": ["P3"], "title": "Summer", "old_title": "Trip"}
        pairs = [("album_rename", "album_rename"), ("album_rename", "album_delete"), ("album_delete", "album_rename"),
                 ("album_rename", "album_add"), ("album_rename", "album_remove"), ("album_add", "album_rename"),
                 ("album_remove", "album_rename")]
        for first, second in pairs:
            with self.subTest(first=first, second=second):
                self.fresh()
                self.hosts.modify_answers = [(200, {"records": [{"recordName": album, "serverErrorCode": "BAD_REQUEST"}]})]
                ready, go = self.held_at("records/modify")
                self.srv.handle_command({"cmd": first, "id": 1, **msg})
                self.assertTrue(ready.wait(10))
                self.srv.handle_command({"cmd": second, "id": 2, **msg})
                busy = first in ("album_rename", "album_delete") and second in ("album_rename", "album_delete")
                if busy:  # answered at once
                    refused = self.events(answers[second])[-1]
                    self.assertEqual((refused["id"], refused["code"]), (2, "write_busy"))
                go.set()
                deadline = time.monotonic() + 10
                wanted = {(answers[first], 1), (answers[second], 2)}
                while (not wanted <= {(e["event"], e.get("id")) for e in self.events()}
                       and time.monotonic() < deadline):
                    time.sleep(0.01)
                self.assertLessEqual(wanted, {(e["event"], e.get("id")) for e in self.events()})
                if not busy:
                    self.assertNotIn("write_busy", [e.get("code") for e in self.events(*answers.values())])

    def test_signing_out_during_a_rename_leaves_the_catalog_alone(self) -> None:
        for endpoint, sent in (("records/lookup", 0), ("records/modify", 1)):
            with self.subTest(endpoint):
                self.setUp()
                album = self.album_with_photos()
                ready, go = self.held_at(endpoint)
                old = self.srv
                self.start_rename(album)
                self.assertTrue(ready.wait(10))
                self.srv = old.handle_command({"cmd": "sign_out", "id": 7})
                self.addCleanup(self.srv.shutdown)
                go.set()
                deadline = time.monotonic() + 10
                while old._album_rename_busy and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertFalse(old._album_rename_busy)
                self.assertEqual(len(self.deletes()), sent)  # nothing goes out once signed out
                self.assertEqual(self.events("album_renamed"), [])
                self.assertEqual(self.title_of(album), "Trip")

    def test_a_listing_older_than_the_rename_does_not_bring_the_old_name_back(self) -> None:
        """The rename lands while a sync waits for this answer, which still has the old name."""
        def listing(body: dict[str, Any]) -> bool:
            return body.get("query", {}).get("recordType") == "CPLAlbumByPositionLive"

        def members(body: dict[str, Any]) -> bool:
            return body.get("query", {}).get("recordType") == "CPLContainerRelationLiveByAssetDate"

        def relation_feed(body: dict[str, Any]) -> bool:
            return any("containerId" in z.get("desiredKeys", ()) for z in body.get("zones", ()))

        for during in (listing, members, relation_feed):
            with self.subTest(during=during.__name__):
                self.setUp()
                album = self.album_with_photos()
                self.srv.db.mark_album_members_pending([album])
                self.hosts.relations = [{"recordName": f"P2-IN-{album}", "recordType": "CPLContainerRelation", "fields": {
                    "itemId": {"type": "STRING", "value": "P2"}, "containerId": {"type": "STRING", "value": album}}}]
                renamed: list[dict[str, Any]] = []

                def on_answered(endpoint: str, body: dict[str, Any]) -> None:
                    if not renamed and during(body):
                        renamed.append({})  # the rename's own requests come by here too
                        renamed[0] = self.rename(album)
                self.hosts.on_answered = on_answered
                self.album_sync()
                self.assertTrue(renamed and renamed[0]["ok"])
                self.assertEqual(self.title_of(album), "Summer")
                self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})

    def test_a_listing_that_lags_the_rename_does_not_bring_the_old_name_back(self) -> None:
        for how in ("renamed here", "renamed elsewhere"):
            with self.subTest(how):
                self.setUp()
                album = self.album_with_photos()
                self.hosts.listed_as[album] = json.loads(json.dumps(self.hosts.albums[album]))
                if how == "renamed elsewhere":
                    self.name_in_icloud(album, "Summer")
                    self.assertEqual(self.rename(album, "Mine")["code"], "renamed_elsewhere")
                else:
                    self.assertTrue(self.rename(album)["ok"])
                self.fresh()
                self.album_sync()
                self.assertEqual(self.hosts.album_listings(), 1)  # which showed the old name
                self.assertEqual(self.title_of(album), "Summer")
                # A later name, under its own tag, comes through.
                del self.hosts.listed_as[album]
                self.name_in_icloud(album, "Autumn", "later")
                self.album_sync()
                self.assertEqual(self.title_of(album), "Autumn")

    def test_a_newer_name_a_sync_brought_before_the_answer_stays(self) -> None:
        album = self.album_with_photos()

        def renamed_again(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify":  # iCloud has taken ours; then another device's, which a sync brings
                self.hosts.on_answered = lambda endpoint, body: None
                self.name_in_icloud(album, "Theirs", "newest")
                self.album_sync()
        self.hosts.on_answered = renamed_again
        self.assertTrue(self.rename(album)["ok"])
        self.assertEqual(self.title_of(album), "Theirs")
        self.album_sync()
        self.assertEqual(self.title_of(album), "Theirs")

    def test_an_album_whose_name_icloud_does_not_say_is_not_renamed(self) -> None:
        album = self.album_with_photos()
        record = self.hosts.albums[album]
        self.hosts.albums[album] = record | {
            "fields": {name: value for name, value in record["fields"].items() if name != "albumNameEnc"}}
        reply = self.rename(album)
        self.assertEqual((reply["ok"], reply["code"]), (False, "album_rename_failed"))
        self.assertEqual((self.sent_names(), self.title_of(album)), ([], "Trip"))
        self.assertTrue(self.rename(album, "Summer", "")["ok"])  # the user saw it without one

    def test_a_rename_found_elsewhere_gives_way_only_to_a_name_synced_meanwhile(self) -> None:
        """The dialog opened on "Trip", and a sync stored "Paris" since. The lookup finds "Rome"."""
        for meanwhile, kept in ((None, "Rome"), ("Venice", "Venice")):
            with self.subTest(meanwhile=meanwhile):
                self.setUp()
                album = self.album_with_photos()
                self.name_in_icloud(album, "Paris", "second")
                self.album_sync()
                self.assertEqual(self.title_of(album), "Paris")
                self.name_in_icloud(album, "Rome", "third")

                def renamed_again(endpoint: str, body: dict[str, Any]) -> None:
                    if meanwhile and endpoint == "records/lookup":
                        self.hosts.on_answered = lambda endpoint, body: None
                        self.name_in_icloud(album, meanwhile, "fourth")
                        self.album_sync()
                self.hosts.on_answered = renamed_again
                reply = self.rename(album)
                self.assertEqual((reply["code"], reply["title"]), ("renamed_elsewhere", kept))
                self.assertEqual((self.sent_names(), self.title_of(album)), ([], kept))

    def test_a_listing_that_lags_a_rename_the_catalog_already_had_is_passed_over(self) -> None:
        album = self.album_with_photos()
        self.name_in_icloud(album, "Trip", "replaced")  # changed in another way: the catalog lacks this tag
        before = json.loads(json.dumps(self.hosts.albums[album]))

        def synced(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint == "records/modify":  # a sync brings our name before the rename's answer is handled
                self.hosts.on_answered = lambda endpoint, body: None
                self.album_sync()
                self.assertEqual(self.title_of(album), "Summer")
        self.hosts.on_answered = synced
        self.assertTrue(self.rename(album)["ok"])
        self.hosts.listed_as[album] = before
        self.album_sync()
        self.assertEqual(self.title_of(album), "Summer")

    def test_a_rename_made_elsewhere_is_told_also_if_the_catalog_cannot_keep_it(self) -> None:
        album = self.album_with_photos()
        self.name_in_icloud(album, "Theirs")
        with patch.object(self.srv.db, "rename_album", side_effect=sqlite3.OperationalError("disk I/O error")):
            reply = self.rename(album)
        self.assertEqual((reply["code"], reply["title"]), ("renamed_elsewhere", "Theirs"))

    def test_a_rename_the_catalog_could_not_keep_leaves_the_album_to_the_listing(self) -> None:
        album = self.album_with_photos()
        db = self.srv.db
        with patch.object(db, "_conn", CommitFails(db._conn)), self.assertRaises(OSError):
            db.rename_album(album, "Summer", "Trip", "tag-before")
        self.assertEqual(db._stale_album_tags, set())
        self.assertEqual(self.title_of(album), "Trip")
        self.album_sync()  # the tag it still has is not passed over
        self.name_in_icloud(album, "Summer", "tag-before")
        self.album_sync()
        self.assertEqual(self.title_of(album), "Summer")

    # album_remove: photos leave a user album and stay in the library (#33).

    def start_remove(self, album_id: Any, *names: Any) -> None:
        self.srv.handle_command({"cmd": "album_remove", "id": 5, "album_id": album_id, "asset_ids": list(names)})

    def remove(self, album_id: str, *names: str) -> dict[str, Any]:
        with patch.object(writes_mod, "BUSY_BACKOFF_S", (0, 0, 0)):
            self.start_remove(album_id, *names)
            self.srv._album_remove_thread.join(10)
        return self.events("album_removed")[-1]

    def removed_requests(self) -> list[list[str]]:
        """The photos of each request that deleted relations, and of no other write."""
        for body in self.deletes():
            self.assertEqual({op["operationType"] for op in body["operations"]}, {"forceDelete"})
        return self.added_requests()

    def shared_library_member(self, name: str, album_id: str) -> str:
        """A Shared Library photo in an album: only the relation feed tells of it. Returns its relation's name."""
        self.seed_photos(name, zone="SharedSync-A")
        self.hosts.member(name, album_id)
        relation = f"{name}-IN-{album_id}"
        self.hosts.unlisted_members.add(relation)
        self.hosts.relations = [self.hosts.members[relation]]
        self.album_sync()
        self.hosts.relations = []
        self.assertIn(name, self.live_albums()[album_id])
        return relation

    def test_removing_photos_deletes_only_their_relations(self) -> None:
        album = self.album_with_photos()
        self.hosts.album("OTHER", "Other")
        self.hosts.member("P2", "OTHER")
        self.shared_library_member("ours", album)
        photos, assets = self.rows("SELECT * FROM assets ORDER BY asset_id"), copy.deepcopy(self.hosts.assets_in)
        self.assertEqual(self.live_albums(), {album: ["P1", "P2", "ours"], "OTHER": ["P2"]})
        self.fresh()

        reply = self.remove(album, "P2", "ours", "P2")
        self.assertEqual(reply, {"event": "album_removed", "id": 5, "album_id": album, "ok": True,
                                 "removed": ["P2", "ours"], "failed": []})
        ((database, body),) = self.hosts.sent("/records/modify")
        self.assertEqual((database, body["zoneID"], body["atomic"]), ("private", PERSONAL, False))
        self.assertEqual(body["operations"], [{"operationType": "forceDelete", "record": {
            "recordName": f"{name}-IN-{album}", "recordType": "CPLContainerRelation", "zoneID": PERSONAL,
            "fields": {}, "pluginFields": {}}} for name in ("P2", "ours")])
        self.assertEqual(sorted(self.hosts.members), [f"P1-IN-{album}", "P2-IN-OTHER"])
        self.assertEqual(self.hosts.assets_in, assets)
        self.assertEqual(self.live_albums(), {album: ["P1"], "OTHER": ["P2"]})
        self.assertEqual(self.rows("SELECT * FROM assets ORDER BY asset_id"), photos)
        self.assertEqual(self.rows("SELECT * FROM pending_deletions"), [])
        self.assertEqual(self.rows(f"SELECT item_count, cover_asset_id FROM albums WHERE album_id = '{album}'"),
                         [(1, "P1")])
        names = [e["event"] for e in _parse_events(self.out) if e["event"] != "asset_failed"]  # the sync's covers
        self.assertEqual(names, ["albums_updated", "album_removed"])

        self.assertTrue(self.remove(album, "P1")["ok"])
        self.assertEqual(self.rows(f"SELECT item_count, cover_asset_id FROM albums WHERE album_id = '{album}'"),
                         [(0, "")])

    def test_a_photo_no_longer_in_the_album_counts_as_removed(self) -> None:
        album = self.album_with_photos()
        del self.hosts.members[f"P1-IN-{album}"]  # another device was first
        self.hosts.record_errors = {f"P2-IN-{album}": ["NOT_FOUND"]}
        reply = self.remove(album, "P1", "P2")
        self.assertEqual((reply["ok"], reply["removed"]), (True, ["P1", "P2"]))
        self.assertEqual(self.removed_requests(), [["P1", "P2"]])
        self.assertEqual(self.members(album), [])

    def test_only_removals_turned_down_as_busy_are_sent_again(self) -> None:
        album = self.album_with_photos()
        self.hosts.record_errors = {f"P1-IN-{album}": ["BAD_REQUEST"], f"P2-IN-{album}": ["THROTTLED"]}
        reply = self.remove(album, "P1", "P2")
        self.assertEqual((reply["ok"], reply["code"], reply["removed"], reply["failed"]),
                         (False, "album_remove_failed", ["P2"], [{"asset_id": "P1", "code": "refused"}]))
        self.assertEqual(self.removed_requests(), [["P1", "P2"], ["P2"]])
        self.assertEqual(self.members(album), ["P1"])
        for answers, ok in (([BUSY], True), ([BUSY] * 4, False)):
            with self.subTest(answers=len(answers)):
                self.fresh()
                self.hosts.modify_answers = list(answers)
                self.assertEqual(self.remove(album, "P1")["ok"], ok)
                self.assertEqual(len(self.removed_requests()), 2 if ok else 4)
                self.assertEqual(self.events("auth_state"), [])  # busy never ends the session

    def test_a_removal_icloud_may_have_taken_is_never_sent_again(self) -> None:
        album = self.album_with_photos()
        lib = self.srv._libraries["root"]
        sent: list[int] = []

        def timeout(**kwargs: Any) -> Any:
            sent.append(1)
            raise reading_mod.requests.Timeout("read timed out")

        with patch.object(lib._client, "modify", timeout):
            reply = self.remove(album, "P1")
        self.assertEqual((sent, reply["ok"], reply["removed"]), ([1], False, []))
        self.assertEqual(reply["failed"], [{"asset_id": "P1", "code": "not_confirmed"}])
        self.assertEqual(self.members(album), ["P1", "P2"])  # the next album change settles it

    def test_a_removal_without_a_clear_answer_for_each_photo_ends_the_run(self) -> None:
        """One left out of the answer, or answered as a record that is still there."""
        names = [f"P{n:03}" for n in range(1, 151)]
        still_there = {"recordType": "CPLContainerRelation", "fields": {}, "recordChangeTag": "tag-1"}
        for how, answer in (("left out", None), ("not deleted", still_there)):
            with self.subTest(how):
                self.setUp()
                album = self.album_of(names)
                self.hosts.modify_answers = [(200, {"records": [
                    {"recordName": f"{name}-IN-{album}", **({"deleted": True} if name != "P002" else answer or {})}
                    for name in names[:100] if name != "P002" or answer]})]
                reply = self.remove(album, *names)
                self.assertEqual(self.removed_requests(), [names[:100]])
                self.assertEqual(reply["removed"], [n for n in names[:100] if n != "P002"])
                self.assertEqual({f["asset_id"]: f["code"] for f in reply["failed"]},
                                 dict.fromkeys(["P002", *names[100:]], "not_confirmed"))
                self.assertEqual(self.members(album), ["P002", *names[100:]])

    def album_of(self, names: list[str]) -> str:
        """The album BIG with these photos, as a sync brought it."""
        self.srv._ensure_libraries()
        self.seed_photos(*names)
        self.hosts.album("BIG", "Big")
        for name in names:
            self.hosts.member(name, "BIG")
        self.album_sync()
        self.assertEqual(self.members("BIG"), names)
        self.fresh()
        return "BIG"

    def test_a_batch_that_fails_leaves_the_photos_of_the_first_removed(self) -> None:
        names = [f"P{n:03}" for n in range(150)]
        for status, body in ((500, {"serverErrorCode": "INTERNAL_ERROR"}),
                             (401, {"serverErrorCode": "AUTHENTICATION_FAILED"})):
            with self.subTest(status):
                self.setUp()
                album = self.album_of(names)

                def then_fails(endpoint: str, _: dict[str, Any]) -> None:
                    if endpoint == "records/modify":
                        self.hosts.failures["records/modify"] = [(status, body)]
                self.hosts.on_answered = then_fails
                reply = self.remove(album, *names)
                self.assertEqual(self.removed_requests(), [names[:100], names[100:]])
                self.assertEqual((reply["ok"], reply["removed"]), (False, names[:100]))
                self.assertEqual(reply["failed"], [{"asset_id": n, "code": "not_confirmed"} for n in names[100:]])
                self.assertEqual(self.members(album), names[100:])
                self.assertEqual([e["state"] for e in self.events("auth_state")],
                                 ["session_expired"] if status == 401 else [])
                if status == 401:
                    told = [e["event"] for e in _parse_events(self.out)]
                    self.assertLess(told.index("album_removed"), told.index("auth_state"))

    def test_removing_photos_is_refused_without_a_request(self) -> None:
        album = self.album_with_photos()
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title, is_deleted) VALUES"
                        " ('icloud', 'FOLD', 'PrimarySync', 'folder', 'Travels', 0),"
                        " ('icloud', 'OLD', 'PrimarySync', 'album', 'Old', 1),"
                        " ('icloud_shared', 'THEIRS', '', 'shared', 'Family', 0)")
        before = self.live_albums()
        for album_id, ids, code in ((album, [], "invalid_request"), (album, ["P"] * 501, "invalid_request"),
                                    (album, [1], "invalid_request"), (album, [""], "invalid_request"),
                                    (None, ["P1"], "invalid_request"), ("FOLD", ["P1"], "album_unavailable"),
                                    ("OLD", ["P1"], "album_unavailable"), ("THEIRS", ["P1"], "album_unavailable"),
                                    ("UNKNOWN", ["P1"], "album_unavailable"), (album, ["P1"], "writes_unavailable")):
            with self.subTest(album_id=album_id, ids=ids[:1], code=code):
                self.srv._icloud_writes = code != "writes_unavailable"
                self.start_remove(album_id, *ids)
                self.assertEqual(self.events("album_removed")[-1], {
                    "event": "album_removed", "id": 5, "album_id": album_id, "ok": False, "code": code,
                    "removed": [], "failed": []})
        self.assertEqual(self.deletes(), [])
        self.assertEqual(self.live_albums(), before)

    def test_signing_out_during_a_removal_leaves_the_catalog_alone(self) -> None:
        names = [f"P{n:03}" for n in range(150)]
        album = self.album_of(names)
        ready, go = self.held_at("records/modify")
        old = self.srv
        self.start_remove(album, *names)
        self.assertTrue(ready.wait(10))
        self.srv = old.handle_command({"cmd": "sign_out", "id": 7})
        self.addCleanup(self.srv.shutdown)
        go.set()
        old._album_remove_thread.join(10)
        self.assertFalse(old._album_remove_thread.is_alive() or old._album_add_busy)
        self.assertEqual(self.removed_requests(), [names[:100]])  # nothing goes out once signed out
        self.assertEqual(self.events("album_removed"), [])
        self.assertEqual(self.members(album), names)

    def test_a_listing_or_relation_page_older_than_the_removal_does_not_bring_the_photo_back(self) -> None:
        """The removal lands while a sync waits for this answer, which still has the photo."""
        for name, kind in (("P2", "CPLContainerRelationLiveByAssetDate"), ("ours", "relation feed")):
            with self.subTest(name):
                self.setUp()
                album = self.album_with_photos()
                self.shared_library_member("ours", album)
                self.srv.db.mark_album_members_pending([album])
                self.hosts.relations = [self.hosts.members[f"{name}-IN-{album}"]]
                removed: list[dict[str, Any]] = []

                def on_answered(_endpoint: str, body: dict[str, Any]) -> None:
                    shown = (any("containerId" in z.get("desiredKeys", ()) for z in body.get("zones", ()))
                             if kind == "relation feed" else body.get("query", {}).get("recordType") == kind)
                    if shown and not removed:
                        removed.append({})  # the removal's own request comes by here too
                        removed[0] = self.remove(album, name)
                self.hosts.on_answered = on_answered
                self.album_sync()
                self.assertTrue(removed and removed[0]["ok"])
                left = sorted({"P1", "P2", "ours"} - {name})
                self.assertEqual(self.live_albums(), {album: left})
                self.assertEqual(self.shown_count(album), 2)

    def test_a_listing_that_lags_the_removal_does_not_bring_the_photo_back(self) -> None:
        album = self.album_with_photos()
        relation = self.shared_library_member("ours", album)
        self.assertTrue(self.remove(album, "P2", "ours")["ok"])
        lagging = {f"P2-IN-{album}": {"recordName": f"P2-IN-{album}"}}  # what the index still lists
        self.hosts.relations = [{"recordName": relation, "recordType": "CPLContainerRelation", "fields": {
            "itemId": {"type": "STRING", "value": "ours"}, "containerId": {"type": "STRING", "value": album}}}]
        self.srv.db.mark_album_members_pending([album])
        answer = self.hosts.answer

        def lags(request: Any) -> Any:
            listed = "CPLContainerRelationLiveByAssetDate" in str(request.body)
            with patch.dict(self.hosts.members, lagging if listed else {}):
                return answer(request)
        with patch.object(self.hosts, "answer", lags):
            self.album_sync()
        self.assertEqual(self.album_lookups(relation) and self.album_lookups(f"P2-IN-{album}"), [[f"P2-IN-{album}"]])
        self.assertEqual(self.live_albums(), {album: ["P1"]})
        self.assertTrue(self.albums_synced())  # nothing is left for the next sync

    def test_what_was_removed_is_remembered_after_a_restart_until_it_is_added_again(self) -> None:
        album = self.album_with_photos()
        self.assertTrue(self.remove(album, "P2")["ok"])

        def remembered() -> list[tuple[str, str]]:
            db = SyncDatabase(self.srv.db.db_path)  # as the next process opens it
            try:
                return db.removed_here([(album, "P1"), (album, "P2")])
            finally:
                db.close()
        self.assertEqual(remembered(), [(album, "P2")])
        self.srv.db.add_album_members(album, ["P2"])
        self.assertEqual(remembered(), [])
        self.srv.db.remove_album_members("icloud", album, ["P2"])
        self.srv.db.let_back_in([(album, "P2")])
        self.assertEqual(remembered(), [])

    def test_a_photo_added_again_on_another_device_comes_back(self) -> None:
        for name in ("P2", "ours"):
            with self.subTest(name):
                self.setUp()
                album = self.album_with_photos()
                relation = self.shared_library_member("ours", album)
                self.assertTrue(self.remove(album, name)["ok"])
                self.hosts.member(name, album)
                if name == "ours":
                    self.hosts.unlisted_members.add(relation)
                    self.hosts.relations = [self.hosts.members[relation]]
                self.srv.db.mark_album_members_pending([album])
                self.album_sync()
                self.assertEqual(self.live_albums(), {album: ["P1", "P2", "ours"]})
                self.hosts.relations = []
                self.assertTrue(self.remove(album, name)["ok"])  # and may be taken out again
                self.srv.db.mark_album_members_pending([album])
                self.album_sync()
                self.assertEqual(self.live_albums(), {album: sorted({"P1", "P2", "ours"} - {name})})

    def test_a_photo_added_again_elsewhere_that_icloud_could_not_be_asked_about_comes_with_the_next_sync(self) -> None:
        """What showed it must not be left behind: neither the album's mark nor the feed's token moves on."""
        key = reading_mod.ALBUM_RELATIONS_ZONE_KEY
        for name in ("P2", "ours"):
            with self.subTest(name):
                self.setUp()
                album = self.album_with_photos()
                relation = f"{name}-IN-{album}"
                self.shared_library_member("ours", album)
                self.assertTrue(self.remove(album, name)["ok"])
                self.hosts.member(name, album)
                if name == "ours":
                    self.hosts.unlisted_members.add(relation)
                    self.hosts.relations = [self.hosts.members[relation]]
                self.srv.db.mark_album_members_pending([album])
                self.srv.db.upsert_zone_state(key, sync_token="tok-before", total_remote_count=0,
                                              initial_crawl_done=True)
                self.hosts.lookup_answers_for[relation] = [
                    (200, {"records": [{"recordName": relation, "serverErrorCode": "ZONE_BUSY"}]})]
                self.album_sync()
                self.assertNotIn(name, self.live_albums()[album])
                self.assertFalse(self.albums_synced())
                if name == "ours":
                    self.assertEqual(self.srv.db.get_zone_state(key).sync_token, "tok-before")
                self.album_sync()
                self.assertEqual(self.live_albums(), {album: ["P1", "P2", "ours"]})
                self.assertTrue(self.albums_synced())

    def test_a_photo_added_again_from_chitra_comes_back(self) -> None:
        album = self.album_with_photos()
        self.assertTrue(self.remove(album, "P2")["ok"])
        self.assertEqual(self.add(album, "P2")["added"], ["P2"])
        self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})
        self.srv.db.mark_album_members_pending([album])
        self.album_sync()
        self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})
        self.assertEqual(self.srv.db.members_awaiting_listing(), [])  # the listing's own row now

    def test_a_removed_photo_no_longer_waits_to_be_added(self) -> None:
        album = self.waiting_album("S1", "S2")
        self.assertTrue(self.remove(album, "S1")["ok"])
        self.assertEqual(self.srv.db.waiting_adds(), {album: ["S2"]})
        self.assertEqual(self.events("album_waiting")[-1]["count"], 1)

    def test_a_removal_the_catalog_could_not_keep_leaves_the_photo_to_the_listing(self) -> None:
        album = self.album_with_photos()
        with patch.object(self.srv.db, "_refresh_one_album_summary_locked", side_effect=OSError("disk full")):
            reply = self.remove(album, "P2")
        self.assertEqual((reply["ok"], reply["removed"]), (False, []))
        self.assertEqual(reply["failed"], [{"asset_id": "P2", "code": "not_confirmed"}])
        self.assertEqual(self.srv.db._removed_members, set())
        self.assertEqual(self.live_albums(), {album: ["P1", "P2"]})
        self.srv.db.mark_album_members_pending([album])  # as the change feed has it
        self.album_sync()
        self.assertEqual(self.live_albums(), {album: ["P1"]})

    def relation_writes(self) -> list[dict[str, Any]]:
        """The album memberships written to iCloud."""
        return [op["record"] for _, ep, body in self.hosts.requests if ep.endswith("/records/modify")
                for op in (body or {}).get("operations", []) if op["record"]["recordType"] == "CPLContainerRelation"]

    def upload_into(self, album_id: str, asset_id: str, sent: Callable[[], None] = lambda: None) -> dict[str, Any]:
        """Drop one file on the album; the queue's answer. Only the upload itself is stood in for,
        and ``sent`` runs once it is done."""
        lib = self.srv._libraries["root"]

        def upload(path: Any, *, zone_name: str, **kw: Any) -> SimpleNamespace:
            sent()
            return SimpleNamespace(cplAsset=asset_id, cplMaster=f"M_{asset_id}", is_duplicate=False)
        lib._client.upload_file = upload
        lib._hydrate_uploaded_asset = lambda result: _FakeAsset(
            asset_id, f"{asset_id}.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
        photo = self.root / f"{asset_id}.jpg"
        photo.write_bytes(b"synthetic")
        self.srv.handle_command({"cmd": "upload", "id": 3, "album_id": album_id, "files": [{"path": str(photo)}]})
        queued = self.events("upload_queued")[-1]
        self.srv._uploader.join(timeout=10)
        return queued

    def album_sync(self) -> None:
        """What a sync runs when iCloud reports album changes: the listing, then memberships."""
        self.srv._sync_session = self.srv._current_session()
        self.srv._sync_user_albums("PrimarySync", self.srv._libraries["root"], has_shared_library=True)

    def live_albums(self) -> dict[str, list[str]]:
        """Each album the catalog shows, with its photos."""
        with self.srv.db._lock:
            conn = self.srv.db._conn
            return {album_id: [m[0] for m in conn.execute(
                "SELECT asset_id FROM album_assets WHERE album_id = ? ORDER BY asset_id", (album_id,))]
                for (album_id,) in conn.execute("SELECT album_id FROM albums WHERE is_deleted = 0")}

    def album_lookups(self, album_id: str) -> list[list[str]]:
        """The lookups that asked for this album (photo lookups for thumbnails run beside them)."""
        return [names for _, b in self.hosts.sent("/records/lookup")
                if album_id in (names := [r["recordName"] for r in b["records"]])]

    def test_an_album_the_listing_lags_keeps_its_photos_and_takes_more(self) -> None:
        # iCloud's listing showed a new album 1.9 s after its create on a real account (#272).
        self.srv._ensure_libraries()
        album = self.create_album("Trip")["album_id"]
        self.hosts.unlisted.add(album)
        self.assertTrue(self.upload_into(album, "A1")["ok"])
        # Meanwhile another device adds a photo of the account's Shared Library to it.
        self.hosts.relations = [{"recordName": f"A0-IN-{album}", "recordType": "CPLContainerRelation", "fields": {
            "itemId": {"type": "STRING", "value": "A0"}, "containerId": {"type": "STRING", "value": album}}}]

        listings = self.hosts.album_listings()
        self.album_sync()
        self.assertEqual(self.hosts.album_listings(), listings + 1)
        self.assertEqual(self.live_albums(), {album: ["A0", "A1"]})
        self.assertEqual(self.album_lookups(album), [[album]])  # asked by name, which is never behind

        # The sidecar restarts before the listing catches up: nothing it held in memory is left.
        self.srv.shutdown()
        self.start_sidecar()
        self.srv._ensure_libraries()
        self.album_sync()
        self.assertEqual(self.live_albums(), {album: ["A0", "A1"]})
        queued = self.upload_into(album, "A2")
        self.assertTrue(queued["ok"], queued)
        self.assertEqual(self.events("upload_state")[-1]["state"], "done")
        self.assertEqual(self.live_albums(), {album: ["A0", "A1", "A2"]})

    def test_an_album_deleted_elsewhere_is_dropped_listed_or_not(self) -> None:
        self.srv._ensure_libraries()
        self.hosts.album("OLD", "Old")
        self.album_sync()
        self.assertEqual(set(self.live_albums()), {"OLD"})
        album = self.create_album("Trip")["album_id"]
        self.hosts.unlisted.add(album)
        self.assertTrue(self.upload_into(album, "A1")["ok"])

        # Another device deletes both: the new album before iCloud ever listed it (gone from
        # the zone), the old one as Photos deletes, marked deleted and out of the listing.
        del self.hosts.albums[album]
        self.hosts.albums["OLD"]["fields"]["isDeleted"]["value"] = 1
        self.hosts.unlisted.add("OLD")
        listed = self.hosts.album_listings()
        self.album_sync()
        self.assertEqual(self.hosts.album_listings() - listed, 1)  # the lookup lists nothing more (#266)
        self.assertEqual(self.live_albums(), {})
        self.assertEqual([sorted(names) for names in self.album_lookups("OLD")], [sorted([album, "OLD"])])
        self.assertEqual(self.upload_into(album, "A2")["code"], "album_unavailable")

    def test_an_album_icloud_could_not_be_asked_about_stays(self) -> None:
        self.srv._ensure_libraries()
        album = self.create_album("Trip")["album_id"]
        self.hosts.unlisted.add(album)
        self.srv.db.add_album_member(album, "A1")  # no upload: its thumbnail's lookup would meet the failure
        failures = {"busy record": lambda h: h.lookup_errors.append("ZONE_BUSY"),
                    "no answer for it": lambda h: h.lookup_answers.append((200, {"records": []})),
                    "throttled": lambda h: h.lookup_answers.append((503, {"serverErrorCode": "THROTTLED"}))}
        for tries, (name, fail) in enumerate(failures.items(), 1):
            with self.subTest(name):
                fail(self.hosts)
                self.album_sync()
                self.assertEqual(self.live_albums(), {album: ["A1"]})
                self.assertEqual(len(self.album_lookups(album)), tries)
        self.assertEqual(self.events("auth_state"), [])

    def test_an_album_the_lookup_could_not_settle_is_asked_about_at_the_next_sync(self) -> None:
        # The change feed tells of a deletion once; a sync after it whose lookup failed must not
        # leave the album for good (review of #295).
        self.hosts.personal_only()
        self.hosts.album("OLD", "Old")
        self.srv._run_sync("incremental")
        self.assertEqual(self.live_albums(), {"OLD": []})

        del self.hosts.albums["OLD"]  # deleted on another device
        self.hosts.zone_changes = [{"recordName": "OLD", "deleted": True}]
        self.hosts.lookup_answers = [(503, {"serverErrorCode": "THROTTLED"})]
        self.srv._run_sync("incremental")
        self.assertEqual(self.live_albums(), {"OLD": []})  # couldn't ask: kept
        self.srv._run_sync("incremental")  # nothing new in the feed
        self.assertEqual(self.live_albums(), {})
        self.assertEqual(len(self.album_lookups("OLD")), 2)

        self.srv._run_sync("incremental")  # settled: no more album syncs, nor lookups
        self.assertEqual(len(self.album_lookups("OLD")), 2)

    def test_an_album_made_while_a_sync_looks_others_up_stays(self) -> None:
        self.srv._ensure_libraries()
        self.hosts.album("OLD", "Old")
        self.album_sync()
        del self.hosts.albums["OLD"]  # deleted on another device: the next album sync looks it up
        # The album-create thread stores its album meanwhile: after the listing, before the write.
        self.hosts.on_lookup = lambda: self.srv.db.add_created_album("NEW", "New")
        self.album_sync()
        self.assertEqual(self.live_albums(), {"NEW": []})

    def test_photos_added_to_an_album_the_listing_lags_are_crawled_once_it_lists(self) -> None:
        # An account without a Shared Library: memberships come only from crawling listed albums.
        self.hosts.personal_only()
        self.srv._run_sync("incremental")
        self.srv._ensure_libraries()
        album = self.create_album("Trip")["album_id"]
        self.hosts.unlisted.add(album)
        # Another device adds a photo to it; the change feed says so once.
        self.hosts.zone_changes = [{"recordName": f"A0-IN-{album}", "recordType": "CPLContainerRelation",
                                    "fields": {"itemId": {"type": "STRING", "value": "A0"},
                                               "containerId": {"type": "STRING", "value": album}}}]
        self.srv._run_sync("incremental")
        self.assertEqual(self.live_albums(), {album: []})  # kept, but not listed: nothing to crawl yet

        def crawls() -> int:
            return sum(album in json.dumps(b) for _, b in self.hosts.sent("/records/query"))

        self.assertEqual(crawls(), 0)
        self.hosts.unlisted.clear()  # the listing catches up
        self.srv._run_sync("incremental")  # nothing new in the feed
        self.assertGreater(crawls(), 0)
        crawled = crawls()
        self.srv._run_sync("incremental")  # all listed: album sync is done
        self.assertEqual(crawls(), crawled)

    def upload_an_unlisted_member(self) -> str:
        """An account without a Shared Library uploads N1 into TRIP, which holds P1. iCloud stores
        the relation, but the album's photo listing leaves N1 out (#303). Returns its record name."""
        self.hosts.personal_only()
        self.hosts.album("TRIP", "Trip")
        self.hosts.member("P1", "TRIP")
        self.srv._run_sync("incremental")
        self.assertTrue(self.upload_into("TRIP", "N1")["ok"])
        self.assertEqual(self.events("upload_state")[-1]["state"], "done")
        self.hosts.unlisted_members.add("N1-IN-TRIP")
        return "N1-IN-TRIP"

    def sync_album_change(self, *changes: dict[str, Any]) -> None:
        """A sync the change feed tells of an album change (by default, one to TRIP itself)."""
        self.hosts.zone_changes = list(changes) or [
            {"recordName": "TRIP", "recordType": "CPLAlbum", "recordChangeTag": "2", "fields": {}}]
        self.srv._run_sync("incremental")

    def shown_count(self, album_id: str) -> int:
        return self.srv.db.get_album_counts("icloud")[album_id]

    def test_a_photo_added_to_an_album_whose_listing_leaves_it_out_stays_in_it(self) -> None:
        relation = self.upload_an_unlisted_member()
        self.sync_album_change(self.hosts.members[relation])  # the feed tells of Chitra's own add
        self.assertEqual(self.live_albums(), {"TRIP": ["N1", "P1"]})
        self.assertEqual(self.shown_count("TRIP"), 2)

        # Nothing held in memory decides it: the same after a restart, and at every later sync.
        self.srv.shutdown()
        self.start_sidecar()
        self.sync_album_change()
        self.srv._run_sync("full")
        self.assertEqual(self.live_albums(), {"TRIP": ["N1", "P1"]})
        # A listing that never shows it doesn't keep album sync running at every sync.
        asked = len(self.album_lookups(relation))
        self.srv._run_sync("incremental")
        self.assertEqual(len(self.album_lookups(relation)), asked)

    def test_a_photo_added_here_then_removed_elsewhere_leaves_the_album(self) -> None:
        for how in ("gone from the zone", "marked deleted"):
            with self.subTest(how):
                self.setUp()
                relation = self.upload_an_unlisted_member()
                self.sync_album_change()
                self.assertEqual(self.live_albums(), {"TRIP": ["N1", "P1"]})
                if how == "marked deleted":
                    self.hosts.members[relation]["fields"]["isDeleted"] = {"type": "INT64", "value": 1}
                    change = self.hosts.members[relation]
                else:
                    del self.hosts.members[relation]
                    change = {"recordName": relation, "deleted": True}
                self.sync_album_change(change)
                self.assertEqual(self.live_albums(), {"TRIP": ["P1"]})
                self.assertEqual(self.shown_count("TRIP"), 1)

    def test_a_photo_added_here_and_then_deleted_no_longer_shows_in_the_album(self) -> None:
        relation = self.upload_an_unlisted_member()
        self.hosts.zone_changes = [{"recordName": "N1", "deleted": True}]
        self.srv._run_sync("incremental")
        self.assertEqual(self.shown_count("TRIP"), 1)
        self.sync_album_change()
        self.assertEqual(self.shown_count("TRIP"), 1)
        self.assertEqual(self.album_lookups(relation), [])  # a deleted photo isn't asked about

    def test_once_listed_a_photo_added_here_is_a_member_like_any_other(self) -> None:
        relation = self.upload_an_unlisted_member()
        self.hosts.unlisted_members.clear()
        self.sync_album_change()
        self.assertEqual(self.live_albums(), {"TRIP": ["N1", "P1"]})
        asked = len(self.album_lookups(relation))
        del self.hosts.members[relation]
        self.sync_album_change()
        self.assertEqual(self.live_albums(), {"TRIP": ["P1"]})
        self.assertEqual(len(self.album_lookups(relation)), asked)  # the listing alone decides again

    def test_an_added_photo_icloud_could_not_be_asked_about_stays_and_is_asked_about_again(self) -> None:
        unclear = {"busy record": (200, {"records": [{"recordName": "N1-IN-TRIP", "serverErrorCode": "ZONE_BUSY"}]}),
                   "no answer for it": (200, {"records": []}),
                   "throttled": (503, {"serverErrorCode": "THROTTLED"})}
        for name, answer in unclear.items():
            with self.subTest(name):
                self.setUp()
                relation = self.upload_an_unlisted_member()
                del self.hosts.members[relation]  # removed on another device; the feed says so once
                self.hosts.lookup_answers_for[relation] = [answer]
                self.sync_album_change({"recordName": relation, "deleted": True})
                self.assertEqual(self.live_albums(), {"TRIP": ["N1", "P1"]})  # couldn't ask: kept
                self.srv._run_sync("incremental")  # nothing new in the feed
                self.assertEqual(self.live_albums(), {"TRIP": ["P1"]})
                self.assertEqual(len(self.album_lookups(relation)), 2)
                self.assertEqual(self.events("auth_state"), [])

    def test_a_refused_lookup_of_an_added_photo_ends_the_session_and_keeps_the_photo(self) -> None:
        relation = self.upload_an_unlisted_member()
        self.hosts.lookup_answers_for[relation] = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})]
        self.sync_album_change()
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(self.live_albums(), {"TRIP": ["N1", "P1"]})
        self.assertFalse(self.albums_synced())  # so the next sync asks again

    def test_a_photo_added_while_its_album_is_being_listed_stays(self) -> None:
        self.upload_an_unlisted_member()
        records_gone = reading_mod._records_gone

        def then_another_is_added(lib: Any, zone_name: str, names: list[str]) -> dict[str, bool]:
            # The upload thread stores another member after this sync asked about the first.
            answers = records_gone(lib, zone_name, names)
            self.srv.db.add_album_member("TRIP", "N2")
            return answers
        with patch.object(reading_mod, "_records_gone", side_effect=then_another_is_added):
            self.sync_album_change()
        self.assertEqual(self.live_albums(), {"TRIP": ["N1", "N2", "P1"]})

    def test_the_relation_feed_keeps_and_removes_a_photo_the_listing_leaves_out(self) -> None:
        # An account with a Shared Library also reads the album relations' own change feed.
        self.srv._ensure_libraries()
        self.hosts.album("TRIP", "Trip")
        self.assertEqual(self.live_albums(), {})
        self.album_sync()
        self.upload_into("TRIP", "N1")
        self.hosts.unlisted_members.add("N1-IN-TRIP")
        self.hosts.relations = [self.hosts.members["N1-IN-TRIP"]]
        self.album_sync()
        self.hosts.relations = []  # told once
        self.album_sync()
        self.assertEqual(self.live_albums(), {"TRIP": ["N1"]})
        del self.hosts.members["N1-IN-TRIP"]
        self.album_sync()
        self.assertEqual(self.live_albums(), {"TRIP": []})

    def test_asking_about_added_photos_costs_one_request_per_fifty_and_none_without_any(self) -> None:
        self.upload_an_unlisted_member()
        added = [f"B{i}" for i in range(119)]
        for asset_id in added:
            self.hosts.member(asset_id, "TRIP")
            self.hosts.unlisted_members.add(f"{asset_id}-IN-TRIP")
        self.srv.db.upsert_asset_batch([records_mod._asset_to_row(
            _FakeAsset(a, f"{a}.jpg", dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), "PrimarySync") for a in added])
        for asset_id in added:
            self.srv.db.add_album_member("TRIP", asset_id)

        def asked() -> int:
            return sum(any("-IN-" in r["recordName"] for r in b["records"])
                       for _, b in self.hosts.sent("/records/lookup"))
        before = asked()
        self.sync_album_change()
        self.assertEqual(asked() - before, 3)  # 120 photos
        self.assertEqual(self.shown_count("TRIP"), 121)
        self.hosts.unlisted_members.clear()
        self.sync_album_change()  # this one lists them all
        before = asked()
        self.sync_album_change()
        self.assertEqual(asked(), before)

    def test_a_catalog_synced_before_continues_from_its_token(self) -> None:
        # As an earlier sidecar left it: every per-zone key is the zone's name alone.
        db = self.srv.db
        db.upsert_zone_state("PrimarySync", sync_token="tok-stored", total_remote_count=0, initial_crawl_done=True,
                             media_kinds_backfilled=True)
        db.upsert_zone_state(reading_mod.USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                             initial_crawl_done=True)
        self.hosts.personal_only()
        self.srv._run_sync("incremental")
        (database, body), (people_database, people_body), (faces_database, faces_body) = \
            self.hosts.sent("/changes/zone")
        self.assertEqual((database, people_database, faces_database), ("private",) * 3)
        (zone,) = body["zones"]
        self.assertEqual((zone["zoneID"]["zoneName"], zone["syncToken"]), ("PrimarySync", "tok-stored"))
        # The people (019) are read once, from the start, with nothing else in the answer.
        (people,) = people_body["zones"]
        self.assertEqual(people["zoneID"], zone["zoneID"])
        self.assertEqual(people["desiredRecordTypes"], ["CPLPerson", "CPLFaceCrop"])
        self.assertEqual(people["desiredKeys"], records_mod.PEOPLE_KEYS)
        self.assertNotIn("syncToken", people)
        # And so are the faces confirmed in its photos (020), with only the one field.
        (faces,) = faces_body["zones"]
        self.assertEqual(faces["zoneID"], zone["zoneID"])
        self.assertEqual((faces["desiredRecordTypes"], faces["desiredKeys"]), (["CPLAsset"], ["faces"]))
        self.assertNotIn("syncToken", faces)
        # Changes only: no photo is listed (or downloaded) again.
        # (Its Recently Deleted is, once: an earlier sidecar never read it, #24.)
        listed = [b["query"]["recordType"] for _, b in self.hosts.sent("/records/query")
                  if b.get("query", {}).get("recordType", "").startswith("CPLAssetAndMaster")]
        self.assertEqual(listed, [DELETED_INDEX])
        state = db.get_zone_state("PrimarySync")
        self.assertEqual((state.sync_token, state.initial_crawl_done), ("tok-next", True))
        self.assertEqual((state.people_sync_token, state.people_backfilled), ("tok-next", True))
        self.assertEqual((state.faces_sync_token, state.faces_backfilled), ("tok-next", True))
        self.srv._run_sync("incremental")
        self.assertEqual(len(self.hosts.sent("/changes/zone")), 4)


    def crawled(self) -> dict[str, bool]:
        """Each zone's photos: whether a sync has read them all."""
        states = {zone: self.srv.db.get_zone_state(zone) for zone in ("PrimarySync", "SharedSync-A", "SharedSync-B")}
        return {zone: bool(state and state.initial_crawl_done) for zone, state in states.items()}

    def photo_zones(self) -> dict[str, str]:
        """The catalog's photos, by asset id, with the zone each came from."""
        with self.srv.db._lock:
            return dict(self.srv.db._conn.execute("SELECT asset_id, zone_name FROM assets WHERE NOT is_deleted"))

    def albums_synced(self) -> bool:
        state = self.srv.db.get_zone_state(reading_mod.USER_ALBUMS_SYNC_SENTINEL)
        return bool(state and state.initial_crawl_done)

    def relations_read(self) -> bool:
        state = self.srv.db.get_zone_state(reading_mod.ALBUM_RELATIONS_ZONE_KEY)
        return bool(state and state.initial_crawl_done)

    def recently_deleted(self) -> dict[str, tuple[str, int]]:
        """The catalog's Recently Deleted: asset id -> (zone, expunge_epoch_ms)."""
        with self.srv.db._lock:
            return {r[0]: (r[1], r[2]) for r in self.srv.db._conn.execute(
                "SELECT asset_id, zone_name, expunge_epoch_ms FROM assets WHERE is_deleted AND in_recently_deleted")}

    def deleted_listings(self) -> list[tuple[str, str]]:
        return [(database, b["zoneID"]["zoneName"]) for database, b in self.hosts.sent("/records/query")
                if b["query"]["recordType"] == DELETED_INDEX]

    def test_recently_deleted_is_the_album_pyicloud_lists(self) -> None:
        lib = _discover_libraries(self.hosts.photos)["root"]
        sent = []
        for album in (reading_mod._recently_deleted(lib), lib.albums[SmartAlbumEnum.RECENTLY_DELETED]):
            list(album._get_photos_at(0, DirectionEnum.ASCENDING, 5))
            sent.append(self.hosts.sent("/records/query")[-1])
        self.assertEqual(sent[0], sent[1])
        self.assertEqual(sent[0][1]["query"]["recordType"], DELETED_INDEX)

    def test_a_sync_lists_recently_deleted_in_every_zone_through_pyicloud(self) -> None:
        self.hosts.photos_in = {"PrimarySync": ["P1"], "SharedSync-A": ["SA1"], "SharedSync-B": ["SB1"]}
        self.hosts.deleted_in = {"PrimarySync": ["D1", "D2"], "SharedSync-B": ["DB1"]}
        self.srv._run_sync("incremental")
        expunge = 1_800_000_000_000
        self.assertEqual(self.recently_deleted(), {"D1": ("PrimarySync", expunge), "D2": ("PrimarySync", expunge),
                                                   "DB1": ("SharedSync-B", expunge)})
        self.assertEqual(self.photo_zones(), {"P1": "PrimarySync", "SA1": "SharedSync-A", "SB1": "SharedSync-B"})
        # Each zone in its own database; a page of records, then the empty page that ends it.
        self.assertEqual(sorted(set(self.deleted_listings())),
                         [("private", "PrimarySync"), ("private", "SharedSync-A"), ("shared", "SharedSync-B")])
        self.assertEqual(self.deleted_listings().count(("private", "PrimarySync")), 2)
        # The listing's own token never becomes the zone's position.
        self.assertEqual(self.srv.db.get_zone_state("PrimarySync").sync_token, "tok-primary")
        self.hosts.requests.clear()
        self.srv._run_sync("incremental")  # nothing changed: not listed again
        self.assertEqual(self.deleted_listings(), [])

    def test_a_crawl_through_pyicloud_receives_the_details_it_stores(self) -> None:
        # pyicloud's listings name no fields, so all come back. If one ever names its
        # PHOTO_DESIRED_KEYS, which lack these, a crawl would store empty details and mark
        # the zone as done.
        def blob(value: Any) -> dict[str, Any]:
            data = plistlib.dumps(value, fmt=plistlib.FMT_BINARY)
            return {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(data).decode()}

        viewed = dt.datetime(2026, 1, 2, 3, 4, 5)
        self.hosts.photos_in = {"PrimarySync": ["P1"]}
        self.hosts.photo_fields = {
            "M_P1": {"mediaMetaDataEnc": blob({"{TIFF}": {"Model": "Synthetic One"}})},
            "P1": {"keywordsEnc": blob(["Beach"]), "lastViewedDateEnc": blob(viewed),
                   "lastSharedDate": {"type": "TIMESTAMP", "value": 1_770_000_000_000},
                   **{k: {"type": "INT64", "value": n} for n, k in enumerate(
                       ("burstFlags", "viewCount", "playCount", "shareCount"), start=1)}}}
        self.srv._run_sync("incremental")
        with self.srv.db._lock:
            rows = self.srv.db._conn.execute(
                "SELECT asset_id, camera_model, keywords, last_viewed_epoch_ms, last_shared_epoch_ms, burst_flags,"
                " view_count, play_count, share_count FROM asset_details").fetchall()
        self.assertEqual([tuple(r) for r in rows], [
            ("P1", "Synthetic One", '["Beach"]', int(viewed.replace(tzinfo=dt.timezone.utc).timestamp() * 1000),
             1_770_000_000_000, 1, 2, 3, 4)])

    def test_a_recently_deleted_listing_icloud_fails_changes_nothing_and_is_read_by_the_next_sync(self) -> None:
        self.hosts.personal_only()
        self.hosts.photos_in = {"PrimarySync": ["P1"]}
        self.hosts.deleted_in = {"PrimarySync": ["D1", "D2"]}
        self.srv._run_sync("incremental")
        self.assertEqual(set(self.recently_deleted()), {"D1", "D2"})
        self.hosts.deleted_in = {"PrimarySync": ["D2", "D3"]}  # D1 is gone for good, D3 was deleted
        self.srv._recently_deleted_stale("PrimarySync")
        for status, code in ((500, "INTERNAL_ERROR"), (503, "SERVICE_UNAVAILABLE"), (400, "BAD_REQUEST")):
            with self.subTest(code):
                self.hosts.deleted_listing_answers = [(status, {"serverErrorCode": code})]
                self.srv._run_sync("incremental")
                self.assertEqual(self.hosts.deleted_listing_answers, [])  # the listing met it
                self.assertEqual(set(self.recently_deleted()), {"D1", "D2"})
                self.assertEqual(self.events("auth_state"), [])  # not a sign-out
                self.assertTrue(self.srv._auth_ready.is_set())
                self.assertEqual(self.events("error"), [])  # the photos synced: only this view waits
                self.assertIn("Recently Deleted listing failed for PrimarySync", self.err.getvalue())
        self.srv._run_sync("incremental")
        self.assertEqual(set(self.recently_deleted()), {"D2", "D3"})
        with self.srv.db._lock:
            kept = self.srv.db._conn.execute(
                "SELECT is_deleted, in_recently_deleted FROM assets WHERE asset_id = 'D1'").fetchone()
        self.assertEqual(tuple(kept), (1, 0))  # hidden from the view, still in the catalog

    def test_a_refused_recently_deleted_listing_ends_the_session_and_changes_nothing(self) -> None:
        self.hosts.personal_only()
        self.hosts.deleted_in = {"PrimarySync": ["D1"]}
        self.srv._run_sync("incremental")
        self.hosts.deleted_in = {}
        self.srv._recently_deleted_stale("PrimarySync")
        self.hosts.deleted_listing_answers = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})]
        self.srv._run_sync("incremental")
        self.assertEqual(set(self.recently_deleted()), {"D1"})
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")

    def test_opening_the_libraries_lists_no_albums(self) -> None:
        # pyicloud's lib.all lists every album of the zone, folders included, to find All Photos (#266).
        self.srv._discover_after_sign_in()
        self.assertEqual(len(self.srv._ensure_libraries(force_refresh=True)), 3)
        self.assertEqual(self.hosts.album_listings(), 0)
        self.assertTrue(self.events("capabilities")[-1]["canAlbums"])

    def test_all_photos_is_the_album_pyicloud_lists(self) -> None:
        # Built without the listing, the way pyicloud builds it from one: an update to
        # pyicloud's All Photos query must show up here.
        for key, lib in _discover_libraries(self.hosts.photos).items():
            with self.subTest(key):
                sent = []
                for album in (reading_mod._all_photos(lib), lib.all):
                    list(album._get_photos_at(0, DirectionEnum.ASCENDING, 5))
                    sent.append(self.hosts.sent("/records/query")[-1])
                self.assertEqual(sent[0], sent[1])

    def test_a_sync_lists_the_albums_once_and_only_when_it_syncs_them(self) -> None:
        self.hosts.album("ALBUM-1", "Trip")
        self.srv._run_sync("incremental")  # the first: every zone crawled, the albums read
        self.assertEqual(self.crawled(), dict.fromkeys(self.crawled(), True))
        self.assertEqual(self.album_titles(), [("ALBUM-1", "Trip")])
        self.assertEqual(self.hosts.album_listings(), 1)
        # Changes since the zone's token from before the crawl are read next (no listing gave it).
        self.assertEqual(self.srv.db.get_zone_state("PrimarySync").sync_token, "tok-primary")
        self.hosts.requests.clear()
        self.srv._run_sync("incremental")  # nothing changed
        self.assertEqual(len(self.hosts.sent("/changes/zone")), 3)
        self.assertEqual(self.hosts.album_listings(), 0)

    def test_an_account_without_albums_lists_them_once_until_one_is_made(self) -> None:
        self.hosts.photos_in = {"SharedSync-A": ["SA1"]}
        self.srv._run_sync("incremental")
        self.assertEqual(self.hosts.album_listings(), 1)
        self.assertTrue(self.albums_synced())
        self.hosts.requests.clear()
        self.srv._run_sync("incremental")  # nothing changed
        self.assertEqual(len(self.hosts.sent("/changes/zone")), 3)
        self.assertEqual(self.hosts.album_listings(), 0)
        # The first album, made on another device, comes as a change.
        self.hosts.album("ALBUM-1", "Trip")
        self.hosts.zone_changes = [{"recordName": "ALBUM-1", "recordType": "CPLAlbum", "recordChangeTag": "1",
                                    "fields": {}}]
        self.hosts.member("SA1", "ALBUM-1")
        self.hosts.relations = list(self.hosts.members.values())
        self.hosts.unlisted_members = set(self.hosts.members)  # an album's listing has no Shared Library photo
        self.srv._run_sync("incremental")
        self.assertEqual(self.album_titles(), [("ALBUM-1", "Trip")])
        self.assertTrue(self.relations_read())
        with self.srv.db._lock:
            members = self.srv.db._conn.execute("SELECT album_id, asset_id FROM album_assets").fetchall()
        self.assertEqual([tuple(row) for row in members], [("ALBUM-1", "SA1")])

    def test_a_personal_library_without_albums_lists_them_once(self) -> None:
        self.hosts.personal_only()
        self.srv._run_sync("incremental")
        self.assertEqual(self.hosts.album_listings(), 1)
        self.hosts.requests.clear()
        self.srv._run_sync("incremental")
        self.assertEqual(self.hosts.album_listings(), 0)

    def test_albums_that_cannot_be_listed_are_skipped_for_the_sync_and_read_by_the_next(self) -> None:
        self.hosts.album("ALBUM-1", "Trip")
        self.hosts.photos_in = {"PrimarySync": ["P1", "P2"], "SharedSync-A": ["SA1"], "SharedSync-B": ["SB1"]}
        self.hosts.album_listing_error = (503, {"serverErrorCode": "SERVICE_UNAVAILABLE"})
        self.srv._run_sync("incremental")
        # Every zone's photos still sync, the personal library's too: only its albums wait.
        self.assertEqual(self.crawled(), dict.fromkeys(self.crawled(), True))
        photos = {"P1": "PrimarySync", "P2": "PrimarySync", "SA1": "SharedSync-A", "SB1": "SharedSync-B"}
        self.assertEqual(self.photo_zones(), photos)
        self.assertEqual(self.album_titles(), [])
        self.assertFalse(self.albums_synced())
        self.assertIn("Album listing failed in PrimarySync", self.err.getvalue())
        self.assertEqual([e["code"] for e in self.events("error")], ["network"])  # not silent
        self.assertEqual(self.events("auth_state"), [])  # nor a sign-out

        self.hosts.album_listing_error = None
        self.srv._run_sync("incremental")
        self.assertEqual(self.album_titles(), [("ALBUM-1", "Trip")])
        self.assertTrue(self.albums_synced())
        self.assertEqual(self.photo_zones(), photos)

        # A failure after that keeps the albums the catalog has.
        self.hosts.album_listing_error = (503, {"serverErrorCode": "SERVICE_UNAVAILABLE"})
        self.srv._run_sync("full")
        self.assertEqual(self.album_titles(), [("ALBUM-1", "Trip")])
        self.assertEqual(self.srv.db.count_active_albums("icloud"), 1)
        self.assertFalse(self.albums_synced())
        self.assertEqual(self.crawled(), dict.fromkeys(self.crawled(), True))
        self.assertEqual(self.photo_zones(), photos)  # the full crawl read them all again

    def test_a_failed_album_listing_waits_for_the_next_sync_though_albums_change(self) -> None:
        self.hosts.personal_only()
        self.hosts.album_listing_error = (503, {"serverErrorCode": "SERVICE_UNAVAILABLE"})
        self.srv._run_sync("incremental")  # photos crawled, albums pending
        listed = self.hosts.album_listings()
        self.forget()
        # The next sync lists the albums first, fails, then hears from the delta that one changed.
        self.hosts.zone_changes = [{"recordName": "ALBUM-2", "recordType": "CPLAlbum", "recordChangeTag": "2", "fields": {}}]
        self.srv._run_sync("incremental")
        self.assertEqual(self.hosts.album_listings() - listed, 1)  # not asked again straight away
        self.assertEqual(len(self.events("error")), 1)
        self.assertFalse(self.albums_synced())

    def test_an_album_listing_refused_after_the_photos_ends_the_sync(self) -> None:
        shared_album_syncs: list[int] = []  # the Shared Albums pass, which runs after the user albums
        self.hosts.photos._shared_library = SimpleNamespace(
            albums=[], refresh_albums=lambda: shared_album_syncs.append(1) or [])
        self.hosts.album("ALBUM-1", "Trip")
        self.srv._run_sync("incremental")
        self.assertTrue(self.albums_synced())
        self.assertTrue(shared_album_syncs)
        shared_album_syncs.clear()
        # The delta says an album changed: the album pass lists them, after the photo zones.
        self.hosts.zone_changes = [{"recordName": "ALBUM-1", "recordType": "CPLAlbum", "recordChangeTag": "2",
                                    "fields": {}}]
        self.hosts.album_listing_error = (401, {"serverErrorCode": "AUTHENTICATION_FAILED"})
        self.srv._run_sync("incremental")
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(shared_album_syncs, [])  # nothing more is asked of a refused session
        self.assertEqual(self.album_titles(), [("ALBUM-1", "Trip")])

    def test_an_album_listing_refused_for_the_session_ends_it(self) -> None:
        self.hosts.album_listing_error = (401, {"serverErrorCode": "AUTHENTICATION_FAILED"})
        self.srv._run_sync("incremental")
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(self.crawled(), dict.fromkeys(self.crawled(), False))  # the sync ended there
        self.assertNotIn("Album listing failed", self.err.getvalue())

if __name__ == "__main__":
    unittest.main()
