"""Versioned schema migrations for catalog.db, shared with the C++ UI.

The SQL lives once, in ``share/migrations/NNN_name.sql`` at the top of the
repository. This package reaches those files through per-file symlinks in
``chitra_sync/migrations/`` (the wheel stores them as regular files), and the
C++ ``SchemaMigrations`` embeds the same files as Qt resources. Both runners
follow the same rules, so either process can bring the database up to date:

* ``PRAGMA user_version`` records the last step applied. The first step is the
  baseline a new database starts from (``007``, the v0.1 schema); the rest follow
  it with no gaps. A database below the baseline predates the first release and is
  refused untouched.
* Pending steps run in one ``BEGIN IMMEDIATE`` transaction, and the version is
  read again once the lock is held, so when the UI and the sidecar open the
  database together one applies the steps and the other waits, then skips.
* Before changing a database that already has tables, a WAL-consistent copy is
  written to ``backups/`` next to it with ``VACUUM INTO``; only the newest
  ``MAX_BACKUPS`` copies are kept. A failed step rolls everything back and keeps
  the copy.
* A database whose version is newer than the newest step is never written to.
"""

from __future__ import annotations

import contextlib
import datetime as dt
import os
import re
import sqlite3
import time
from dataclasses import dataclass
from importlib import resources
from importlib.resources.abc import Traversable
from pathlib import Path

MIGRATION_NAME_RE = re.compile(r"^(\d{3})_([a-z0-9_]+)\.sql$")
MAX_BACKUPS = 3
# How long a process waits for another one that is migrating the same database.
LOCK_TIMEOUT_SEC = 60.0
BACKUP_DIR_NAME = "backups"


class SchemaError(Exception):
    """The catalog schema can't be used; carries an error ``code`` for the JSONL protocol."""

    code = "schema_error"


class SchemaTooNewError(SchemaError):
    code = "schema_too_new"

    def __init__(self, found: int, supported: int) -> None:
        super().__init__(
            f"The photo library was created by a newer version of Chitra (schema {found}; "
            f"this version supports up to {supported}). Update Chitra to use it; "
            "the library was not changed."
        )
        self.found = found
        self.supported = supported


class MigrationError(SchemaError):
    code = "schema_migration_failed"

    def __init__(self, message: str, *, backup_path: Path | None = None) -> None:
        super().__init__(message)
        self.backup_path = backup_path


@dataclass(frozen=True)
class Migration:
    version: int
    name: str
    sql: str

    @property
    def filename(self) -> str:
        return f"{self.version:03d}_{self.name}.sql"


@dataclass(frozen=True)
class MigrationResult:
    from_version: int
    to_version: int
    applied: tuple[int, ...] = ()
    backup_path: Path | None = None

    @property
    def migrated(self) -> bool:
        return self.to_version != self.from_version


def _default_dir() -> Traversable:
    return resources.files("chitra_sync") / "migrations"


def load_migrations(directory: Path | Traversable | None = None) -> list[Migration]:
    """Read and validate ``NNN_name.sql`` files, ordered by version."""
    root = directory if directory is not None else _default_dir()
    found: list[Migration] = []
    for entry in root.iterdir():
        if not entry.name.endswith(".sql"):
            continue
        match = MIGRATION_NAME_RE.match(entry.name)
        if match is None:
            raise MigrationError(f"Migration file name {entry.name!r} is not NNN_name.sql")
        sql = entry.read_bytes().decode("utf-8")
        found.append(Migration(int(match.group(1)), match.group(2), sql))
    found.sort(key=lambda m: m.version)
    # The first file is the baseline (007, the v0.1 schema); the rest follow it without gaps.
    expected = list(range(found[0].version, found[0].version + len(found))) if found else []
    if [m.version for m in found] != expected:
        raise MigrationError(
            "Migrations must be numbered consecutively without gaps or duplicates; found "
            + ", ".join(m.filename for m in found)
        )
    latest_marker = root / "LATEST"
    if latest_marker.is_file():
        try:
            recorded = latest_marker.read_text(encoding="utf-8").strip()
        except (OSError, UnicodeDecodeError) as exc:
            raise MigrationError(f"share/migrations/LATEST could not be read: {exc}") from exc
        expected_latest = found[-1].filename if found else ""
        if not found or recorded != expected_latest:
            raise MigrationError(
                f"share/migrations/LATEST names {recorded!r}, expected {expected_latest!r}"
            )
    return found


def latest_version(migrations: list[Migration] | None = None) -> int:
    steps = migrations if migrations is not None else load_migrations()
    return steps[-1].version if steps else 0


def _user_version(conn: sqlite3.Connection) -> int:
    return int(conn.execute("PRAGMA user_version").fetchone()[0])


def _has_tables(conn: sqlite3.Connection) -> bool:
    row = conn.execute(
        "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' LIMIT 1"
    ).fetchone()
    return row is not None


def backup_dir_for(db_path: Path) -> Path:
    return db_path.parent / BACKUP_DIR_NAME


def _backup_glob(db_path: Path) -> str:
    return f"{db_path.stem}-*.db"


def list_backups(db_path: Path) -> list[Path]:
    """Backups of ``db_path``, oldest first (names start with a UTC timestamp)."""
    try:  # not Path.is_dir() or glob(): they take a folder that can't be read for a missing or empty one
        files = list(backup_dir_for(db_path).iterdir())
    except FileNotFoundError:
        return []
    return sorted((p for p in files if p.match(_backup_glob(db_path))), key=lambda p: p.name)


