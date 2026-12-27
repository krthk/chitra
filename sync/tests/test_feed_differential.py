"""A delta stored from the records changes/zone brings (#825) leaves the catalog that looking every
changed photo up leaves, over seeded random sequences of syncs.

Two copies of one remote library get the same changes, and each is synced into its own catalog: one
by the sync as it is, one with no record of the feed good enough, so that every changed photo is looked
up as before #825. Between syncs photos are added, edited, made favorites, hidden, deleted, restored,
purged, duplicated, moved to the Shared Library and put in albums, and masters change their files. A
sync can meet records without some or all of their fields, from its first page or a later one, or
with an error in their place, masters left out, throttles, changes made while it reads, a dropped
connection and a killed process; the page size and the step size vary, so masters land on other
pages and steps end inside pages.

After every sync:
- when both syncs met the same events, every column of every table is the same, the tokens too, and
  the sync as it is sent no more lookups;
- whatever happened, a sync of each catalog that looks every photo up and reads to the end leaves
  the same catalog, and every photo in it has the rows a lookup of it now gives. A token saved past
  a change that was never applied, or a photo stored with a field that no later change corrects,
  fails this.

Some events reach only the path that asks for more (a lookup of a photo the other one doesn't look
up fails, or the process stops or is killed during it), and the two catalogs part until a sync
brings them together again; only the second check holds then.

``FEED_DIFF_SEEDS=500`` runs more sequences than the default.
"""

from __future__ import annotations

import copy
import os
import random
import sqlite3
import tempfile
import unittest
from contextlib import ExitStack, closing
from pathlib import Path
from typing import Any, Callable, Iterable
from unittest.mock import patch

from fake_cloudkit import FakeAsset, FakeZone
from scale_harness import make_server
from test_feed_records import catalog as every_table
from test_feed_records import dropped, every_photo_looked_up

from chitra_sync import db as db_mod
from chitra_sync import reading as reading_mod
from chitra_sync.records import _asset_to_row

# The fields a photo's row is built from that every finished photo has in iCloud, and the fingerprints
# of the files it has: what a record of the list may come without. Written out here, not taken from
# the code under test, so that a rule that asks for less is caught. (A field iCloud leaves out when it
# isn't set, a favorite's flag, can't be told apart from one the list leaves out: see feed_probe.)
LEFT_OUT = {"CPLAsset": ("masterRef", "assetDate", "addedDate"),
            "CPLMaster": ("filenameEnc", "itemType", "resOriginalWidth", "resOriginalHeight", "resOriginalRes",
                          "resOriginalFingerprint", "resJPEGThumbRes", "resJPEGThumbFingerprint",
                          "resJPEGMedFingerprint", "resOriginalAltFingerprint")}
OPTIONAL_FILES = ("resJPEGMedFingerprint", "resOriginalAltFingerprint")
SEEDS = int(os.environ.get("FEED_DIFF_SEEDS", "16"))
ROUNDS = 7


class Killed(BaseException):
    """The process ends here: no handler of the sync's runs, as when it is killed."""


Op = tuple[Any, ...]


def alternatives(zone: FakeZone, keys: Iterable[int]) -> None:
    """A third of the photos have an alternative original (a RAW's JPEG), whose checksum the row takes."""
    for key in keys:
        if key % 3 == 1:
            zone.master_details.setdefault(key, {}).update(FakeZone._file("resOriginalAlt", key))


