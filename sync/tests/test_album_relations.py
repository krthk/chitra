"""Album members that only the Personal Library's change feed tells of (offline only).

The Personal Library's zone here is a change feed read a page at a time, each record with the times
iCloud saved it, as CloudKit gives them. The members in question are Shared Library photos: no album
listing shows those, so a relation the feed is not read back to is a photo missing from its album.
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

from chitra_sync.db import ALBUM_RELATIONS_ZONE_KEY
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
        self.clock = 1_700_000_000_000  # iCloud's, never this machine's
        self.records: dict[str, tuple[int, dict[str, Any]]] = {}  # by name: (change number, record), in feed order
        self.saved = 0
        self.positions: list[str | None] = []  # the token of each page of relations asked for
        self.stale_tokens: set[str] = set()
        self.drop_after: int | None = None  # relations pages before the connection drops
        for n in range(STAND_INS):
            self.save(f"X{n}", "CPLAsset", isSparsePrivateRecord=1)

    def save(self, name: str, kind: str, **values: Any) -> None:
        self.clock += 1000
        self.saved += 1
        old = self.records.pop(name, None)
        times = {"modified": {"timestamp": self.clock, "userRecordName": "_u", "deviceID": "1"}}
        times["created"] = old[1]["created"] if old else times["modified"]
        self.records[name] = (self.saved, {
            "recordName": name, "recordType": kind, "recordChangeTag": str(self.saved), "deleted": False,
            "fields": {k: {"type": "INT64" if isinstance(v, int) else "ENCRYPTED_BYTES" if k.endswith("Enc") else "STRING",
                           "value": v} for k, v in values.items()}, **times})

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
        self.addCleanup(lambda: self.srv.shutdown())
        self.sync()
        self.assertEqual(self.members(), {"OLD": ["P0", "S0"]})
        self.assertEqual(self.positions()[0], None)
        self.assertGreater(len(self.icloud.positions), 4)
        self.icloud.positions.clear()

    def start(self) -> None:
        self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                              session_dir=self.root / "session", out_stream=io.StringIO(), err_stream=self.log)
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.icloud.photos)
        self.srv._auth_ready.set()
        self.srv._downloader.queue_fetches = lambda **_: None

    def sync(self, mode: str = "incremental") -> None:
        self.srv._run_sync(mode)
        self.assertNotIn("Album member sync failed", self.log.getvalue())

    def positions(self) -> list[str | None]:
        return self.icloud.positions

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


if __name__ == "__main__":
    unittest.main()
