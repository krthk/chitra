"""Reading the album relations on from the saved position against reading them from the start (#823).

Two sync servers read one fake iCloud: the one under test keeps its position as a user's would, and
through random, seeded sequences of what other devices do and of what goes wrong on the way (dropped
connections, a killed process, a stop, an entry iCloud returns as an error, an expired position, an
older Chitra moving the position). The reference reads every relation from the feed's start in each
sync and never fails. After every sync in which the one under test read the relations to the end,
their albums' members (every column), counts and covers are the same; and whenever the one under test
knows which albums have a relation behind its position, every album with a live relation there is
among them. Offline only.
"""
from __future__ import annotations

import base64
import contextlib
import io
import json
import random
import sqlite3
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import patch

from chitra_sync import reading as reading_mod
from chitra_sync.db import ALBUM_RELATIONS_SEEN_KEY, ALBUM_RELATIONS_ZONE_KEY, SyncDatabase
from chitra_sync.server import SyncServer
from test_album_relations import PAGE, SHARED, Feed
from test_libraries import CloudKitHosts, _photo

SEEDS = range(8)  # 300 passed when it was written; widen it to look further
STEPS = 24


class Killed(BaseException):
    """The process ends here: nothing after it runs, nothing not yet committed is kept."""


class World(Feed):
    """The fake iCloud with a Shared Library zone whose photos can come after their relations, and
    hooks on the relation pages of the server under test."""

    def __init__(self, cookie_dir: str) -> None:
        super().__init__(cookie_dir)
        self.shared_records: dict[str, tuple[int, dict[str, Any]]] = {}  # the Shared Library zone's feed
        self.on_relations_page: Callable[[int, list[dict[str, Any]]], list[dict[str, Any]]] | None = None
        self.relation_pages = 0  # asked since the last reset
        self.last_relations_reply: tuple[str, bool] | None = None  # (token, moreComing)

    def save_raw(self, feed: dict[str, tuple[int, dict[str, Any]]], record: dict[str, Any]) -> None:
        self.saved += 1
        feed.pop(record["recordName"], None)
        feed[record["recordName"]] = (self.saved, record)

    def photo_arrives(self, name: str) -> None:
        zone = SHARED if name.startswith("S") else "PrimarySync"
        self.photos_in[zone].insert(0, name)  # for a crawl: the newest
        for record in _photo(name):
            self.save_raw(self.shared_records if zone == SHARED else self.records, record)
            self.assets_in.setdefault(zone, {})[record["recordName"]] = record

    def answer(self, request: Any) -> Any:
        body = json.loads(request.body or b"{}")
        if not str(request.url).split("?")[0].endswith("changes/zone"):
            return CloudKitHosts.answer(self, request)
        zone, = body["zones"]
        token = zone.get("syncToken")
        relations = "containerId" in zone.get("desiredKeys", ())
        n = self.relation_pages
        if relations:
            self.relation_pages += 1
            if self.relation_pages > 1000:
                raise Killed(f"read without end: {self.positions[-5:]}")
            self.positions.append(token)
            if token in self.stale_tokens:  # once: what a read from the start ends at is a new token
                self.stale_tokens.discard(token)
                return 200, json.dumps({"zones": [{"zoneID": zone["zoneID"],
                                                   "serverErrorCode": "CHANGE_TOKEN_EXPIRED"}]}).encode()
        since = int((token or "t0")[1:])
        feed = {} if zone.get("desiredRecordTypes") else (
            self.shared_records if zone["zoneID"]["zoneName"] == SHARED else self.records)
        later = [r for r in feed.values() if r[0] > since]
        page = [r for _, r in later[:PAGE]]
        end = f"t{later[:PAGE][-1][0] if page else max(since, self.saved)}"
        if relations and self.on_relations_page is not None:
            page = self.on_relations_page(n, page)
        if relations:
            self.last_relations_reply = (end, len(later) > PAGE)
        return 200, json.dumps({"zones": [{
            "zoneID": zone["zoneID"], "moreComing": len(later) > PAGE, "records": page,
            "syncToken": end}]}).encode()

    def albums_behind(self, token: str) -> set[str]:
        """The albums with a live relation at or before ``token``."""
        return {record["fields"]["containerId"]["value"] for number, record in self.records.values()
                if number <= int(token[1:]) and record.get("recordType") == "CPLContainerRelation"
                and "containerId" in record["fields"]}


