"""The catalog revision (#824) as the sidecar writes it. Its bulk writes with many rows in a statement write
what one statement for each row wrote before: the same rows, every column, the same counts and the same moves
of the revision. And a sync that drops anywhere leaves the revision where it was only if nothing the app
shows changed."""

from __future__ import annotations

import contextlib
import random
import sqlite3
import tempfile
import unittest
from collections import Counter
from pathlib import Path
from unittest.mock import patch

import requests
from fake_cloudkit import FakeZone
from scale_harness import db_active_names, make_server

from chitra_sync import db as db_mod
from chitra_sync import reading as reading_mod
from chitra_sync.db import AlbumMemberRow, AlbumRow, AssetDetails, AssetRow, SyncDatabase


def _one_by_one(cur: sqlite3.Cursor, insert: str, on_conflict: str, rows: list[tuple]) -> None:
    """How these rows were written before ``_insert_rows``: a statement for each."""
    for row in rows:
        cur.execute(f"{insert} VALUES ({', '.join('?' * len(row))}) {on_conflict}", row)


def _dump(path: Path) -> dict[str, list[tuple]]:
    """Every row of every table, every column."""
    with contextlib.closing(sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)) as conn:
        tables = [r[0] for r in conn.execute(
            "SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' ORDER BY name")]
        return {t: sorted(conn.execute(f"SELECT * FROM {t}").fetchall(), key=repr) for t in tables}


class _Writes:
    """Random batches as a crawl, a change list and album listings bring them, from few keys so that
    they meet rows already stored and each other within one batch and across its chunks of 500."""

    ALBUMS = ["A", "B", "C"]

    def __init__(self, seed: int) -> None:
        self.rng = random.Random(seed)

    def asset(self) -> AssetRow:
        r = self.rng
        n = r.randrange(1400)
        deleted = r.random() < 0.15
        return AssetRow(
            source_id=r.choice(["icloud", "icloud", "icloud_shared"]),
            asset_id=f"a{n}",
            zone_name=r.choice(["PrimarySync", "PrimarySync", "SharedSync-1"]),
            master_id=f"m{r.choice([n, r.randrange(1400)])}",
            filename=r.choice(["", f"IMG_{n}.HEIC", f"IMG_{n}.MOV", "Screenshot.png"]),
            item_type=r.choice(["image", "video"]),
            width=r.choice([0, 4032]), height=r.choice([0, 3024]),
            capture_epoch_ms=r.choice([0, 1_700_000_000_000 + n]),
            tz_offset_sec=r.choice([0, 3600]),
            local_day=r.choice([0, 20261201, 20261202]),
            added_epoch_ms=r.choice([0, 1_700_000_100_000 + n]),
            is_favorite=r.random() < 0.3, is_hidden=r.random() < 0.05, is_deleted=deleted,
            is_live_photo=r.random() < 0.1, has_adjustments=r.random() < 0.1,
            thumb_checksum=r.choice(["", f"t{n}", f"t{n}b"]),
            medium_checksum=r.choice(["", f"md{n}"]),
            edited_checksum=r.choice(["", f"e{n}"]),
            original_checksum=r.choice(["", f"o{n}"]),
            resources_meta={},
            latitude=r.choice([None, 12.5]), longitude=r.choice([None, 77.5]),
            duration_ms=r.choice([0, 9000]), media_kinds=r.choice([0, 1, 128]),
            in_recently_deleted=deleted and r.random() < 0.5,
            expunge_epoch_ms=r.choice([0, 1_800_000_000_000]),
            details=r.choice([None, AssetDetails(), AssetDetails(camera_make="Make", iso=r.choice([100, 200]))]),
        )

    def batch(self) -> list[AssetRow]:
        size = self.rng.choice([0, 1, 2, 30, 499, 500, 501, 1100])
        return [self.asset() for _ in range(size)]

    def member(self) -> AlbumMemberRow:
        r = self.rng
        return AlbumMemberRow(asset_id=f"a{r.randrange(1400)}", position=r.randrange(5),
                              added_epoch_ms=r.choice([0, 1_700_000_200_000]), is_key_asset=r.random() < 0.1,
                              can_remove=r.random() < 0.2)

    def members(self) -> list[AlbumMemberRow]:
        return [self.member() for _ in range(self.rng.choice([0, 1, 40, 600]))]

    def step(self):  # (what, a call on a SyncDatabase)
        r = self.rng
        kind = r.choice(["assets", "assets", "assets", "replace", "merge", "albums"])
        if kind == "assets":
            rows = self.batch()
            zone = r.choice(["PrimarySync", "SharedSync-1"])
            return kind, lambda db: db.upsert_asset_batch(list(rows), zone_name=zone, crawl_offset=len(rows))
        album = r.choice(self.ALBUMS)
        if kind == "replace":
            members = self.members()
            only = r.choice([None, "PrimarySync"])
            return kind, lambda db: db.replace_album_members("icloud", album, list(members), only_replace_zone=only)
        if kind == "merge":
            ups = [(r.choice(self.ALBUMS), self.member()) for _ in range(r.choice([0, 1, 30, 700]))]
            dels = [(r.choice(self.ALBUMS), f"a{r.randrange(1400)}") for _ in range(r.choice([0, 1, 20]))]
            return kind, lambda db: db.merge_album_relations("icloud", list(ups), list(dels))
        albums = [AlbumRow("icloud", a, "PrimarySync", "album", r.choice(["Trip", "Home"])) for a in self.ALBUMS]
        return kind, lambda db: db.sync_albums_metadata("icloud", list(albums))


class BatchedWritesTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        # Times that these writes store come from the clock: the same for both.
        clock = patch.object(db_mod.time, "time", return_value=1_750_000_000.0)
        clock.start()
        self.addCleanup(clock.stop)

    def test_many_rows_in_a_statement_write_what_a_statement_for_each_did(self) -> None:
        for seed in range(6):
            with self.subTest(seed=seed):
                batched = SyncDatabase(self.tmp / f"batched-{seed}" / "catalog.db")
                each = SyncDatabase(self.tmp / f"each-{seed}" / "catalog.db")
                try:
                    writes = _Writes(seed)
                    for n in range(25):
                        what, call = writes.step()
                        got = call(batched)
                        with patch.object(db_mod, "_insert_rows", _one_by_one):
                            want = call(each)
                        at = f"seed {seed}, step {n}: {what}"
                        self.assertEqual(got, want, at)
                        self.assertEqual(_dump(batched.db_path), _dump(each.db_path), at)
                    # The batches did meet stored rows and each other.
                    rows = _dump(batched.db_path)
                    self.assertGreater(len(rows["assets"]), 500)
                    self.assertGreater(len(rows["album_assets"]), 50)
                    self.assertGreater(rows["catalog_revision"][0][0], len(rows["assets"]) + len(rows["masters"]))
                finally:
                    batched.close()
                    each.close()


# The tables whose rows the app keeps while the revision stands. Written out, not read from the triggers: a
# table that lost its triggers would drop out of what the tests below compare. That these are the tables with
# triggers is checked here, and that they are the tables the app's kept reads use, by the C++ test
# everyTableTheAppShowsMovesTheRevision.
SHOWN_TABLES = ("album_assets", "albums", "assets", "face_crops", "masters", "pending_deletions", "people", "sources")


def _shown(path: Path) -> tuple[int, dict[str, list[tuple]]]:
    """The revision, and every row of the tables the app keeps while it stands."""
    rows = _dump(path)
    return rows["catalog_revision"][0][0], {t: rows[t] for t in SHOWN_TABLES}


class ShownTablesTests(unittest.TestCase):
    def test_the_tables_shown_are_the_tables_whose_every_write_moves_the_revision(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "catalog.db"
            SyncDatabase(path).close()
            with contextlib.closing(sqlite3.connect(path)) as conn:
                triggers = conn.execute("SELECT tbl_name, name FROM sqlite_master WHERE type = 'trigger' "
                                        "AND name LIKE '%_moves_revision' AND tbl_name != 'cache_entries'").fetchall()
        self.assertEqual(sorted(triggers), sorted((t, f"{t}_{event}_moves_revision")
                                                  for t in SHOWN_TABLES for event in ("delete", "insert", "update")))


class DroppedSyncTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        for name, value in (("EAGER_THUMB_PREFETCH", 0), ("CRAWL_PAGE_SIZE", 40)):
            patcher = patch.object(reading_mod, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def test_a_sync_that_drops_anywhere_moves_the_revision_if_it_changed_what_is_shown(self) -> None:
        rng = random.Random(824)
        zone = FakeZone(count=200)
        zone.add_album("A", zone.live[:10].tolist())
        srv, _, _ = make_server(self.tmp, [zone])
        self.addCleanup(srv.shutdown)
        db = self.tmp / "catalog.db"
        changes = [
            lambda: zone.add_new(rng.randrange(1, 60)),
            lambda: zone.set_favorite([rng.choice(zone.live)], rng.random() < 0.5),
            lambda: zone.edit([rng.choice(zone.live)]),
            lambda: zone.soft_delete([rng.choice(zone.live)]),
            lambda: zone.remove_permanently([rng.choice(zone.live)]),
            lambda: zone.rename_album("A", rng.choice(["Trip", "Home"])),
            lambda: zone.add_to_album("A", [rng.choice(zone.live)]),
            lambda: zone.remove_from_album("A", sorted(zone.albums["A"]["members"])[:1]),
            lambda: None,
        ]
        moved = unmoved = dropped = 0
        before = _shown(db)
        for n in range(40):
            for _ in range(rng.randrange(3)):
                rng.choice(changes)()
            fail_at = rng.choice([None, 1, 2, 3, 5, 8, 13])
            asked = [0]

            def drop(kind: str, _offset: int) -> None:
                asked[0] += 1
                if asked[0] == fail_at:
                    raise requests.ConnectionError("dropped")

            zone.fault_hook = drop
            srv._sync_cancel.clear()
            srv._run_sync("incremental")
            zone.fault_hook = None
            dropped += fail_at is not None and asked[0] >= fail_at
            after = _shown(db)
            at = f"round {n}, dropped at request {fail_at} of {asked[0]}"
            # Each row written moves it at least once: a row changed is one gone and one new in the dumps.
            written = sum(max(sum((Counter(after[1][t]) - Counter(before[1][t])).values()),
                              sum((Counter(before[1][t]) - Counter(after[1][t])).values())) for t in after[1])
            self.assertGreaterEqual(after[0] - before[0], written, at)
            unmoved += after[0] == before[0]
            moved += written > 0
            before = after
        self.assertGreater(dropped, 10)
        self.assertGreater(moved, 5)
        self.assertGreater(unmoved, 5)
        srv._run_sync("incremental")  # nothing lost to the drops
        self.assertEqual(db_active_names(db), zone.live_names())
        with contextlib.closing(sqlite3.connect(db)) as conn:
            members = {r[0] for r in conn.execute("SELECT asset_id FROM album_assets WHERE album_id = 'A'")}
        self.assertEqual(members, {zone.asset_name(k) for k in zone.albums["A"]["members"]} & zone.live_names())
        self.assertGreater(len(members), 5)


if __name__ == "__main__":
    unittest.main()
