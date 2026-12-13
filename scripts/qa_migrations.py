#!/usr/bin/env python3
"""Verify the staged binary and the installed sidecar upgrade, keep and refuse catalogs (F0.3).

Usage: qa_migrations.py <stage-prefix> <sidecar-python> <artifacts-dir>

Every catalog here is a synthetic v0.1-shaped fixture in a private temp dir;
the user's storage is never read or written.
"""
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SHARE_MIGRATIONS = ROOT / "share/migrations"

# Chitra v0.1 before versioning: user_version 0, no sync_zones.crawl_offset, a legacy 'movie' row.
V01_FIXTURE = """
CREATE TABLE sources (source_id TEXT PRIMARY KEY, kind TEXT NOT NULL, label TEXT NOT NULL,
    config_json TEXT NOT NULL DEFAULT '{}', last_opened_epoch_ms INTEGER NOT NULL DEFAULT 0);
CREATE TABLE sync_zones (source_id TEXT NOT NULL, zone_name TEXT NOT NULL, sync_token TEXT,
    total_remote_count INTEGER NOT NULL DEFAULT 0, initial_crawl_done INTEGER NOT NULL DEFAULT 0,
    last_sync_epoch_ms INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (source_id, zone_name));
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
INSERT INTO sources VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 1700000000000);
INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done)
    VALUES ('icloud', 'PrimarySync', 'tok_fixture', 2, 0);
INSERT INTO masters (source_id, master_id, filename, item_type, thumb_checksum, medium_checksum, resources_json)
    VALUES ('icloud', 'M_img', 'IMG_0001.HEIC', 'image', 't1', 'm1', '{}'),
           ('icloud', 'M_vid', 'IMG_0002.MOV', 'movie', 'cs_vid_mp4', 'cs_vid_mp4',
            '{"thumb_image": {"checksum": "cs_poster_thumb"}, "medium_image": {"checksum": "cs_poster_med"}}');
INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, edited_checksum)
    VALUES ('icloud', 'A_img', 'PrimarySync', 'M_img', 1700000000000, 20231114, ''),
           ('icloud', 'A_vid', 'PrimarySync', 'M_vid', 1700000001000, 20231114, 'cs_vid_mp4');
"""


def seed_v01(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(path)
    conn.execute("PRAGMA journal_mode = WAL")
    conn.executescript(V01_FIXTURE)
    conn.commit()
    conn.close()


def query(path: Path, sql: str) -> list:
    conn = sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)
    try:
        return conn.execute(sql).fetchall()
    finally:
        conn.close()


def latest_version() -> int:
    return len(sorted(SHARE_MIGRATIONS.glob("[0-9][0-9][0-9]_*.sql")))


def backups(db: Path) -> list:
    return sorted((db.parent / "backups").glob(f"{db.stem}-*.db"))


def check_upgraded(db: Path, expected_backups: int) -> None:
    """Fail unless db holds the fixture's data at the newest schema, with the v0 backup kept."""
    def need(condition: bool, message: str) -> None:
        if not condition:
            raise SystemExit(f"{db}: {message}")

    version = query(db, "PRAGMA user_version")[0][0]
    need(version == latest_version(), f"user_version {version}, expected {latest_version()}")
    need(query(db, "SELECT zone_name, sync_token, crawl_offset FROM sync_zones")
         == [("PrimarySync", "tok_fixture", 0)], "sync_zones not upgraded/preserved (crawl_offset)")
    need(query(db, "SELECT master_id, item_type, thumb_checksum, medium_checksum FROM masters ORDER BY 1")
         == [("M_img", "image", "t1", "m1"), ("M_vid", "video", "cs_poster_thumb", "cs_poster_med")],
         "masters not upgraded/preserved (legacy movie)")
    need(query(db, "SELECT asset_id, edited_checksum FROM assets ORDER BY 1")
         == [("A_img", ""), ("A_vid", "cs_poster_med")], "assets not upgraded/preserved")
    kept = backups(db)
    need(len(kept) == expected_backups, f"{len(kept)} backups, expected {expected_backups}")
    need(query(kept[0], "PRAGMA user_version")[0][0] == 0
         and query(kept[0], "SELECT item_type FROM masters WHERE master_id = 'M_vid'") == [("movie",)],
         "backup is not the untouched version-0 catalog")


def make_too_new(db: Path) -> str:
    conn = sqlite3.connect(db)
    conn.execute(f"PRAGMA user_version = {latest_version() + 1}")
    conn.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    conn.close()
    return hashlib.sha256(db.read_bytes()).hexdigest()


def run(argv, env, timeout=60, stdin=subprocess.DEVNULL) -> subprocess.CompletedProcess:
    print("$", " ".join(map(str, argv)), flush=True)
    proc = subprocess.run(list(map(str, argv)), env=env, stdin=stdin, capture_output=True, text=True,
                          timeout=timeout)
    for stream in (proc.stdout, proc.stderr):
        if stream.strip():
            print(stream.rstrip())
    return proc


