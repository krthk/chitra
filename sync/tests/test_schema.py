"""Tests for the versioned schema migrations shared with the C++ UI (F0.3)."""

from __future__ import annotations

import contextlib
import hashlib
import json
import os
import sqlite3
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import unittest.mock
from pathlib import Path

from chitra_sync import schema
from chitra_sync.db import SyncDatabase

REPO_ROOT = Path(__file__).resolve().parents[2]
SHARE_MIGRATIONS = REPO_ROOT / "share" / "migrations"

# A row in each table the data checks below read.
SAMPLE_ROWS = """
INSERT INTO masters (source_id, master_id, filename, item_type, thumb_checksum, medium_checksum)
    VALUES ('icloud', 'M_img', 'IMG_1.HEIC', 'image', 't1', 'm1');
INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, edited_checksum)
    VALUES ('icloud', 'A_img', 'PrimarySync', 'M_img', 1700000000000, 'e1');
"""

# The version every v0.1 release shipped: 007_baseline.sql.
V01 = 7

# A further step, as the next schema change would add one.
NEXT_STEP = "ALTER TABLE assets ADD COLUMN next_step INTEGER NOT NULL DEFAULT 7;\n"


def make_populated_db(path: Path) -> None:
    schema.migrate(path)
    conn = sqlite3.connect(str(path))
    conn.executescript(SAMPLE_ROWS)
    conn.commit()
    conn.close()


def query(path: Path, sql: str) -> list[tuple]:
    conn = sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)
    try:
        return conn.execute(sql).fetchall()
    finally:
        conn.close()


def user_version(path: Path) -> int:
    return int(query(path, "PRAGMA user_version")[0][0])


def schema_dump(path: Path) -> list[tuple]:
    return query(path, "SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY type, name")


def data_dump(path: Path) -> list[tuple]:
    return query(
        path,
        "SELECT 'm', master_id, item_type, thumb_checksum, medium_checksum, resources_json FROM masters "
        "UNION ALL SELECT 'a', asset_id, master_id, edited_checksum, capture_epoch_ms, '' FROM assets "
        "ORDER BY 1, 2",
    )


def migration_set(tmp: Path, up_to: int | None = None, extra: dict[str, str] | None = None) -> list[schema.Migration]:
    """The shipped migrations up to version ``up_to`` (all if None) plus ``extra`` files, from a temp dir."""
    folder = tmp / f"set-{up_to}-{len(extra or {})}-{time.monotonic_ns()}"
    folder.mkdir()
    for src in sorted(SHARE_MIGRATIONS.glob("*.sql")):
        if up_to is None or int(src.name[:3]) <= up_to:
            (folder / src.name).write_bytes(src.read_bytes())
    for name, sql in (extra or {}).items():
        (folder / name).write_text(sql)
    return schema.load_migrations(folder)


def every_row(path: Path) -> dict[str, list[tuple]]:
    """Every row of every table, every column."""
    tables = [r[0] for r in query(path, "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name")]
    return {t: sorted(query(path, f"SELECT * FROM '{t}'"), key=repr) for t in tables}


def fill_every_table(conn: sqlite3.Connection) -> set[str]:
    """A row in each table that takes one made of plain values; the tables that took none."""
    refused = set()
    for (table,) in conn.execute("SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%'"
                                 ).fetchall():
        columns = conn.execute(f"PRAGMA table_info('{table}')").fetchall()
        values = [2 if "INT" in (c[2] or "").upper() else 2.5 if "REAL" in (c[2] or "").upper() else f"{table}-{c[1]}"
                  for c in columns]
        try:
            conn.execute(f"INSERT INTO '{table}' VALUES ({', '.join('?' * len(values))})", values)
        except sqlite3.IntegrityError:
            refused.add(table)
    return refused


# The normalized schema of a catalog v0.1.1 created (see test_the_baseline_is_the_v01_schema).
V01_SCHEMA_DIGEST = "3bd9e622f28481a6276a289a9c0ceeca380e107c0a3b6022b45128e3abb1b3a4"


def normalized_schema(conn: sqlite3.Connection) -> dict:
    """Columns, indexes, triggers and views, independent of how their DDL was written."""
    out: dict = {}
    for name, kind, table, sql in conn.execute(
            "SELECT name, type, tbl_name, sql FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' ORDER BY name"):
        if kind == "table":
            out[name] = ["table", [list(r[1:6]) for r in conn.execute(f"PRAGMA table_xinfo('{name}')")]]
        elif kind == "index":
            info = next(r for r in conn.execute(f"PRAGMA index_list('{table}')") if r[1] == name)
            columns = [list(r[1:]) for r in conn.execute(f"PRAGMA index_xinfo('{name}')") if r[5]]
            out[name] = ["index", list(info[2:]), columns, " ".join((sql or "").split())]
        else:
            out[name] = [kind, " ".join(sql.split())]
    return out


