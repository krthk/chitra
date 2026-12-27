"""A photo is stored from the records changes/zone sent of it (#825), and only what is missing of
them is looked up: the same catalog as when every changed photo was looked up, for fewer requests."""

from __future__ import annotations

import copy
import gc
import io
import random
import sqlite3
import tempfile
import unittest
from contextlib import closing
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import patch

import requests
from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.exceptions import PhotosApiError

from fake_cloudkit import FakeZone
from scale_harness import EventSink, make_server
from test_libraries import CloudKitHosts, _photo

from chitra_sync import reading as reading_mod
from chitra_sync import records as records_mod
from chitra_sync.server import SyncServer

# Columns that hold when something was written, not what iCloud sent.
WRITTEN_AT = {"last_sync_epoch_ms", "last_opened_epoch_ms", "updated_epoch_ms", "last_access_epoch_ms"}


def catalog(path: Path) -> dict[str, list[tuple]]:
    """Every table of the catalog."""
    with closing(sqlite3.connect(path)) as conn:
        tables = [name for (name,) in conn.execute("SELECT name FROM sqlite_master WHERE type = 'table'")
                  if name not in ("cache_entries", "sqlite_sequence")]  # thumbnails arrive when they do
        return {table: sorted(conn.execute(f"SELECT {', '.join(columns)} FROM {table}"), key=repr)
                for table in tables
                if (columns := [c[1] for c in conn.execute(f"PRAGMA table_info({table})") if c[1] not in WRITTEN_AT])}


def dropped() -> PhotosApiError:
    """What pyicloud raises when no answer comes."""
    exc = PhotosApiError("Request failed to iCloud")
    exc.__cause__ = requests.ConnectionError()
    return exc


def every_photo_looked_up() -> Any:
    """The sync before #825: no record of the feed is good enough."""
    return patch.object(reading_mod, "_has_row_fields", lambda _rec: False)


class FeedRecordTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.runs = 0

    def sync(self, folder: Path, *zones: FakeZone, on_rpc: Callable[[str, int], None] | None = None
             ) -> tuple[list[list[str]], EventSink]:
        """One incremental sync: the names of each lookup it sent. ``on_rpc`` gets each request's
        kind, and how many of that kind there were, as it is sent."""
        folder.mkdir(exist_ok=True)
        srv, sink, service = make_server(folder, list(zones))
        lookups: list[list[str]] = []
        seen: dict[str, int] = {}

        def hook(kind: str, _offset: int) -> None:
            seen[kind] = seen.get(kind, 0) + 1
            if on_rpc:
                on_rpc(kind, seen[kind])

        for zone in zones:
            client = service.library(zone.name).all._client
            real = client.lookup
            client.lookup = lambda *, record_names, real=real, **kw: (
                lookups.append(list(record_names)), real(record_names=record_names, **kw))[1]
            zone.fault_hook = hook
        try:
            with patch.object(srv._downloader, "queue_fetches"):  # whose lookups are not the delta's
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
            for zone in zones:
                zone.fault_hook = None
        return lookups, sink

    def both_ways(self, zones: Callable[[], list[FakeZone]], change: Callable[..., None], *,
                  on_rpc: Callable[..., Callable[[str, int], None]] | None = None) -> tuple[list[list[str]], list[list[str]]]:
        """The lookups of a sync of ``change``, and of one that looks every photo up. Both must
        leave the same catalog."""
        got = []
        for looked_up in (False, True):
            self.runs += 1
            folder, remote = self.root / str(self.runs), zones()
            self.sync(folder, *remote)
            change(*remote)
            hook = on_rpc(*remote) if on_rpc else None
            if looked_up:
                with every_photo_looked_up():
                    lookups, _ = self.sync(folder, *remote, on_rpc=hook)
            else:
                lookups, _ = self.sync(folder, *remote, on_rpc=hook)
            got.append((lookups, catalog(folder / "catalog.db")))
        (fewer, ours), (all_of_them, theirs) = got
        self.assertEqual(ours.keys(), theirs.keys())
        for table in ours:
            self.assertEqual(ours[table], theirs[table], table)
        return fewer, all_of_them

    def test_new_photos_cost_no_lookup_and_an_edited_one_only_its_master(self) -> None:
        zone = FakeZone(count=250)
        self.sync(self.root, zone)
        new = zone.add_new(60)
        self.assertEqual(self.sync(self.root, zone)[0], [])
        with closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            self.assertEqual({name for (name,) in conn.execute("SELECT asset_id FROM assets ORDER BY rowid DESC LIMIT 60")},
                             {zone.asset_name(k) for k in new})
        zone.add_new(60)
        for key in range(3, 123):  # four of them edits, far apart, and still one request
            zone._log_asset(key, with_master=key % 30 != 0)
        self.assertEqual(self.sync(self.root, zone)[0], [[zone.master_name(k) for k in (30, 60, 90, 120)]])
        zone.shared_masters[31] = 32  # duplicates merged: not the master that the catalog knows
        zone._log_asset(31, with_master=False)
        self.assertEqual(self.sync(self.root, zone)[0], [[zone.master_name(32)]])

    def test_the_catalog_is_the_one_that_looking_every_photo_up_leaves(self) -> None:
        def change(personal: FakeZone, shared: FakeZone) -> None:
            for zone in (personal, shared):
                new = zone.add_new(40)
                zone.shared_masters[new[5]] = new[4]  # a duplicate, with the other's master
                zone.edit([1, 2, new[0]])
                zone.set_favorite([3, 4, new[1]])
                zone.set_favorite([17], False)
                zone.overrides[6] = {"hidden": True}
                zone._log_asset(6, with_master=False)
                zone.asset_details[9] = {"viewCount": 5, "lastSharedDate": 1_770_000_000_000}
                zone._log_asset(9, with_master=True)
                zone.soft_delete([10, new[2]], expunge_ms=1_900_000_000_000)
                zone.restore([12])
                zone.remove_permanently([13, new[3]])
            personal.touch_stand_ins([shared.asset_name(k) for k in range(20)])
            personal.touch_stand_ins([personal.asset_name(14)])  # moved to the Shared Library
            personal.add_to_album("AL1", [3, 20])
            personal.remove_from_album("AL1", [1])

        def zones() -> list[FakeZone]:
            both = [FakeZone(count=120), FakeZone("SharedSync-A", 120, prefix="S")]
            for zone in both:
                zone.soft_delete([12])
            both[0].add_album("AL1", [1, 2, 13])
            return both

        for page, chunk in ((200, 500), (7, 10), (7, 500)):
            with self.subTest(page=page, chunk=chunk), patch.object(reading_mod, "CHANGES_APPLY_CHUNK", chunk):
                def paged(page: int = page) -> list[FakeZone]:
                    both = zones()
                    for zone in both:
                        zone.changes_page = page
                    return both

                fewer, all_of_them = self.both_ways(paged, change)
                self.assertLess(len(fewer), len(all_of_them))

    def stored(self, folder: Path, name: str) -> list[tuple]:
        """What the catalog has of a photo: its favorite flag and its thumbnail's checksum."""
        with closing(sqlite3.connect(folder / "catalog.db")) as conn:
            return conn.execute("SELECT a.is_favorite, m.thumb_checksum FROM assets a JOIN masters m "
                                "USING (source_id, master_id) WHERE a.asset_id = ?", (name,)).fetchall()

    def test_a_photo_is_stored_from_the_very_records_that_came(self) -> None:
        """What the other tests rest on: a feed that says something else than a lookup shows in the catalog."""
        zone = FakeZone(count=3)
        self.sync(self.root, zone)
        whole, part = zone.add_new(2)
        zone.feed_fields = {
            zone.master_name(whole): {"resJPEGThumbFingerprint": "fed"},
            zone.master_name(part): {"resJPEGThumbFingerprint": "fed", "itemType": None}}
        self.assertEqual(self.sync(self.root, zone)[0], [[zone.master_name(part)]])
        self.assertEqual(self.stored(self.root, zone.asset_name(whole)), [(0, "fed")])
        self.assertEqual(self.stored(self.root, zone.asset_name(part)), [(0, f"resJPEGThumb{part}")])

    def test_a_newer_master_that_is_not_whole_is_looked_up_not_taken_from_the_page_before(self) -> None:
        for how in ("without its fields", "an error in its place"):
            with self.subTest(how):
                self.runs += 1
                folder, zone = self.root / str(self.runs), FakeZone(count=20, changes_page=4)
                self.sync(folder, zone)
                key = zone.add_new(3)[0]  # two photos on the first page, and one on the second
                name, master = zone.asset_name(key), zone.master_name(key)

                def on_rpc(kind: str, n: int, how: str = how, zone: FakeZone = zone, key: int = key, master: str = master) -> None:
                    if (kind, n) == ("changes", 2):  # where the first one follows, changed again
                        zone.master_details[key] = {"resJPEGThumbFingerprint": "newer"}
                        if how == "without its fields":
                            zone.feed_without_fields = {master}
                        else:
                            zone.feed_errors = {master: "INTERNAL_ERROR"}
                        zone.changes += [(master, "CPLMaster", False), (zone.asset_name(key), "CPLAsset", False)]

                self.assertEqual(self.sync(folder, zone, on_rpc=on_rpc)[0], [[master]])
                self.assertEqual(self.stored(folder, name), [(0, "newer")])

    def test_an_error_entry_has_its_record_looked_up(self) -> None:
        """Whether the sync holds an older version of the photo, or of its master, or knows nothing of it."""
        for record in ("asset", "master"):
            for seen in (True, False):
                with self.subTest(record, seen=seen):
                    self.runs += 1
                    folder, zone = self.root / str(self.runs), FakeZone(count=20, changes_page=2)
                    self.sync(folder, zone)
                    (key,) = zone.add_new(1)
                    name = getattr(zone, f"{record}_name")(key)

                    def fail(zone: FakeZone = zone, key: int = key, name: str = name) -> None:
                        zone.overrides[key] = {"favorite": True}
                        zone.master_details[key] = {"resJPEGThumbFingerprint": "newer"}
                        zone.feed_errors = {name: "INTERNAL_ERROR"}

                    def later(kind: str, n: int, zone: FakeZone = zone, name: str = name,
                              fail: Callable[[], None] = fail) -> None:
                        if (kind, n) == ("changes", 2):
                            fail()
                            zone.changes.append((name, "CPLAsset", False))

                    if seen:
                        zone.add_new(1)  # so that there is a second page
                    else:
                        fail()
                    lookups, _ = self.sync(folder, zone, on_rpc=later if seen else None)
                    # Of a photo held already with its flag as it was, only the master is asked for again.
                    self.assertEqual(self.stored(folder, zone.asset_name(key)),
                                     [(0 if (record, seen) == ("master", True) else 1, "newer")])
                    self.assertEqual(lookups[0], [name])

    def test_an_error_that_stays_does_not_stop_the_sync_and_a_throttle_waits_as_a_lookup_does(self) -> None:
        def ended(code: str, entry: bool) -> tuple[Path, FakeZone, set[str], str]:
            """What a sync leaves when a photo of the second of three pages can't be looked up: its rows and token."""
            self.runs += 1
            folder, zone = self.root / str(self.runs), FakeZone(count=20, changes_page=4)
            self.sync(folder, zone)
            bad = zone.asset_name(zone.add_new(6)[3])
            zone.record_errors = {bad: code}
            if entry:
                zone.feed_errors = {bad: code}
            else:
                zone.feed_without_fields = {bad}
            with patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 1):
                self.sync(folder, zone)
            with closing(sqlite3.connect(folder / "catalog.db")) as conn:
                (token,) = conn.execute("SELECT sync_token FROM sync_zones WHERE zone_name = 'PrimarySync'").fetchone()
            return folder, zone, {row[1] for row in catalog(folder / "catalog.db")["assets"]}, token

        every = {f"A{k:07d}" for k in range(26)}
        _, zone, rows, token = ended("ACCESS_DENIED", True)
        self.assertEqual((rows, token), (every - {"A0000023"}, zone.token()))

        folder, zone, rows, token = ended("THROTTLED", True)
        self.assertEqual((rows, token), ended("THROTTLED", False)[2:])
        self.assertEqual((rows, token), ({f"A{k:07d}" for k in range(23)}, zone.token(4)))
        zone.record_errors = {}  # the feed still has the error, and the sync gets past it
        self.sync(folder, zone)
        self.assertEqual({row[1] for row in catalog(folder / "catalog.db")["assets"]}, every)

    def test_an_error_for_an_album_or_its_photo_has_the_album_read_again(self) -> None:
        zone = FakeZone(count=20)
        zone.add_album("AL1", [1, 2])
        self.sync(self.root, zone)
        zone.add_to_album("AL1", [3])
        zone.feed_errors = {f"{zone.asset_name(3)}-IN-AL1": "INTERNAL_ERROR"}
        self.assertEqual(self.sync(self.root, zone)[0], [], "no photo has that name")
        with closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            self.assertEqual(conn.execute("SELECT count(*) FROM album_assets").fetchone(), (3,))

    def test_an_error_for_a_new_album_has_the_albums_listed_and_one_for_a_photo_does_not(self) -> None:
        """A name the catalog doesn't know: only the lookup can tell what it is."""
        zone = FakeZone(count=20)
        zone.add_album("AL1", [1, 2])
        self.sync(self.root, zone)
        listed = zone.rpc_counts["albums"]

        photo = zone.asset_name(zone.add_new(1)[0])
        zone.feed_errors = zone.record_errors = {photo: "THROTTLED"}
        for _ in range(3):  # nor at every sync while the throttle stays
            self.sync(self.root, zone)
        zone.record_errors = {}
        self.sync(self.root, zone)
        self.assertEqual(len(self.stored(self.root, photo)), 1)
        gone = zone.asset_name(zone.add_new_without_fields(1)[0])
        zone.lookup_missing = {gone}  # a photo, says its record, though a lookup no longer finds it
        self.sync(self.root, zone)
        self.assertEqual(zone.rpc_counts["albums"], listed)

        zone.add_album("AL2", [])
        zone.feed_errors = {"AL2": "INTERNAL_ERROR"}
        self.sync(self.root, zone)
        with closing(sqlite3.connect(self.root / "catalog.db")) as conn:
            self.assertEqual(conn.execute("SELECT title FROM albums ORDER BY title").fetchall(),
                             [("Album AL1",), ("Album AL2",)])
        self.assertEqual(zone.rpc_counts["albums"], listed + 1)
        self.sync(self.root, zone)
        self.assertEqual(zone.rpc_counts["albums"], listed + 1, "once")

    def test_photos_deleted_later_in_the_delta_are_not_looked_up_and_do_not_stay_in_memory(self) -> None:
        for gone in ("deleted", "moved"):
            with self.subTest(gone):
                self.runs += 1
                folder, zone = self.root / str(self.runs), FakeZone(count=900, changes_page=40)
                self.sync(folder, zone)
                held: list[int] = []

                def on_rpc(kind: str, n: int, gone: str = gone, zone: FakeZone = zone, held: list[int] = held) -> None:
                    if kind != "changes" or n > 41:
                        return
                    keys = [n // 2 * 20 + k for k in range(20)]  # by turns: 20 photos change, and then go
                    if n % 2 == 0:
                        zone.set_favorite(keys)
                        zone.changes += [(f"GONE-{n}-{k}", None, True) for k in range(20)]
                        held.append(sum(isinstance(o, CKRecord) for o in gc.get_objects()))
                    elif n > 1 and gone == "deleted":
                        zone.changes += [(zone.asset_name(k), None, True) for k in keys]
                        zone.changes += [(f"GONE-{n}-{k}", None, True) for k in range(20)]
                    elif n > 1:
                        zone.touch_stand_ins([zone.asset_name(k) for k in keys])
                        zone.changes += [(f"GONE-{n}-{k}", None, True) for k in range(20)]

                zone.changes += [(f"GONE-0-{k}", None, True) for k in range(41)]
                with patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 100_000), \
                        patch.object(reading_mod, "TOMBSTONE_APPLY_CHUNK", 100_000):
                    self.assertEqual(self.sync(folder, zone, on_rpc=on_rpc)[0], [])
                self.assertGreater(len(held), 15)
                self.assertLess(max(held), min(held) + 100, held)  # 20 photos a round

    def test_never_more_requests_than_looking_every_photo_up(self) -> None:
        for seed in range(12):
            rng = random.Random(seed)
            known, new, dropped, bare = (rng.choice((1, 24, 26, 60)), rng.choice((1, 25, 51)), rng.random(), rng.random())

            def change(zone: FakeZone, seed: int = seed) -> None:
                draw = random.Random(seed)
                touched = zone.random_live_keys(draw, known)
                zone.set_favorite(touched)
                names = [name(k) for k in touched + zone.add_new(new) for name in (zone.asset_name, zone.master_name)]
                zone.feed_leaves_out = {n for n in names if n[0] == "M" and draw.random() < dropped}
                zone.feed_without_fields = {n for n in names if draw.random() < bare}
                zone.feed_errors = {n: "INTERNAL_ERROR" for n in names if draw.random() < bare / 4}

            with self.subTest(seed=seed):
                fewer, all_of_them = self.both_ways(lambda: [FakeZone(count=150)], change)
                self.assertLessEqual(len(fewer), len(all_of_them))
                self.assertLessEqual(max(map(len, fewer), default=0), 50)

    def test_a_master_across_the_end_of_a_page(self) -> None:
        for asset_first, chunk in ((True, 500), (False, 500), (True, 1)):
            with self.subTest(asset_first=asset_first, chunk=chunk), \
                    patch.object(reading_mod, "CHANGES_APPLY_CHUNK", chunk):
                self.runs += 1
                folder, zone = self.root / str(self.runs), FakeZone(count=30, changes_page=3)
                self.sync(folder, zone)
                (key,) = zone.add_new(1)
                if not asset_first:
                    zone.changes.reverse()
                zone.changes[:0] = [("GONE-1", None, True), ("GONE-2", None, True)]  # the page ends after one more
                lookups, _ = self.sync(folder, zone)
                # A master still to come is looked up only if the photo must be stored first.
                self.assertEqual(lookups, [[zone.master_name(key)]] if chunk == 1 else [])
                with closing(sqlite3.connect(folder / "catalog.db")) as conn:
                    self.assertEqual(conn.execute("SELECT master_id FROM assets WHERE asset_id = ?",
                                                  (zone.asset_name(key),)).fetchall(), [(zone.master_name(key),)])

    def test_what_changes_while_the_delta_is_read_ends_as_iCloud_has_it(self) -> None:
        """The record of the first page is not the last word: the delta tells of what came after it."""
        def favorite(zone: FakeZone) -> None:
            zone.set_favorite([40, 5], False)

        def bare(zone: FakeZone) -> None:  # the newer version lacks its fields: not the older one instead
            zone.feed_without_fields = {zone.asset_name(40)}
            zone.set_favorite([40], False)

        def purge(zone: FakeZone) -> None:
            zone.remove_permanently([40, 5])

        def move(zone: FakeZone) -> None:
            zone.touch_stand_ins([zone.asset_name(40), zone.asset_name(5)])

        def master(zone: FakeZone) -> None:
            zone.master_details[40] = {"itemType": "com.compuserve.gif"}  # Animated now
            zone.changes.append((zone.master_name(40), "CPLMaster", False))

        def change(zone: FakeZone) -> None:
            zone.add_new(1)  # key 40
            zone.set_favorite([40, 5])
            zone.add_new(20)

        for later in (favorite, bare, purge, move, master):
            def on_rpc(zone: FakeZone, later: Callable = later) -> Callable[[str, int], None]:
                return lambda kind, n: later(zone) if (kind, n) == ("changes", 2) else None

            with self.subTest(later.__name__):
                self.both_ways(lambda: [FakeZone(count=40, changes_page=15)], change, on_rpc=on_rpc)

        # The photo is stored before the page that tells of the rest: that page still has the last word.
        for later in (favorite, purge):
            with self.subTest(f"{later.__name__} after it was stored"), patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 10):
                zone, folder = FakeZone(count=40, changes_page=15), self.root / later.__name__
                self.sync(folder, zone)
                change(zone)
                self.sync(folder, zone, on_rpc=on_rpc(zone, later))
                with closing(sqlite3.connect(folder / "catalog.db")) as conn:
                    live = dict(conn.execute("SELECT asset_id, is_favorite FROM assets WHERE is_deleted = 0"))
                self.assertEqual(live, {zone.asset_name(k): zone.overrides.get(k, {}).get("favorite", k % 17 == 0)
                                        for k in zone.live})

    def test_a_dropped_connection_keeps_what_was_read_and_the_next_sync_ends_it(self) -> None:
        def away() -> FakeZone:
            zone = FakeZone(count=100, changes_page=40)
            self.sync(self.root / str(self.runs), zone)
            zone.add_new(150)  # 300 records: 8 pages
            zone.remove_permanently([3])
            return zone

        self.runs += 1
        whole = away()
        self.sync(self.root / str(self.runs), whole)
        expected = catalog(self.root / str(self.runs) / "catalog.db")["assets"]
        for cut in range(1, 9):
            with self.subTest(cut=cut):
                self.runs += 1
                folder, zone = self.root / str(self.runs), away()

                def drop(kind: str, n: int, cut: int = cut) -> None:
                    if kind == "lookup" or (kind == "changes" and n >= cut):
                        raise dropped()

                self.sync(folder, zone, on_rpc=drop)
                stored = {row[1] for row in catalog(folder / "catalog.db")["assets"]}
                self.assertEqual(stored, {zone.asset_name(k) for k in range(100 + 20 * (cut - 1))} if cut < 8 else stored)
                self.sync(folder, zone)
                self.assertEqual(catalog(folder / "catalog.db")["assets"], expected)

    def test_a_connection_that_always_drops_gets_there(self) -> None:
        zone = FakeZone(count=100, changes_page=40)
        self.sync(self.root, zone)
        zone.add_new(150)

        def drop(kind: str, n: int) -> None:
            if n > 2 or kind == "lookup":  # two pages a sync, and nothing else
                raise dropped()

        for _ in range(8):
            self.sync(self.root, zone, on_rpc=drop)
        self.assertEqual({row[1] for row in catalog(self.root / "catalog.db")["assets"]}, zone.live_names())