def _write_backup(db_path: Path, from_version: int, max_backups: int) -> Path:
    """Copy the committed state of ``db_path`` (WAL included) while the caller holds the write lock."""
    folder = backup_dir_for(db_path)
    folder.mkdir(mode=0o700, parents=True, exist_ok=True)
    # Names sort chronologically (retention relies on it), so a clash moves the stamp on by 1 ms.
    when = dt.datetime.now(dt.timezone.utc)
    while True:
        stamp = when.strftime("%Y%m%d-%H%M%S-") + f"{when.microsecond // 1000:03d}"
        target = folder / f"{db_path.stem}-{stamp}-v{from_version}.db"
        if not target.exists():
            break
        when += dt.timedelta(milliseconds=1)
    # A second connection reads the last committed snapshot; the migrating
    # connection holds the write lock, so nothing can commit in between.
    reader = sqlite3.connect(str(db_path), timeout=LOCK_TIMEOUT_SEC)
    try:
        reader.execute("VACUUM INTO ?", (str(target),))
    finally:
        reader.close()
    os.chmod(target, 0o600)
    with contextlib.suppress(OSError):  # an old backup too many must not stop the upgrade
        for old in list_backups(db_path)[:-max_backups] if max_backups > 0 else []:
            with contextlib.suppress(OSError):
                old.unlink()
    return target


def _switch_to_wal(conn: sqlite3.Connection, timeout_sec: float) -> None:
    """``PRAGMA journal_mode = WAL``, waiting out other openers doing the same.

    SQLite does not call the busy handler for every lock this pragma takes:
    when several processes open a new database at once, the losers can get
    "database is locked" at once instead of waiting (about 6% of 6-way races).
    Retry with a short backoff for up to ``timeout_sec``.
    """
    deadline = time.monotonic() + timeout_sec
    delay = 0.005
    while True:
        try:
            conn.execute("PRAGMA journal_mode = WAL")
            return
        except sqlite3.OperationalError as exc:
            if "locked" not in str(exc).lower() or time.monotonic() >= deadline:
                raise MigrationError(
                    f"Could not lock the photo library to upgrade it ({exc}); another process may be using it."
                ) from exc
            time.sleep(delay)
            delay = min(delay * 2, 0.1)


def migrate(
    db_path: Path,
    *,
    migrations: list[Migration] | None = None,
    max_backups: int = MAX_BACKUPS,
    lock_timeout_sec: float = LOCK_TIMEOUT_SEC,
) -> MigrationResult:
    """Bring ``db_path`` up to the newest schema, creating it if needed.

    Raises ``SchemaTooNewError`` (database untouched) or ``MigrationError``
    (rolled back; ``backup_path`` names the copy taken first, if any).
    """
    steps = migrations if migrations is not None else load_migrations()
    latest = latest_version(steps)
    db_path = Path(db_path)
    db_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)

    conn = sqlite3.connect(str(db_path), timeout=lock_timeout_sec, autocommit=True)
    try:
        current = _user_version(conn)
        if current > latest:
            raise SchemaTooNewError(current, latest)
        if current == latest:
            return MigrationResult(current, current)
        # Schemas below the baseline come from builds older than the first release.
        if steps and 0 < current < steps[0].version:
            raise MigrationError(
                f"The photo library was made by a pre-release build of Chitra (schema {current}). "
                "Open it once with Chitra 0.1.1 to upgrade it; the library was not changed."
            )

        # The backup reader must not block on the migrating writer, so switch to
        # WAL first; journal_mode can't change inside a transaction.
        _switch_to_wal(conn, lock_timeout_sec)
        try:
            conn.execute("BEGIN IMMEDIATE")
        except sqlite3.OperationalError as exc:
            raise MigrationError(
                f"Could not lock the photo library to upgrade it ({exc}); another process may be using it."
            ) from exc

        backup: Path | None = None
        applied: list[int] = []
        try:
            # Another process may have finished the same migration while we waited.
            current = _user_version(conn)
            if current > latest:
                raise SchemaTooNewError(current, latest)
            if current == latest:
                conn.execute("ROLLBACK")
                return MigrationResult(current, current)

            if _has_tables(conn):
                try:
                    backup = _write_backup(db_path, current, max_backups)
                except (sqlite3.Error, OSError) as exc:
                    raise MigrationError(
                        f"Could not back up the photo library before upgrading it: {exc}. Nothing was changed."
                    ) from exc

            step_name = "COMMIT"
            try:
                for step in steps:
                    if step.version <= current:
                        continue
                    step_name = step.filename
                    conn.executescript(step.sql)
                    applied.append(step.version)
                    conn.execute(f"PRAGMA user_version = {int(step.version)}")
                step_name = "COMMIT"
                conn.execute("COMMIT")
            except sqlite3.Error as exc:
                raise MigrationError(
                    f"Could not upgrade the photo library: {step_name} failed ({exc}). Nothing was changed"
                    + (f"; a backup is at {backup}." if backup else "."),
                    backup_path=backup,
                ) from exc
        except BaseException:
            if conn.in_transaction:
                conn.execute("ROLLBACK")
            raise
        return MigrationResult(current, latest, tuple(applied), backup)
    finally:
        conn.close()
