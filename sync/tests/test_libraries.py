"""Opening the iCloud libraries (#258): pyicloud's real PhotoLibrary and CloudKit client,
with only the transport fake.

The New Album tests elsewhere stand in for the library, so pyicloud's own checks never ran
there and a zone id pyicloud refuses went unnoticed. These run them.
"""

import io
import json
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
from typing import Any
import unittest
from urllib.parse import urlsplit

from fake_cloudkit import FakeTransport, real_session
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.service import PhotoLibrary

from chitra_sync import server as server_mod
from chitra_sync.probe import _discover_libraries
from chitra_sync.server import SyncServer
from test_server import _parse_events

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
        if endpoint == "zones/list":
            reply: dict[str, Any] = {"zones": self.private_zones if database == "private" else self.shared_zones}
        elif endpoint == "records/modify":
            # Accepted as sent, with the change tag CloudKit gives a saved record.
            reply = {"records": [{**op["record"], "recordChangeTag": "tag-1"} for op in body["operations"]]}
        elif endpoint == "changes/zone":
            reply = {"zones": [{"zoneID": z["zoneID"], "syncToken": "tok-next", "moreComing": False, "records": []}
                               for z in body["zones"]]}
        elif endpoint == "records/query":
            reply = {"records": []}
        else:
            return 404, b"{}"
        return 200, json.dumps(reply).encode()

    def sent(self, endpoint: str) -> list[tuple[str, dict[str, Any]]]:
        return [(db, body) for db, ep, body in self.requests if ep == endpoint]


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
        self.out = io.StringIO()
        self.srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache", session_dir=root / "session",
                              out_stream=self.out, err_stream=io.StringIO())
        self.addCleanup(self.srv.shutdown)
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.hosts.photos)
        self.srv._auth_ready.set()
        self.srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})

    def events(self, name: str) -> list[dict[str, Any]]:
        return [e for e in _parse_events(self.out) if e.get("event") == name]

    def test_new_album_is_offered_and_created_in_the_personal_library(self) -> None:
        self.assertFalse(self.events("capabilities")[-1]["canAlbums"])  # not opened yet
        self.srv._ensure_libraries()
        self.assertTrue(self.events("capabilities")[-1]["canAlbums"])

        self.srv.handle_command({"cmd": "album_create", "id": 2, "title": "Trip"})
        deadline = time.monotonic() + 5  # a guard against a hang, not a timing assertion
        while not self.events("album_created") and time.monotonic() < deadline:
            time.sleep(0.01)
        (reply,) = self.events("album_created")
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
