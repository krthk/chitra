"""What a sync asks iCloud about albums, and when (#640). The sidecar runs with pyicloud's own
libraries and session over fake hosts: CloudKit and the Shared Albums host."""

from __future__ import annotations

import collections
import io
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any

from chitra_sync import server as server_mod
from chitra_sync.server import SyncServer
from test_server import _parse_events
from test_shared_album_add import Hosts

GUARD_SEC = 10.0  # against a hang, not a timing assertion
LISTING = "webgetalbumslist"
ALBUM_LISTING = "CPLAlbumByPositionLive"


class _SeenWaiting(threading.Condition):
    """A Condition that says when a thread starts to wait on it."""

    def __init__(self) -> None:
        super().__init__()
        self.waiting = threading.Event()

    def wait(self, timeout: float | None = None) -> bool:
        self.waiting.set()
        return super().wait(timeout)


class AlbumRequestTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        # A Shared Library account: the personal zone, its Shared Library and one shared with it.
        self.hosts = Hosts(str(self.root / "cookies"))
        self.hosts.photos_in = {"PrimarySync": ["P1", "P2"]}
        self.hosts.album("TRIP", "Trip")
        self.hosts.member("P1", "TRIP")
        self.hosts.stream("MINE")
        self.hosts.streams["MINE"]["posts"] = ["S1.jpg"]
        self.out, self.err = io.StringIO(), io.StringIO()
        self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                              session_dir=self.root / "session", out_stream=self.out, err_stream=self.err)
        self.addCleanup(self.srv.shutdown)
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.hosts.photos)
        self.srv._auth_ready.set()
        self.srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": False})

    # --- Helpers ---------------------------------------------------------------------------

    def forget(self) -> None:
        self.hosts.shared.clear()
        self.hosts.requests.clear()
        self.out.seek(0)
        self.out.truncate()

    def sent(self) -> list[str]:
        """Each CloudKit request in order, by what it asks for."""
        kinds = []
        for database, endpoint, body in self.hosts.requests:
            if endpoint == "/records/query":
                kinds.append(body["query"]["recordType"])
            elif endpoint == "/changes/zone":
                kinds += ["relations" if "containerId" in zone.get("desiredKeys", ()) else
                          f"changes {zone['zoneID']['zoneName']}" for zone in body["zones"]]
            else:
                kinds.append(f"{database} {endpoint}")
        return kinds

    def albums(self, source: str) -> dict[str, list[str]]:
        with self.srv.db._lock:
            conn = self.srv.db._conn
            return {album_id: [m[0] for m in conn.execute(
                "SELECT asset_id FROM album_assets WHERE source_id = ? AND album_id = ? ORDER BY asset_id",
                (source, album_id))]
                for (album_id,) in conn.execute(
                    "SELECT album_id FROM albums WHERE source_id = ? AND is_deleted = 0", (source,))}

    def members_done(self) -> bool:
        state = self.srv.db.get_zone_state(server_mod.USER_ALBUMS_SYNC_SENTINEL)
        return bool(state and state.initial_crawl_done)

    def first_sync(self) -> None:
        self.srv._run_sync("incremental")
        self.assertEqual(self.albums("icloud"), {"TRIP": ["P1"]})
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"]})
        self.assertTrue(self.members_done())
        self.forget()

    def listing_threads(self) -> list[threading.Thread]:
        return [t for t in threading.enumerate() if t.name == "chitra-shared-albums"]

    # --- A sync with nothing new -----------------------------------------------------------

    def test_a_sync_with_nothing_new_asks_for_albums_no_more_than_it_must(self) -> None:
        self.first_sync()
        self.srv._run_sync("incremental")
        self.assertEqual(collections.Counter(self.sent()), collections.Counter({
            "private /zones/list": 1, "shared /zones/list": 1,  # the libraries, as every sync opens them
            "changes PrimarySync": 1, "changes SharedSync-A": 1, "changes SharedSync-B": 1}))
        self.assertEqual(self.hosts.endpoints(), [LISTING])  # and no Shared Album's photos
        self.assertEqual(self.albums("icloud"), {"TRIP": ["P1"]})
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"]})

    def test_the_shared_albums_listing_is_answered_while_the_photos_are_read(self) -> None:
        self.first_sync()
        listing_sent, photos_asked = threading.Event(), threading.Event()
        missed: list[str] = []

        def photos(endpoint: str, _body: Any) -> None:
            if endpoint == "changes/zone" and not photos_asked.is_set():
                photos_asked.set()
                if not listing_sent.wait(GUARD_SEC):
                    missed.append("the listing was not sent before the photos were read")

        def listing(_body: Any) -> None:
            listing_sent.set()
            if not photos_asked.wait(GUARD_SEC):
                missed.append("the photos were not read while the listing was out")

        self.hosts.on_answered = photos
        self.hosts.on[LISTING] = listing
        self.srv._run_sync("incremental")
        self.assertEqual(missed, [])
        self.assertEqual(self.hosts.endpoints(), [LISTING])
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"]})

    # --- A listing that fails, and a stop ----------------------------------------------------

    def test_a_failed_listing_skips_the_shared_albums_and_the_photos_still_sync(self) -> None:
        self.first_sync()
        self.hosts.stream("NEW")
        self.hosts.on[LISTING] = lambda _: (500, {})
        self.hosts.zone_changes = [{"recordName": "TRIP", "recordType": "CPLAlbum", "recordChangeTag": "2",
                                    "fields": {}}]
        self.srv._run_sync("incremental")
        self.assertIn("Shared Albums listing failed", self.err.getvalue())
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"]})  # kept as they were
        self.assertIn(ALBUM_LISTING, self.sent())  # the user albums still sync
        self.assertTrue(self.members_done())
        self.assertFalse([e for e in _parse_events(self.out) if e.get("event") == "auth_state"])

        self.hosts.on.clear()  # the next sync lists them again
        self.srv._run_sync("incremental")
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"], "NEW": []})

    def test_a_listing_refused_ends_the_session(self) -> None:
        self.first_sync()
        self.hosts.stream("NEW")
        self.hosts.on[LISTING] = lambda _: (401, {})
        self.srv._run_sync("incremental")
        self.assertEqual([e["state"] for e in _parse_events(self.out) if e.get("event") == "auth_state"],
                         ["session_expired"])
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"]})
        self.assertEqual(self.hosts.endpoints(), [LISTING])  # nothing more is asked of the refused session

    def test_a_stop_while_the_listing_is_out_ends_the_sync_without_it(self) -> None:
        self.first_sync()
        self.srv._listing_cond = waits = _SeenWaiting()
        listing_sent, answer = threading.Event(), threading.Event()
        self.hosts.stream("NEW")
        def first_listing(_body: Any) -> Any:
            """Answers only once let, and then that every album is gone; the next ones as usual."""
            del self.hosts.on[LISTING]
            listing_sent.set()
            answer.wait(GUARD_SEC)
            return 200, {"albums": []}

        self.hosts.on[LISTING] = first_listing
        self.addCleanup(answer.set)
        sync = threading.Thread(target=self.srv._run_sync, args=("incremental",), daemon=True)
        sync.start()
        self.assertTrue(listing_sent.wait(GUARD_SEC))
        self.assertTrue(waits.waiting.wait(GUARD_SEC))  # the sync waits for the listing
        self.srv._sync_cancel.set()
        sync.join(GUARD_SEC)
        self.assertFalse(sync.is_alive())
        self.assertFalse(answer.is_set())  # it didn't wait for the answer
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"]})

        # The next sync sends its own listing, and is not held up by the one still out.
        self.srv._sync_cancel.clear()
        self.srv._run_sync("incremental")
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"], "NEW": []})
        answer.set()  # the old listing's answer comes, and nothing takes it
        for thread in self.listing_threads():
            thread.join(GUARD_SEC)
        self.assertEqual(self.albums("icloud_shared"), {"MINE": ["S_S1.jpg"], "NEW": []})

    # --- The user albums ---------------------------------------------------------------------

    def test_a_first_sync_lists_the_albums_before_the_photos(self) -> None:
        self.srv._run_sync("incremental")
        sent = self.sent()
        self.assertLess(sent.index(ALBUM_LISTING), sent.index("CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"))
        self.assertEqual(self.albums("icloud"), {"TRIP": ["P1"]})
        self.assertTrue(self.members_done())

    def test_members_owed_on_a_crawled_catalog_are_read_after_the_photos(self) -> None:
        self.first_sync()
        # A relations read that failed leaves the members owed (#667); meanwhile P2 joined the album.
        self.srv.db.upsert_zone_state(server_mod.USER_ALBUMS_SYNC_SENTINEL, sync_token=None,
                                      total_remote_count=0, initial_crawl_done=False)
        self.srv.db.upsert_zone_state(server_mod.ALBUM_RELATIONS_ZONE_KEY, sync_token=None,
                                      total_remote_count=0, initial_crawl_done=False)
        self.hosts.member("P2", "TRIP")
        self.hosts.relations = [self.hosts.members["P2-IN-TRIP"]]
        self.srv._run_sync("incremental")
        sent = self.sent()
        self.assertLess(sent.index("changes PrimarySync"), sent.index(ALBUM_LISTING))
        self.assertEqual(sent.count(ALBUM_LISTING), 1)
        self.assertTrue(self.members_done())
        self.assertEqual(self.albums("icloud"), {"TRIP": ["P1", "P2"]})


if __name__ == "__main__":
    unittest.main()