class SharedSqlTests(unittest.TestCase):
    def test_packaged_migrations_are_the_share_directory_files(self) -> None:
        # chitra_sync/migrations/ holds one symlink per share/migrations file. A new
        # migration needs its link: ln -s ../../../../share/migrations/NNN_x.sql
        # sync/src/chitra_sync/migrations/ (the C++ side embeds the folder itself).
        shared = {p.name: p.read_bytes() for p in SHARE_MIGRATIONS.glob("*.sql")}
        packaged_dir = schema._default_dir()
        packaged = {e.name: e.read_bytes() for e in packaged_dir.iterdir() if e.name.endswith(".sql")}
        self.assertTrue(shared)
        self.assertEqual(sorted(packaged), sorted(shared), "chitra_sync/migrations is missing or has extra files")
        for name, data in shared.items():
            self.assertEqual(packaged[name], data, f"{name} differs from share/migrations")
        self.assertEqual([m.filename for m in schema.load_migrations()], sorted(shared))
        latest = (SHARE_MIGRATIONS / "LATEST").read_text(encoding="utf-8").strip()
        self.assertEqual(latest, sorted(shared)[-1], "share/migrations/LATEST must name the latest migration file")

    def test_loader_rejects_gaps_and_bad_names(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(schema.MigrationError, "without gaps"):
                migration_set(Path(tmp), V01, {"009_gap.sql": "SELECT 1;"})
            with self.assertRaisesRegex(schema.MigrationError, "NNN_name.sql"):
                migration_set(Path(tmp), V01, {"2_Bad.sql": "SELECT 1;"})

    def test_loader_rejects_stale_latest_marker(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "m"
            folder.mkdir()
            (folder / "LATEST").write_text("008_next.sql\n", encoding="utf-8")
            with self.assertRaisesRegex(schema.MigrationError, "LATEST"):
                schema.load_migrations(folder)
            baseline = f"{V01:03d}_baseline.sql"
            (folder / baseline).write_bytes((SHARE_MIGRATIONS / baseline).read_bytes())
            (folder / "008_next.sql").write_text("SELECT 1;", encoding="utf-8")
            (folder / "LATEST").write_bytes(b"\xff\xfe")
            with self.assertRaisesRegex(schema.MigrationError, "LATEST"):
                schema.load_migrations(folder)
            (folder / "LATEST").write_text(f"{baseline}\n", encoding="utf-8")
            with self.assertRaisesRegex(schema.MigrationError, "LATEST"):
                schema.load_migrations(folder)
            (folder / "LATEST").write_text("008_next.sql\n", encoding="utf-8")
            self.assertEqual(schema.load_migrations(folder)[-1].filename, "008_next.sql")

    def test_the_baseline_is_the_v01_schema(self) -> None:
        # Every v0.1.0/v0.1.1 catalog was built by migrations 001-007, squashed into this
        # baseline; the digest was taken from a catalog v0.1.1's own runner created. If this
        # fails, the baseline was edited: v0.1 catalogs no longer match it, so put it back
        # and make the change a new migration step.
        first = schema.load_migrations()[0]
        self.assertEqual(first.filename, f"{V01:03d}_baseline.sql")
        conn = sqlite3.connect(":memory:")
        conn.executescript(first.sql)
        digest = hashlib.sha256(json.dumps(normalized_schema(conn), sort_keys=True).encode()).hexdigest()
        self.assertEqual(digest, V01_SCHEMA_DIGEST)


class MigrateTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.db = self.tmp / "catalog.db"
        self.latest = schema.latest_version()

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_fresh_database_gets_every_step_without_backup(self) -> None:
        result = schema.migrate(self.db)
        self.assertEqual((result.from_version, result.to_version), (0, self.latest))
        self.assertEqual(result.applied, tuple(range(V01, self.latest + 1)))
        self.assertIsNone(result.backup_path)
        self.assertEqual(user_version(self.db), self.latest)
        self.assertEqual(query(self.db, "PRAGMA journal_mode")[0][0], "wal")
        self.assertFalse(schema.backup_dir_for(self.db).exists())
        self.assertFalse(schema.migrate(self.db).migrated)

    def test_v01_catalog_upgrades_to_the_schema_a_new_catalog_gets(self) -> None:
        # A catalog a v0.1 release made: the baseline, a synced zone and a photo.
        schema.migrate(self.db, migrations=migration_set(self.tmp, V01))
        conn = sqlite3.connect(str(self.db))
        conn.executescript(SAMPLE_ROWS)
        conn.execute(
            "INSERT INTO sync_zones (source_id, zone_name, sync_token, initial_crawl_done, locations_backfilled)"
            " VALUES ('icloud', 'PrimarySync', 'tok', 1, 1)"
        )
        conn.commit()
        conn.close()
        data_before = data_dump(self.db)

        result = schema.migrate(self.db)
        self.assertEqual((result.from_version, result.applied), (V01, tuple(range(V01 + 1, self.latest + 1))))
        self.assertIsNotNone(result.backup_path)
        self.assertEqual(data_dump(self.db), data_before)
        self.assertEqual(
            query(self.db, "SELECT zone_name, sync_token, initial_crawl_done FROM sync_zones"),
            [("PrimarySync", "tok", 1)],
        )
        fresh = self.tmp / "fresh.db"
        schema.migrate(fresh)
        self.assertEqual(
            [(t, n, tbl) for t, n, tbl, _ in schema_dump(self.db)],
            [(t, n, tbl) for t, n, tbl, _ in schema_dump(fresh)],
        )
        for (table,) in query(fresh, "SELECT name FROM sqlite_master WHERE type = 'table'"):
            self.assertEqual(
                query(self.db, f"PRAGMA table_xinfo({table})"), query(fresh, f"PRAGMA table_xinfo({table})"), table
            )

    def test_upgrade_removes_only_the_retired_local_folder_rows(self) -> None:
        schema.migrate(self.db, migrations=migration_set(self.tmp, V01))
        conn = sqlite3.connect(str(self.db))
        conn.executescript(
            SAMPLE_ROWS
            + """
            INSERT INTO sources (source_id, kind, label) VALUES
                ('icloud', 'icloud', 'iCloud Photos'), ('local:abc', 'local', 'Pictures');
            INSERT INTO masters (source_id, master_id, thumb_checksum) VALUES ('local:abc', 'L_m', 'lt1');
            INSERT INTO assets (source_id, asset_id, master_id, local_path) VALUES
                ('local:abc', 'L_a', 'L_m', '/media/photos/a.jpg'),
                ('local:abc', 'L_b', '', '/media/photos/b.jpg');
            INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES
                ('lt1', 'thumb', 'thumbs/lt/lt1.jpg'), ('local:abc|L_b', 'thumb', 'thumbs/lb.jpg'),
                ('t1', 'thumb', 'thumbs/t1.jpg'), ('m1', 'display', 'display/m1.jpg');
            """
        )
        conn.commit()
        conn.close()
        schema.migrate(self.db)
        self.assertEqual(query(self.db, "SELECT source_id FROM sources"), [("icloud",)])
        self.assertEqual(query(self.db, "SELECT source_id, asset_id FROM assets"), [("icloud", "A_img")])
        self.assertEqual(query(self.db, "SELECT source_id, master_id FROM masters"), [("icloud", "M_img")])
        # The cached thumbnails stay accounted for; ThumbnailCap evicts photo-less ones first.
        self.assertEqual(query(self.db, "SELECT cache_key FROM cache_entries ORDER BY 1"),
                         [("local:abc|L_b",), ("lt1",), ("m1",), ("t1",)])

    def test_pre_release_catalog_is_refused_untouched(self) -> None:
        conn = sqlite3.connect(str(self.db))
        conn.execute("CREATE TABLE assets (asset_id TEXT)")
        conn.execute(f"PRAGMA user_version = {V01 - 1}")
        conn.close()
        before = self.db.read_bytes()
        with self.assertRaises(schema.MigrationError) as ctx:
            schema.migrate(self.db)
        self.assertIn("pre-release build", str(ctx.exception))
        self.assertIn("Chitra 0.1.1", str(ctx.exception))
        self.assertEqual(self.db.read_bytes(), before)
        self.assertFalse(schema.backup_dir_for(self.db).exists())

    def test_media_kinds_step_marks_existing_videos_and_live_photos(self) -> None:
        schema.migrate(self.db, migrations=migration_set(self.tmp, V01))
        conn = sqlite3.connect(str(self.db))
        conn.executescript(
            """
            INSERT INTO masters (source_id, master_id, item_type) VALUES
                ('icloud', 'M_img', 'image'), ('icloud', 'M_live', 'image'), ('icloud', 'M_vid', 'video');
            INSERT INTO assets (source_id, asset_id, master_id, is_live_photo) VALUES
                ('icloud', 'A_img', 'M_img', 0), ('icloud', 'A_live', 'M_live', 1),
                ('icloud', 'A_vid', 'M_vid', 0), ('icloud', 'A_orphan', 'M_gone', 0);
            INSERT INTO sync_zones (source_id, zone_name, initial_crawl_done) VALUES ('icloud', 'PrimarySync', 1);
            """
        )
        conn.commit()
        conn.close()
        result = schema.migrate(self.db)
        self.assertIn(8, result.applied)
        self.assertEqual(
            query(self.db, "SELECT asset_id, media_kinds FROM assets ORDER BY asset_id"),
            [("A_img", 0), ("A_live", 2), ("A_orphan", 0), ("A_vid", 1)],
        )
        # Every zone synced before the step still owes the backfill of the other kinds.
        self.assertEqual(
            query(self.db, "SELECT media_kinds_backfilled, media_kinds_backfill_rowid FROM sync_zones"), [(0, 0)]
        )

    def test_photos_filed_as_videos_become_images(self) -> None:
        schema.migrate(self.db, migrations=migration_set(self.tmp, 11))
        conn = sqlite3.connect(str(self.db))
        conn.executescript(
            """
            INSERT INTO masters (source_id, master_id, filename, item_type) VALUES
                ('icloud', 'M_webp', 'Photo.WEBP', 'video'), ('icloud', 'M_gif', 'a.gif', 'video'),
                ('icloud', 'M_mov', 'IMG_1.MOV', 'video'), ('icloud', 'M_heic', 'IMG_2.HEIC', 'image'),
                ('icloud', 'M_jp2', 'b.jp2', 'video'), ('icloud', 'M_psd', 'c.psd', 'video');
            INSERT INTO assets (source_id, asset_id, master_id, media_kinds, duration_ms, has_adjustments, edited_checksum) VALUES
                ('icloud', 'A_webp', 'M_webp', 1, 5000, 1, 'poster'),  -- an edited photo
                ('icloud', 'A_gif', 'M_gif', 257, 0, 0, 'med'),
                ('icloud', 'A_mov', 'M_mov', 1, 4000, 1, 'edit'),
                ('icloud', 'A_heic', 'M_heic', 2, 0, 0, 'med'),
                ('icloud', 'A_jp2', 'M_jp2', 1, 0, 0, 'med'), ('icloud', 'A_psd', 'M_psd', 1, 0, 0, 'med');
            """
        )
        conn.commit()
        conn.close()
        self.assertIn(12, schema.migrate(self.db).applied)
        self.assertEqual(
            query(self.db, "SELECT master_id, item_type FROM masters ORDER BY master_id"),
            [("M_gif", "image"), ("M_heic", "image"), ("M_jp2", "image"), ("M_mov", "video"),
             ("M_psd", "image"), ("M_webp", "image")],
        )
        # Video bit and runtime go; only an edited photo loses its (poster) display checksum.
        self.assertEqual(
            query(self.db, "SELECT asset_id, media_kinds, duration_ms, edited_checksum FROM assets ORDER BY asset_id"),
            [("A_gif", 256, 0, "med"), ("A_heic", 2, 0, "med"), ("A_jp2", 0, 0, "med"),
             ("A_mov", 1, 4000, "edit"), ("A_psd", 0, 0, "med"), ("A_webp", 0, 0, "")],
        )

    def test_recently_deleted_step_keeps_every_row_and_shows_none_until_a_listing(self) -> None:
        schema.migrate(self.db, migrations=migration_set(self.tmp, 15))
        conn = sqlite3.connect(str(self.db))
        conn.executescript(
            """
            INSERT INTO assets (source_id, asset_id, is_deleted) VALUES
                ('icloud', 'A_live', 0), ('icloud', 'A_deleted', 1), ('icloud', 'A_also_deleted', 1);
            INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('icloud|A_deleted', 'display', 'display/d.jpg');
            """
        )
        conn.commit()
        conn.close()
        self.assertIn(16, schema.migrate(self.db).applied)
        # A deleted row may be in Recently Deleted or gone for good: only iCloud's listing says.
        self.assertEqual(
            query(self.db, "SELECT asset_id, is_deleted, in_recently_deleted, expunge_epoch_ms FROM assets ORDER BY 1"),
            [("A_also_deleted", 1, 0, 0), ("A_deleted", 1, 0, 0), ("A_live", 0, 0, 0)],
        )
        self.assertEqual(query(self.db, "SELECT COUNT(*) FROM cache_entries"), [(1,)])
        plan = query(self.db, "EXPLAIN QUERY PLAN SELECT COUNT(*) FROM assets WHERE in_recently_deleted != 0")
        self.assertIn("idx_assets_recently_deleted", plan[0][3])

    def test_asset_details_step_leaves_every_synced_zone_its_backfill(self) -> None:
        for start in (V01, 16):
            with self.subTest(start):
                db = self.tmp / f"from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.executescript(SAMPLE_ROWS + """
                    INSERT INTO sync_zones (source_id, zone_name, sync_token, initial_crawl_done)
                        VALUES ('icloud', 'PrimarySync', 'tok', 1);
                """)
                conn.commit()
                conn.close()
                before = data_dump(db)
                self.assertIn(17, schema.migrate(db).applied)
                self.assertEqual(data_dump(db), before)
                self.assertEqual(query(db, "SELECT COUNT(*) FROM asset_details"), [(0,)])
                self.assertEqual(
                    query(db, "SELECT sync_token, initial_crawl_done, details_backfilled, details_backfill_rowid"
                              " FROM sync_zones"), [("tok", 1, 0, 0)])

    def test_people_step_leaves_every_synced_zone_its_people_to_read(self) -> None:
        for start in (V01, 18):
            with self.subTest(start):
                db = self.tmp / f"people-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.executescript(SAMPLE_ROWS + """
                    INSERT INTO sync_zones (source_id, zone_name, sync_token, initial_crawl_done)
                        VALUES ('icloud', 'PrimarySync', 'tok', 1);
                """)
                conn.commit()
                conn.close()
                before = data_dump(db)
                self.assertIn(19, schema.migrate(db).applied)
                self.assertEqual(data_dump(db), before)
                self.assertEqual(query(db, "SELECT sync_token, initial_crawl_done, people_backfilled, people_sync_token"
                                           " FROM sync_zones"), [("tok", 1, 0, None)])

    def test_faces_step_leaves_every_synced_zone_its_faces_to_read(self) -> None:
        for start in (V01, 19):
            with self.subTest(start):
                db = self.tmp / f"faces-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.executescript(SAMPLE_ROWS + """
                    INSERT INTO sync_zones (source_id, zone_name, sync_token, initial_crawl_done)
                        VALUES ('icloud', 'PrimarySync', 'tok', 1);
                """)
                conn.commit()
                conn.close()
                before = data_dump(db)
                self.assertIn(20, schema.migrate(db).applied)
                self.assertEqual(data_dump(db), before)
                self.assertEqual(query(db, "SELECT COUNT(*) FROM asset_faces"), [(0,)])
                self.assertEqual(query(db, "SELECT sync_token, initial_crawl_done, faces_backfilled, faces_sync_token"
                                           " FROM sync_zones"), [("tok", 1, 0, None)])

    def test_album_members_step_leaves_every_album_to_read_and_keeps_its_members(self) -> None:
        for start in (V01, 17):
            with self.subTest(start):
                db = self.tmp / f"albums-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.executescript("""
                    INSERT INTO albums (source_id, album_id, title, sync_tag) VALUES
                        ('icloud', 'trip', 'Trip', 't1'), ('icloud_shared', 'friends', 'Friends', 't2');
                    INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'trip', 'A1');
                    INSERT INTO sync_zones (source_id, zone_name, initial_crawl_done)
                        VALUES ('icloud', 'PrimarySync:AlbumMembers', 1);
                """)
                conn.commit()
                conn.close()
                self.assertIn(18, schema.migrate(db).applied)
                self.assertEqual(query(db, "SELECT album_id, title, sync_tag, members_pending FROM albums ORDER BY 1"),
                                 [("friends", "Friends", "", 1), ("trip", "Trip", "t1", 1)])  # 024 clears a tag
                self.assertEqual(query(db, "SELECT album_id, asset_id FROM album_assets"), [("trip", "A1")])
                self.assertEqual(query(db, "SELECT zone_name, initial_crawl_done FROM sync_zones"),
                                 [("PrimarySync:AlbumMembers", 1)])

    def test_can_post_step_offers_no_album_until_a_listing_says_so(self) -> None:
        for start in (V01, 20):
            with self.subTest(start):
                db = self.tmp / f"can-post-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.execute("INSERT INTO albums (source_id, album_id, title, sync_tag) VALUES"
                             " ('icloud', 'trip', 'Trip', 't1'), ('icloud_shared', 'friends', 'Friends', 't2')")
                conn.commit()
                conn.close()
                self.assertIn(21, schema.migrate(db).applied)
                self.assertEqual(query(db, "SELECT album_id, title, sync_tag, can_post FROM albums ORDER BY 1"),
                                 [("friends", "Friends", "", 0), ("trip", "Trip", "t1", 0)])  # 024 clears a tag

    def test_album_adds_waiting_step_starts_with_nothing_waiting(self) -> None:
        for start in (V01, 21):
            with self.subTest(start):
                db = self.tmp / f"waiting-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                make_rows = sqlite3.connect(str(db))
                make_rows.executescript(SAMPLE_ROWS)
                make_rows.commit()
                make_rows.close()
                data_before = data_dump(db)
                self.assertIn(22, schema.migrate(db).applied)
                self.assertEqual(data_dump(db), data_before)
                self.assertEqual(query(db, "SELECT * FROM album_adds_waiting"), [])
                waiting = SyncDatabase(db)
                try:
                    waiting.wait_to_add("trip", ["A_img"])
                    self.assertEqual(waiting.waiting_adds(), {"trip": ["A_img"]})
                finally:
                    waiting.close()

    def test_can_remove_step_has_every_shared_album_read_again_and_keeps_its_posts(self) -> None:
        for start in (V01, 23):
            with self.subTest(start):
                db = self.tmp / f"can-remove-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.executescript("""
                    INSERT INTO albums (source_id, album_id, title, sync_tag) VALUES
                        ('icloud', 'trip', 'Trip', 't1'), ('icloud_shared', 'friends', 'Friends', 't2');
                    INSERT INTO album_assets (source_id, album_id, asset_id, position) VALUES
                        ('icloud', 'trip', 'A', 3), ('icloud_shared', 'friends', 'S', 4);""")
                conn.commit()
                conn.close()
                self.assertIn(24, schema.migrate(db).applied)
                self.assertEqual(query(db, "SELECT album_id, sync_tag FROM albums ORDER BY 1"),
                                 [("friends", ""), ("trip", "t1")])
                self.assertEqual(query(db, "SELECT album_id, asset_id, position, can_remove FROM album_assets"
                                           " ORDER BY 1"),
                                 [("friends", "S", 4, 0), ("trip", "A", 3, 0)])

    def test_shared_posts_step_keeps_queued_uploads_and_posts_none_of_them(self) -> None:
        for start in (11, 24):  # from the first catalog with an upload queue
            with self.subTest(start):
                db = self.tmp / f"posts-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                make_rows = sqlite3.connect(str(db))
                make_rows.executescript(SAMPLE_ROWS)
                make_rows.execute("INSERT INTO upload_queue (path, album_id, state, created_ms)"
                                  " VALUES ('/synthetic/a.jpg', NULL, 'queued', 1), ('/synthetic/b.jpg', 'trip', 'failed', 2)")
                make_rows.commit()
                make_rows.close()
                data_before = data_dump(db)
                self.assertIn(25, schema.migrate(db).applied)
                self.assertEqual(query(db, "SELECT path, album_id, post_album_id, state FROM upload_queue ORDER BY 1"),
                                 [("/synthetic/a.jpg", None, None, "queued"), ("/synthetic/b.jpg", "trip", None, "failed")])
                self.assertEqual(query(db, "SELECT * FROM shared_posts_waiting"), [])
                self.assertEqual(data_dump(db), data_before)
                catalog = SyncDatabase(db)
                try:
                    (row,) = catalog.enqueue_uploads([{"path": "/synthetic/c.jpg"}], post_album_id="friends")
                    self.assertTrue(catalog.finish_upload(row["upload_id"], "A_c"))
                    self.assertEqual(catalog.waiting_posts(), {"friends": {"A_c": unittest.mock.ANY}})
                    catalog.clear_icloud_library()
                    self.assertEqual(catalog.waiting_posts(), {})
                finally:
                    catalog.close()

    def test_contributors_step_leaves_every_synced_zone_its_pass_and_its_share_record_to_read(self) -> None:
        for start in (V01, 27):
            with self.subTest(start):
                db = self.tmp / f"contributors-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                conn = sqlite3.connect(str(db))
                conn.executescript(SAMPLE_ROWS + """
                    INSERT INTO sync_zones (source_id, zone_name, sync_token, initial_crawl_done)
                        VALUES ('icloud', 'SharedSync-1A2B', 'tok', 1);
                """)
                conn.commit()
                conn.close()
                before = data_dump(db)
                self.assertIn(28, schema.migrate(db).applied)
                self.assertEqual(data_dump(db), before)
                self.assertEqual(query(db, "SELECT (SELECT COUNT(*) FROM asset_contributors),"
                                           " (SELECT COUNT(*) FROM library_members)"), [(0, 0)])
                self.assertEqual(query(db, "SELECT sync_token, initial_crawl_done, contributors_backfilled,"
                                           " contributors_backfill_rowid, members_read FROM sync_zones"),
                                 [("tok", 1, 0, 0, 0)])

    def test_revision_step_moves_with_each_row_of_what_the_app_shows(self) -> None:
        # Which tables those are is checked against the app's reads by everyTableTheAppShowsMovesTheRevision.
        for start in (V01, 25):
            with self.subTest(start):
                db = self.tmp / f"revision-from-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                make_rows = sqlite3.connect(str(db))
                make_rows.executescript(SAMPLE_ROWS)
                make_rows.close()
                data_before = data_dump(db)
                self.assertIn(26, schema.migrate(db).applied)
                self.assertEqual(data_dump(db), data_before)
                conn = sqlite3.connect(str(db))
                self.addCleanup(conn.close)

                def moved(sql: str) -> int:
                    before = conn.execute("SELECT revision FROM catalog_revision").fetchone()[0]
                    conn.execute(sql)
                    return conn.execute("SELECT revision FROM catalog_revision").fetchone()[0] - before

                self.assertEqual(moved("UPDATE assets SET is_favorite = 1"), 1)
                self.assertEqual(moved("UPDATE masters SET width = 5"), 1)
                self.assertEqual(moved("UPDATE assets SET is_favorite = 1 WHERE asset_id = 'none'"), 0)
                self.assertEqual(moved("INSERT INTO assets (source_id, asset_id) VALUES ('icloud', 'A_img') "
                                       "ON CONFLICT DO UPDATE SET is_favorite = 1 WHERE is_favorite != 1"), 0)
                self.assertEqual(moved("INSERT OR REPLACE INTO assets (source_id, asset_id) VALUES ('icloud', 'A_img')"), 1)
                self.assertEqual(moved("INSERT INTO album_assets (source_id, album_id, asset_id) "
                                       "VALUES ('icloud', 'a', '1'), ('icloud', 'a', '2'), ('icloud', 'b', '3')"), 3)
                self.assertEqual(moved("DELETE FROM album_assets WHERE album_id = 'a'"), 2)
                # What every sync and download writes.
                self.assertEqual(moved("INSERT INTO sync_zones (source_id, zone_name) VALUES ('icloud', 'PrimarySync')"), 0)
                self.assertEqual(moved("UPDATE sync_zones SET sync_token = 'next'"), 0)
                self.assertEqual(moved("INSERT INTO cache_entries (cache_key, tier, rel_path) "
                                       "VALUES ('k', 'thumb', 't'), ('k', 'preview', 'p')"), 0)
                self.assertEqual(moved("DELETE FROM cache_entries WHERE tier = 'thumb'"), 0)
                self.assertEqual(moved("DELETE FROM cache_entries"), 1)

    def test_revision_step_from_every_version_keeps_every_row_and_fails_whole(self) -> None:
        # 026 only adds the revision and its triggers: from each schema a catalog can have, every row of
        # every table stays as it was, and a step that fails halfway leaves no trigger behind.
        step = (SHARE_MIGRATIONS / "026_catalog_revision.sql").read_text()
        for start in range(V01, 26):
            with self.subTest(start):
                db = self.tmp / f"every-{start}.db"
                schema.migrate(db, migrations=migration_set(self.tmp, start))
                with contextlib.closing(sqlite3.connect(str(db))) as conn, conn:
                    conn.executescript(SAMPLE_ROWS)
                    refused = fill_every_table(conn)
                    if start >= 11:  # its states are checked: an upload waiting, as a real queue holds one
                        self.assertEqual(refused, {"upload_queue"})
                        conn.execute("INSERT INTO upload_queue (path, album_id, state, created_ms)"
                                     " VALUES ('/synthetic/a.jpg', 'trip', 'queued', 1)")
                    else:
                        self.assertEqual(refused, set())
                self.assertEqual([t for t, rows in every_row(db).items() if not rows], [])
                schema.migrate(db, migrations=migration_set(self.tmp, 25))
                schema_before, rows_before = schema_dump(db), every_row(db)
                with self.assertRaises(schema.MigrationError):
                    schema.migrate(db, migrations=migration_set(self.tmp, 25, {
                        "026_catalog_revision.sql": step + "INSERT INTO no_such_table VALUES (1);\n"}))
                self.assertEqual(user_version(db), 25)
                self.assertEqual(schema_dump(db), schema_before)
                self.assertEqual(every_row(db), rows_before)
                self.assertEqual(schema.migrate(db, migrations=migration_set(self.tmp, 26)).applied, (26,))
                after = every_row(db)
                self.assertEqual(after.pop("catalog_revision"), [(1,)])
                self.assertEqual(after, rows_before)

    def test_next_step_runs_only_the_new_step_after_a_backup(self) -> None:
        make_populated_db(self.db)
        data_before = data_dump(self.db)
        name = f"{self.latest + 1:03d}_next.sql"
        result = schema.migrate(self.db, migrations=migration_set(self.tmp, None, {name: NEXT_STEP}))
        self.assertEqual((result.from_version, result.applied), (self.latest, (self.latest + 1,)))
        self.assertEqual(query(self.db, "SELECT next_step FROM assets"), [(7,)])
        assert result.backup_path is not None
        self.assertEqual(user_version(result.backup_path), self.latest)
        self.assertEqual(data_dump(result.backup_path), data_before)
        self.assertEqual(stat.S_IMODE(result.backup_path.stat().st_mode), 0o600)

    @unittest.skipIf(os.geteuid() == 0, "root can read every folder")
    def test_backups_out_of_reach_are_not_taken_for_none(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            closed = Path(tmp, "closed")
            (closed / "backups").mkdir(parents=True)
            db_path = Path(tmp, "catalog.db")
            self.assertEqual(schema.list_backups(db_path), [])
            schema.backup_dir_for(db_path).symlink_to(closed / "backups")
            closed.chmod(0)
            try:
                with self.assertRaises(PermissionError):
                    schema.list_backups(db_path)
            finally:
                closed.chmod(0o700)

    def test_failing_migration_rolls_back_and_keeps_bounded_backups(self) -> None:
        make_populated_db(self.db)
        schema_before, data_before = schema_dump(self.db), data_dump(self.db)
        broken_name = f"{self.latest + 1:03d}_broken.sql"
        broken = migration_set(self.tmp, None, {
            broken_name: "CREATE TABLE half_done (x);\n"
                         "UPDATE assets SET edited_checksum = 'clobbered';\n"
                         "INSERT INTO no_such_table VALUES (1);\n",
        })
        backups = []
        for _ in range(5):
            with self.assertRaises(schema.MigrationError) as ctx:
                schema.migrate(self.db, migrations=broken)
            err = ctx.exception
            self.assertIn(broken_name, str(err))
            self.assertIn("no_such_table", str(err))
            self.assertIn("Nothing was changed", str(err))
            assert err.backup_path is not None
            self.assertTrue(err.backup_path.exists())
            self.assertIn(str(err.backup_path), str(err))
            backups.append(err.backup_path)
        self.assertEqual(user_version(self.db), self.latest)
        self.assertEqual(schema_dump(self.db), schema_before)
        self.assertEqual(data_dump(self.db), data_before)
        kept = schema.list_backups(self.db)
        self.assertEqual(len(kept), schema.MAX_BACKUPS)
        self.assertEqual(kept[-1], backups[-1])
        self.assertEqual(data_dump(kept[-1]), data_before)

    def test_too_new_database_is_never_written(self) -> None:
        schema.migrate(self.db)
        conn = sqlite3.connect(str(self.db))
        conn.execute(f"PRAGMA user_version = {self.latest + 1}")
        conn.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        conn.close()
        before = self.db.read_bytes()
        with self.assertRaises(schema.SchemaTooNewError) as ctx:
            SyncDatabase(self.db)
        self.assertIn("newer version of Chitra", str(ctx.exception))
        self.assertEqual(ctx.exception.code, "schema_too_new")
        self.assertEqual(self.db.read_bytes(), before)
        self.assertFalse(schema.backup_dir_for(self.db).exists())

    def test_start_reports_schema_error_event_and_exits(self) -> None:
        schema.migrate(self.db)
        conn = sqlite3.connect(str(self.db))
        conn.execute(f"PRAGMA user_version = {self.latest + 1}")
        conn.close()
        proc = subprocess.run(
            [sys.executable, "-m", "chitra_sync.cli", "start", "--db", str(self.db), "--cache-dir",
             str(self.tmp / "cache"), "--session-dir", str(self.tmp / "session")],
            stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 3, proc.stderr)
        events = [json.loads(line) for line in proc.stdout.splitlines()]
        self.assertEqual(events[0]["event"], "error")
        self.assertEqual(events[0]["code"], "schema_too_new")
        self.assertIn("newer version of Chitra", events[0]["message"])
        self.assertIn("newer version of Chitra", proc.stderr)

    def test_loser_waits_for_the_lock_then_skips(self) -> None:
        # Hold the write lock as another process mid-migration would, then finish its job.
        winner = sqlite3.connect(str(self.db), autocommit=True)
        winner.execute("BEGIN IMMEDIATE")
        results: list[schema.MigrationResult | BaseException] = []

        def run() -> None:
            try:
                results.append(schema.migrate(self.db))
            except BaseException as exc:  # noqa: BLE001 - reported below
                results.append(exc)

        loser = threading.Thread(target=run)
        loser.start()
        time.sleep(0.3)
        self.assertTrue(loser.is_alive(), "the loser must wait for the lock")
        for step in schema.load_migrations():
            winner.executescript(step.sql)
        winner.execute(f"PRAGMA user_version = {self.latest}")
        winner.execute("COMMIT")
        winner.close()
        loser.join(30)
        self.assertEqual(len(results), 1)
        result = results[0]
        self.assertIsInstance(result, schema.MigrationResult)
        assert isinstance(result, schema.MigrationResult)
        self.assertFalse(result.migrated)
        self.assertEqual(schema.list_backups(self.db), [])

    def test_wal_switch_waits_for_a_writer_instead_of_failing(self) -> None:
        # A rollback-journal writer holding RESERVED makes PRAGMA journal_mode = WAL
        # fail at once ("database is locked") without calling the busy handler; this
        # is how 6-way first opens lost the race. The runner must wait it out.
        holder = sqlite3.connect(str(self.db), autocommit=True)
        holder.execute("CREATE TABLE IF NOT EXISTS t (x)")
        holder.execute("BEGIN IMMEDIATE")
        results: list[object] = []

        def run() -> None:
            try:
                results.append(schema.migrate(self.db))
            except BaseException as exc:  # noqa: BLE001 - reported below
                results.append(exc)

        t = threading.Thread(target=run)
        t.start()
        time.sleep(0.3)
        self.assertTrue(t.is_alive(), "migrate must wait for the writer, not fail")
        holder.execute("COMMIT")
        holder.close()
        t.join(30)
        self.assertEqual(len(results), 1)
        self.assertIsInstance(results[0], schema.MigrationResult)
        self.assertEqual(user_version(self.db), self.latest)

    def test_concurrent_opens_migrate_once(self) -> None:
        steps = migration_set(self.tmp, None, {f"{self.latest + 1:03d}_next.sql": NEXT_STEP})
        for fresh in (True, False):
            db = self.tmp / f"race-{fresh}.db"
            if not fresh:
                make_populated_db(db)
            barrier = threading.Barrier(6)
            results: list[object] = []

            def run(db: Path = db, barrier: threading.Barrier = barrier) -> None:
                barrier.wait()
                try:
                    results.append(schema.migrate(db, migrations=steps))
                except BaseException as exc:  # noqa: BLE001 - reported below
                    results.append(exc)

            threads = [threading.Thread(target=run) for _ in range(6)]
            for t in threads:
                t.start()
            for t in threads:
                t.join(60)
            errors = [r for r in results if isinstance(r, BaseException)]
            self.assertEqual(errors, [])
            self.assertEqual(sum(1 for r in results if r.migrated), 1)  # type: ignore[union-attr]
            self.assertEqual(user_version(db), self.latest + 1)
            self.assertEqual(len(schema.list_backups(db)), 0 if fresh else 1)


if __name__ == "__main__":
    unittest.main()