def check_staged_binary(stage: Path, artifacts: Path, temp: Path) -> None:
    # Qt may route warnings to journald; force stderr so the refusal message is in the log.
    env = dict(os.environ, OMARCHY_LOOK_SIZE="960x640", OMARCHY_LOOK_DELAY_MS="600", QT_FORCE_STDERR_LOGGING="1")
    for variable in ("XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME"):
        env[variable] = str(temp / "app" / variable.lower())
        Path(env[variable]).mkdir(parents=True, mode=0o700)
    db = Path(env["XDG_DATA_HOME"]) / "chitra/catalog.db"
    seed_v01(db)
    binary = stage / "bin/chitra"

    for attempt, shot in enumerate(("installed-migration.png", "installed-migration-restart.png")):
        proc = run([binary], dict(env, OMARCHY_LOOK_SCREENSHOT=str(artifacts / shot)))
        if proc.returncode != 0:
            raise SystemExit(f"staged chitra exited {proc.returncode}")
        # The restart must take the fast path: same data, still exactly one backup.
        check_upgraded(db, expected_backups=1)
        print(f"staged chitra run {attempt + 1}: catalog at v{latest_version()}, one v0 backup kept")

    digest = make_too_new(db)
    proc = run([binary], dict(env, OMARCHY_LOOK_SCREENSHOT=str(artifacts / "installed-too-new.png")))
    if proc.returncode != 0:
        raise SystemExit(f"staged chitra exited {proc.returncode} on a too-new catalog")
    if "newer version of Chitra" not in proc.stderr:
        raise SystemExit("staged chitra did not report the too-new catalog")
    if hashlib.sha256(db.read_bytes()).hexdigest() != digest or len(backups(db)) != 1:
        raise SystemExit("staged chitra modified or backed up a too-new catalog")
    print("staged chitra refused a too-new catalog without modifying it")


def check_sidecar(python: Path, temp: Path) -> None:
    # No PYTHONPATH: the sidecar must find chitra_sync and its SQL where it is installed.
    env = {k: v for k, v in os.environ.items() if k != "PYTHONPATH"}
    probe = run([python, "-P", "-c",
                 "import json, importlib.metadata as m, chitra_sync, chitra_sync.schema as s; "
                 "d = s._default_dir(); package = m.distribution('chitra-sync'); "
                 "print(json.dumps({'module': chitra_sync.__file__, 'migrations': str(d), "
                 "'license': package.metadata.get('License-Expression'), "
                 "'license_text': package.read_text('licenses/LICENSE'), "
                 "'files': {e.name: e.read_bytes().hex() for e in d.iterdir() if e.name.endswith('.sql')}}))"],
                env)
    if probe.returncode != 0:
        raise SystemExit("installed sidecar cannot load chitra_sync.schema")
    info = json.loads(probe.stdout.strip().splitlines()[-1])
    source_tree = str(ROOT / "sync/src")
    editable = info["module"].startswith(source_tree)
    # uv's editable metadata declares License-File but leaves the notice in the
    # source project. A distributed wheel must contain its own copy.
    if info["license"] != "MIT" or (not editable and info["license_text"] != (ROOT / "LICENSE").read_text()):
        raise SystemExit("installed sidecar is missing its MIT license metadata or notice")
    shared = {p.name: p.read_bytes().hex() for p in SHARE_MIGRATIONS.glob("*.sql")}
    if info["files"] != shared:
        raise SystemExit(f"installed sidecar's migrations ({sorted(info['files'])}) differ from share/migrations")
    mode = "editable install (source tree via symlinks)" if editable \
        else "packaged install (wheel contents)"
    print(f"sidecar loads {len(shared)} migrations from {info['migrations']} — {mode}")

    db = temp / "sidecar/catalog.db"
    seed_v01(db)
    args = ["--cache-dir", temp / "sidecar/cache", "--session-dir", temp / "sidecar/session"]
    proc = run([python, "-P", "-m", "chitra_sync.cli", "serve", "--db", db, *args], env)
    if proc.returncode != 0:
        raise SystemExit(f"chitra-sync serve exited {proc.returncode} upgrading a v0.1 catalog")
    check_upgraded(db, expected_backups=1)
    print(f"installed chitra-sync upgraded a v0.1 catalog to v{latest_version()} and kept one backup")

    digest = make_too_new(db)
    proc = run([python, "-P", "-m", "chitra_sync.cli", "serve", "--db", db, *args], env)
    events = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{")]
    if proc.returncode != 3 or not events or events[0].get("code") != "schema_too_new":
        raise SystemExit(f"chitra-sync serve on a too-new catalog: exit {proc.returncode}, events {events}")
    if hashlib.sha256(db.read_bytes()).hexdigest() != digest:
        raise SystemExit("chitra-sync modified a too-new catalog")
    print("installed chitra-sync refused a too-new catalog with a schema_too_new event")


def main() -> int:
    stage, python, artifacts = map(Path, sys.argv[1:4])
    if latest_version() < 1:
        raise SystemExit(f"no migrations in {SHARE_MIGRATIONS}")
    with tempfile.TemporaryDirectory(prefix="chitra-qa-migrations-") as tmp:
        check_staged_binary(stage, artifacts, Path(tmp))
        check_sidecar(python, Path(tmp))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
