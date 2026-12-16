"""Tests for the versioned schema migrations shared with the C++ UI (F0.3)."""

from __future__ import annotations

import io
import json
import sqlite3
import stat
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stdout
from pathlib import Path

from chitra_sync import cli, schema
from chitra_sync.db import SyncDatabase

REPO_ROOT = Path(__file__).resolve().parents[2]
SHARE_MIGRATIONS = REPO_ROOT / "share" / "migrations"

# The schema exactly as v0.1 created it, before user_version was used.
V01_SCHEMA = """
CREATE TABLE sources (source_id TEXT PRIMARY KEY, kind TEXT NOT NULL, label TEXT NOT NULL,
    config_json TEXT NOT NULL DEFAULT '{}', last_opened_epoch_ms INTEGER NOT NULL DEFAULT 0);
CREATE TABLE sync_zones (source_id TEXT NOT NULL, zone_name TEXT NOT NULL, sync_token TEXT,
    total_remote_count INTEGER NOT NULL DEFAULT 0, initial_crawl_done INTEGER NOT NULL DEFAULT 0,
    last_sync_epoch_ms INTEGER NOT NULL DEFAULT 0, %CRAWL%
    PRIMARY KEY (source_id, zone_name));
CREATE TABLE masters (source_id TEXT NOT NULL, master_id TEXT NOT NULL, filename TEXT NOT NULL DEFAULT '',
    item_type TEXT NOT NULL DEFAULT 'image', width INTEGER NOT NULL DEFAULT 0, height INTEGER NOT NULL DEFAULT 0,
    original_checksum TEXT NOT NULL DEFAULT '', thumb_checksum TEXT NOT NULL DEFAULT '',
    medium_checksum TEXT NOT NULL DEFAULT '', resources_json TEXT NOT NULL DEFAULT '{}',
    is_deleted INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (source_id, master_id));
CREATE TABLE assets (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, zone_name TEXT NOT NULL DEFAULT '',
    master_id TEXT NOT NULL DEFAULT '', capture_epoch_ms INTEGER NOT NULL DEFAULT 0,
    tz_offset_sec INTEGER NOT NULL DEFAULT 0, local_day INTEGER NOT NULL DEFAULT 0,
    added_epoch_ms INTEGER NOT NULL DEFAULT 0, is_favorite INTEGER NOT NULL DEFAULT 0,
    is_hidden INTEGER NOT NULL DEFAULT 0, is_deleted INTEGER NOT NULL DEFAULT 0,
    is_live_photo INTEGER NOT NULL DEFAULT 0, has_adjustments INTEGER NOT NULL DEFAULT 0,
    edited_checksum TEXT NOT NULL DEFAULT '', local_path TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (source_id, asset_id));
CREATE TABLE cache_entries (cache_key TEXT NOT NULL, tier TEXT NOT NULL, rel_path TEXT NOT NULL,
    size_bytes INTEGER NOT NULL DEFAULT 0, last_access_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (cache_key, tier));
CREATE INDEX idx_assets_active_sort ON assets (is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
INSERT INTO sources VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 1700000000000);
INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done)
    VALUES ('icloud', 'PrimarySync', 'tok', 2, 1);
INSERT INTO masters (source_id, master_id, filename, item_type, thumb_checksum, medium_checksum, resources_json)
    VALUES ('icloud', 'M_img', 'IMG_1.HEIC', 'image', 't1', 'm1', '{}'),
           ('icloud', 'M_vid', 'IMG_2.MOV', 'Movie', 'cs_vid_mp4', 'cs_vid_mp4',
            '{"thumb_image": {"fileChecksum": "cs_poster_thumb"}}'),
           ('icloud', 'M_bad', 'IMG_3.MOV', 'movie', 'keep_t', 'keep_m', 'not json');
INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, edited_checksum)
    VALUES ('icloud', 'A_img', 'PrimarySync', 'M_img', 1700000000000, ''),
           ('icloud', 'A_vid', 'PrimarySync', 'M_vid', 1700000001000, 'cs_vid_mp4'),
           ('icloud', 'A_bad', 'PrimarySync', 'M_bad', 1700000002000, 'old');
"""


def make_v01_db(path: Path, *, with_crawl_offset: bool = True) -> None:
    conn = sqlite3.connect(str(path))
    conn.execute("PRAGMA journal_mode = WAL")
    crawl = "crawl_offset INTEGER NOT NULL DEFAULT 0," if with_crawl_offset else ""
    conn.executescript(V01_SCHEMA.replace("%CRAWL%", crawl))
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