def apply(zones: list[FakeZone], op: Op) -> None:
    """One change in iCloud, the same in each copy of the library."""
    kind, z, *args = op
    zone = zones[z]
    if kind == "new":
        alternatives(zone, zone.add_new(args[0]))
    elif kind == "new_bare":
        alternatives(zone, zone.add_new_without_fields(args[0]))
    elif kind == "duplicate":  # a new photo that keeps another one's master
        (new,) = zone.add_new(1)
        zone.shared_masters[new] = args[0]
    elif kind == "favorite":
        zone.set_favorite(args[0], args[1])
    elif kind == "edit":
        zone.edit(args[0])
    elif kind == "hide":
        for key in args[0]:
            zone.overrides.setdefault(key, {})["hidden"] = args[1]
            zone._log_asset(key, with_master=False)
    elif kind == "details":  # the asset changes, and its master is sent along, as it was
        for key in args[0]:
            zone.asset_details[key] = {"viewCount": args[1]}
            zone._log_asset(key, with_master=True)
    elif kind == "master_first":  # the master is sent before its asset this time
        for key in args[0]:
            zone.changes.append((zone.master_name(zone.master_key(key)), "CPLMaster", False))
            zone.overrides.setdefault(key, {})["favorite"] = args[1]
            zone.changes.append((zone.asset_name(key), "CPLAsset", False))
    elif kind == "master_change":  # its files change, and the photos it is the master of change with it
        for key in args[0]:
            master = zone.master_key(key)
            details = zone.master_details.setdefault(master, {})  # an alternative original stays, and changes too
            details |= {f"{file}Fingerprint": f"{file}{master}.v{args[1]}"
                        for file in ("resJPEGThumb", "resJPEGMed", "resOriginalAlt")
                        if file != "resOriginalAlt" or "resOriginalAltRes" in details}
            zone.changes.append((zone.master_name(master), "CPLMaster", False))
            for other in range(zone.next_key):
                if zone.master_key(other) == master and zone.exists(other):
                    zone.changes.append((zone.asset_name(other), "CPLAsset", False))
    elif kind == "soft_delete":
        zone.soft_delete(args[0], expunge_ms=1_900_000_000_000 + args[0][0])
    elif kind == "restore":
        zone.restore(args[0])
    elif kind == "purge":
        zone.remove_permanently(args[0], typed_masters=args[1])
    elif kind == "move":  # to the Shared Library: the Personal Library keeps a stand-in
        zone.touch_stand_ins(args[0])
    elif kind == "purge_stand_ins":
        zone.purge_stand_ins(args[0])
    elif kind == "album_new":
        zone.add_album(args[0], args[1])
    elif kind == "album_add":
        zone.add_to_album(args[0], args[1])
    elif kind == "album_remove":
        zone.remove_from_album(args[0], args[1])
    elif kind == "album_rename":
        zone.rename_album(args[0], args[1])
    elif kind == "album_delete":
        zone.delete_album(args[0])
    else:
        raise AssertionError(kind)


def library() -> list[FakeZone]:
    """A Personal Library and a Shared Library, as the first crawl finds them."""
    zones = [FakeZone(count=40), FakeZone("SharedSync-A", 24, prefix="S")]
    for zone in zones:
        zone.soft_delete([3])
        alternatives(zone, range(zone.next_key))
    zones[0].add_album("AL1", [1, 2, 5, 8])
    zones[0].add_album("AL2", [])
    return zones