def _old_build_save(db: SyncDatabase) -> Callable[..., None]:
    """How a Chitra from before #823 moved the position: without the albums seen behind it."""
    def save(token: str | None, pages: int, *, done: bool, seen: set[str] | None, **_: Any) -> bool:
        db.upsert_zone_state(ALBUM_RELATIONS_ZONE_KEY, sync_token=token, total_remote_count=pages,
                             initial_crawl_done=done)
        return True
    return save


class Run:
    """One seeded sequence."""

    def __init__(self, test: unittest.TestCase, seed: int, root: Path) -> None:
        self.t = test
        self.rng = random.Random(seed)
        self.seed = seed
        self.root = root
        self.world = World(str(root))
        self.log = io.StringIO()
        self.a = self.start("a")
        self.b = self.start("b")
        self.compared = self.seen_checked = 0
        self.history: list[str] = []
        # What the sequence knows of iCloud, to pick what to change.
        self.albums: dict[str, bool] = {}  # album -> deleted
        self.future: list[str] = []  # albums whose relations were saved before them
        self.unlisted: list[str] = []
        self.photos = ["P0", *(f"S{n}" for n in range(9))]
        self.late: list[str] = []  # photos with relations, still to come
        self.counter = 0
        self.unreadable: list[str] = []
        self.syncs = 0
        self.made_in_next_read = ""
        self.to_register: list[str] = []  # made in Chitra, in iCloud, the catalog yet to take them
        self.changed_in_read = False
        self.related: set[str] = set()  # every relation's name so far

    # -- servers

    def start(self, who: str) -> SyncServer:
        srv = SyncServer(db_path=self.root / who / "catalog.db", cache_dir=self.root / who / "cache",
                         session_dir=self.root / who / "session", out_stream=io.StringIO(), err_stream=self.log)
        srv.db.claim_library("", "synthetic")
        srv._api = SimpleNamespace(photos=self.world.photos)
        srv._auth_ready.set()
        srv._downloader.queue_fetches = lambda **_: None
        return srv

    def restart_a(self) -> None:
        self.a.shutdown()
        self.a = self.start("a")

    def shutdown(self) -> None:
        for srv in (self.a, self.b):
            srv.shutdown()

    def catalog(self, who: str) -> sqlite3.Connection:
        return contextlib.closing(sqlite3.connect(self.root / who / "catalog.db"))  # type: ignore[return-value]

    def shown(self, who: str) -> tuple[list[Any], list[Any]]:
        with self.catalog(who) as conn:
            return (conn.execute("SELECT * FROM album_assets ORDER BY source_id, album_id, asset_id").fetchall(),
                    conn.execute("SELECT album_id, kind, title, parent_id, item_count, cover_asset_id FROM albums"
                                 " WHERE source_id = 'icloud' AND is_deleted = 0 ORDER BY album_id").fetchall())

    def active(self, who: str) -> set[str]:
        with self.catalog(who) as conn:
            return {r[0] for r in conn.execute(
                "SELECT album_id FROM albums WHERE source_id = 'icloud' AND is_deleted = 0")}

    # -- what other devices do

    def name(self, prefix: str) -> str:
        self.counter += 1
        return f"{prefix}{self.counter}"

    def some_photos(self) -> list[str]:
        return self.rng.sample(self.photos + self.late, self.rng.randint(0, 3))

    def live_albums(self) -> list[str]:
        return sorted(a for a, deleted in self.albums.items() if not deleted)

    def relations_of(self, album: str) -> list[str]:
        return sorted(name for name in self.world.members if name.endswith(f"-IN-{album}"))

    def relate(self, photo: str, album: str, **changes: Any) -> None:
        """A photo's place in an album, made or changed. When it was added stays as it was."""
        name = f"{photo}-IN-{album}"
        old = self.world.members.get(name)
        values = {k: v["value"] for k, v in old["fields"].items()} if old else {
            "itemId": photo, "containerId": album, "position": 1024}
        # Some without a time, but not one that was there before: a catalog that saw the earlier one keeps its
        # time (merge_album_relations), and one that didn't has none, both before #823 and after.
        if not old and (name in self.related or self.rng.random() < 0.7):
            values["addedDate"] = 1_700_000_000_000 + self.rng.randrange(10**9)
        self.related.add(name)
        self.world.save(name, "CPLContainerRelation", **(values | changes))
        self.world.members[name] = self.world.records[name][1]
        if photo.startswith("S"):  # no album listing shows a Shared Library photo
            self.world.unlisted_members.add(name)

    def op_new_album(self) -> str:
        album = self.future.pop(0) if self.future and self.rng.random() < 0.5 else self.name("A")
        self.world.new_album(album)
        for photo in self.some_photos():
            self.relate(photo, album)
        self.albums[album] = False
        if self.rng.random() < 0.25:  # the listing doesn't show it yet (#272)
            self.world.unlisted.add(album)
            self.unlisted.append(album)
        return f"new album {album}"

    def op_relation_first(self) -> str:
        album = self.name("F")
        self.future.append(album)
        photo = self.rng.choice(self.photos + self.late)
        self.relate(photo, album)
        return f"relation {photo} of {album} before the album"

    def op_listing_catches_up(self) -> str:
        if not self.unlisted:
            return self.op_join()
        album = self.unlisted.pop(self.rng.randrange(len(self.unlisted)))
        self.world.unlisted.discard(album)
        return f"listing shows {album}"

    def op_join(self) -> str:
        albums = self.live_albums()
        if not albums:
            return self.op_new_album()
        album, photo = self.rng.choice(albums), self.rng.choice(self.photos + self.late)
        if f"{photo}-IN-{album}" in self.world.members:
            return self.op_move()
        self.relate(photo, album)
        return f"join {photo} {album}"

    def op_leave(self) -> str:
        relations = [r for a in self.live_albums() for r in self.relations_of(a)]
        if not relations:
            return self.op_join()
        photo, album = self.rng.choice(relations).split("-IN-")
        self.world.leave(photo, album)
        return f"leave {photo} {album}"

    def op_move(self) -> str:
        relations = [r for a in self.live_albums() for r in self.relations_of(a)]
        if not relations:
            return self.op_join()
        photo, album = self.rng.choice(relations).split("-IN-")
        changes = {"position": self.rng.randrange(1, 9) * 1024, "isKeyAsset": int(self.rng.random() < 0.5)}
        self.relate(photo, album, **changes)
        return f"move {photo} {album} {changes}"

    def save_album(self, album: str, **changes: Any) -> None:
        fields = {k: v["value"] for k, v in self.world.albums[album]["fields"].items()} | changes
        self.world.save(album, "CPLAlbum", **fields)
        self.world.albums[album] = self.world.records[album][1]

    def op_delete_album(self) -> str:
        albums = self.live_albums()
        if not albums:
            return self.op_new_album()
        album = self.rng.choice(albums)
        self.save_album(album, isDeleted=1)
        self.albums[album] = True
        return f"delete {album}"

    def op_restore_album(self) -> str:
        albums = sorted(a for a, deleted in self.albums.items() if deleted)
        if not albums:
            return self.op_delete_album()
        album = self.rng.choice(albums)
        self.save_album(album, isDeleted=0)
        self.albums[album] = False
        return f"restore {album}"

    def op_rename(self) -> str:
        albums = self.live_albums()
        if not albums:
            return self.op_new_album()
        album = self.rng.choice(albums)
        self.save_album(album, albumNameEnc=base64.b64encode(self.name("title").encode()).decode())
        return f"rename {album}"

    def op_made_in_chitra(self) -> str:
        """An album made in Chitra, and photos another device puts in it. iCloud has the album before the
        catalog of the one under test takes it (add_created_album), so their relations can come first:
        the catalog takes it at once, a few pages later in the next read, or after the next sync (the
        listing not showing it yet). Or all that while the next sync reads the relations."""
        how = self.rng.choice(("now", "during the next read", "first in iCloud, during the next read",
                               "first in iCloud, after the next sync"))
        if how == "now":
            return f"made in Chitra {self.make_here()}"
        if how == "first in iCloud, after the next sync":
            album = self.make_here(register=False)
            self.world.unlisted.add(album)
            self.unlisted.append(album)
            self.to_register.append(album)
            return f"made in Chitra {album}, in iCloud first"
        self.made_in_next_read = how
        return f"made in Chitra {how}"

    def make_here(self, *, register: bool = True) -> str:
        album = self.name("C")
        self.world.new_album(album)
        self.albums[album] = False
        if register:
            self.register(album)
        for photo in self.some_photos():
            self.relate(photo, album)
        return album

    def register(self, album: str) -> None:
        """The catalog takes it, and from here on the listing shows it as well: the reference has no other way to."""
        self.a.db.add_created_album(album, album)
        self.world.unlisted.discard(album)
        if album in self.unlisted:
            self.unlisted.remove(album)
        self.history.append(f"catalog takes {album}")

    def op_late_photo(self) -> str:
        """A relation whose photo isn't in either zone's feed yet."""
        photo = self.name(self.rng.choice("SP") + "L")
        self.late.append(photo)
        albums = self.live_albums()
        if albums:
            self.relate(photo, self.rng.choice(albums))
        return f"late photo {photo}"

    def op_photo_arrives(self) -> str:
        if not self.late:
            return self.op_late_photo()
        photo = self.late.pop(0)
        self.world.photo_arrives(photo)
        self.photos.append(photo)
        return f"photo arrives {photo}"

    def op_unreadable(self) -> str:
        """A relation that names no album, and later its deletion."""
        if self.unreadable and self.rng.random() < 0.6:
            name = self.unreadable.pop()
            self.world.saved += 1
            self.world.records.pop(name)
            self.world.records[name] = (self.world.saved, {"recordName": name, "deleted": True})
            return f"unreadable {name} deleted"
        name = self.name("U")
        self.unreadable.append(name)
        self.world.save(name, "CPLContainerRelation", itemId=self.rng.choice(self.photos))
        return f"unreadable {name}"

    def op_padding(self) -> str:
        for _ in range(self.rng.randint(1, 2 * PAGE)):
            self.world.save(self.name("X"), "CPLAsset", isSparsePrivateRecord=1)
        return "padding"

    OPS = [(op_new_album, 5), (op_relation_first, 2), (op_listing_catches_up, 2), (op_join, 5), (op_leave, 3),
           (op_move, 3), (op_delete_album, 2), (op_restore_album, 2), (op_rename, 1), (op_made_in_chitra, 1),
           (op_late_photo, 2), (op_photo_arrives, 2), (op_unreadable, 1), (op_padding, 3)]

    def change_icloud(self) -> None:
        while self.to_register:  # made in Chitra, iCloud's reply in only now
            self.register(self.to_register.pop())
        ops, weights = zip(*self.OPS)
        for _ in range(self.rng.randint(1, 3)):
            self.history.append(self.rng.choices(ops, weights)[0](self))

    # -- what goes wrong for the one under test

    def error_entries(self, page_at: int) -> Callable[[int, list[dict[str, Any]]], list[dict[str, Any]]]:
        """On one page, an entry iCloud returns as an error, added or in place of a record. Not of a
        relation of an album being read: that one is lost to a read that goes on, as it was before #823."""
        def page(n: int, records: list[dict[str, Any]]) -> list[dict[str, Any]]:
            if n != page_at:
                return records
            active = self.active("a")  # as listed in this sync
            spare = [i for i, r in enumerate(records) if r["recordName"].split("-IN-")[-1] not in active]
            error = {"recordName": self.name("E"), "serverErrorCode": "INTERNAL_ERROR"}
            if spare and self.rng.random() < 0.7:
                records = list(records)
                records[self.rng.choice(spare)] = error
                return records
            return [*records, error]
        return page

    def sync_a(self) -> bool:
        """Sync the one under test, with what may go wrong. Whether it read the relations to the end."""
        world, rng = self.world, self.rng
        world.relation_pages = 0
        world.last_relations_reply = None
        fault = rng.choices(["none", "drop", "kill", "stop", "stop after listing", "error", "stale", "full",
                             "restart", "old build"], [8, 2, 2, 1, 1, 2, 1, 1, 1, 1])[0]
        if self.syncs == 0 and rng.random() < 0.3:  # a catalog saved before #823
            fault = "old build"
        self.syncs += 1
        at = rng.randrange(4)
        self.history.append(f"sync a: {fault} {at}")
        mode = "full" if fault == "full" else "incremental"
        restart = fault in ("kill", "stop", "stop after listing", "restart")
        if fault == "restart":
            self.restart_a()
        if fault == "stale":
            state = self.a.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
            if state and state.sync_token:
                world.stale_tokens.add(state.sync_token)

        srv = self.a

        def faults(n: int, records: list[dict[str, Any]]) -> list[dict[str, Any]]:
            if n == at and fault == "drop":
                raise ConnectionError("dropped")
            if n == at and fault == "kill":
                raise Killed()
            if n == at and fault == "stop":
                srv._sync_cancel.set()
            return records

        on_page = self.error_entries(at) if fault == "error" else faults
        made_at = rng.randrange(3)
        taken_at = [10**9]  # the page on which the catalog takes an album made during this read

        def relations_page(n: int, records: list[dict[str, Any]]) -> list[dict[str, Any]]:
            if self.made_in_next_read and n == made_at:  # its relations on later pages, if any are left
                late = self.made_in_next_read != "during the next read"
                self.made_in_next_read = ""
                self.changed_in_read = True
                album = self.make_here(register=not late)
                self.history.append(f"made in Chitra {album} on page {n}")
                if late:  # and more changes after its relations, for the read to save a position past them
                    self.to_register.append(album)
                    self.op_padding()
            if self.to_register and n >= taken_at[0]:  # before this page's records are read
                self.changed_in_read = True
                self.register(self.to_register.pop())
                taken_at[0] = 10**9
            if self.to_register and taken_at[0] == 10**9 and any(  # the read passes over its relation
                    ((r.get("fields") or {}).get("containerId") or {}).get("value") == self.to_register[-1]
                    for r in records):
                taken_at[0] = n + 1 + rng.randrange(3)  # before a save, or after one
            return on_page(n, records)

        world.on_relations_page = relations_page
        listed = srv.db.sync_albums_metadata

        def listed_then_stopped(*args: Any, **kwargs: Any) -> int:
            changed = listed(*args, **kwargs)
            srv._sync_cancel.set()
            return changed

        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.object(reading_mod, "ALBUM_RELATIONS_FLUSH_PAGES", rng.choice((1, 2, 5))))
            if fault == "stop after listing":
                stack.enter_context(patch.object(srv.db, "sync_albums_metadata", listed_then_stopped))
            if fault == "old build":
                stack.enter_context(patch.object(srv.db, "save_album_relations_position", _old_build_save(srv.db)))
                stack.enter_context(patch.object(SyncDatabase, "_album_relations_seen_locked",
                                                 staticmethod(lambda cur: None)))
            try:
                srv._run_sync(mode)
            except Killed as killed:
                self.t.assertFalse(killed.args, self.where())
        world.on_relations_page = None
        world.stale_tokens.clear()
        if restart:
            self.restart_a()
        state = self.a.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
        reply = world.last_relations_reply
        return bool(world.relation_pages and reply and not reply[1] and state and state.initial_crawl_done
                    and state.sync_token == reply[0])

    def sync_b(self) -> None:
        """The reference: every relation from the feed's start, nothing going wrong."""
        with self.b.db._write() as cur:
            cur.execute("DELETE FROM sync_zones WHERE zone_name IN (?, ?)",
                        (ALBUM_RELATIONS_ZONE_KEY, ALBUM_RELATIONS_SEEN_KEY))
        self.world.relation_pages = 0
        self.world.last_relations_reply = None
        self.b._run_sync("incremental")
        if self.active("b"):
            self.t.assertEqual(self.world.positions[-self.world.relation_pages], None, self.where())
            self.t.assertFalse(self.world.last_relations_reply[1], self.where())

    # -- checks

    def where(self) -> str:
        return f"seed {self.seed}:\n  " + "\n  ".join(self.history)

    def check_seen(self) -> None:
        """Every album with a live relation behind the position is among those it keeps as seen."""
        state = self.a.db.get_zone_state(ALBUM_RELATIONS_ZONE_KEY)
        seen = self.a.db.album_relations_seen()
        if state is None or not state.sync_token or seen is None:
            return
        self.seen_checked += 1
        self.t.assertEqual(self.world.albums_behind(state.sync_token) - seen, set(), self.where())

    def compare(self) -> None:
        self.compared += 1
        self.t.assertEqual(self.shown("a"), self.shown("b"), self.where())

    def step(self, *, faults: bool = True) -> None:
        self.changed_in_read = False
        completed = self.sync_a() if faults else self.sync_clean_a()
        self.check_seen()
        self.sync_b()
        # Not when iCloud changed after the read began: the reference saw more. The next sync reads it.
        if (completed and not self.changed_in_read) or not (self.active("a") or self.active("b")):
            self.compare()

    def sync_clean_a(self) -> bool:
        self.world.relation_pages = 0
        self.world.last_relations_reply = None
        self.history.append("sync a")
        self.a._run_sync("incremental")
        return bool(self.world.relation_pages)

    def play(self) -> None:
        for _ in range(self.rng.randint(0, 4)):
            self.change_icloud()
        self.history.append("first sync")
        for _ in range(STEPS):
            self.step()
            self.change_icloud()
        # Settle: the listing catches up, something changes in an album, and nothing goes wrong.
        self.world.unlisted.clear()
        self.unlisted.clear()
        self.history.append("settle")
        self.world.new_album(self.name("Z"), "S0")
        self.step(faults=False)
        self.world.new_album(self.name("Z"), "S1")
        self.step(faults=False)
        self.compare()


class RelationsDifferentialTests(unittest.TestCase):
    def test_reading_on_gives_what_a_read_from_the_start_gives(self) -> None:
        compared = seen_checked = 0
        for seed in SEEDS:
            with self.subTest(seed=seed), tempfile.TemporaryDirectory() as tmp:
                run = Run(self, seed, Path(tmp))
                try:
                    run.play()
                finally:
                    run.shutdown()
                compared += run.compared
                seen_checked += run.seen_checked
        # Most syncs read to the end, so most are compared, not only the last; and the albums seen are
        # mostly known.
        self.assertGreater(compared, len(SEEDS) * STEPS // 3)
        self.assertGreater(seen_checked, len(SEEDS) * STEPS // 3)


if __name__ == "__main__":
    unittest.main()
