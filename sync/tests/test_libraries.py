"""Opening the iCloud libraries (#258): pyicloud's real PhotoLibrary and CloudKit client,
with only the transport fake.

The New Album tests elsewhere stand in for the library, so pyicloud's own checks never ran
there and a zone id pyicloud refuses went unnoticed. These run them.
"""

import base64
import datetime as dt
import io
import json
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
from typing import Any
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit

from fake_cloudkit import FakeTransport, real_session
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.service import PhotoLibrary

from chitra_sync import server as server_mod
from chitra_sync import writes as writes_mod
from chitra_sync.probe import _discover_libraries
from chitra_sync.server import SyncServer
from test_server import _FakeAsset, _parse_events

# Apple names the zone's owner in every zones/list answer, the account's own zones too.
OWNER = "_synthetic_owner"
OTHER_OWNER = "_synthetic_other_owner"
PERSONAL = {"zoneName": "PrimarySync", "zoneType": "REGULAR_CUSTOM_ZONE"}


def _zone(name: str, owner: str, token: str) -> dict[str, Any]:
    return {"zoneID": {"zoneName": name, "ownerRecordName": owner, "zoneType": "REGULAR_CUSTOM_ZONE"},
            "syncToken": token}


class CloudKitHosts:
    """The private and shared Photos databases, answered the way CloudKit answers them."""

    def __init__(self, cookie_dir: str) -> None:
        self.private_zones = [_zone("PrimarySync", OWNER, "tok-primary"),
                              _zone("SharedSync-A", OWNER, "tok-shared-a")]
        self.shared_zones = [_zone("SharedSync-B", OTHER_OWNER, "tok-shared-b")]
        self.requests: list[tuple[str, str, dict[str, Any]]] = []  # (database, endpoint, body)
        self.albums: dict[str, dict[str, Any]] = {}  # CPLAlbum records, by name
        # Fields iCloud leaves out of album records, in replies and listings alike.
        self.album_fields_omitted: set[str] = set()
        self.on_album_create = lambda: None  # e.g. another device makes an album meanwhile
        self.album_create_lost = False  # the reply comes back, but the album never lists
        self.album_create_error = ""  # a serverErrorCode for the create
        self.zones_list_refused: set[str] = set()  # databases that answer zones/list 401
        session = real_session(cookie_dir, FakeTransport(self.answer))
        self.photos = SimpleNamespace(
            session=session, service_endpoint="https://ck.invalid/private", params={}, _shared_library=None,
            _private_client=PhotosCloudKitClient(base_url="https://ck.invalid/private", session=session,
                                                 base_params={}),
            _shared_client=PhotosCloudKitClient(base_url="https://ck.invalid/shared", session=session,
                                                base_params={}))

    def answer(self, request: Any) -> tuple[int, bytes]:
        _, database, endpoint = urlsplit(str(request.url)).path.split("/", 2)
        body = json.loads(request.body or b"{}")
        self.requests.append((database, "/" + endpoint, body))
        if endpoint == "zones/list" and database in self.zones_list_refused:
            return 401, json.dumps({"serverErrorCode": "AUTHENTICATION_FAILED"}).encode()
        if endpoint == "zones/list":
            reply: dict[str, Any] = {"zones": self.private_zones if database == "private" else self.shared_zones}
        elif endpoint == "records/modify":
            # Accepted as sent, with the change tag CloudKit gives a saved record.
            records = []
            for op in body["operations"]:
                record = {**op["record"], "recordChangeTag": "tag-1"}
                if record["recordType"] == "CPLAlbum":
                    self.on_album_create()
                    if self.album_create_error:
                        record = {"recordName": record["recordName"], "serverErrorCode": self.album_create_error}
                    elif self.album_create_lost:
                        record = {**record, "fields": {}}
                    else:
                        record = self.add_album(record)
                records.append(record)
            reply = {"records": records}
        elif endpoint == "changes/zone":
            reply = {"zones": [{"zoneID": z["zoneID"], "syncToken": "tok-next", "moreComing": False, "records": []}
                               for z in body["zones"]]}
        elif endpoint == "records/lookup":
            # By name, as stored: never behind, unlike the album listing's index.
            reply = {"records": [self.albums.get(r["recordName"]) or {"recordName": r["recordName"],
                                                                       "serverErrorCode": "NOT_FOUND"}
                                 for r in body["records"]]}
        elif endpoint == "records/query":
            listing = body["query"]["recordType"] == "CPLAlbumByPositionLive"
            reply = {"records": list(self.albums.values()) if listing else []}
        else:
            return 404, b"{}"
        return 200, json.dumps(reply).encode()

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

    def sent(self, endpoint: str) -> list[tuple[str, dict[str, Any]]]:
        return [(db, body) for db, ep, body in self.requests if ep == endpoint]

    def album_listings(self) -> int:
        return sum(b["query"]["recordType"] == "CPLAlbumByPositionLive" for _, b in self.sent("/records/query"))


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


class NewAlbumThroughPyiCloudTests(unittest.TestCase):
    """The sidecar, signed in, with pyicloud's own library and client under it."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        root = Path(self._tmp.name)
        self.hosts = CloudKitHosts(str(root / "cookies"))
        self.root = root
        self.out = io.StringIO()
        self.err = io.StringIO()
        self.srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache", session_dir=root / "session",
                              out_stream=self.out, err_stream=self.err)
        self.addCleanup(self.srv.shutdown)
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.hosts.photos)
        self.srv._auth_ready.set()
        self.srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})

    def events(self, name: str) -> list[dict[str, Any]]:
        return [e for e in _parse_events(self.out) if e.get("event") == name]

    def test_a_refused_private_zones_list_ends_the_session_though_the_shared_one_answers(self) -> None:
        self.hosts.zones_list_refused = {"private"}
        self.srv._discover_after_sign_in(self.srv._api, self.srv._session_guard)
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertFalse(self.events("capabilities")[-1]["canAlbums"])
        # The shared database alone may refuse (no Shared Library to list): the account's
        # own library still opens.
        self.hosts.zones_list_refused = {"shared"}
        self.assertEqual(sorted(_discover_libraries(self.hosts.photos)), ["root", "shared:SharedSync-A"])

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
                self.out.seek(0)
                self.out.truncate()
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

    def test_a_catalog_synced_before_continues_from_its_token(self) -> None:
        # As an earlier sidecar left it: every per-zone key is the zone's name alone.
        db = self.srv.db
        db.upsert_zone_state("PrimarySync", sync_token="tok-stored", total_remote_count=0, initial_crawl_done=True,
                             media_kinds_backfilled=True)
        db.upsert_zone_state(server_mod.USER_ALBUMS_SYNC_SENTINEL, sync_token=None, total_remote_count=0,
                             initial_crawl_done=True)
        self.hosts.private_zones = self.hosts.private_zones[:1]
        self.hosts.shared_zones = []
        self.srv._run_sync("incremental")
        ((database, body),) = self.hosts.sent("/changes/zone")
        self.assertEqual(database, "private")
        (zone,) = body["zones"]
        self.assertEqual((zone["zoneID"]["zoneName"], zone["syncToken"]), ("PrimarySync", "tok-stored"))
        # Changes only: no photo is listed (or downloaded) again.
        crawls = [b for _, b in self.hosts.sent("/records/query")
                  if b.get("query", {}).get("recordType", "").startswith("CPLAssetAndMaster")]
        self.assertEqual(crawls, [])
        state = db.get_zone_state("PrimarySync")
        self.assertEqual((state.sync_token, state.initial_crawl_done), ("tok-next", True))


if __name__ == "__main__":
    unittest.main()