class RealRecordTests(unittest.TestCase):
    """Through pyicloud's own library and models: what makes a record good enough."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.hosts = CloudKitHosts(str(root / "cookies"))
        self.hosts.private_zones = self.hosts.private_zones[:1]
        self.hosts.shared_zones = []
        self.srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache", session_dir=root / "session",
                              out_stream=io.StringIO(), err_stream=io.StringIO())
        self.addCleanup(self.srv.shutdown)
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.hosts.photos)
        self.srv._auth_ready.set()
        self.srv._run_sync("incremental")

    def photo(self, name: str) -> list[dict[str, Any]]:
        """The master and the asset of a photo, with what iCloud sends of every one."""
        master, asset = copy.deepcopy(_photo(name, addedDate={"type": "TIMESTAMP", "value": 1_700_000_100_000},
                                             isFavorite={"type": "INT64", "value": 1}))
        for field in ("resOriginal", "resJPEGThumb", "resJPEGMed"):
            master["fields"] |= {f"{field}Res": {"type": "ASSETID", "value": {
                "fileChecksum": f"{field}-{name}", "size": 10, "downloadURL": "https://cvws.icloud-content.com/x"}},
                f"{field}Width": {"type": "INT64", "value": 400}, f"{field}Height": {"type": "INT64", "value": 300},
                f"{field}Fingerprint": {"type": "STRING", "value": f"{field}-{name}"},
                f"{field}FileType": {"type": "STRING", "value": "public.jpeg"}}
        self.hosts.assets_in.setdefault("PrimarySync", {}).update({r["recordName"]: r for r in (master, asset)})
        return copy.deepcopy([master, asset])

    def rows(self, name: str) -> list[tuple]:
        with self.srv.db._lock:
            return [tuple(r) for r in self.srv.db._conn.execute(
                "SELECT m.filename, m.original_checksum, m.thumb_checksum, m.medium_checksum, a.edited_checksum, "
                "m.width, a.capture_epoch_ms, a.added_epoch_ms, a.is_favorite FROM assets a JOIN masters m USING (source_id, master_id) "
                "WHERE a.asset_id = ?", (name,))]

    def delta(self, records: list[dict[str, Any]]) -> list[list[str]]:
        """A sync that the change feed tells of these records: the names of each lookup it sent."""
        self.hosts.requests.clear()
        self.hosts.zone_changes = records
        with patch.object(self.srv._downloader, "queue_fetches"):
            self.srv._run_sync("incremental")
        return [[r["recordName"] for r in body["records"]] for _, body in self.hosts.sent("/records/lookup")]

    def test_an_incomplete_record_is_looked_up_and_never_stored_as_it_is(self) -> None:
        def expected(name: str) -> list[tuple]:
            return [(f"{name}.JPG", f"resOriginal-{name}", f"resJPEGThumb-{name}", f"resJPEGMed-{name}",
                     f"resJPEGMed-{name}", 400, 1_700_000_000_000, 1_700_000_100_000, 1)]

        self.assertEqual(self.delta(self.photo("WHOLE")), [])
        self.assertEqual(self.rows("WHOLE"), expected("WHOLE"))

        cases = [("CPLMaster", f) for f in records_mod._ROW_FIELDS["CPLMaster"]] + [
            ("CPLAsset", f) for f in records_mod._ROW_FIELDS["CPLAsset"]] + [("CPLMaster", ""), ("CPLAsset", "")]
        for n, (kind, field) in enumerate(cases):
            with self.subTest(kind, missing=field or "all: an error with it"):
                name = f"N{n}"
                records = self.photo(name)
                record = records[kind == "CPLAsset"]
                if field:
                    del record["fields"][field]
                else:
                    record |= {"fields": {}, "serverErrorCode": "INTERNAL_ERROR"}
                lookups = self.delta(records)
                self.assertEqual(lookups[0], [f"M_{name}"] if kind == "CPLMaster" else [name])
                self.assertEqual(self.rows(name), expected(name))

        # An entry with an error alone, in the place of the master.
        master, asset = self.photo("E")
        self.assertEqual(self.delta([{"recordName": "M_E", "serverErrorCode": "INTERNAL_ERROR"}, asset]), [["M_E"]])
        self.assertEqual(self.rows("E"), expected("E"))

    def test_a_file_without_its_fingerprint_has_its_master_looked_up_and_a_file_iCloud_lacks_does_not(self) -> None:
        """Without it the photo as edited would be known by the checksum of another of its files."""
        def with_alternative(name: str) -> list[dict[str, Any]]:
            master, asset = self.photo(name)
            for field, value in list(master["fields"].items()):
                if field.startswith("resJPEGMed"):
                    master["fields"]["resOriginalAlt" + field.removeprefix("resJPEGMed")] = value | (
                        {"value": f"alt-{name}"} if field.endswith("Fingerprint") else {})
            self.hosts.assets_in["PrimarySync"][f"M_{name}"] = copy.deepcopy(master)
            return [master, asset]

        for n, (records, file, edited) in enumerate((
                (self.photo, "resJPEGMed", "resJPEGMed-"), (with_alternative, "resOriginalAlt", "alt-"))):
            with self.subTest(file):
                master, asset = records(f"P{n}")
                del master["fields"][f"{file}Fingerprint"]
                self.assertEqual(self.delta([master, asset]), [[f"M_P{n}"]])
                self.assertEqual(self.rows(f"P{n}")[0][3:5], (f"resJPEGMed-P{n}", f"{edited}P{n}"))

        master, asset = self.photo("SMALL")
        master["fields"] = {k: v for k, v in master["fields"].items() if not k.startswith("resJPEGMed")}
        self.assertEqual(self.delta([master, asset]), [])
        self.assertEqual(self.rows("SMALL")[0][3:5], ("", "resOriginal-SMALL"))

    def test_a_record_that_is_deleted_or_an_error_is_not_whole_whatever_its_fields(self) -> None:
        for record in self.photo("ALL"):
            for more, whole in (({}, True), ({"deleted": True}, False), ({"serverErrorCode": "INTERNAL_ERROR"}, False)):
                with self.subTest(record["recordType"], **more):
                    self.assertIs(records_mod._has_row_fields(CKRecord.model_validate(record | more)), whole)

    def test_the_last_word_of_a_page_on_a_record_counts(self) -> None:
        def older(name: str) -> list[dict[str, Any]]:
            """Its records before the ones a lookup gives."""
            master, asset = self.photo(name)
            master["fields"]["resJPEGThumbFingerprint"]["value"] = "older"
            asset["fields"]["isFavorite"]["value"] = 0
            return [master, asset]

        def error(name: str) -> dict[str, Any]:
            return {"recordName": name, "serverErrorCode": "INTERNAL_ERROR"}

        def part(record: dict[str, Any]) -> dict[str, Any]:
            return record | {"fields": {"itemType": record["fields"]["itemType"]}}

        for n, (order, asked) in enumerate((
                (lambda m, a: [m, part(m), a], "M_"), (lambda m, a: [m, a, part(m)], "M_"),
                (lambda m, a: [m, error(m["recordName"]), a], "M_"), (lambda m, a: [m, a, error(m["recordName"])], "M_"),
                (lambda m, a: [m, a, error(a["recordName"])], ""))):
            with self.subTest(n):
                name = f"T{n}"
                lookups = self.delta(order(*older(name)))
                self.assertEqual(lookups[0], [asked + name])
                (_, _, thumb, *_, favorite), = self.rows(name)
                self.assertEqual((thumb, favorite), (f"resJPEGThumb-{name}", 0) if asked else (f"resJPEGThumb-{name}", 1))

        for name, last, asked in (("WHOLE", lambda m: m, []), ("PART", part, [["M_PART"]])):
            with self.subTest("stored between two versions of its master", last=name), \
                    patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 2):
                old, asset = older(name)
                other_master, other = self.photo(f"{name}-NEXT")
                new = copy.deepcopy(self.hosts.assets_in["PrimarySync"][f"M_{name}"])
                self.assertEqual(self.delta([other_master, asset, old, other, last(new)]), asked)
                self.assertEqual(self.rows(name)[0][2], f"resJPEGThumb-{name}")

        self.assertEqual(self.delta([{"serverErrorCode": "INTERNAL_ERROR"}, *self.photo("LAST")]), [], "no name to ask for")


if __name__ == "__main__":
    unittest.main()