def migration_set(tmp: Path, count: int | None = None, extra: dict[str, str] | None = None) -> list[schema.Migration]:
    """The first ``count`` shipped migrations (all if None) plus ``extra`` files, loaded from a temp dir."""
    folder = tmp / f"set-{count}-{len(extra or {})}-{time.monotonic_ns()}"
    folder.mkdir()
    for src in sorted(SHARE_MIGRATIONS.glob("*.sql"))[:count]:
        (folder / src.name).write_bytes(src.read_bytes())
    for name, sql in (extra or {}).items():
        (folder / name).write_text(sql)
    return schema.load_migrations(folder)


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

    def test_loader_rejects_gaps_and_bad_names(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(schema.MigrationError, "without gaps"):
                migration_set(Path(tmp), 1, {"003_gap.sql": "SELECT 1;"})
            with self.assertRaisesRegex(schema.MigrationError, "NNN_name.sql"):
                migration_set(Path(tmp), 1, {"2_Bad.sql": "SELECT 1;"})
        self.assertEqual(schema.parse_skip_if("-- x\n  -- skip-if: SELECT 1\nSELECT 2;\n"), ("SELECT 1",))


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
        self.assertEqual(result.applied, tuple(range(1, self.latest + 1)))
        self.assertIsNone(result.backup_path)
        self.assertEqual(user_version(self.db), self.latest)
        self.assertEqual(query(self.db, "PRAGMA journal_mode")[0][0], "wal")
        self.assertFalse(schema.backup_dir_for(self.db).exists())
        self.assertFalse(schema.migrate(self.db).migrated)

    def test_v01_database_at_version_zero_is_baselined_in_place(self) -> None:
        make_v01_db(self.db)
        result = schema.migrate(self.db)
        self.assertEqual(result.skipped, (2,))
        self.assertEqual(user_version(self.db), self.latest)
        self.assertEqual(
            data_dump(self.db),
            [
                ("a", "A_bad", "M_bad", "old", 1700000002000, ""),
                ("a", "A_img", "M_img", "", 1700000000000, ""),
                ("a", "A_vid", "M_vid", "cs_poster_thumb", 1700000001000, ""),
                ("m", "M_bad", "video", "keep_t", "keep_m", "{}"),
                ("m", "M_img", "image", "t1", "m1", "{}"),
                ("m", "M_vid", "video", "cs_poster_thumb", "cs_poster_thumb", "{}"),
            ],
        )
        self.assertEqual(query(self.db, "SELECT sync_token, crawl_offset FROM sync_zones"), [("tok", 0)])
        assert result.backup_path is not None
        self.assertEqual(user_version(result.backup_path), 0)
        self.assertEqual(query(result.backup_path, "SELECT item_type FROM masters WHERE master_id = 'M_vid'"),
                         [("Movie",)])
        self.assertEqual(stat.S_IMODE(result.backup_path.stat().st_mode), 0o600)

    def test_pre_crawl_offset_database_gets_the_column(self) -> None:
        make_v01_db(self.db, with_crawl_offset=False)
        result = schema.migrate(self.db)
        self.assertEqual(result.applied, tuple(range(1, self.latest + 1)))
        self.assertEqual(query(self.db, "SELECT crawl_offset FROM sync_zones"), [(0,)])

    def test_partially_migrated_database_runs_only_the_rest(self) -> None:
        schema.migrate(self.db, migrations=migration_set(self.tmp, 2))
        conn = sqlite3.connect(str(self.db))
        conn.execute("INSERT INTO masters (source_id, master_id, item_type) VALUES ('icloud', 'M', 'movie')")
        conn.commit()
        conn.close()
        self.assertEqual(user_version(self.db), 2)
        result = schema.migrate(self.db)
        self.assertEqual((result.from_version, result.applied), (2, tuple(range(3, self.latest + 1))))
        self.assertIsNotNone(result.backup_path)
        self.assertEqual(query(self.db, "SELECT item_type FROM masters"), [("video",)])

    def test_media_kinds_step_marks_existing_videos_and_live_photos(self) -> None:
        schema.migrate(self.db, migrations=migration_set(self.tmp, 7))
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

    def test_failing_migration_rolls_back_and_keeps_bounded_backups(self) -> None:
        make_v01_db(self.db)
        schema.migrate(self.db)
        schema_before, data_before = schema_dump(self.db), data_dump(self.db)
        next_num = self.latest + 1
        broken_name = f"{next_num:03d}_broken.sql"
        guard_name = f"{next_num:03d}_guard.sql"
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

        bad_guard = migration_set(self.tmp, None, {guard_name: "-- skip-if: SELECT nope FROM nowhere\nSELECT 1;\n"})
        with self.assertRaisesRegex(schema.MigrationError, guard_name):
            schema.migrate(self.db, migrations=bad_guard)
        self.assertEqual(user_version(self.db), self.latest)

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

    def test_serve_reports_schema_error_event_and_exits(self) -> None:
        schema.migrate(self.db)
        conn = sqlite3.connect(str(self.db))
        conn.execute(f"PRAGMA user_version = {self.latest + 1}")
        conn.close()
        out = io.StringIO()
        saved_stderr = sys.stderr
        try:
            with redirect_stdout(out):
                rc = cli.main([
                    "serve", "--db", str(self.db), "--cache-dir", str(self.tmp / "cache"),
                    "--session-dir", str(self.tmp / "session"),
                ])
        finally:
            sys.stderr = saved_stderr  # serve wraps stderr in a redacting stream
        self.assertEqual(rc, 3)
        events = [json.loads(line) for line in out.getvalue().splitlines() if line.strip()]
        self.assertEqual(events[0]["event"], "error")
        self.assertEqual(events[0]["code"], "schema_too_new")
        self.assertIn("newer version of Chitra", events[0]["message"])

    def test_loser_waits_for_the_lock_then_skips(self) -> None:
        make_v01_db(self.db)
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
            if not any(winner.execute(q).fetchone() for q in step.skip_if):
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
        for fresh in (True, False):
            db = self.tmp / f"race-{fresh}.db"
            if not fresh:
                make_v01_db(db)
            barrier = threading.Barrier(6)
            results: list[object] = []

            def run(db: Path = db, barrier: threading.Barrier = barrier) -> None:
                barrier.wait()
                try:
                    results.append(schema.migrate(db))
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
            self.assertEqual(user_version(db), self.latest)
            self.assertEqual(len(schema.list_backups(db)), 0 if fresh else 1)


if __name__ == "__main__":
    unittest.main()