class Draw:
    """The random changes and events of one round, drawn from the state both copies share."""

    def __init__(self, rng: random.Random, zones: list[FakeZone], albums: list[str]) -> None:
        self.rng, self.zones, self.albums = rng, zones, albums

    def keys(self, z: int, most: int) -> list[int]:
        zone = self.zones[z]
        return sorted(zone.random_live_keys(self.rng, self.rng.randint(1, most))) if len(zone.live) else []

    def between(self, both: Callable[[Op], None]) -> None:
        """Changes made while no sync runs, each made in ``both`` copies before the next is drawn."""
        for _ in range(self.rng.randint(1, 6)):
            if op := self.one():
                both(op)

    def one(self) -> Op | None:
        """A change drawn from the library as it is now, or None."""
        rng = self.rng
        z = rng.randrange(2)
        kind = rng.choice(("new", "new", "new_bare", "duplicate", "favorite", "favorite", "edit", "edit", "hide",
                           "details", "master_first", "master_change", "soft_delete", "restore", "purge", "move",
                           "purge_stand_ins",
                           "album", "album"))
        if kind == "album":
            return self.album()
        if kind in ("new", "new_bare"):
            return (kind, z, rng.choice((1, 3, 12, 30)))
        if kind == "restore":
            if trashed := self.zones[z].trashed:
                return ("restore", z, sorted(rng.sample(trashed, min(len(trashed), rng.randint(1, 3)))))
            return None
        if kind == "purge_stand_ins":
            stand_ins = sorted(self.zones[0].stand_ins)
            if stand_ins:
                return ("purge_stand_ins", 0, rng.sample(stand_ins, 1))
            return None
        keys = self.keys(z, 6)
        if not keys:
            return None
        if kind == "duplicate":
            return ("duplicate", z, keys[0])
        if kind in ("favorite", "hide", "master_first"):
            return (kind, z, keys, rng.random() < 0.6)
        if kind in ("details", "master_change"):
            return (kind, z, keys, rng.randint(1, 99))
        if kind == "purge":  # not a master another photo still has (the fake would leave that one without it)
            shared = self.zones[z].shared_masters
            keys = [k for k in keys if k not in shared and k not in shared.values()]
            return (kind, z, keys[:2], rng.random() < 0.3) if keys else None
        if kind == "move":  # the Personal Library's own photos, or more of the Shared Library's
            names = [self.zones[0].asset_name(k) for k in keys[:2]] if z == 0 else [
                self.zones[1].asset_name(k) for k in keys]
            return ("move", 0, names)
        return (kind, z, keys)

    def album(self) -> Op:
        rng = self.rng
        kind = rng.choice(("album_new", "album_add", "album_add", "album_remove", "album_rename", "album_delete"))
        if kind == "album_new" or not self.albums:
            album = f"AL{sum(len(zone.albums) + len(zone.deleted_albums) for zone in self.zones) + 10}"
            self.albums.append(album)
            return ("album_new", 0, album, self.keys(0, 5))
        album = rng.choice(self.albums)
        if kind == "album_delete":
            self.albums.remove(album)
            return ("album_delete", 0, album)
        if kind == "album_rename":
            return ("album_rename", 0, album, f"Renamed {rng.randint(0, 999)}")
        return (kind, 0, album, self.keys(0, 4))

    def during(self, z: int) -> list[Op]:
        """Changes made to zone ``z`` while a sync reads one of its pages: none that iCloud's answer a
        moment later would tell apart from the delta's (see test_feed_records for those). Only that
        zone's (the albums are the Personal Library's), and a plan has at most one such page a zone, so
        a copy whose sync stops before the page and makes these changes afterwards ends in the same
        order of changes, and the same library, as the other."""
        rng, ops = self.rng, []
        for _ in range(rng.randint(1, 3)):
            kind = rng.choice(("new", "favorite", "edit", "hide", "soft_delete", "master_change",
                               *(("album_add", "album_remove") if z == 0 else ())))
            if kind == "new":
                ops.append(("new", z, rng.choice((1, 4))))
            elif kind.startswith("album"):
                if self.albums:
                    ops.append((kind, 0, rng.choice(self.albums), self.keys(0, 3)))
            elif keys := self.keys(z, 3):
                ops.append((kind, z, keys, rng.random() < 0.5) if kind in ("favorite", "hide")
                           else (kind, z, keys, rng.randint(100, 199)) if kind == "master_change" else (kind, z, keys))
        return ops


class Plan:
    """What a sync meets. Events keyed to a page of changes/zone, or to a record both copies have looked
    up, reach both paths alike; those keyed to a lookup of a given record reach only the paths that ask
    for it."""

    def __init__(self) -> None:
        self.feed_without_fields: list[set[str]] = [set(), set()]
        self.feed_leaves_out: list[set[str]] = [set(), set()]
        self.feed_fields: list[dict[str, dict[str, None]]] = [{}, {}]  # fields of a record the list leaves out
        self.feed_errors: list[dict[str, str]] = [{}, {}]
        self.odd_from = [1, 1]  # the page of changes/zone from which the list says the above (not the throttles)
        self.lookup_errors: list[dict[str, str]] = [{}, {}]  # serverErrorCode of a record in a lookup's answer
        self.at_page: dict[tuple[int, int], tuple[str, list[Op]]] = {}  # (zone, page) -> (event, changes)
        self.at_lookup: tuple[str, str] | None = None  # (event, record): drop, stop or kill
        self.chunk = 500

    @property
    def alike(self) -> bool:
        """Whether both paths meet the same events, at the same points.

        A step is stored once it holds CHANGES_APPLY_CHUNK photos. An error entry in place of a master
        counts as one more of them when nothing else says whose master it is, as in the path that looks
        every photo up, so steps can end elsewhere there. Where a sync is then cut short inside a step
        (a kill, which no handler sees, or a throttle, which stores nothing of the step it fails in), the
        two keep different parts of the delta, and neither keeps a token past what it stored."""
        cut_inside_a_step = any(event == "kill" for event, _ops in self.at_page.values()) or any(self.lookup_errors)
        error_for_a_master = any(name.lstrip("S").startswith("M") for errors in self.feed_errors for name in errors)
        return (self.at_lookup is None
                and all(name in self.feed_errors[z] for z in range(2) for name in self.lookup_errors[z])
                and not (cut_inside_a_step and error_for_a_master))


