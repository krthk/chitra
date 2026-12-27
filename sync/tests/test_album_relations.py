"""Where the album relations are read from after a new album is found (#823, offline only).

The Personal Library's zone here is a change feed read a page at a time. The members in question are
Shared Library photos: no album listing shows those, so a relation the feed is not read back to is a
photo missing from its album.
"""
from __future__ import annotations

import base64
import contextlib
import io
import json
import sqlite3
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

from chitra_sync import reading as reading_mod
from chitra_sync.db import ALBUM_RELATIONS_SEEN_KEY, ALBUM_RELATIONS_ZONE_KEY, AlbumMemberRow, SyncDatabase
from chitra_sync.server import SyncServer
from test_libraries import OWNER, CloudKitHosts, _zone

SHARED = "SharedSync-A"
PAGE = 10
STAND_INS = 45  # records of the Personal zone before any album: five pages with what follows


class Feed(CloudKitHosts):
    def __init__(self, cookie_dir: str) -> None:
        super().__init__(cookie_dir)
        self.private_zones = [_zone("PrimarySync", OWNER, "t0"), _zone(SHARED, OWNER, "t0")]
        self.shared_zones = []
        self.photos_in = {SHARED: [f"S{n}" for n in range(9)], "PrimarySync": ["P0"]}
        self.records: dict[str, tuple[int, dict[str, Any]]] = {}  # by name: (change number, record), in feed order
        self.saved = 0
        self.positions: list[str | None] = []  # the token of each page of relations asked for
        self.stale_tokens: set[str] = set()
        self.drop_after: int | None = None  # relations pages before the connection drops
        for n in range(STAND_INS):
            self.save(f"X{n}", "CPLAsset", isSparsePrivateRecord=1)

    def save(self, name: str, kind: str, **values: Any) -> None:
        self.saved += 1
        self.records.pop(name, None)
        self.records[name] = (self.saved, {
            "recordName": name, "recordType": kind, "recordChangeTag": str(self.saved), "deleted": False,
            "fields": {k: {"type": "INT64" if isinstance(v, int) else "ENCRYPTED_BYTES" if k.endswith("Enc") else "STRING",
                           "value": v} for k, v in values.items()}})

    def new_album(self, name: str, *photos: str, deleted: int = 0) -> None:
        self.save(name, "CPLAlbum", albumNameEnc=base64.b64encode(name.encode()).decode(), albumType=0,
                  isDeleted=deleted, position=1024)
        self.albums[name] = self.records[name][1]
        for photo in photos:
            self.join(photo, name)

    def join(self, photo: str, album: str) -> None:
        relation = f"{photo}-IN-{album}"
        self.save(relation, "CPLContainerRelation", itemId=photo, containerId=album, position=1024)
        self.members[relation] = self.records[relation][1]
        if photo.startswith("S"):
            self.unlisted_members.add(relation)

    def make_key(self, photo: str, album: str) -> None:
        self.save(f"{photo}-IN-{album}", "CPLContainerRelation", itemId=photo, containerId=album, position=2048,
                  isKeyAsset=1)

    def leave(self, photo: str, album: str) -> None:
        relation = f"{photo}-IN-{album}"
        self.saved += 1
        self.records.pop(relation)
        self.members.pop(relation)
        self.records[relation] = (self.saved, {"recordName": relation, "deleted": True})

    def answer(self, request: Any) -> Any:
        body = json.loads(request.body or b"{}")
        if not str(request.url).split("?")[0].endswith("changes/zone"):
            return super().answer(request)
        zone, = body["zones"]
        token = zone.get("syncToken")
        relations = "containerId" in zone.get("desiredKeys", ())
        if relations:
            if self.drop_after is not None:
                self.drop_after -= 1
                if self.drop_after < 0:
                    raise ConnectionError("dropped")
            self.positions.append(token)
            if token in self.stale_tokens:
                return 200, json.dumps({"zones": [{"zoneID": zone["zoneID"],
                                                   "serverErrorCode": "CHANGE_TOKEN_EXPIRED"}]}).encode()
        since = int((token or "t0")[1:])
        later = [] if zone["zoneID"]["zoneName"] == SHARED or zone.get("desiredRecordTypes") else [
            r for r in self.records.values() if r[0] > since]
        page = later[:PAGE]
        return 200, json.dumps({"zones": [{
            "zoneID": zone["zoneID"], "moreComing": len(later) > PAGE, "records": [r for _, r in page],
            "syncToken": f"t{page[-1][0] if page else max(since, self.saved)}"}]}).encode()


class AlbumRelationsTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.log = io.StringIO()
        self.icloud = Feed(tmp.name)
        self.icloud.new_album("OLD", "P0", "S0")
        self.start()
        self.sync()
        self.assertEqual(self.members(), {"OLD": ["P0", "S0"]})
        self.assertEqual(self.positions()[0], None)
        self.assertGreater(len(self.icloud.positions), 4)
        self.icloud.positions.clear()

    def start(self) -> None:
        self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                              session_dir=self.root / "session", out_stream=io.StringIO(), err_stream=self.log)
        self.addCleanup(self.srv.shutdown)  # each server's own: a test may start several
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.icloud.photos)
        self.srv._auth_ready.set()
        self.srv._downloader.queue_fetches = lambda **_: None

    def sync(self, mode: str = "incremental") -> None:
        self.srv._run_sync(mode)
        self.assertNotIn("Album member sync failed", self.log.getvalue())

    def interrupted_sync(self) -> None:
        """Stopped as soon as the album listing is stored, then a new process."""
        emit = self.srv._emit

        def stop(event: dict[str, Any], *clients: Any) -> None:
            emit(event, *clients)
            if event.get("event") == "albums_updated":
                self.srv._sync_cancel.set()

        with patch.object(self.srv, "_emit", stop):
            self.sync()
        self.assertEqual(self.icloud.positions, [])
        self.srv.shutdown()
        self.start()

    def positions(self) -> list[str | None]:
        return self.icloud.positions

    def saved_position(self) -> str | None:
        state = self.srv.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
        return state and state.sync_token

    def members(self) -> dict[str, list[str]]:
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            return {album: [r[0] for r in conn.execute(
                "SELECT asset_id FROM album_assets WHERE album_id = ? ORDER BY asset_id", (album,))]
                for (album,) in conn.execute("SELECT album_id FROM albums WHERE is_deleted = 0 ORDER BY album_id")}

    def assert_nothing_missed(self) -> None:
        """The members and what the sidebar shows of them are what reading the feed from its start gives."""
        def shown() -> list[Any]:
            with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
                return [conn.execute(sql).fetchall() for sql in (
                    "SELECT album_id, asset_id, position, added_epoch_ms, is_key_asset FROM album_assets ORDER BY 1, 2",
                    "SELECT album_id, title, item_count, cover_asset_id, is_deleted FROM albums ORDER BY 1")]
        found = shown()
        with self.srv.db._write() as cur:
            cur.execute("DELETE FROM sync_zones WHERE zone_name = ?", (ALBUM_RELATIONS_ZONE_KEY,))
        self.sync()
        self.assertEqual(shown(), found)

    def assert_went_on_from(self, position: str | None) -> None:
        self.assertIsNotNone(position)
        self.assertEqual(self.positions(), [position])  # one page, from there

    def assert_started_over(self) -> None:
        self.assertIsNone(self.positions()[0])
        self.assertGreater(len(self.positions()), 4)

    # -- goes on

    def test_a_new_album_is_read_from_the_saved_position(self) -> None:
        for name in ("NEW", "NEWER"):  # the second after a position that itself came from going on
            position = self.saved_position()
            self.icloud.new_album(name, "P0", "S1", "S2")
            self.sync()
            self.assert_went_on_from(position)
            self.assertEqual(self.members()[name], ["P0", "S1", "S2"])
            self.positions().clear()
        self.assert_nothing_missed()

    def test_several_new_albums_and_changes_to_an_old_one(self) -> None:
        position = self.saved_position()
        self.icloud.new_album("NEW", "S1")
        self.icloud.leave("S0", "OLD")
        self.icloud.join("S3", "OLD")
        self.icloud.new_album("NEW2", "S2", "S1")
        self.sync()
        self.assert_went_on_from(position)
        self.assertEqual(self.members(), {"NEW": ["S1"], "NEW2": ["S1", "S2"], "OLD": ["P0", "S3"]})
        self.assert_nothing_missed()

    def test_an_album_read_again_keeps_the_cover_chosen_for_it(self) -> None:
        """Its listing doesn't say which photo that is, and the relation that does doesn't come again."""
        self.icloud.make_key("P0", "OLD")
        self.sync()
        self.icloud.join("S3", "OLD")
        self.sync()
        self.assertEqual(self.members()["OLD"], ["P0", "S0", "S3"])
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            self.assertEqual(conn.execute("SELECT cover_asset_id FROM albums").fetchall(), [("P0",)])
        self.assert_nothing_missed()

    def test_interrupted_between_the_listing_and_the_relations(self) -> None:
        position = self.saved_position()
        self.icloud.new_album("NEW", "S1")
        self.interrupted_sync()
        # The album is known from here on, so nothing but this says that its members are owed.
        self.assertFalse(self.srv.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY).initial_crawl_done)
        self.sync()
        self.assert_went_on_from(position)
        self.assertEqual(self.members()["NEW"], ["S1"])
        self.assert_nothing_missed()

    def test_first_seen_after_syncs_that_could_not_list_the_albums(self) -> None:
        position = self.saved_position()
        self.icloud.album_listing_error = (503, {"serverErrorCode": "TRY_AGAIN_LATER"})
        self.icloud.new_album("NEW", "S1")
        self.sync()
        self.icloud.join("S2", "NEW")
        self.sync()
        self.assertEqual((self.positions(), self.saved_position()), ([], position))
        self.icloud.album_listing_error = None
        self.sync()
        self.assert_went_on_from(position)
        self.assertEqual(self.members()["NEW"], ["S1", "S2"])
        self.assert_nothing_missed()

    def test_a_connection_dropped_during_the_read(self) -> None:
        """What was read before the drop is kept, and the next sync goes on after it."""
        for flush_every in (1, 50):
            with self.subTest(flush_every=flush_every), \
                    patch.object(reading_mod, "ALBUM_RELATIONS_FLUSH_PAGES", flush_every):
                name = f"NEW{flush_every}"
                position = self.saved_position()
                self.icloud.new_album(name, "S1")
                for n in range(3 * PAGE):
                    self.icloud.save(f"X{n}", "CPLAsset", isSparsePrivateRecord=1)
                self.icloud.join("S2", name)
                self.icloud.drop_after = 2
                self.sync()
                self.assertEqual(self.positions()[0], position)
                self.icloud.drop_after = None
                self.positions().clear()
                position = self.saved_position()
                self.icloud.new_album(name + "-NEXT", "S3")  # found with the read half done
                self.sync()
                self.assertEqual(self.positions()[0], position)
                self.assertEqual((self.members()[name], self.members()[name + "-NEXT"]), (["S1", "S2"], ["S3"]))
                self.assert_nothing_missed()
                self.positions().clear()

    def test_after_a_stale_token_or_a_full_sync(self) -> None:
        """Both read from the start, so what was seen is found out anew: GONE has no photo by then."""
        for how in ("stale", "full"):
            with self.subTest(how):
                self.setUp()
                self.icloud.join("S1", "GONE")
                self.sync()
                self.assertEqual(self.srv.db.album_relations_seen(), {"GONE", "OLD"})
                self.icloud.leave("S1", "GONE")
                self.icloud.join("S3", "OLD")
                if how == "stale":
                    self.icloud.stale_tokens.add(self.saved_position())
                self.sync("full" if how == "full" else "incremental")
                self.assertEqual(self.srv.db.album_relations_seen(), {"OLD"})
                self.positions().clear()
                position = self.saved_position()
                self.icloud.new_album("NEW", "S1")
                self.sync()
                self.assert_went_on_from(position)
                self.assertEqual(self.members(), {"NEW": ["S1"], "OLD": ["P0", "S0", "S3"]})

    def test_an_older_album_goes_on_if_none_of_its_photos_was_passed_over(self) -> None:
        self.icloud.new_album("LATE")
        self.icloud.unlisted.add("LATE")
        self.sync()
        self.icloud.unlisted.clear()
        self.positions().clear()
        position = self.saved_position()
        self.icloud.join("S1", "LATE")
        self.sync()
        self.assert_went_on_from(position)
        self.assertEqual(self.members()["LATE"], ["S1"])
        self.assert_nothing_missed()

    def test_a_photo_not_in_the_catalog_yet_is_a_member_all_the_same(self) -> None:
        position = self.saved_position()
        self.icloud.join("S-unseen", "OLD")
        self.sync()
        self.assert_went_on_from(position)
        self.assertEqual(self.members()["OLD"], ["P0", "S-unseen", "S0"])

    def test_an_album_made_here_while_the_relations_are_read(self) -> None:
        """Another device puts a photo in it before the read is over: the read had no such album when it
        began, and the next sync's listing finds none new."""
        for n in range(2 * PAGE):
            self.icloud.save(f"X{n}", "CPLAsset", isSparsePrivateRecord=1)
        self.icloud.join("S3", "OLD")

        def made_here(endpoint: str, body: dict[str, Any]) -> None:
            if endpoint.endswith("changes/zone") and "containerId" in body["zones"][0].get("desiredKeys", ()):
                self.icloud.on_answered = lambda *_: None
                self.icloud.new_album("MINE")
                self.srv.db.add_created_album("MINE", "Mine")
                self.icloud.join("S1", "MINE")

        self.icloud.on_answered = made_here
        self.sync()
        self.assertGreater(len(self.positions()), 1)
        self.sync()
        self.assertEqual(self.members()["MINE"], ["S1"])
        self.assert_nothing_missed()

    def test_an_album_made_here_that_the_catalog_takes_after_the_read_passed_its_relation(self) -> None:
        """iCloud has the album before the catalog does, so another device's relation can come first. The
        catalog takes it on the same page, after a save the read goes on from, or after the read; then
        also when the albums seen behind the position aren't known (a read by an older Chitra)."""
        for when in ("same page", "after a save", "after the read", "after a read, albums seen unknown"):
            with self.subTest(when), patch.object(reading_mod, "ALBUM_RELATIONS_FLUSH_PAGES",
                                                  50 if when == "same page" else 1):
                self.setUp()
                self.icloud.new_album("MINE", "S1")  # on the first page from the position
                self.icloud.unlisted.add("MINE")  # and not in this sync's listing
                for n in range(2 * PAGE):
                    self.icloud.save(f"X{n}", "CPLAsset", isSparsePrivateRecord=1)
                let_back_in = self.srv._let_back_in

                def taken(*args: Any) -> None:  # once a page's relations are read
                    if len(self.positions()) == {"same page": 1, "after a save": 2}.get(when):
                        self.srv.db.add_created_album("MINE", "Mine")
                    let_back_in(*args)

                with patch.object(self.srv, "_let_back_in", taken):
                    self.sync()
                self.assertGreaterEqual(len(self.positions()), 2)  # past the relation; after a save, it stops there
                if when == "after a read, albums seen unknown":
                    with self.srv.db._write() as cur:
                        cur.execute("DELETE FROM sync_zones WHERE zone_name = ?", (ALBUM_RELATIONS_SEEN_KEY,))
                if when in ("after the read", "after a read, albums seen unknown"):
                    self.srv.db.add_created_album("MINE", "Mine")
                self.icloud.unlisted.clear()
                self.icloud.join("S3", "OLD")
                self.sync()
                self.assertEqual(self.members()["MINE"], ["S1"])
                self.assert_nothing_missed()

    # -- starts over

    def late_album(self) -> None:
        """An album whose relations were passed over because the listing didn't show it yet."""
        self.icloud.new_album("LATE", "S1", "S2")
        self.icloud.unlisted.add("LATE")
        self.sync()
        self.assertNotIn("LATE", self.members())
        self.icloud.unlisted.clear()
        self.positions().clear()

    def test_an_album_from_before_the_position_starts_over(self) -> None:
        for alone in (True, False):
            with self.subTest(alone=alone):
                self.setUp()
                self.late_album()
                if alone:
                    self.icloud.join("S3", "OLD")
                else:
                    self.icloud.new_album("NEW", "S4")
                self.interrupted_sync()
                self.sync()
                self.assert_started_over()
                self.assertEqual(self.members()["LATE"], ["S1", "S2"])
                self.assert_nothing_missed()

    def test_a_restored_album_starts_over(self) -> None:
        self.icloud.new_album("BACK", "S1")
        self.sync()
        self.icloud.albums["BACK"]["fields"]["isDeleted"]["value"] = 1
        self.icloud.join("S3", "OLD")
        self.sync()
        self.assertNotIn("BACK", self.members())
        self.icloud.new_album("BACK")  # its relations stay where they were in the feed
        self.positions().clear()
        self.sync()
        self.assert_started_over()
        self.assertEqual(self.members()["BACK"], ["S1"])
        self.assert_nothing_missed()

    def test_a_relation_read_before_its_album_was_ever_there(self) -> None:
        """A device that saves the relation first: nothing in iCloud's times would tell."""
        self.icloud.join("S1", "EARLY")
        self.icloud.join("S3", "OLD")
        self.sync()
        self.positions().clear()
        self.icloud.new_album("EARLY", "S2")
        self.sync()
        self.assert_started_over()
        self.assertEqual(self.members()["EARLY"], ["S1", "S2"])
        self.assert_nothing_missed()

    def test_the_albums_seen_stay_known_over_later_syncs(self) -> None:
        self.late_album()
        self.icloud.unlisted.add("LATE")
        for change in (lambda: self.icloud.leave("S0", "OLD"), lambda: self.icloud.new_album("NEW", "S4")):
            change()
            self.sync()
        self.icloud.unlisted.clear()
        self.positions().clear()
        self.icloud.join("S3", "OLD")
        self.sync()
        self.assert_started_over()
        self.assertEqual(self.members(), {"LATE": ["S1", "S2"], "NEW": ["S4"], "OLD": ["P0", "S3"]})

    def test_an_album_passed_over_just_before_the_connection_drops(self) -> None:
        for flush_every in (1, 50):  # stored by a flush on the way, or by the one after the drop
            with self.subTest(flush_every=flush_every), \
                    patch.object(reading_mod, "ALBUM_RELATIONS_FLUSH_PAGES", flush_every):
                self.setUp()
                position = self.saved_position()
                self.icloud.new_album("LATE", "S1")
                self.icloud.unlisted.add("LATE")
                self.icloud.join("S3", "OLD")
                for n in range(2 * PAGE):
                    self.icloud.save(f"X{n}", "CPLAsset", isSparsePrivateRecord=1)
                self.icloud.drop_after = 1
                self.sync()
                self.assertNotEqual(self.saved_position(), position)
                self.icloud.drop_after = None
                self.icloud.unlisted.clear()
                self.positions().clear()
                self.sync()
                self.assert_started_over()
                self.assertEqual(self.members()["LATE"], ["S1"])
                self.assert_nothing_missed()

    def test_the_position_never_moves_without_the_albums_seen(self) -> None:
        position = self.saved_position()
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            for when in ("INSERT", "UPDATE"):
                conn.execute(f"CREATE TRIGGER no_{when} BEFORE {when} ON sync_zones"
                             f" WHEN NEW.zone_name = '{ALBUM_RELATIONS_SEEN_KEY}' AND NEW.sync_token LIKE '%LATE%'"
                             " BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END")
            self.late_album()
            self.assertEqual(self.saved_position(), position)
            self.assertNotIn("LATE", self.srv.db.album_relations_seen())
            conn.execute("DROP TRIGGER no_INSERT")
            conn.execute("DROP TRIGGER no_UPDATE")
        self.sync()
        self.assertEqual(self.members()["LATE"], ["S1", "S2"])
        self.assert_nothing_missed()

    def test_an_album_whose_row_is_gone_starts_over(self) -> None:
        """Its relations were read while the catalog had it, and went with it."""
        with self.srv.db._write() as cur:
            cur.execute("DELETE FROM album_assets WHERE album_id = 'OLD'")
            cur.execute("DELETE FROM albums WHERE album_id = 'OLD'")
        self.icloud.new_album("NEW", "S1")
        self.sync()
        self.assert_started_over()
        self.assertEqual(self.members(), {"NEW": ["S1"], "OLD": ["P0", "S0"]})
        self.assert_nothing_missed()

    def test_an_entry_icloud_could_not_give_makes_the_albums_seen_unknown(self) -> None:
        """It may be any album's relation. Reading from the start makes them known again."""
        self.icloud.join("S3", "OLD")
        self.icloud.records["broken"] = (self.icloud.saved, {"recordName": "broken", "serverErrorCode": "INTERNAL_ERROR"})
        self.sync()
        self.icloud.records.pop("broken")
        self.icloud.join("S4", "OLD")  # later pages without one say nothing of it
        self.sync()
        self.assertIsNone(self.srv.db.album_relations_seen())
        self.positions().clear()
        self.icloud.new_album("NEW", "S1")
        self.sync()
        self.assert_started_over()
        self.assertEqual(self.srv.db.album_relations_seen(), {"NEW", "OLD"})

    def test_a_relation_of_no_known_album_makes_the_albums_seen_unknown(self) -> None:
        self.icloud.save("unreadable", "CPLContainerRelation", itemId="S3")
        self.sync()
        self.assertIsNone(self.srv.db.album_relations_seen())

    def test_an_error_on_reading_again_drops_the_albums_seen_before(self) -> None:
        """Also when the read ends at the token that they were stored for."""
        position = self.saved_position()
        self.assertIsNotNone(self.srv.db.album_relations_seen())
        self.icloud.stale_tokens.add(position)
        self.icloud.new_album("EMPTY")  # gives the sync a reason to read them
        # Both among the older entries, so that the feed ends where it did.
        self.icloud.saved -= 1
        self.icloud.records["EMPTY"] = (1, self.icloud.albums["EMPTY"])
        self.icloud.records["broken"] = (1, {"recordName": "broken", "serverErrorCode": "INTERNAL_ERROR"})
        self.icloud.records = dict(sorted(self.icloud.records.items(), key=lambda entry: entry[1][0]))
        self.sync()
        self.assertIn(None, self.positions())
        self.assertEqual(self.saved_position(), position)
        self.assertIsNone(self.srv.db.album_relations_seen())

    def test_a_position_from_an_older_chitra_starts_over(self) -> None:
        for older in ("moved it", "stored it first"):
            with self.subTest(older):
                self.setUp()
                self.late_album()
                position = self.saved_position()
                with self.srv.db._write() as cur:
                    if older == "stored it first":
                        cur.execute("DELETE FROM sync_zones WHERE zone_name = ?", (ALBUM_RELATIONS_SEEN_KEY,))
                self.icloud.join("S3", "OLD")
                if older == "moved it":  # past a relation of a second album it passes over
                    self.icloud.new_album("LATER", "S4")
                    self.icloud.unlisted |= {"LATE", "LATER"}
                    self.srv.db.upsert_zone_state(ALBUM_RELATIONS_ZONE_KEY, sync_token=f"t{self.icloud.saved}",
                                                  total_remote_count=1, initial_crawl_done=True)
                    self.assertNotEqual(self.saved_position(), position)
                    self.icloud.unlisted = {"LATE"}
                self.assertIsNone(self.srv.db.album_relations_seen())
                self.sync()
                self.assert_started_over()
                self.assert_nothing_missed()

    def test_clearing_the_library_forgets_the_albums_seen(self) -> None:
        self.srv.db.clear_icloud_library()
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            self.assertEqual(conn.execute("SELECT zone_name FROM sync_zones").fetchall(), [])
        self.icloud.new_album("NEW", "S1")
        self.sync()
        self.assert_started_over()
        self.assertEqual(self.members(), {"NEW": ["S1"], "OLD": ["P0", "S0"]})


