#!/usr/bin/env python3
"""Verify the staged binary and the installed sidecar upgrade, keep and refuse catalogs (F0.3).

Usage: qa_migrations.py <stage-prefix> <sidecar-python> <artifacts-dir>

Every catalog here is a synthetic v0.1 catalog in a private temp dir;
the user's storage is never read or written.
"""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SHARE_MIGRATIONS = ROOT / "share/migrations"
V01_BASELINE = SHARE_MIGRATIONS / "007_baseline.sql"

# What a v0.1 release leaves behind: a synced zone, a photo and a cached thumbnail.
V01_ROWS = """
INSERT INTO sources (source_id, kind, label, account_id) VALUES ('icloud', 'icloud', 'iCloud Photos', 'acct');
INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done)
    VALUES ('icloud', 'PrimarySync', 'tok_fixture', 1, 1);
INSERT INTO masters (source_id, master_id, filename, thumb_checksum, medium_checksum)
    VALUES ('icloud', 'M_img', 'IMG_0001.HEIC', 't1', 'm1');
INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day)
    VALUES ('icloud', 'A_img', 'PrimarySync', 'M_img', 1700000000000, 20231114);
INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes) VALUES ('t1', 'thumb', 'thumbs/t1/t1.jpg', 10);
"""


def seed_v01(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(path)
    conn.execute("PRAGMA journal_mode = WAL")
    conn.executescript(V01_BASELINE.read_text() + V01_ROWS)
    conn.execute("PRAGMA user_version = 7")
    conn.commit()
    conn.close()


def query(path: Path, sql: str) -> list:
    conn = sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)
    try:
        return conn.execute(sql).fetchall()
    finally:
        conn.close()


def latest_version() -> int:
    return max((int(p.name[:3]) for p in SHARE_MIGRATIONS.glob("[0-9][0-9][0-9]_*.sql")), default=0)


def backups(db: Path) -> list:
    return sorted((db.parent / "backups").glob(f"{db.stem}-*.db"))


def check_upgraded(db: Path) -> None:
    """Fail unless db holds the fixture's data at the newest schema, with the v7 backup kept."""
    def need(condition: bool, message: str) -> None:
        if not condition:
            raise SystemExit(f"{db}: {message}")

    version = query(db, "PRAGMA user_version")[0][0]
    need(version == latest_version(), f"user_version {version}, expected {latest_version()}")
    need(query(db, "SELECT zone_name, sync_token, initial_crawl_done FROM sync_zones")
         == [("PrimarySync", "tok_fixture", 1)], "sync position not preserved")
    need(query(db, "SELECT account_id FROM sources") == [("acct",)], "library owner not preserved")
    need(query(db, "SELECT asset_id, master_id FROM assets") == [("A_img", "M_img")], "photo not preserved")
    need(query(db, "SELECT cache_key, tier, rel_path FROM cache_entries") == [("t1", "thumb", "thumbs/t1/t1.jpg")],
         "cache index not preserved")
    kept = backups(db)
    need(len(kept) == 1, f"{len(kept)} backups, expected 1")
    need(query(kept[0], "PRAGMA user_version")[0][0] == 7, "backup is not the untouched v7 catalog")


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
        check_upgraded(db)
        print(f"staged chitra run {attempt + 1}: catalog at v{latest_version()}, one v7 backup kept")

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
    proc = run([python, "-P", "-m", "chitra_sync.cli", "start", "--db", db, *args], env)
    if proc.returncode != 0:
        raise SystemExit(f"chitra-sync start exited {proc.returncode} upgrading a catalog")
    stop_server(db.parent)
    check_upgraded(db)
    print(f"installed chitra-sync upgraded a v0.1 catalog to v{latest_version()}")

    digest = make_too_new(db)
    proc = run([python, "-P", "-m", "chitra_sync.cli", "start", "--db", db, *args], env)
    events = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{")]
    if proc.returncode != 3 or not events or events[0].get("code") != "schema_too_new":
        raise SystemExit(f"chitra-sync start on a too-new catalog: exit {proc.returncode}, events {events}")
    if hashlib.sha256(db.read_bytes()).hexdigest() != digest:
        raise SystemExit("chitra-sync modified a too-new catalog")
    print("installed chitra-sync refused a too-new catalog with a schema_too_new event")


def stop_server(folder: Path) -> None:
    """End the server that `start` left waiting for clients, and wait until it has let go of the library."""
    dir_fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
    try:
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(60)
            sock.connect(f"/proc/self/fd/{dir_fd}/chitra-sync.sock")
            sock.sendall(b'{"role": "stop"}\n')
            sock.recv(65536)
    finally:
        os.close(dir_fd)
    with (folder / "chitra-sync.lock").open() as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)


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