def plan(rng: random.Random, zones: list[FakeZone], draw: Draw, tokens: list[str]) -> Plan:
    """What the next sync meets, of the changes after each zone's saved token."""
    p = Plan()
    p.chunk = rng.choice((1, 3, 8, 25, 500))
    for z, zone in enumerate(zones):
        zone.changes_page = rng.choice((2, 3, 5, 9, 17, 40, 200))
        pending = zone.last_changes(zone.token_pos(tokens[z]) or 0, len(zone.changes))
        names = [name for name, rtype, deleted in pending if rtype in ("CPLAsset", "CPLMaster") and not deleted]
        if not names:
            continue
        odd = rng.random()
        for name in names:
            roll = rng.random()
            if roll < odd * 0.25:
                p.feed_without_fields[z].add(name)
            elif roll < odd * 0.35:
                p.feed_errors[z][name] = "INTERNAL_ERROR"
            elif roll < odd * 0.45 and name[len(zone.prefix)] == "M":
                p.feed_leaves_out[z].add(name)
            elif roll < odd * 0.75:  # fields every finished photo has, or a file's fingerprint
                record = zone.photo_record(name)
                fields = [f for f in LEFT_OUT[record["recordType"]] if f in record["fields"]]
                # Half the time only the fingerprint of a file not every photo has: those need a rule of
                # their own, and the alternative original is on a third of the masters.
                if (fingerprints := [f for f in fields if f in OPTIONAL_FILES]) and rng.random() < 0.5:
                    p.feed_fields[z][name] = {rng.choice(fingerprints): None}
                elif fields:
                    p.feed_fields[z][name] = dict.fromkeys(rng.sample(fields, min(len(fields), rng.randint(1, 3))))
        p.odd_from[z] = rng.choice((1, 1, 2, 3))
        if rng.random() < 0.15:  # throttled in the feed and in the lookup that follows: both paths wait
            name = rng.choice(names)
            p.feed_errors[z][name] = p.lookup_errors[z][name] = "THROTTLED"
        if rng.random() < 0.04:  # a record whose lookup is throttled: only a path that asks for it waits
            p.lookup_errors[z][rng.choice(names)] = "THROTTLED"
        pages = max(1, -(-len(pending) // zone.changes_page))
        if rng.random() < 0.35:
            p.at_page[(z, rng.randint(1, pages + 1))] = ("during", draw.during(z))
        if rng.random() < 0.25:
            event = rng.choice(("drop", "drop", "kill"))
            p.at_page.setdefault((z, rng.randint(1, pages + 1)), (event, []))
        if p.at_lookup is None and rng.random() < 0.06:
            p.at_lookup = (rng.choice(("drop", "stop", "kill")), rng.choice(names))
    return p


def catalog(path: Path) -> dict[str, list[tuple]]:
    """Every table, but the count of writes to them (``catalog_revision``, which the app reads to tell a
    change): a path may write the same rows more often or less."""
    tables = every_table(path)
    del tables["catalog_revision"]
    return tables


def departed(zones: list[FakeZone]) -> set[str]:
    """The names of the photos that left their zone (purged, or moved to the Shared Library) and of their
    masters, whose rows stay as each catalog last had them, and of the albums deleted."""
    moved = {zone.master_name(zone.master_key(key)) for zone in zones for name in zone.lookup_missing
             if (key := zone.key_for_name(name)) is not None} | {name for zone in zones for name in zone.lookup_missing}
    return {name(k) for zone in zones for k in zone.gone for name in (zone.asset_name, zone.master_name)} | moved | {
        name for zone in zones for name in zone.deleted_albums}


def held(*catalogs: dict[str, list[tuple]]) -> set[str]:
    """The photos whose deletion waits in any of these catalogs: the mass-delete guard (F2.14) counts
    what each sync reported, so two that took different ways hold different ones."""
    return {row[1] for tables in catalogs for row in tables["pending_deletions"]}


def without(rows: list[tuple], names: set[str]) -> list[tuple]:
    return [row for row in rows if not names.intersection(v for v in row if isinstance(v, str))] if names else rows


def loose(tables: dict[str, list[tuple]]) -> dict[str, list[tuple]]:
    """Without what two catalogs that took different ways to the same library may differ in, with or without
    #825: how often they were written to, the photo count a delta notes before the deletions it read are
    applied (behind by those until the next delta), where the people and faces were last read to (they
    are read only after a photo changed), ``masters.is_deleted``, which depends on the order photos were
    deleted and stored in, and which nothing reads, and a photo's position in an album, which depends on
    whether the album was read whole or had members added since."""
    loosened = {"sync_zones": lambda row: (*row[:3], None, *row[4:-3], None, row[-2], None),
                "masters": lambda row: (*row[:-1], None),
                "album_assets": lambda row: (*row[:3], None, *row[4:])}
    return {table: sorted(map(loosened[table], rows), key=repr) if table in loosened else rows
            for table, rows in tables.items() if table != "pending_deletions"}


def symmetric_difference(a: list[tuple], b: list[tuple]) -> list[tuple]:
    return [r for r in a if r not in b] + [r for r in b if r not in a]


class FeedDifferentialTests(unittest.TestCase):
    def folder(self) -> Path:
        self.folders += 1
        path = self.root / str(self.folders)
        path.mkdir()
        return path

    def sync(self, folder: Path, zones: list[FakeZone], *, old: bool, p: Plan | None = None) -> list[list[str]]:
        """One sync of ``zones`` into ``folder``'s catalog, by a new server: the names of each lookup."""
        p = p or Plan()
        srv, _sink, service = make_server(folder, zones)
        lookups: list[list[str]] = []
        pages = [0, 0]
        bare = [p.feed_without_fields[z] - zone.feed_without_fields for z, zone in enumerate(zones)]

        def at_page(z: int) -> Callable[[str, int], None]:
            def hook(kind: str, _offset: int) -> None:
                if kind != "changes":
                    return
                pages[z] += 1
                if pages[z] == p.odd_from[z]:  # this page and the ones after tell less of some records
                    zone = zones[z]
                    zone.feed_without_fields |= bare[z]
                    zone.feed_leaves_out = set(p.feed_leaves_out[z])
                    zone.feed_errors = dict(p.feed_errors[z])
                    zone.feed_fields = dict(p.feed_fields[z])
                event, ops = p.at_page.pop((z, pages[z]), ("", []))
                for op in ops:
                    apply(zones, op)
                if event == "drop":
                    raise dropped()
                if event == "kill":
                    raise Killed()
            return hook

        with ExitStack() as stack:
            for z, zone in enumerate(zones):
                zone.fault_hook = at_page(z)
                zone.record_errors = dict(p.lookup_errors[z])
                zone.feed_errors = {n: code for n, code in p.feed_errors[z].items() if n in p.lookup_errors[z]}
                client = service.library(zone.name).all._client
                real = client.lookup

                def lookup(*, record_names: list[str], real: Any = real, **kw: Any) -> Any:
                    lookups.append(list(record_names))
                    if p.at_lookup and p.at_lookup[1] in record_names:
                        event = p.at_lookup[0]
                        if event == "drop":
                            raise dropped()
                        if event == "kill":
                            raise Killed()
                        srv._stop_event.set()
                    return real(record_names=record_names, **kw)

                client.lookup = lookup
            stack.enter_context(patch.object(srv._downloader, "queue_fetches"))  # whose lookups are not the delta's
            stack.enter_context(patch.object(reading_mod, "CHANGES_APPLY_CHUNK", p.chunk))
            if old:
                stack.enter_context(every_photo_looked_up())
            try:
                srv._run_sync("incremental")
            except Killed:
                pass
            finally:
                srv.shutdown()
                for z, zone in enumerate(zones):
                    zone.fault_hook = None
                    zone.feed_without_fields -= bare[z]
                    zone.feed_leaves_out, zone.feed_errors, zone.record_errors, zone.feed_fields = set(), {}, {}, {}
                # What was to change in iCloud while a page the sync didn't reach was read changes all the same.
                for _event, ops in p.at_page.values():
                    for op in ops:
                        apply(zones, op)
        return lookups

    def finished(self, folder: Path, zones: list[FakeZone]) -> dict[str, list[tuple]]:
        """The catalog a sync that looks every photo up and reads to the end makes of a copy of this one."""
        twin = self.folder()
        with closing(sqlite3.connect(folder / "catalog.db")) as src, closing(sqlite3.connect(twin / "catalog.db")) as dst:
            src.backup(dst)
            # And every album read again: which ones a catalog reads depends on the way it came, and the
            # albums are not what this compares (the comparisons in step do).
            dst.execute("UPDATE albums SET members_pending = 1 WHERE source_id = 'icloud'")
            dst.execute("UPDATE sync_zones SET initial_crawl_done = 0 WHERE zone_name = ?",
                        (reading_mod.USER_ALBUMS_SYNC_SENTINEL,))
            dst.commit()
        self.sync(twin, zones, old=True)
        return catalog(twin / "catalog.db")

    def assertSameCatalog(self, ours: dict[str, list[tuple]], theirs: dict[str, list[tuple]], what: str,
                          excused: set[str] = frozenset()) -> None:
        self.assertEqual(ours.keys(), theirs.keys(), what)
        for table in ours:
            mine, other = without(ours[table], excused), without(theirs[table], excused)
            if mine != other:
                only_ours = [r for r in mine if r not in other]
                only_theirs = [r for r in other if r not in mine]
                self.fail(f"{what}: {table} differs\n  only as it is: {only_ours[:5]}\n  only looked up: {only_theirs[:5]}")

    def assertGoneIsDeleted(self, tables: dict[str, list[tuple]], zones: list[FakeZone], what: str) -> None:
        """A photo purged from iCloud is deleted in the catalog, or its deletion waits for the user."""
        held = {row[1] for row in tables["pending_deletions"]}
        for zone in zones:
            gone = {zone.asset_name(k) for k in zone.gone}
            for row in tables["assets"]:
                if row[1] in gone and row[2] == zone.name:
                    self.assertTrue(row[10] or row[1] in held, f"{what}: {row[1]} is gone from iCloud: {row}")

    def assertAsICloudHasIt(self, tables: dict[str, list[tuple]], zones: list[FakeZone], what: str) -> None:
        """Every photo still in iCloud has the rows a lookup of it now gives, unless its deletion waits
        for the user: an oracle that doesn't come from either path."""
        held = {row[1] for row in tables["pending_deletions"]}
        rows = [_asset_to_row(FakeAsset(zone, key), zone.name) for zone in zones for key in range(zone.next_key)
                if zone.exists(key) and zone.asset_name(key) not in zone.lookup_missing | held]
        truth = self.folder() / "truth.db"
        db = db_mod.SyncDatabase(truth)
        db.upsert_asset_batch(rows)
        db.close()
        expected = catalog(truth)
        names = {row.asset_id for row in rows} | {row.master_id for row in rows}
        for table in ("assets", "asset_details", "masters"):
            got = [row[:-1] if table == "masters" else row for row in tables[table] if row[1] in names]
            want = [row[:-1] if table == "masters" else row for row in expected[table]]  # not is_deleted: see loose()
            if got != want:
                self.fail(f"{what}: {table} is not as iCloud has it\n  catalog: {[r for r in got if r not in want][:4]}"
                          f"\n  iCloud: {[r for r in want if r not in got][:4]}")

    def run_sequence(self, seed: int) -> dict[str, int]:
        rng = random.Random(seed)
        ours_zones, theirs_zones = library(), library()
        ours, theirs = self.folder(), self.folder()
        self.sync(ours, ours_zones, old=False)
        self.sync(theirs, theirs_zones, old=True)
        in_step = True
        # Photos that left the library (purged, or moved to the Shared Library) while one catalog was behind
        # the other: the one that was ahead stored a change the other never heard of, as iCloud told the
        # first one of it and the second one only of their leaving. Their rows are not compared.
        excused: set[str] = set()
        albums = ["AL1", "AL2"]
        tally = {"alike": 0, "apart": 0, "lookups": 0, "looked_up": 0, "names": 0, "names_looked_up": 0}
        for round_ in range(ROUNDS):
            what = f"seed {seed}, round {round_}"
            draw = Draw(rng, ours_zones, albums)
            draw.between(lambda op: (apply(ours_zones, op), apply(theirs_zones, op)))
            p = plan(rng, ours_zones, draw, [self.token(ours, zone.name) for zone in ours_zones])
            for ours_zone, theirs_zone in zip(ours_zones, theirs_zones):
                theirs_zone.changes_page = ours_zone.changes_page
            few = self.sync(ours, ours_zones, old=False, p=copy.deepcopy(p))
            many = self.sync(theirs, theirs_zones, old=True, p=copy.deepcopy(p))
            self.assertEqual(len(ours_zones[0].changes), len(theirs_zones[0].changes), what)
            self.assertEqual(len(ours_zones[1].changes), len(theirs_zones[1].changes), what)
            mine, other = catalog(ours / "catalog.db"), catalog(theirs / "catalog.db")
            if in_step and p.alike:
                tally["alike"] += 1
                tally["lookups"] += len(few)
                tally["looked_up"] += len(many)
                tally["names"] += sum(map(len, few))
                tally["names_looked_up"] += sum(map(len, many))
                if not any(p.lookup_errors):  # else the path that asks for more may meet the throttle sooner
                    self.assertLessEqual(len(few), len(many), what)
                if any(event == "during" for event, _ops in p.at_page.values()):
                    # The photo count is noted at the end of the delta, before the Recently Deleted pass:
                    # a photo deleted while the sync read counts there in the path that took it from the
                    # list, and not in the one whose lookup came after (the next delta evens it).
                    mine, other = ({**tables, "sync_zones": [(*row[:3], None, *row[4:]) for row in tables["sync_zones"]]}
                                   for tables in (mine, other))
                self.assertSameCatalog(mine, other, what, excused)
            else:
                tally["apart"] += 1
                gone = excused | departed(ours_zones)
                in_step = all(without(mine[t], gone) == without(other[t], gone) for t in mine)
                if in_step:
                    excused |= {name for t in mine for row in symmetric_difference(mine[t], other[t])
                                for name in row if isinstance(name, str)} & departed(ours_zones)
            finished_ours, finished_theirs = self.finished(ours, ours_zones), self.finished(theirs, theirs_zones)
            for tables in (finished_ours, finished_theirs):
                self.assertGoneIsDeleted(tables, ours_zones, what)
                self.assertAsICloudHasIt(tables, ours_zones, f"{what}, each read to the end")
            if in_step:
                self.assertSameCatalog(finished_ours, finished_theirs, f"{what}, each read to the end", excused)
            else:
                self.assertSameCatalog(loose(finished_ours), loose(finished_theirs), f"{what}, each read to the end",
                                       excused | departed(ours_zones) | held(finished_ours, finished_theirs))
        return tally

    def token(self, folder: Path, zone: str) -> str:
        with closing(sqlite3.connect(folder / "catalog.db")) as conn:
            row = conn.execute("SELECT sync_token FROM sync_zones WHERE zone_name = ?", (zone,)).fetchone()
        return row[0] if row and row[0] else ""

    def test_random_deltas_leave_the_catalog_that_looking_every_photo_up_leaves(self) -> None:
        totals = dict.fromkeys(("alike", "apart", "lookups", "looked_up", "names", "names_looked_up"), 0)
        for seed in range(SEEDS):
            with (self.subTest(seed=seed), patch.object(db_mod, "MASS_DELETE_MIN", 2 if seed % 4 == 3 else 500),
                  tempfile.TemporaryDirectory() as tmp):
                self.root, self.folders = Path(tmp), 0
                for key, value in self.run_sequence(seed).items():
                    totals[key] += value
        # The sequences are what the test is worth: most syncs comparable row by row, and most photos
        # stored from the list (about 60% of the names are looked up, with the records the plans spoil;
        # all of them if the list were never used).
        self.assertGreater(totals["alike"], SEEDS * ROUNDS * 0.4, totals)
        self.assertLess(totals["lookups"], totals["looked_up"], totals)
        self.assertLess(totals["names"], totals["names_looked_up"] * 0.8, totals)


if __name__ == "__main__":
    unittest.main()