class MembersReadAgainTests(unittest.TestCase):
    """What an album's listing changes of the members whose relations were read (replace_album_members)."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.db = SyncDatabase(Path(tmp.name) / "catalog.db")
        self.addCleanup(self.db.close)
        self.db.claim_library("", "synthetic")

    def listing(self, *members: AlbumMemberRow) -> None:
        self.db.replace_album_members("icloud", "A", members, only_replace_zone="PrimarySync")

    def member(self, asset_id: str) -> tuple[int, ...] | None:
        with self.db._lock:
            row = self.db._conn.execute("SELECT position, added_epoch_ms, is_key_asset, awaiting_listing, can_remove"
                                        " FROM album_assets WHERE asset_id = ?", (asset_id,)).fetchone()
        return row and tuple(row)

    def test_a_photo_added_here_keeps_its_relation_once_the_listing_shows_it(self) -> None:
        self.db.add_album_members("A", ["cover", "added"])
        self.db.merge_album_relations(
            "icloud", [("A", AlbumMemberRow("cover", position=2048, added_epoch_ms=500, is_key_asset=True))])
        added = self.member("added")
        self.listing(AlbumMemberRow("other"))  # it lags: both stay, and still await it
        self.assertEqual(self.member("cover"), (2048, 500, 1, 1, 0))
        self.assertEqual(self.member("added"), added)
        self.listing(AlbumMemberRow("other"), AlbumMemberRow("cover", position=1, added_epoch_ms=9))
        self.assertEqual(self.member("cover"), (2048, 500, 1, 0, 0))
        self.assertEqual(self.member("added"), added)
        self.assertEqual(self.db.members_awaiting_listing(), [])  # "added" has no row among the photos
        with self.db._write() as cur:
            cur.execute("INSERT INTO assets (source_id, asset_id, zone_name) VALUES ('icloud', 'cover', 'PrimarySync')")
        self.listing(AlbumMemberRow("other"))
        self.assertIsNone(self.member("cover"))  # awaited no more, so the listing decides

    def test_a_time_the_relation_did_not_have_comes_from_the_listing(self) -> None:
        self.db.merge_album_relations("icloud", [("A", AlbumMemberRow("timeless", position=7, is_key_asset=True)),
                                                 ("A", AlbumMemberRow("timed", position=8, added_epoch_ms=500))])
        self.listing(AlbumMemberRow("timeless", added_epoch_ms=900), AlbumMemberRow("timed", added_epoch_ms=900))
        self.assertEqual(self.member("timeless"), (7, 900, 1, 0, 0))
        self.assertEqual(self.member("timed"), (8, 500, 0, 0, 0))

    def test_a_member_whose_photo_is_yet_to_come_stays(self) -> None:
        """A Shared Library photo whose crawl isn't there yet: no listing shows it, and its relation doesn't come again."""
        self.db.merge_album_relations("icloud", [("A", AlbumMemberRow(aid, position=7)) for aid in ("S1", "S2", "P1", "P2")])
        with self.db._write() as cur:
            cur.executemany("INSERT INTO assets (source_id, asset_id, zone_name) VALUES ('icloud', ?, ?)",
                            [("S1", "SharedSync-1"), ("P1", "PrimarySync"), ("P2", "PrimarySync")])
        self.listing(AlbumMemberRow("P1"))
        self.assertEqual([aid for aid in ("S1", "S2", "P1", "P2") if self.member(aid)], ["S1", "S2", "P1"])

    def test_only_the_listed_members_are_read(self) -> None:
        """Not the Shared Library's, which no listing shows and which can be most of the album."""
        self.db.merge_album_relations("icloud", [("A", AlbumMemberRow(f"S{n}")) for n in range(5000)])
        with self.db._write() as cur:
            cur.executemany("INSERT INTO assets (source_id, asset_id, zone_name) VALUES ('icloud', ?, 'SharedSync-1')",
                            [(f"S{n}",) for n in range(5000)])
        own = [AlbumMemberRow(f"P{n}") for n in range(10)]
        self.listing(*own)

        def work(*members: AlbumMemberRow) -> tuple[int, int]:
            rows = steps = 0

            def row_read(cur: sqlite3.Cursor, row: tuple[Any, ...]) -> sqlite3.Row:
                nonlocal rows
                rows += 1
                return sqlite3.Row(cur, row)

            def stepped() -> int:
                nonlocal steps
                steps += 10
                return 0

            def count(row_factory: Any, progress: Any) -> None:
                with self.db._lock:
                    self.db._conn.row_factory = row_factory
                    self.db._conn.set_progress_handler(progress, 10)

            count(row_read, stepped)
            self.listing(*members)
            count(sqlite3.Row, None)
            return rows, steps

        read, with_own = work(*own)
        self.assertGreaterEqual(read, 10)
        self.assertLess(read, 30)  # handed to Python
        # SQLite finds them by key: what they add doesn't grow with the album.
        self.assertLess(with_own - work()[1], 5000)


if __name__ == "__main__":
    unittest.main()
