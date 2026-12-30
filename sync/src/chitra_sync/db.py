"""SQLite WAL catalog writer shared between chitra-sync and the C++ Qt UI."""

from __future__ import annotations

import contextlib
import datetime as dt
import hashlib
import itertools
import json
import os
import sqlite3
import threading
import time
from dataclasses import astuple, dataclass, fields, replace
from pathlib import Path
from typing import Any, Callable, Iterable, Iterator

from . import schema


ALBUM_RELATIONS_ZONE_KEY = "PrimarySync:AlbumRelations"
# Which albums have a relation behind that position (#823): in sync_token, as JSON, the "albums" and the
# "token" of the position they are for. For any other token, or with no such row, they are unknown.
ALBUM_RELATIONS_SEEN_KEY = "PrimarySync:AlbumRelationsSeen"
# No zone: its last_sync_epoch_ms is when a sync last read all that iCloud had changed, also when
# that was nothing. The commands read it too (src/catalogquery.cpp).
LAST_SYNC_KEY = "LastSync"


CACHE_TIER_DIRS = {
    "thumb": "thumbs", "preview": "previews", "preview_source": "preview-sources",
    "display": "display", "original": "originals", "edited": "edited", "video": "videos",
    "face": "faces",  # not in cache_entries, so outside the cache limit: see face_crop_rel_path
}


# Names of files being written in the cache: this process's own, and what any left behind when it
# was cut short, which the app's start sweeps away (SyncServer._sweep_partials).
PARTIAL_MARK = ".chitra_"
PARTIAL_PREFIX = f"{PARTIAL_MARK}{os.urandom(4).hex()}_"


# The key of a photo's thumbnail (assets a, masters m): the edited one's, if it has its own (027).
_THUMB_KEY_SQL = "COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum) AS thumb_checksum"


def sharded_rel_path(tier: str, cache_key: str, ext: str) -> str:
    """Match C++ CacheManager::shardedRelPath byte-for-byte."""
    tier_dir = CACHE_TIER_DIRS.get(tier, "thumbs")
    safe_ext = "".join(ch for ch in ext.strip().lower().lstrip(".") if ch.isalnum()) or "bin"
    digest = hashlib.sha256(cache_key.encode("utf-8")).hexdigest()
    return f"{tier_dir}/{digest[:2]}/{digest[2:4]}/{digest}.{safe_ext}"


def face_crop_rel_path(crop_id: str) -> str:
    """Where a face crop's file is, whatever version of it: a new one replaces the old."""
    return sharded_rel_path("face", f"icloud|{crop_id}", "jpg")


def compute_local_day(capture_epoch_ms: int, tz_offset_sec: int) -> int:
    """Return YYYYMMDD in the photo's capture-local timezone."""
    if capture_epoch_ms <= 0:
        return 0
    tz = dt.timezone(dt.timedelta(seconds=tz_offset_sec))
    local_dt = dt.datetime.fromtimestamp(capture_epoch_ms / 1000.0, tz=tz)
    return local_dt.year * 10000 + local_dt.month * 100 + local_dt.day


@dataclass(frozen=True)
class AssetDetails:
    """What asset_details holds for one asset (017); the defaults mean iCloud didn't say."""

    camera_make: str = ""
    camera_model: str = ""
    lens_model: str = ""
    focal_length: float = 0.0
    focal_length_35mm: int = 0
    f_number: float = 0.0
    exposure_time: float = 0.0
    iso: int = 0
    exposure_bias: float | None = None
    altitude: float | None = None
    direction: float | None = None
    view_count: int = 0
    play_count: int = 0
    share_count: int = 0
    last_viewed_epoch_ms: int = 0
    last_shared_epoch_ms: int = 0
    burst_flags: int = 0
    keywords: str = ""  # JSON array of strings


_DETAIL_COLUMNS = tuple(f.name for f in fields(AssetDetails))
_UPSERT_DETAILS_SQL = f"""
    INSERT INTO asset_details (source_id, asset_id, {", ".join(_DETAIL_COLUMNS)})
    VALUES (?, ?{", ?" * len(_DETAIL_COLUMNS)})
    ON CONFLICT(source_id, asset_id) DO UPDATE SET {", ".join(f"{c} = excluded.{c}" for c in _DETAIL_COLUMNS)}
    WHERE {" OR ".join(f"excluded.{c} IS NOT asset_details.{c}" for c in _DETAIL_COLUMNS)}
"""


def _rows_written(cur: sqlite3.Cursor) -> int:
    """How many rows the connection has written, for the difference across writes of one transaction.

    ``total_changes`` counts what triggers write too: one move of the revision for each row (migration 026).
    """
    conn = cur.connection
    return conn.total_changes - conn.execute("SELECT revision FROM catalog_revision").fetchone()[0]


def _insert_rows(cur: sqlite3.Cursor, insert: str, on_conflict: str, rows: list[tuple]) -> None:
    """``INSERT INTO t (…)`` with many rows in one statement, for the tables whose triggers move ``catalog_revision``.

    SQLite guards each statement that fires a trigger with a savepoint, which for one asset and its indexes
    spills to a temporary file: with a statement for each row, a crawl holds the write lock three times as long.
    """
    for start in range(0, len(rows), 500):  # SQLite takes 32,766 values in a statement
        chunk = rows[start:start + 500]
        values = ", ".join(["(" + ", ".join("?" * len(chunk[0])) + ")"] * len(chunk))
        cur.execute(f"{insert} VALUES {values} {on_conflict}", list(itertools.chain.from_iterable(chunk)))


def _upsert_details(cur: sqlite3.Cursor, rows: Iterable[tuple[str, str, AssetDetails]]) -> None:
    """Store ``(source_id, asset_id, details)``, writing only rows that differ."""
    cur.executemany(_UPSERT_DETAILS_SQL,
                    [(sid, aid, *(getattr(d, c) for c in _DETAIL_COLUMNS)) for sid, aid, d in rows])


def _store_contributors(cur: sqlite3.Cursor, photos: dict[str, tuple[str, tuple[str, ...]]]) -> None:
    """Make each of these photos, ``asset_id -> (zone_name, user ids)``, have exactly these contributors.

    A user no photo or share record has named before gets a row without a name, and has the zone's
    share record read (``members_read``)."""
    if (not any(users for _, users in photos.values())
            and cur.execute("SELECT 1 FROM asset_contributors LIMIT 1").fetchone() is None):
        return  # no Shared Library: nothing to look up for each photo of the Personal one
    stored: dict[str, tuple[int, set[int]]] = {}
    for asset_id, row, member in cur.execute(
            "SELECT a.asset_id, a.rowid, c.member FROM json_each(?) j"
            " CROSS JOIN assets a ON a.source_id = 'icloud' AND a.asset_id = j.value"
            " LEFT JOIN asset_contributors c ON c.asset_row = a.rowid", (json.dumps(list(photos)),)):
        members = stored.setdefault(asset_id, (row, set()))[1]
        if member is not None:
            members.add(member)
    numbers: dict[str, int] = {}
    for zone_name, users in photos.values():
        for user in users:
            if user in numbers:
                continue
            known = cur.execute("SELECT member FROM library_members WHERE user_id = ?", (user,)).fetchone()
            if known is None:
                cur.execute("INSERT INTO library_members (user_id) VALUES (?)", (user,))
                numbers[user] = cur.lastrowid
                cur.execute("UPDATE sync_zones SET members_read = 0 WHERE source_id = 'icloud' AND zone_name = ?",
                            (zone_name,))
            else:
                numbers[user] = known[0]
    gone: list[tuple[int, int]] = []
    new: list[tuple[int, int]] = []
    for asset_id, (row, before) in stored.items():
        now = {numbers[user] for user in photos[asset_id][1]}
        gone += [(row, member) for member in before - now]
        new += [(row, member) for member in now - before]
    cur.executemany("DELETE FROM asset_contributors WHERE asset_row = ? AND member = ?", gone)
    cur.executemany("INSERT INTO asset_contributors (asset_row, member) VALUES (?, ?)", new)


@dataclass
class AssetRow:
    source_id: str
    asset_id: str
    zone_name: str
    master_id: str
    filename: str
    item_type: str
    width: int
    height: int
    capture_epoch_ms: int
    tz_offset_sec: int
    local_day: int
    added_epoch_ms: int
    is_favorite: bool
    is_hidden: bool
    is_deleted: bool
    is_live_photo: bool
    has_adjustments: bool
    thumb_checksum: str
    medium_checksum: str
    edited_checksum: str
    original_checksum: str
    resources_meta: dict[str, Any]
    latitude: float | None = None
    longitude: float | None = None
    duration_ms: int = 0  # videos only; 0 = unknown
    media_kinds: int = 0  # bitmask of MEDIA_* in server.py
    edited_thumb_checksum: str = ""  # the thumbnail as edited, on the asset (027); "" if it has none
    in_recently_deleted: bool = False  # deleted, and iCloud still holds it in Recently Deleted
    expunge_epoch_ms: int = 0  # the record's dateExpunged as sent; 0 = not sent
    details: AssetDetails | None = None  # None for Shared Albums, whose records have none
    contributors: tuple[str, ...] | None = None  # who added it (028), by userRecordName; None: not known, keep what is stored


@dataclass
class AlbumRow:
    source_id: str
    album_id: str
    zone_name: str
    kind: str  # "album" | "folder" | "shared"
    title: str
    parent_id: str = ""
    position: int = 0
    sort_ascending: bool = True
    cover_asset_id: str = ""
    item_count: int = 0
    sync_tag: str = ""
    is_deleted: bool = False
    updated_epoch_ms: int = 0
    can_post: bool = False  # a Shared Album the user may post to


@dataclass
class AlbumMemberRow:
    asset_id: str
    position: int = 0
    added_epoch_ms: int = 0
    is_key_asset: bool = False
    can_remove: bool = False  # a post of a Shared Album that the user may take out of it


@dataclass
class ZoneState:
    zone_name: str
    sync_token: str | None
    total_remote_count: int
    initial_crawl_done: bool
    last_sync_epoch_ms: int
    crawl_offset: int = 0
    media_kinds_backfilled: bool = False
    media_kinds_backfill_rowid: int = 0
    details_backfilled: bool = False
    details_backfill_rowid: int = 0
    edits_backfilled: bool = False
    edits_backfill_rowid: int = 0
    people_backfilled: bool = False
    people_sync_token: str | None = None
    faces_backfilled: bool = False
    faces_sync_token: str | None = None
    contributors_backfilled: bool = False
    contributors_backfill_rowid: int = 0
    members_read: bool = False


@dataclass(frozen=True)
class PersonRow:
    """A CPLPerson as iCloud sent it (019)."""

    person_id: str
    full_name: str = ""
    display_name: str = ""
    person_type: int = 0
    verified_type: int = 0
    detection_type: int | None = None
    merge_target: str = ""
    manual_sort_order: int = 0
    modified_epoch_ms: int = 0


@dataclass(frozen=True)
class FaceCropRow:
    """A CPLFaceCrop as iCloud sent it (019)."""

    crop_id: str
    person_id: str = ""
    crop_type: int = 0
    checksum: str = ""
    size_bytes: int = 0
    modified_epoch_ms: int = 0


@dataclass(frozen=True)
class AssetFace:
    """A person's face that somebody confirmed or corrected in a photo (020)."""

    person_id: str
    center_x: float
    center_y: float  # from the top
    size: float
    not_person_id: str = ""


@dataclass(frozen=True)
class LibraryMember:
    """A member of a Shared Library, of whom only this is kept (028)."""

    user_id: str
    given_name: str
    family_name: str


# Of an assets row ``a``: the photo is gone for good. Deleted and not in Recently Deleted, as the
# last listing of its zone's Recently Deleted said: until a listing, a row from before migration
# 016 is never in it, and a Shared Library photo restored from there needn't bring its faces back.
_GONE_FOR_GOOD = ("a.is_deleted = 1 AND a.in_recently_deleted = 0 AND EXISTS (SELECT 1 FROM sync_zones z"
                  " WHERE z.source_id = a.source_id AND z.zone_name = a.zone_name || ':RecentlyDeleted'"
                  " AND z.initial_crawl_done = 1)")


# Of an assets row: the photo has edits, and can be looked at (Recently Deleted shows what is in it).
_EDITED_SQL = "has_adjustments = 1 AND (is_deleted = 0 OR in_recently_deleted = 1)"


def _upsert_sql(table: str, row: type, extra: str = "") -> str:
    names = [f.name for f in fields(row)]
    return (f"INSERT INTO {table} (source_id, {', '.join(names)}) VALUES ('icloud'{', ?' * len(names)}) "
            f"ON CONFLICT DO UPDATE SET {extra}{', '.join(f'{n} = excluded.{n}' for n in names[1:])}")


_UPSERT_PERSON_SQL = _upsert_sql("people", PersonRow)
_UPSERT_FACE_CROP_SQL = _upsert_sql("face_crops", FaceCropRow, "cached = cached AND checksum = excluded.checksum, ")


# Rows per tombstone write transaction. Marking a row deleted rewrites it in the four
# is_deleted indexes: about 8 us a row at 300k assets, so 500 rows hold the WAL write
# lock for ~4 ms (sync/tests/scale_harness.py).
TOMBSTONE_TXN_ROWS = 500
# A sync that reports more deletions than this and more than this share of the library is
# held for the user instead of applied (F2.14).
MASS_DELETE_MIN = 500
MASS_DELETE_PERCENT = 5
# Numbers every held set there has been, also across the instances of one process (sign-out).
_HELD_REVISIONS = itertools.count(1)
# Rows per transaction when clearing the library; whole-row deletes by rowid are cheap.
CLEAR_TXN_ROWS = 2000
# Bulk writers pause about as long as they held the write lock (at most this long)
# before the next transaction. Back-to-back transactions otherwise starve the UI's
# writers, whose busy handler sleeps up to 100 ms between attempts.
BULK_PACE_MAX_SEC = 0.05


class SyncDatabase:
    """Thread-safe SQLite WAL writer for chitra-sync.

    Every write goes through ``_write()``: one ``BEGIN IMMEDIATE`` transaction
    under the connection lock, with the time it holds the database write lock
    recorded so the scale harness can check UI writers are never starved.
    """

    def __init__(self, db_path: Path) -> None:
        self.db_path = db_path
        self.db_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        # Raises schema.SchemaError if the catalog is too new or can't be upgraded.
        self.migration = schema.migrate(self.db_path)
        try:
            if self.db_path.is_file() and not self.db_path.is_symlink():
                os.chmod(self.db_path, 0o600)
        except OSError:
            pass
        self._lock = threading.Lock()
        # Deciding on the pending deletions and applying the held ones never interleave, so
        # Apply can't take deletions that join the held set while it runs.
        self._deletions_lock = threading.Lock()
        self._held_revision = next(_HELD_REVISIONS)  # changes with the held set; under _lock
        self._txn_count = 0
        self._txn_total_ms = 0.0
        self._txn_max_ms = 0.0
        self._last_hold_sec = 0.0
        self._waits = threading.local()  # per thread: how long its write transactions waited to begin
        self._conn = sqlite3.connect(str(self.db_path), timeout=10.0, check_same_thread=False)
        self._conn.row_factory = sqlite3.Row
        with self._lock:
            self._conn.execute("PRAGMA journal_mode = WAL;")
            self._conn.execute("PRAGMA synchronous = NORMAL;")
            self._deleted_albums = {  # see delete_album()
                str(r[0]) for r in self._conn.execute("SELECT album_id FROM albums WHERE is_deleted = 2")}
            # (source, album, asset) of what Chitra took out of an album; see remove_album_members()
            self._removed_members = {
                (str(r[0]), str(r[1]), str(r[2]))
                for r in self._conn.execute("SELECT source_id, album_id, asset_id FROM album_removals")}
            self._conn.execute("PRAGMA busy_timeout = 5000;")
            self._conn.execute("PRAGMA foreign_keys = ON;")

    def take_wait_ms(self) -> float | None:
        """How long this thread's write transactions waited to begin since the last call (ms);
        None when it ran none."""
        ms, self._waits.ms = getattr(self._waits, "ms", None), None
        return None if ms is None else round(ms, 3)

    @contextlib.contextmanager
    def _write(self, on_rollback: Callable[[], None] | None = None) -> Iterator[sqlite3.Cursor]:
        """One write transaction; commits on success, rolls back on any error.

        ``on_rollback`` undoes what the transaction set beside the catalog, still under the lock.
        """
        asked = time.perf_counter()
        with self._lock:
            cur = self._conn.cursor()
            cur.execute("BEGIN IMMEDIATE;")
            started = time.perf_counter()
            # For this process's lock and SQLite's; summed until take_wait_ms() takes it.
            self._waits.ms = (getattr(self._waits, "ms", None) or 0.0) + (started - asked) * 1000.0
            try:
                yield cur
                self._conn.commit()
            except BaseException:
                try:
                    self._conn.rollback()
                finally:
                    if on_rollback:
                        on_rollback()
                raise
            finally:
                held_ms = (time.perf_counter() - started) * 1000.0
                self._last_hold_sec = held_ms / 1000.0
                self._txn_count += 1
                self._txn_total_ms += held_ms
                if held_ms > self._txn_max_ms:
                    self._txn_max_ms = held_ms

    def pace_bulk_write(self) -> None:
        """Leave the write lock free for about as long as the last transaction held it."""
        time.sleep(min(self._last_hold_sec, BULK_PACE_MAX_SEC))

    def txn_stats(self) -> dict[str, float]:
        """Write transactions since the last reset: count, max and mean lock hold (ms)."""
        with self._lock:
            n = self._txn_count
            return {
                "count": n,
                "max_ms": round(self._txn_max_ms, 2),
                "mean_ms": round(self._txn_total_ms / n, 3) if n else 0.0,
                "total_ms": round(self._txn_total_ms, 1),
            }

    def reset_txn_stats(self) -> None:
        with self._lock:
            self._txn_count = 0
            self._txn_total_ms = 0.0
            self._txn_max_ms = 0.0

    def checkpoint(self) -> None:
        """PASSIVE WAL checkpoint after a sync: never waits for readers or writers."""
        with self._lock:
            try:
                self._conn.execute("PRAGMA wal_checkpoint(PASSIVE);")
            except sqlite3.Error:
                pass

    def close(self) -> None:
        with self._lock:
            try:
                self._conn.execute("PRAGMA wal_checkpoint(PASSIVE);")
            except sqlite3.Error:
                pass
            self._conn.close()

    def claim_library(self, account_id: str, redacted_apple_id: str, *, replace: bool = False) -> bool:
        """Record ``account_id`` as the owner of the iCloud library.

        False, changing nothing, if the library already belongs to another account.
        ``replace`` takes it over; only for a library that was just cleared.
        """
        cfg = json.dumps({"appleId": redacted_apple_id})
        with self._write() as cur:
            row = cur.execute("SELECT account_id FROM sources WHERE source_id = 'icloud'").fetchone()
            if row and row[0] and row[0] != account_id and not replace:
                return False
            cur.execute(
                """
                INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms, account_id)
                VALUES ('icloud', 'icloud', 'iCloud Photos', ?, 0, ?)
                ON CONFLICT(source_id) DO UPDATE SET config_json = excluded.config_json,
                                                     account_id = excluded.account_id
                """,
                (cfg, account_id),
            )
        return True

    def library_open_to(self, account_id: str) -> bool:
        """Whether ``claim_library`` would accept ``account_id``, without recording it."""
        with self._lock:
            row = self._conn.execute("SELECT account_id FROM sources WHERE source_id = 'icloud'").fetchone()
        return not (row and row[0]) or row[0] == account_id

    def clear_icloud_library(self) -> None:
        """Delete every iCloud row, in short transactions, and the cache index of its files.

        Safe to interrupt and repeat. Sync positions and albums go first, so that a library
        left half cleared is crawled from the start if its owner signs in again. The owner
        stays recorded until ``claim_library(replace=True)``.
        """
        mine = "source_id IN ('icloud', 'icloud_shared')"
        with self._write() as cur:
            cur.execute(f"DELETE FROM sync_zones WHERE {mine}")
            cur.execute(f"DELETE FROM albums WHERE {mine}")
            cur.execute("DELETE FROM pending_deletions")
            cur.execute("DELETE FROM sources WHERE source_id = 'icloud_shared'")
            # Files queued for the old account never go to the new one. The files stay put.
            cur.execute("DELETE FROM upload_queue")
            cur.execute("DELETE FROM album_adds_waiting")  # and no photo waits to be added for it
            cur.execute("DELETE FROM album_removals")
            cur.execute("DELETE FROM shared_posts_waiting")  # nor to be posted
            for table in ("album_assets", "assets", "masters"):
                cur.execute(f"DELETE FROM {table} WHERE source_id = 'upload'")
        # Before the assets: another photo may get the rowid of one that is gone.
        self._delete_in_chunks("asset_contributors", "1", key="asset_row, member")
        self._delete_in_chunks("library_members", "1")  # after the rows with their numbers, which others may get
        for table in ("album_assets", "assets", "masters"):
            self._delete_in_chunks(table, mine)
        self._delete_in_chunks("asset_details", mine, key="source_id, asset_id")  # WITHOUT ROWID
        self._delete_in_chunks("people", mine, key="source_id, person_id")
        self._delete_in_chunks("face_crops", mine, key="source_id, crop_id")
        self._delete_in_chunks("asset_faces", mine, key="source_id, asset_id, n")
        # All of it, after the assets: the app names only photos of the library that are still there (#744).
        self._delete_in_chunks("asset_towns", "1")
        self.drop_unused_cache_entries()

    def drop_unused_cache_entries(self) -> None:
        """Drop the cache index of every file no remaining row refers to."""
        self._delete_in_chunks(
            "cache_entries",
            """cache_key NOT IN (SELECT thumb_checksum FROM masters UNION SELECT original_checksum FROM masters
                                 UNION SELECT edited_checksum FROM assets
                                 UNION SELECT edited_thumb_checksum FROM assets
                                 UNION SELECT source_id || '|' || asset_id FROM assets)""",
        )

    def forget_library(self) -> None:
        """Forget whose library this was, once ``clear_icloud_library`` has emptied it."""
        with self._write() as cur:
            cur.execute("DELETE FROM sources WHERE source_id = 'icloud'")

    def scrub(self) -> None:
        """Leave no trace of deleted rows: neither in the database file nor in its backups."""
        for backup in schema.list_backups(self.db_path):
            backup.unlink(missing_ok=True)
        with self._lock:
            self._conn.execute("VACUUM;")
            # The old pages stay in the file until the WAL is copied back. SQLite only returns
            # that a reader held this up past the busy timeout.
            if self._conn.execute("PRAGMA wal_checkpoint(TRUNCATE);").fetchone()[0]:
                raise sqlite3.OperationalError("the catalog is in use, so deleted rows are still in it")

    def _delete_in_chunks(self, table: str, where: str, key: str = "rowid") -> None:
        deleted = 1
        while deleted:
            with self._write() as cur:
                deleted = cur.execute(
                    f"DELETE FROM {table} WHERE ({key}) IN (SELECT {key} FROM {table} WHERE {where} LIMIT ?)",
                    (CLEAR_TXN_ROWS,),
                ).rowcount
            self.pace_bulk_write()

    def cached_rel_paths(self) -> set[str]:
        with self._lock:
            return {r[0] for r in self._conn.execute("SELECT rel_path FROM cache_entries")}

    def ensure_shared_albums_source(self) -> None:
        with self._write() as cur:
            cur.execute(
                """
                INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms)
                VALUES ('icloud_shared', 'icloud_shared', 'Shared Albums', '{}', 0)
                ON CONFLICT(source_id) DO NOTHING
                """
            )

    def get_zone_state(self, zone_name: str, source_id: str = "icloud") -> ZoneState | None:
        with self._lock:
            row = self._conn.execute(
                """
                SELECT zone_name, sync_token, total_remote_count, initial_crawl_done,
                       last_sync_epoch_ms, crawl_offset, media_kinds_backfilled, media_kinds_backfill_rowid,
                       details_backfilled, details_backfill_rowid, people_backfilled, people_sync_token,
                       faces_backfilled, faces_sync_token, edits_backfilled, edits_backfill_rowid,
                       contributors_backfilled, contributors_backfill_rowid, members_read
                FROM sync_zones WHERE source_id = ? AND zone_name = ?
                """,
                (source_id, zone_name),
            ).fetchone()
        if row is None:
            return None
        return ZoneState(
            zone_name=row["zone_name"],
            sync_token=row["sync_token"],
            total_remote_count=int(row["total_remote_count"]),
            initial_crawl_done=bool(row["initial_crawl_done"]),
            last_sync_epoch_ms=int(row["last_sync_epoch_ms"]),
            crawl_offset=int(row["crawl_offset"] or 0),
            media_kinds_backfilled=bool(row["media_kinds_backfilled"]),
            media_kinds_backfill_rowid=int(row["media_kinds_backfill_rowid"] or 0),
            details_backfilled=bool(row["details_backfilled"]),
            details_backfill_rowid=int(row["details_backfill_rowid"] or 0),
            people_backfilled=bool(row["people_backfilled"]),
            people_sync_token=row["people_sync_token"],
            faces_backfilled=bool(row["faces_backfilled"]),
            faces_sync_token=row["faces_sync_token"],
            edits_backfilled=bool(row["edits_backfilled"]),
            edits_backfill_rowid=int(row["edits_backfill_rowid"] or 0),
            contributors_backfilled=bool(row["contributors_backfilled"]),
            contributors_backfill_rowid=int(row["contributors_backfill_rowid"] or 0),
            members_read=bool(row["members_read"]),
        )

    def upsert_zone_state(
        self,
        zone_name: str,
        *,
        sync_token: str | None,
        total_remote_count: int,
        initial_crawl_done: bool,
        crawl_offset: int | None = None,
        preserve_sync_token: bool = False,
        media_kinds_backfilled: bool | None = None,
        details_backfilled: bool | None = None,
        edits_backfilled: bool | None = None,
        contributors_backfilled: bool | None = None,
        source_id: str = "icloud",
    ) -> None:
        now_ms = int(time.time() * 1000)
        token_expr = (
            "COALESCE(sync_zones.sync_token, excluded.sync_token)"
            if preserve_sync_token
            else "COALESCE(excluded.sync_token, sync_zones.sync_token)"
        )
        offset_expr = "excluded.crawl_offset" if crawl_offset is not None else "sync_zones.crawl_offset"
        kinds_expr = (
            "excluded.media_kinds_backfilled"
            if media_kinds_backfilled is not None
            else "sync_zones.media_kinds_backfilled"
        )
        details_expr = (
            "excluded.details_backfilled" if details_backfilled is not None else "sync_zones.details_backfilled"
        )
        edits_expr = "excluded.edits_backfilled" if edits_backfilled is not None else "sync_zones.edits_backfilled"
        contributors_expr = ("excluded.contributors_backfilled" if contributors_backfilled is not None
                             else "sync_zones.contributors_backfilled")
        with self._write() as cur:
            cur.execute(
                f"""
                INSERT INTO sync_zones (
                    source_id, zone_name, sync_token, total_remote_count,
                    initial_crawl_done, last_sync_epoch_ms, crawl_offset, media_kinds_backfilled,
                    details_backfilled, edits_backfilled, contributors_backfilled
                )
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(source_id, zone_name) DO UPDATE SET
                    sync_token = {token_expr},
                    total_remote_count = excluded.total_remote_count,
                    initial_crawl_done = excluded.initial_crawl_done,
                    last_sync_epoch_ms = excluded.last_sync_epoch_ms,
                    crawl_offset = {offset_expr},
                    media_kinds_backfilled = {kinds_expr},
                    details_backfilled = {details_expr},
                    edits_backfilled = {edits_expr},
                    contributors_backfilled = {contributors_expr}
                """,
                (
                    source_id,
                    zone_name,
                    sync_token,
                    total_remote_count,
                    1 if initial_crawl_done else 0,
                    now_ms,
                    int(crawl_offset or 0),
                    # A zone first written by this code stores every asset's kinds, details,
                    # edits and contributors as it crawls; only rows migrations 008, 017, 027
                    # and 028 found need the backfills.
                    0 if media_kinds_backfilled is False else 1,
                    0 if details_backfilled is False else 1,
                    0 if edits_backfilled is False else 1,
                    0 if contributors_backfilled is False else 1,
                ),
            )

    def note_synced(self) -> None:
        """The catalog has the photos as they were in iCloud a moment ago; the albums may follow."""
        self.upsert_zone_state(LAST_SYNC_KEY, sync_token=None, total_remote_count=0, initial_crawl_done=True)

    def synced_within(self, seconds: float) -> bool:
        """Whether that was less than ``seconds`` ago. Not by a clock that has been set back since."""
        state = self.get_zone_state(LAST_SYNC_KEY)
        return state is not None and 0 <= time.time() * 1000 - state.last_sync_epoch_ms < seconds * 1000

    def has_shared_library(self) -> bool:
        """Whether photos of an iCloud Shared Library were synced."""
        with self._lock:
            return self._conn.execute("SELECT 1 FROM sync_zones WHERE source_id = 'icloud' AND zone_name LIKE 'SharedSync%' "
                                      "LIMIT 1").fetchone() is not None

    def save_sync_token(self, zone_name: str, sync_token: str, source_id: str = "icloud") -> None:
        """Checkpoint a changes/zone cursor after every change before it has been applied."""
        with self._write() as cur:
            cur.execute(
                "UPDATE sync_zones SET sync_token = ?, last_sync_epoch_ms = ? WHERE source_id = ? AND zone_name = ?",
                (sync_token, int(time.time() * 1000), source_id, zone_name),
            )

    def zone_crawl_frontier_ms(self, zone_name: str, source_id: str = "icloud") -> int | None:
        """Capture time of the oldest asset the newest-first crawl has stored for a zone.

        Before ``initial_crawl_done`` every row of the zone came from the crawl,
        which stores the remote album newest first, so this is where it stopped.
        """
        with self._lock:
            row = self._conn.execute(
                "SELECT MIN(capture_epoch_ms) FROM assets WHERE source_id = ? AND zone_name = ? AND capture_epoch_ms > 0",
                (source_id, zone_name),
            ).fetchone()
        return int(row[0]) if row is not None and row[0] is not None else None

    def count_zone_assets(self, zone_name: str, source_id: str = "icloud") -> int:
        with self._lock:
            row = self._conn.execute(
                "SELECT COUNT(*) AS cnt FROM assets WHERE source_id = ? AND zone_name = ? AND is_deleted = 0",
                (source_id, zone_name),
            ).fetchone()
        return int(row["cnt"]) if row is not None else 0

    def upsert_asset_batch(
        self,
        rows: Iterable[AssetRow],
        *,
        zone_name: str | None = None,
        crawl_offset: int | None = None,
        source_id: str = "icloud",
    ) -> tuple[int, int]:
        """Insert or update a batch of assets and masters in a single WAL transaction.

        Returns ``(changed_active, changed_deleted)`` reflecting only rows that were actually
        inserted or modified. A change to ``asset_details`` alone doesn't count: nothing on
        screen depends on it, and the counts make the UI reload.

        A row marked deleted never takes down a photo that is live in the catalog: that
        deletion is recorded for ``settle_deletions()``. A live row brings a photo back and
        withdraws its recorded deletion. A row marked deleted in one zone changes nothing about
        a photo stored under another: the Personal zone holds a private record, named like the
        photo, for many Shared Library photos (#699).
        """
        batch = list(rows)
        if deleted := [(r.source_id, r.asset_id) for r in batch if r.is_deleted]:
            with self._lock:
                stored = {key: row[0] for key in deleted if (row := self._conn.execute(
                    "SELECT zone_name FROM assets WHERE source_id = ? AND asset_id = ?", key).fetchone())}
            batch = [r for r in batch
                     if not r.is_deleted or stored.get((r.source_id, r.asset_id), r.zone_name) == r.zone_name]
        if not batch:
            if zone_name is not None and crawl_offset is not None:
                now_ms = int(time.time() * 1000)
                with self._write() as cur:
                    cur.execute(
                        """
                        UPDATE sync_zones
                        SET crawl_offset = MAX(crawl_offset, ?), last_sync_epoch_ms = ?
                        WHERE source_id = ? AND zone_name = ?
                        """,
                        (int(crawl_offset), now_ms, source_id, zone_name),
                    )
            return (0, 0)

        master_params = [
            (
                r.source_id,
                r.master_id,
                r.filename,
                r.item_type,
                r.width,
                r.height,
                r.original_checksum,
                r.thumb_checksum,
                r.medium_checksum,
                "{}",
                1 if r.is_deleted else 0,
            )
            for r in batch
        ]
        asset_params = [
            (
                r.source_id,
                r.asset_id,
                r.zone_name,
                r.master_id,
                r.capture_epoch_ms,
                r.tz_offset_sec,
                r.local_day,
                r.added_epoch_ms,
                1 if r.is_favorite else 0,
                1 if r.is_hidden else 0,
                1 if r.is_deleted else 0,
                1 if r.is_live_photo else 0,
                1 if r.has_adjustments else 0,
                r.edited_checksum,
                r.edited_thumb_checksum,
                r.latitude,
                r.longitude,
                max(0, int(r.duration_ms or 0)),
                max(0, int(r.media_kinds or 0)),
                1 if r.is_deleted and r.in_recently_deleted else 0,
                max(0, int(r.expunge_epoch_ms or 0)) if r.is_deleted else 0,
            )
            for r in batch
        ]

        with self._write() as cur:
            staged = self._record_batch_deletions(cur, batch)
            before_masters = _rows_written(cur)
            _insert_rows(
                cur,
                """
                INSERT INTO masters (
                    source_id, master_id, filename, item_type, width, height,
                    original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted
                )
                """,
                """
                ON CONFLICT(source_id, master_id) DO UPDATE SET
                    filename = CASE WHEN excluded.filename != '' THEN excluded.filename ELSE masters.filename END,
                    item_type = excluded.item_type,
                    width = CASE WHEN excluded.width > 0 THEN excluded.width ELSE masters.width END,
                    height = CASE WHEN excluded.height > 0 THEN excluded.height ELSE masters.height END,
                    original_checksum = CASE WHEN excluded.original_checksum != '' THEN excluded.original_checksum ELSE masters.original_checksum END,
                    thumb_checksum = CASE WHEN excluded.thumb_checksum != '' THEN excluded.thumb_checksum ELSE masters.thumb_checksum END,
                    medium_checksum = CASE WHEN excluded.medium_checksum != '' THEN excluded.medium_checksum ELSE masters.medium_checksum END,
                    resources_json = '{}',
                    is_deleted = MIN(excluded.is_deleted, masters.is_deleted)
                WHERE
                    (excluded.filename != '' AND excluded.filename IS NOT masters.filename)
                    OR excluded.item_type IS NOT masters.item_type
                    OR (excluded.width > 0 AND excluded.width IS NOT masters.width)
                    OR (excluded.height > 0 AND excluded.height IS NOT masters.height)
                    OR (excluded.original_checksum != '' AND excluded.original_checksum IS NOT masters.original_checksum)
                    OR (excluded.thumb_checksum != '' AND excluded.thumb_checksum IS NOT masters.thumb_checksum)
                    OR (excluded.medium_checksum != '' AND excluded.medium_checksum IS NOT masters.medium_checksum)
                    OR excluded.is_deleted < masters.is_deleted
                """,
                master_params,
            )
            master_changes = _rows_written(cur) - before_masters

            before_assets = _rows_written(cur)
            _insert_rows(
                cur,
                """
                INSERT INTO assets (
                    source_id, asset_id, zone_name, master_id,
                    capture_epoch_ms, tz_offset_sec, local_day, added_epoch_ms,
                    is_favorite, is_hidden, is_deleted, is_live_photo,
                    has_adjustments, edited_checksum, edited_thumb_checksum, latitude, longitude, duration_ms,
                    media_kinds, in_recently_deleted, expunge_epoch_ms
                )
                """,
                """
                ON CONFLICT(source_id, asset_id) DO UPDATE SET
                    zone_name = excluded.zone_name,
                    master_id = excluded.master_id,
                    capture_epoch_ms = excluded.capture_epoch_ms,
                    tz_offset_sec = excluded.tz_offset_sec,
                    local_day = excluded.local_day,
                    is_favorite = excluded.is_favorite,
                    is_hidden = excluded.is_hidden,
                    is_deleted = MIN(excluded.is_deleted, assets.is_deleted),
                    is_live_photo = excluded.is_live_photo,
                    has_adjustments = excluded.has_adjustments,
                    edited_checksum = excluded.edited_checksum,
                    edited_thumb_checksum = excluded.edited_thumb_checksum,
                    latitude = COALESCE(excluded.latitude, assets.latitude),
                    longitude = COALESCE(excluded.longitude, assets.longitude),
                    duration_ms = CASE WHEN excluded.duration_ms > 0 THEN excluded.duration_ms ELSE assets.duration_ms END,
                    media_kinds = excluded.media_kinds,
                    in_recently_deleted = excluded.in_recently_deleted,
                    expunge_epoch_ms = excluded.expunge_epoch_ms
                WHERE
                    excluded.zone_name IS NOT assets.zone_name
                    OR excluded.master_id IS NOT assets.master_id
                    OR excluded.capture_epoch_ms IS NOT assets.capture_epoch_ms
                    OR excluded.tz_offset_sec IS NOT assets.tz_offset_sec
                    OR excluded.local_day IS NOT assets.local_day
                    OR excluded.is_favorite IS NOT assets.is_favorite
                    OR excluded.is_hidden IS NOT assets.is_hidden
                    OR excluded.is_deleted < assets.is_deleted
                    OR excluded.is_live_photo IS NOT assets.is_live_photo
                    OR excluded.has_adjustments IS NOT assets.has_adjustments
                    OR excluded.edited_checksum IS NOT assets.edited_checksum
                    OR excluded.edited_thumb_checksum IS NOT assets.edited_thumb_checksum
                    OR (excluded.latitude IS NOT NULL AND excluded.latitude IS NOT assets.latitude)
                    OR (excluded.longitude IS NOT NULL AND excluded.longitude IS NOT assets.longitude)
                    OR (excluded.duration_ms > 0 AND excluded.duration_ms IS NOT assets.duration_ms)
                    OR excluded.media_kinds IS NOT assets.media_kinds
                    OR excluded.in_recently_deleted IS NOT assets.in_recently_deleted
                    OR excluded.expunge_epoch_ms IS NOT assets.expunge_epoch_ms
                """,
                asset_params,
            )
            asset_changes = _rows_written(cur) - before_assets
            _upsert_details(cur, [(r.source_id, r.asset_id, r.details) for r in batch if r.details is not None])
            _store_contributors(cur, {r.asset_id: (r.zone_name, r.contributors)
                                      for r in batch if r.contributors is not None})

            if zone_name is not None and crawl_offset is not None:
                now_ms = int(time.time() * 1000)
                cur.execute(
                    """
                    UPDATE sync_zones
                    SET crawl_offset = MAX(crawl_offset, ?), last_sync_epoch_ms = ?
                    WHERE source_id = ? AND zone_name = ?
                    """,
                    (int(crawl_offset), now_ms, source_id, zone_name),
                )

        total_changed = max(asset_changes, master_changes)
        if total_changed == 0:
            return (0, 0)
        deleted_in_batch = sum(1 for r in batch if r.is_deleted) - staged
        changed_deleted = min(deleted_in_batch, total_changed)
        return (total_changed - changed_deleted, changed_deleted)

    # ------------------------------------------------------------------
    # Deletions and the mass-delete guard (F2.14)
    # ------------------------------------------------------------------
    # What iCloud reports deleted is only recorded at first (record_deletions, and deleted rows
    # in upsert_asset_batch). settle_deletions() decides about all of it at once, and
    # _mark_deleted() is the only code that turns a live photo into a deleted one.

    def _record_batch_deletions(self, cur: sqlite3.Cursor, batch: list[AssetRow]) -> int:
        """Record the batch's deletions of live photos and withdraw those of live rows.
        Returns how many of its rows have a recorded deletion."""
        dead = [(r.source_id, r.asset_id) for r in batch if r.is_deleted]
        if dead:
            cur.executemany(
                "INSERT OR IGNORE INTO pending_deletions (source_id, asset_id) "
                "SELECT source_id, asset_id FROM assets WHERE source_id = ? AND asset_id = ? AND is_deleted = 0",
                dead,
            )
        if cur.execute("SELECT 1 FROM pending_deletions LIMIT 1").fetchone() is None:
            return 0
        alive = [(r.source_id, r.asset_id) for r in batch if not r.is_deleted]
        withdraw = "DELETE FROM pending_deletions WHERE source_id = ? AND asset_id = ?"
        if alive and cur.executemany(withdraw + " AND held = 1", alive).rowcount > 0:
            self._held_revision = next(_HELD_REVISIONS)
        cur.executemany(withdraw, alive)
        return sum(
            cur.execute("SELECT COUNT(*) FROM pending_deletions WHERE source_id = ? AND asset_id = ?", key).fetchone()[0]
            for key in dead
        )

    def record_deletions(
        self,
        zone_name: str,
        asset_ids: Iterable[str] = (),
        master_ids: Iterable[str] = (),
        *,
        source_id: str = "icloud",
    ) -> None:
        """Record that iCloud reports these assets, and every asset of these masters, deleted
        in ``zone_name``.

        Only photos of that zone match: the Personal zone holds a private record, named like
        the photo, for many Shared Library photos, and its deletion leaves the photo (#699).
        The photos stay live until ``settle_deletions()``. Work is split into transactions of
        at most TOMBSTONE_TXN_ROWS names, so a mass-delete delta never holds the write lock
        for long.
        """
        insert = ("INSERT OR IGNORE INTO pending_deletions (source_id, asset_id) SELECT source_id, asset_id "
                  "FROM assets WHERE source_id = ? AND zone_name = ? AND is_deleted = 0 AND ")
        for by_asset, names in ((True, asset_ids), (False, master_ids)):
            ids = list(dict.fromkeys(n for n in names if n))
            for start in range(0, len(ids), TOMBSTONE_TXN_ROWS):
                chunk = ids[start : start + TOMBSTONE_TXN_ROWS]
                with self._write() as cur:
                    if by_asset:  # one at a time: for a list SQLite reads the whole is_deleted index
                        cur.executemany(insert + "asset_id = ?", [(source_id, zone_name, i) for i in chunk])
                    else:  # no index on assets.master_id: one scan per chunk, not one per master
                        cur.execute(insert + "master_id IN (SELECT value FROM json_each(?))",
                                    (source_id, zone_name, json.dumps(chunk)))
                if len(ids) > TOMBSTONE_TXN_ROWS:
                    self.pace_bulk_write()

    def settle_deletions(self) -> tuple[int, int]:
        """The mass-delete guard: apply every recorded deletion, or hold them all for the user.

        Call it once a sync has read every zone to its end, so that it sees everything the sync
        reported however it was split into pages. Returns ``(applied, newly held)``.

        Deletions recorded by a sync that was cut short wait here, also across a restart, and
        count with those of the sync that finishes the job. While some are held, new ones join
        them: what iCloud reports is in doubt until the user decides.
        """
        with self._deletions_lock:
            with self._lock:
                new, held = self._conn.execute(
                    "SELECT COALESCE(SUM(held = 0), 0), COALESCE(SUM(held), 0) FROM pending_deletions"
                ).fetchone()
                if new == 0:
                    return (0, 0)
                too_many = new > MASS_DELETE_MIN and new * 100 > MASS_DELETE_PERCENT * self._conn.execute(
                    "SELECT COUNT(*) FROM assets WHERE source_id = 'icloud' AND is_deleted = 0").fetchone()[0]
            if held or too_many:
                with self._write() as cur:
                    # One transaction, so no crash leaves half a wave held: 34 ms for 300k photos.
                    cur.execute("UPDATE pending_deletions SET held = 1 WHERE held = 0")
                    self._held_revision = next(_HELD_REVISIONS)
                return (0, new)
            return (self._apply_pending(held=0), 0)

    def held_deletions(self) -> tuple[int, int]:
        """How many deletions wait for the user, and the revision that names exactly this set
        (0 for none)."""
        with self._lock:
            count = self._conn.execute("SELECT COUNT(*) FROM pending_deletions WHERE held = 1").fetchone()[0]
            return count, self._held_revision if count else 0

    def apply_held_deletions(self, revision: int, on_applied: Callable[[int], None]) -> bool:
        """The user chose Apply for the held set ``revision``: follow exactly those deletions.

        False, changing nothing, if the set is another by now. ``on_applied`` gets the number of
        photos each committed step took; interrupted, the rest stays held.
        """
        with self._deletions_lock:
            held, current = self.held_deletions()
            if not held or revision != current:
                return False
            self._apply_pending(held=1, on_applied=on_applied)
            return True

    def _apply_pending(self, *, held: int, on_applied: Callable[[int], None] = lambda _: None) -> int:
        changed = 0
        while True:
            with self._write() as cur:
                rows = cur.execute("SELECT source_id, asset_id FROM pending_deletions WHERE held = ? LIMIT ?",
                                   (held, TOMBSTONE_TXN_ROWS)).fetchall()
                step = sum(self._mark_deleted(cur, source_id, [r["asset_id"] for r in rows if r["source_id"] == source_id])
                           for source_id in {r["source_id"] for r in rows})
            changed += step
            on_applied(step)
            if len(rows) < TOMBSTONE_TXN_ROWS:
                return changed
            self.pace_bulk_write()

    def _mark_deleted(self, cur: sqlite3.Cursor, source_id: str, asset_ids: list[str]) -> int:
        """Turn live photos into deleted ones; the only place that does. Rows and files stay.
        Returns how many were live."""
        # One at a time: for a list SQLite reads the whole is_deleted index.
        cur.executemany("UPDATE assets SET is_deleted = 1 WHERE source_id = ? AND asset_id = ? AND is_deleted = 0",
                        [(source_id, asset_id) for asset_id in asset_ids])
        changed = cur.rowcount
        ids = json.dumps(asset_ids)
        cur.execute("UPDATE masters SET is_deleted = 1 WHERE source_id = ? AND is_deleted = 0 AND master_id IN "
                    "(SELECT master_id FROM assets WHERE source_id = ? AND asset_id IN (SELECT value FROM json_each(?)))",
                    (source_id, source_id, ids))
        cur.execute("DELETE FROM pending_deletions WHERE source_id = ? AND asset_id IN (SELECT value FROM json_each(?))",
                    (source_id, ids))
        if cur.rowcount > 0:
            self._held_revision = next(_HELD_REVISIONS)
        return changed

    def set_assets_favorite(self, asset_ids: list[str], favorite: bool) -> None:
        """Persist confirmed CloudKit writes without changing visibility or cached media."""
        with self._write() as cur:
            cur.executemany("UPDATE assets SET is_favorite = ? WHERE source_id = 'icloud' AND asset_id = ?",
                            [(int(favorite), asset_id) for asset_id in asset_ids])

    def mark_assets_deleted(self, asset_ids: list[str]) -> int:
        """The user deleted these photos in Chitra and iCloud confirmed it; never counts as reported.
        They are in Recently Deleted from now on (#24). Returns how many were live."""
        with self._write() as cur:
            live = [i for i in asset_ids if cur.execute(
                "SELECT 1 FROM assets WHERE source_id = 'icloud' AND asset_id = ? AND is_deleted = 0", (i,)).fetchone()]
            self._mark_deleted(cur, "icloud", asset_ids)
            cur.executemany("UPDATE assets SET in_recently_deleted = 1 WHERE source_id = 'icloud' AND asset_id = ?",
                            [(i,) for i in live])
            return len(live)

    def apply_recently_deleted_listing(
        self,
        zone_name: str,
        rows: Iterable[AssetRow],
        *,
        keep: Iterable[str] = (),
        source_id: str = "icloud",
    ) -> int:
        """Make the catalog agree with one complete listing of a zone's Recently Deleted.

        The only place the listing writes. Call it with every row of a listing that was read
        to its end, never with part of one, and before ``settle_deletions()``.

        It never takes a live photo down. A listed photo that is live in the catalog (deleted
        elsewhere with no changes/zone delta saying so, as after a stale sync token) gets its
        deletion recorded like any other iCloud reports (``upsert_asset_batch``), for
        ``settle_deletions()`` to decide with the rest of the sync. Until that deletion is
        applied the photo stays live and out of the view; ``in_recently_deleted`` and the
        date are stored meanwhile, so it enters the view when it is.

        Rows the catalog had in Recently Deleted that the listing lacks leave the view: iCloud
        no longer lists them, so they were restored (a delta says so) or removed for good.
        They only lose ``in_recently_deleted``; no row and no cached file is removed.
        ``keep`` names assets to leave in the view regardless: deletes confirmed while the
        listing was read.

        Returns the number of rows written.
        """
        batch = [r for r in rows if r.asset_id and r.zone_name == zone_name and r.is_deleted]
        listed = [r.asset_id for r in batch]
        # One transaction, whatever its size: a write that fails partway must not leave part
        # of a wave recorded, for settle_deletions() to find within the limit.
        changed = sum(self.upsert_asset_batch(batch, source_id=source_id))
        with self._write() as cur:
            cur.execute(
                "UPDATE assets SET in_recently_deleted = 0 "
                "WHERE source_id = ? AND zone_name = ? AND in_recently_deleted != 0 "
                "AND asset_id NOT IN (SELECT value FROM json_each(?))",
                (source_id, zone_name, json.dumps(listed + [k for k in keep if k])),
            )
            changed += cur.rowcount
        return changed

    def lookup_asset_zone(self, asset_id: str, source_id: str | None = None) -> dict[str, Any] | None:
        with self._lock:
            if source_id:
                row = self._conn.execute(
                    f"""
                    SELECT a.source_id, a.asset_id, a.zone_name, a.master_id, a.edited_checksum,
                           a.edited_thumb_checksum, a.is_live_photo, a.has_adjustments,
                           m.filename, m.item_type, {_THUMB_KEY_SQL}, m.medium_checksum, m.original_checksum
                    FROM assets a
                    LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                    WHERE a.source_id = ? AND a.asset_id = ?
                    """,
                    (source_id, asset_id),
                ).fetchone()
            else:
                row = self._conn.execute(
                    f"""
                    SELECT a.source_id, a.asset_id, a.zone_name, a.master_id, a.edited_checksum,
                           a.edited_thumb_checksum, a.is_live_photo, a.has_adjustments,
                           m.filename, m.item_type, {_THUMB_KEY_SQL}, m.medium_checksum, m.original_checksum
                    FROM assets a
                    LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                    WHERE a.source_id IN ('icloud', 'icloud_shared') AND a.asset_id = ?
                    ORDER BY CASE a.source_id WHEN 'icloud' THEN 0 ELSE 1 END
                    LIMIT 1
                    """,
                    (asset_id,),
                ).fetchone()
        return dict(row) if row is not None else None

    def live_assets_without_recorded_deletion(
        self, asset_ids: Iterable[str], source_id: str = "icloud"
    ) -> dict[str, str | None]:
        """asset_id -> master_id of those that are live here and have no deletion recorded:
        the photos a new report of their deletion would be news about."""
        ids = json.dumps([a for a in asset_ids if a])
        with self._lock:
            rows = self._conn.execute(
                "SELECT asset_id, master_id FROM assets WHERE source_id = ?1 AND is_deleted = 0 "
                "AND asset_id IN (SELECT value FROM json_each(?2)) "
                "AND asset_id NOT IN (SELECT asset_id FROM pending_deletions WHERE source_id = ?1)",
                (source_id, ids),
            ).fetchall()
        return {str(r[0]): (str(r[1]) if r[1] else None) for r in rows}

    def lookup_assets_zone_batch(
        self, asset_ids: Iterable[str], source_id: str | None = None
    ) -> dict[str, dict[str, Any]]:
        unique_ids = list(dict.fromkeys(aid for aid in asset_ids if aid))
        if not unique_ids:
            return {}
        results: dict[str, dict[str, Any]] = {}
        with self._lock:
            for start in range(0, len(unique_ids), 500):
                chunk = unique_ids[start : start + 500]
                placeholders = ",".join("?" for _ in chunk)
                if source_id:
                    rows = self._conn.execute(
                        f"""
                        SELECT a.source_id, a.asset_id, a.zone_name, a.master_id, a.edited_checksum, a.capture_epoch_ms,
                               a.is_live_photo, a.has_adjustments,
                               m.filename, m.item_type, {_THUMB_KEY_SQL}, m.medium_checksum, m.original_checksum
                        FROM assets a
                        LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                        WHERE a.source_id = ? AND a.asset_id IN ({placeholders})
                        """,
                        [source_id, *chunk],
                    ).fetchall()
                else:
                    rows = self._conn.execute(
                        f"""
                        SELECT a.source_id, a.asset_id, a.zone_name, a.master_id, a.edited_checksum, a.capture_epoch_ms,
                               a.is_live_photo, a.has_adjustments,
                               m.filename, m.item_type, {_THUMB_KEY_SQL}, m.medium_checksum, m.original_checksum
                        FROM assets a
                        LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                        WHERE a.source_id IN ('icloud', 'icloud_shared') AND a.asset_id IN ({placeholders})
                        ORDER BY CASE a.source_id WHEN 'icloud' THEN 1 ELSE 0 END
                        """,
                        list(chunk),
                    ).fetchall()
                for row in rows:
                    results[str(row["asset_id"])] = dict(row)
        return results

    # ------------------------------------------------------------------
    # Albums & Shared Albums
    # ------------------------------------------------------------------
    def count_active_albums(self, source_id: str = "icloud") -> int:
        with self._lock:
            row = self._conn.execute(
                "SELECT COUNT(*) FROM albums WHERE source_id = ? AND is_deleted = 0",
                (source_id,),
            ).fetchone()
        return int(row[0]) if row is not None else 0

    def get_album_sync_tags(self, source_id: str) -> dict[str, str]:
        with self._lock:
            rows = self._conn.execute(
                "SELECT album_id, sync_tag FROM albums WHERE source_id = ? AND is_deleted = 0",
                (source_id,),
            ).fetchall()
        return {str(r["album_id"]): str(r["sync_tag"] or "") for r in rows}

    def mark_album_members_pending(self, album_ids: Iterable[str] | None = None) -> None:
        """The next album pass reads these user albums' members again; all of them if None.
        ``replace_album_members`` clears the mark. An album not known yet starts with it."""
        with self._write() as cur:
            if album_ids is None:
                cur.execute("UPDATE albums SET members_pending = 1 WHERE source_id = 'icloud'")
            else:
                cur.execute("UPDATE albums SET members_pending = 1 WHERE source_id = 'icloud'"
                            " AND album_id IN (SELECT value FROM json_each(?))", (json.dumps(sorted(album_ids)),))

    def albums_with_members_pending(self) -> set[str]:
        with self._lock:
            rows = self._conn.execute("SELECT album_id FROM albums WHERE source_id = 'icloud'"
                                      " AND is_deleted = 0 AND members_pending = 1").fetchall()
        return {str(r[0]) for r in rows}

    def any_photo_not_live(self, asset_ids: Iterable[str]) -> bool:
        """Whether the catalog has any of these photos as deleted, hidden or reported deleted."""
        with self._lock:
            return self._conn.execute(
                "SELECT 1 FROM json_each(?) j CROSS JOIN assets a ON a.source_id = 'icloud' AND a.asset_id = j.value"
                " WHERE a.is_deleted != 0 OR a.is_hidden != 0 OR EXISTS (SELECT 1 FROM pending_deletions p"
                " WHERE p.source_id = a.source_id AND p.asset_id = a.asset_id) LIMIT 1",
                (json.dumps(list(asset_ids)),)).fetchone() is not None

    def get_album_counts(self, source_id: str) -> dict[str, int]:
        with self._lock:
            rows = self._conn.execute(
                """
                SELECT al.album_id,
                       COALESCE((SELECT COUNT(*) FROM album_assets aa
                                 -- CROSS JOIN pins the order (memberships, then assets by
                                 -- primary key); otherwise SQLite scans the library per album.
                                 CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id
                                 WHERE aa.source_id = al.source_id AND aa.album_id = al.album_id
                                   AND a.is_deleted = 0 AND a.is_hidden = 0), al.item_count) AS cnt
                FROM albums al
                WHERE al.source_id = ? AND al.is_deleted = 0 AND al.kind != 'folder'
                """,
                (source_id,),
            ).fetchall()
        return {str(r["album_id"]): int(r["cnt"] or 0) for r in rows}

    def lookup_shared_album_positions(
        self, album_id: str, asset_ids: Iterable[str], source_id: str = "icloud_shared"
    ) -> dict[str, int]:
        unique_ids = list(dict.fromkeys(aid for aid in asset_ids if aid))
        if not album_id or not unique_ids:
            return {}
        positions: dict[str, int] = {}
        with self._lock:
            for start in range(0, len(unique_ids), 500):
                chunk = unique_ids[start : start + 500]
                placeholders = ",".join("?" for _ in chunk)
                rows = self._conn.execute(
                    f"""
                    SELECT asset_id, position
                    FROM album_assets
                    WHERE source_id = ? AND album_id = ? AND asset_id IN ({placeholders})
                    """,
                    [source_id, album_id, *chunk],
                ).fetchall()
                for row in rows:
                    positions[str(row["asset_id"])] = int(row["position"] or 0)
        return positions

    def list_album_cover_assets(self, source_id: str | None = None) -> list[dict[str, Any]]:
        with self._lock:
            if source_id:
                rows = self._conn.execute(
                    f"""
                    SELECT al.source_id, al.album_id, al.cover_asset_id AS asset_id,
                           a.zone_name, a.master_id, a.edited_checksum, a.capture_epoch_ms,
                           a.is_live_photo, a.has_adjustments,
                           m.filename, m.item_type, {_THUMB_KEY_SQL}, m.medium_checksum, m.original_checksum
                    FROM albums al
                    JOIN assets a ON a.source_id = al.source_id AND a.asset_id = al.cover_asset_id
                    LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                    WHERE al.source_id = ? AND al.is_deleted = 0 AND al.kind != 'folder'
                      AND al.cover_asset_id != '' AND a.is_deleted = 0 AND a.is_hidden = 0
                    """,
                    (source_id,),
                ).fetchall()
            else:
                rows = self._conn.execute(
                    f"""
                    SELECT al.source_id, al.album_id, al.cover_asset_id AS asset_id,
                           a.zone_name, a.master_id, a.edited_checksum, a.capture_epoch_ms,
                           a.is_live_photo, a.has_adjustments,
                           m.filename, m.item_type, {_THUMB_KEY_SQL}, m.medium_checksum, m.original_checksum
                    FROM albums al
                    JOIN assets a ON a.source_id = al.source_id AND a.asset_id = al.cover_asset_id
                    LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                    WHERE al.source_id IN ('icloud', 'icloud_shared') AND al.is_deleted = 0
                      AND al.kind != 'folder' AND al.cover_asset_id != ''
                      AND a.is_deleted = 0 AND a.is_hidden = 0
                    """
                ).fetchall()
        return [dict(r) for r in rows]

    def sync_albums_metadata(self, source_id: str, albums: Iterable[AlbumRow], gone: Iterable[str] = ()) -> int:
        """Upsert listed albums/folders for ``source_id``; mark those in ``gone`` (and listed ones
        marked deleted) deleted and drop their memberships. Any other album is left as it is, so
        one made while the caller listed (#272) survives."""
        batch = list(albums)
        gone_ids = sorted(set(gone) | {a.album_id for a in batch if a.album_id and a.is_deleted})
        params = [
            (
                a.source_id,
                a.album_id,
                a.zone_name,
                a.kind,
                a.title,
                a.parent_id,
                a.position,
                1 if a.sort_ascending else 0,
                a.cover_asset_id,
                a.item_count,
                a.sync_tag,
                1 if a.is_deleted else 0,
                int(a.updated_epoch_ms or 0),
                1 if a.can_post else 0,
            )
            for a in batch
            if a.album_id
        ]
        with self._write() as cur:
            batch = [a for a in batch if a.album_id not in self._deleted_albums]
            params = [p for p in params if p[1] not in self._deleted_albums]
            before = _rows_written(cur)
            if source_id == "icloud":
                known = {str(r[0]): bool(r[1]) for r in cur.execute(
                    "SELECT album_id, kind = 'album' AND is_deleted = 0 FROM albums WHERE source_id = ?",
                    (source_id,),
                )}
                found = {a.album_id for a in batch
                         if a.kind == "album" and not a.is_deleted and not known.get(a.album_id)}
                if found:
                    # Relations for an album absent from an earlier listing may
                    # already be behind the cursor. Rewind atomically with its
                    # discovery so interruption/restart cannot lose that history.
                    # If none is, the read only goes on, and is owed (#823).
                    seen = self._album_relations_seen_locked(cur)
                    if seen is None or found & (known.keys() | seen):
                        cur.execute("DELETE FROM sync_zones WHERE source_id = ? AND zone_name IN (?, ?)",
                                    (source_id, ALBUM_RELATIONS_ZONE_KEY, ALBUM_RELATIONS_SEEN_KEY))
                    else:
                        cur.execute("UPDATE sync_zones SET initial_crawl_done = 0 WHERE source_id = ? AND zone_name = ?",
                                    (source_id, ALBUM_RELATIONS_ZONE_KEY))
            if params:
                cur.executemany(
                    """
                    INSERT INTO albums (
                        source_id, album_id, zone_name, kind, title, parent_id,
                        position, sort_ascending, cover_asset_id, item_count,
                        sync_tag, is_deleted, updated_epoch_ms, can_post
                    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                    ON CONFLICT(source_id, album_id) DO UPDATE SET
                        zone_name = excluded.zone_name,
                        kind = excluded.kind,
                        title = excluded.title,
                        parent_id = excluded.parent_id,
                        position = excluded.position,
                        sort_ascending = excluded.sort_ascending,
                        cover_asset_id = CASE WHEN excluded.cover_asset_id != '' THEN excluded.cover_asset_id ELSE albums.cover_asset_id END,
                        item_count = CASE WHEN excluded.item_count > 0 THEN excluded.item_count ELSE albums.item_count END,
                        sync_tag = CASE WHEN albums.is_deleted != 0 THEN excluded.sync_tag
                                        WHEN excluded.sync_tag != '' THEN excluded.sync_tag ELSE albums.sync_tag END,
                        members_pending = CASE WHEN albums.is_deleted != 0 THEN 1 ELSE albums.members_pending END,
                        is_deleted = excluded.is_deleted,
                        updated_epoch_ms = CASE WHEN excluded.updated_epoch_ms > 0 THEN excluded.updated_epoch_ms ELSE albums.updated_epoch_ms END,
                        can_post = excluded.can_post
                    WHERE
                        excluded.zone_name IS NOT albums.zone_name
                        OR excluded.kind IS NOT albums.kind
                        OR excluded.title IS NOT albums.title
                        OR excluded.parent_id IS NOT albums.parent_id
                        OR excluded.position IS NOT albums.position
                        OR excluded.sort_ascending IS NOT albums.sort_ascending
                        OR (excluded.cover_asset_id != '' AND excluded.cover_asset_id IS NOT albums.cover_asset_id)
                        OR (excluded.item_count > 0 AND excluded.item_count IS NOT albums.item_count)
                        OR (excluded.sync_tag != '' AND excluded.sync_tag IS NOT albums.sync_tag)
                        OR (excluded.updated_epoch_ms > 0 AND excluded.updated_epoch_ms IS NOT albums.updated_epoch_ms)
                        OR excluded.is_deleted IS NOT albums.is_deleted
                        OR excluded.can_post IS NOT albums.can_post
                    """,
                    params,
                )
            if gone_ids:
                self._mark_albums_deleted_locked(cur, source_id, gone_ids)
            changed = _rows_written(cur) - before
        return changed

    @staticmethod
    def _album_relations_seen_locked(cur: sqlite3.Cursor) -> set[str] | None:
        tokens = dict(cur.execute("SELECT zone_name, sync_token FROM sync_zones WHERE source_id = 'icloud'"
                                  " AND zone_name IN (?, ?)", (ALBUM_RELATIONS_ZONE_KEY, ALBUM_RELATIONS_SEEN_KEY)))
        seen = json.loads(tokens.get(ALBUM_RELATIONS_SEEN_KEY) or "{}")
        return set(seen["albums"]) if seen and seen["token"] == tokens.get(ALBUM_RELATIONS_ZONE_KEY) else None

    def album_relations_seen(self) -> set[str] | None:
        """The albums with a relation behind the album relations' position, whether or not the catalog
        had them; None if that isn't known of every page from the feed's start."""
        with self._lock:
            return self._album_relations_seen_locked(self._conn.cursor())

    def save_album_relations_position(self, token: str | None, pages: int, *, done: bool,
                                      seen: set[str] | None, since: str | None = None,
                                      passed: Iterable[str] = ()) -> bool:
        """Move the position and, in the same transaction, the albums ``seen`` behind it; None if they
        aren't all known, also for the token they were known for before. Without a token the stored
        position stays.

        Not if the stored position is no longer ``since``, the one the read found or last stored:
        an album made in Chitra dropped it meanwhile (add_created_album). Nor if the catalog keeps
        an album now whose relations the read ``passed`` over since then: the position is dropped,
        so the next read starts over. Returns whether the position moved."""
        rows = [(ALBUM_RELATIONS_ZONE_KEY, token, pages, int(done))]
        if token and seen is not None:
            rows.append((ALBUM_RELATIONS_SEEN_KEY, json.dumps({"token": token, "albums": sorted(seen)}), len(seen), 1))
        now_ms = int(time.time() * 1000)
        with self._write() as cur:
            stored = cur.execute("SELECT sync_token FROM sync_zones WHERE source_id = 'icloud' AND zone_name = ?",
                                 (ALBUM_RELATIONS_ZONE_KEY,)).fetchone()
            if (stored[0] if stored else None) != since:
                return False
            if cur.execute("SELECT 1 FROM json_each(?) j CROSS JOIN albums a ON a.source_id = 'icloud'"
                           " AND a.album_id = j.value WHERE a.is_deleted = 0 LIMIT 1",
                           (json.dumps(sorted(set(passed))),)).fetchone():
                cur.execute("DELETE FROM sync_zones WHERE source_id = 'icloud' AND zone_name IN (?, ?)",
                            (ALBUM_RELATIONS_ZONE_KEY, ALBUM_RELATIONS_SEEN_KEY))
                return False
            if seen is None:
                cur.execute("DELETE FROM sync_zones WHERE source_id = 'icloud' AND zone_name = ?", (ALBUM_RELATIONS_SEEN_KEY,))
            cur.executemany(
                "INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done,"
                " last_sync_epoch_ms) VALUES ('icloud', ?, ?, ?, ?, ?)"
                " ON CONFLICT(source_id, zone_name) DO UPDATE SET"
                " sync_token = COALESCE(excluded.sync_token, sync_zones.sync_token),"
                " total_remote_count = excluded.total_remote_count, initial_crawl_done = excluded.initial_crawl_done,"
                " last_sync_epoch_ms = excluded.last_sync_epoch_ms",
                [(*row, now_ms) for row in rows])
        return True

    def album_kept(self, album_id: str) -> bool:
        """Whether the catalog keeps this user album."""
        with self._lock:
            return self._conn.execute("SELECT 1 FROM albums WHERE source_id = 'icloud' AND album_id = ?"
                                      " AND is_deleted = 0", (album_id,)).fetchone() is not None

    @staticmethod
    def _mark_albums_deleted_locked(cur: sqlite3.Cursor, source_id: str, album_ids: list[str]) -> None:
        ids = json.dumps(album_ids)
        cur.execute(
            "DELETE FROM album_assets WHERE source_id = ? AND album_id IN (SELECT value FROM json_each(?))",
            (source_id, ids),
        )
        cur.execute(
            "UPDATE albums SET is_deleted = 1"
            " WHERE source_id = ? AND is_deleted = 0 AND album_id IN (SELECT value FROM json_each(?))",
            (source_id, ids),
        )

    def delete_album(self, album_id: str) -> None:
        """A user album Chitra just deleted in iCloud. Its photos stay.

        An album's id never returns, so from here on nothing puts it or its members back: not a
        listing that began before the deletion or lags it (#272), nor a crawl or an add under way.
        Its ``is_deleted`` is 2, not the 1 of an album that a listing lacked, so that this also
        holds after a restart.
        """
        # If the catalog can't keep it, it still has the album, and a listing may settle it.
        with self._write(on_rollback=lambda: self._deleted_albums.discard(album_id)) as cur:
            self._deleted_albums.add(album_id)
            self._mark_albums_deleted_locked(cur, "icloud", [album_id])
            cur.execute("UPDATE albums SET is_deleted = 2 WHERE source_id = 'icloud' AND album_id = ?",
                        (album_id,))
            cur.execute("DELETE FROM album_adds_waiting WHERE album_id = ?", (album_id,))
            cur.execute("DELETE FROM album_removals WHERE source_id = 'icloud' AND album_id = ?", (album_id,))

    def deleted_here(self, album_id: str) -> bool:
        """Whether Chitra deleted this album (see delete_album())."""
        with self._lock:
            return album_id in self._deleted_albums

    @staticmethod
    def _refresh_one_album_summary_locked(
        cur: sqlite3.Cursor,
        source_id: str,
        album_id: str,
        *,
        explicit_cover: str = "",
        sync_tag: str | None = None,
        fallback_rows: list[AlbumMemberRow] | None = None,
    ) -> str:
        # CROSS JOIN pins the order in both queries, as in get_album_counts.
        cnt_row = cur.execute(
            """
            SELECT COUNT(*)
            FROM album_assets aa
            CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id
            WHERE aa.source_id = ? AND aa.album_id = ?
              AND a.is_deleted = 0 AND a.is_hidden = 0
            """,
            (source_id, album_id),
        ).fetchone()
        visible_count = int(cnt_row[0]) if cnt_row is not None else 0
        if visible_count == 0 and fallback_rows:
            visible_count = len(fallback_rows)

        resolved_cover = explicit_cover
        if not resolved_cover:
            key_row = cur.execute(
                """
                SELECT aa.asset_id
                FROM album_assets aa
                CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id
                WHERE aa.source_id = ? AND aa.album_id = ?
                  AND a.is_deleted = 0 AND a.is_hidden = 0
                ORDER BY aa.is_key_asset DESC, a.capture_epoch_ms DESC, aa.position DESC, aa.asset_id DESC
                LIMIT 1
                """,
                (source_id, album_id),
            ).fetchone()
            if key_row is not None:
                resolved_cover = str(key_row[0] or "")
            elif fallback_rows:
                resolved_cover = next(
                    (m.asset_id for m in fallback_rows if m.is_key_asset),
                    fallback_rows[-1].asset_id,
                )

        if sync_tag is not None:
            cur.execute(
                """
                UPDATE albums
                SET cover_asset_id = ?, item_count = ?, sync_tag = ?
                WHERE source_id = ? AND album_id = ?
                """,
                (resolved_cover, visible_count, sync_tag, source_id, album_id),
            )
        else:
            cur.execute(
                """
                UPDATE albums
                SET cover_asset_id = ?1, item_count = ?2
                WHERE source_id = ?3 AND album_id = ?4 AND (cover_asset_id IS NOT ?1 OR item_count IS NOT ?2)
                """,
                (resolved_cover, visible_count, source_id, album_id),
            )
        return resolved_cover

    def replace_album_members(
        self,
        source_id: str,
        album_id: str,
        members: Iterable[AlbumMemberRow],
        *,
        cover_asset_id: str = "",
        sync_tag: str | None = None,
        only_replace_zone: str | None = None,
    ) -> tuple[int, str]:
        """Atomically replace the membership of one album, clear its ``members_pending`` and
        refresh its cover & count.

        When ``only_replace_zone`` is set (e.g. ``'PrimarySync'`` on a Shared Library account),
        existing memberships pointing to assets in other zones (``SharedSync-*``), or to none in the
        catalog yet, are preserved, and a photo still in the album keeps what its relation said of it: the listing doesn't say
        which photo is the album's key, and the relation comes again only once it changes. That
        goes for a photo Chitra added too, which awaits the listing no more once it is in it.
        Memberships awaiting the listing (``add_album_member``) that ``members`` leaves out stay too.
        Those that Chitra took out of the album (``remove_album_members``) stay out.
        Returns ``(db_changes, resolved_cover_asset_id)``.
        """
        rows = [m for m in members if m.asset_id]
        with self._write() as cur:
            if album_id in self._deleted_albums:
                return 0, ""
            rows = [m for m in rows if (source_id, album_id, m.asset_id) not in self._removed_members]
            before = _rows_written(cur)
            if only_replace_zone:
                # Only the photos listed: the other zones' can be most of the album. CROSS JOIN looks
                # each up by key.
                kept = {str(r[0]): r for r in cur.execute(
                    "SELECT aa.asset_id, aa.position, aa.added_epoch_ms, aa.is_key_asset FROM json_each(?) listed"
                    " CROSS JOIN album_assets aa ON aa.source_id = ? AND aa.album_id = ? AND aa.asset_id = listed.value",
                    (json.dumps([m.asset_id for m in rows]), source_id, album_id))}
                rows = [replace(m, position=k[1], added_epoch_ms=k[2] or m.added_epoch_ms, is_key_asset=bool(k[3]))
                        if (k := kept.get(m.asset_id)) else m for m in rows]
                # Those of this zone that it leaves out. Not one whose photo isn't in the catalog yet: it can
                # be another zone's, and its relation doesn't come again. Looked up member by member: IN
                # would list every photo of the zone for each album (#820).
                cur.execute(
                    """
                    DELETE FROM album_assets
                    WHERE source_id = ? AND album_id = ? AND awaiting_listing = 0
                      AND EXISTS (
                          SELECT 1 FROM assets a
                          WHERE a.source_id = album_assets.source_id
                            AND a.asset_id = album_assets.asset_id
                            AND a.zone_name = ?
                      )
                    """,
                    (source_id, album_id, only_replace_zone),
                )
            else:
                cur.execute(
                    "DELETE FROM album_assets WHERE source_id = ? AND album_id = ? AND awaiting_listing = 0",
                    (source_id, album_id),
                )
            if rows:
                _insert_rows(
                    cur,
                    """
                    INSERT OR REPLACE INTO album_assets (
                        source_id, album_id, asset_id, position, added_epoch_ms, is_key_asset, can_remove
                    )
                    """,
                    "",
                    [
                        (
                            source_id,
                            album_id,
                            m.asset_id,
                            m.position,
                            m.added_epoch_ms,
                            1 if m.is_key_asset else 0,
                            1 if m.can_remove else 0,
                        )
                        for m in rows
                    ],
                )
            # A photo Chitra added that this listing left out keeps the album marked, so the next
            # pass reads it again and the listing can catch up.
            cur.execute("UPDATE albums SET members_pending = EXISTS (SELECT 1 FROM album_assets aa"
                        " WHERE aa.source_id = albums.source_id AND aa.album_id = albums.album_id"
                        " AND aa.awaiting_listing = 1) WHERE source_id = ? AND album_id = ?",
                        (source_id, album_id))
            resolved_cover = self._refresh_one_album_summary_locked(
                cur,
                source_id,
                album_id,
                explicit_cover=cover_asset_id,
                sync_tag=sync_tag,
                fallback_rows=rows if not only_replace_zone else None,
            )
            changed = _rows_written(cur) - before
        return changed, resolved_cover

    def merge_album_relations(
        self,
        source_id: str,
        upserts: Iterable[tuple[str, AlbumMemberRow]],
        deletes: Iterable[tuple[str, str]] = (),
    ) -> tuple[int, dict[str, str]]:
        """Apply incremental/backfilled CPLContainerRelation upserts & deletes and refresh affected albums.

        A photo that Chitra took out of an album (``remove_album_members``) isn't put back.
        Returns ``(db_changes, {album_id: cover_asset_id})`` for touched albums.
        """
        up_list = [(alb_id, m) for alb_id, m in upserts if alb_id and m.asset_id]
        del_list = [(alb_id, aid) for alb_id, aid in deletes if alb_id and aid]
        affected: set[str] = {alb_id for alb_id, _ in up_list} | {alb_id for alb_id, _ in del_list}
        if not affected:
            return 0, {}
        covers: dict[str, str] = {}
        with self._write() as cur:
            up_list = [(alb_id, m) for alb_id, m in up_list if alb_id not in self._deleted_albums
                       and (source_id, alb_id, m.asset_id) not in self._removed_members]
            before = _rows_written(cur)
            if del_list:
                cur.executemany(
                    "DELETE FROM album_assets WHERE source_id = ? AND album_id = ? AND asset_id = ?",
                    [(source_id, alb_id, aid) for alb_id, aid in del_list],
                )
            if up_list:
                _insert_rows(
                    cur,
                    """
                    INSERT INTO album_assets (
                        source_id, album_id, asset_id, position, added_epoch_ms, is_key_asset
                    )
                    """,
                    """
                    ON CONFLICT(source_id, album_id, asset_id) DO UPDATE SET
                        position = excluded.position,
                        added_epoch_ms = CASE WHEN excluded.added_epoch_ms > 0 THEN excluded.added_epoch_ms ELSE album_assets.added_epoch_ms END,
                        is_key_asset = excluded.is_key_asset
                    """,
                    [
                        (
                            source_id,
                            alb_id,
                            m.asset_id,
                            m.position,
                            m.added_epoch_ms,
                            1 if m.is_key_asset else 0,
                        )
                        for alb_id, m in up_list
                    ],
                )
            for alb_id in sorted(affected):
                cov = self._refresh_one_album_summary_locked(cur, source_id, alb_id)
                if cov:
                    covers[alb_id] = cov
            changed = _rows_written(cur) - before
        return changed, covers

    def refresh_album_summaries(
        self, source_id: str, album_ids: Iterable[str] | None = None,
        stopping: Callable[[], bool] | None = None,
    ) -> tuple[int, dict[str, str]]:
        """Recompute item_count and cover_asset_id for active non-folder albums, each in its own
        short transaction, until ``stopping()``. Returns how many changed, and every cover."""
        covers: dict[str, str] = {}
        changed = 0
        if album_ids is None:
            with self._lock:
                rows = self._conn.execute(
                    "SELECT album_id FROM albums WHERE source_id = ? AND is_deleted = 0 AND kind != 'folder'",
                    (source_id,),
                ).fetchall()
            targets = [str(r[0]) for r in rows]
        else:
            targets = list(dict.fromkeys(a for a in album_ids if a))
        for alb_id in targets:
            if stopping is not None and stopping():
                break
            with self._write() as cur:
                before = _rows_written(cur)
                cov = self._refresh_one_album_summary_locked(cur, source_id, alb_id)
                changed += _rows_written(cur) - before
            if cov:
                covers[alb_id] = cov
            self.pace_bulk_write()
        return changed, covers

    # ------------------------------------------------------------------
    # Media types backfill (v0.1 catalogs synced before migration 008)
    # ------------------------------------------------------------------
    def list_assets_for_media_kinds(
        self,
        zone_name: str,
        after_rowid: int,
        limit: int,
        source_id: str = "icloud",
    ) -> list[tuple[int, str, str, str]]:
        """``(rowid, asset_id, master_id, filename)`` of the zone's live assets after ``after_rowid``.

        NOT INDEXED makes SQLite seek the rowid cursor; left to itself it picks
        idx_assets_source_sort and sorts the whole source for every batch (about
        100 ms a batch at 300k assets, twelve thousand batches).
        """
        with self._lock:
            rows = self._conn.execute(
                """
                SELECT a.rowid AS rowid, a.asset_id AS asset_id, a.master_id AS master_id,
                       COALESCE(m.filename, '') AS filename
                FROM assets a NOT INDEXED
                LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                WHERE a.source_id = ? AND a.zone_name = ? AND a.is_deleted = 0 AND a.rowid > ?
                ORDER BY a.rowid ASC
                LIMIT ?
                """,
                (source_id, zone_name, int(after_rowid), max(1, int(limit))),
            ).fetchall()
        return [
            (int(r["rowid"]), str(r["asset_id"]), str(r["master_id"]), str(r["filename"])) for r in rows
        ]

    def update_asset_media_kinds(
        self,
        updates: Iterable[tuple[int, int, str, str]],
        *,
        zone_name: str,
        last_rowid: int,
        done: bool = False,
        source_id: str = "icloud",
    ) -> int:
        """Store ``(kinds, keep_mask, source_id, asset_id)`` and advance the zone's cursor.

        Bits in an update's ``keep_mask`` weren't looked up, so the stored ones are kept.
        """
        batch = [(int(k) & ~int(keep), int(keep), sid, aid) for k, keep, sid, aid in updates]
        with self._write() as cur:
            before = _rows_written(cur)
            if batch:
                cur.executemany(
                    """
                    UPDATE assets SET media_kinds = (media_kinds & ?) | ?
                    WHERE source_id = ? AND asset_id = ? AND media_kinds IS NOT ((media_kinds & ?) | ?)
                    """,
                    [(keep, k, sid, aid, keep, k) for k, keep, sid, aid in batch],
                )
            updated = _rows_written(cur) - before
            cur.execute(
                """
                UPDATE sync_zones
                SET media_kinds_backfill_rowid = MAX(media_kinds_backfill_rowid, ?),
                    media_kinds_backfilled = CASE WHEN ? THEN 1 ELSE media_kinds_backfilled END
                WHERE source_id = ? AND zone_name = ?
                """,
                (int(last_rowid), 1 if done else 0, source_id, zone_name),
            )
        return updated

    def count_assets_to(self, zone_name: str, rowid: int, *, edited: bool = False) -> tuple[int, int]:
        """The zone's live assets (or the ``edited`` photos) up to ``rowid``, and all of them: how far a
        backfill is.

        NOT INDEXED: the index on the capture time doesn't have the zone, so it costs a lookup
        per asset, ten times a scan where rows aren't stored in that order."""
        with self._lock:
            done, total = self._conn.execute(
                "SELECT COALESCE(SUM(rowid <= ?), 0), COUNT(*) FROM assets NOT INDEXED"
                f" WHERE source_id = 'icloud' AND zone_name = ? AND {_EDITED_SQL if edited else 'is_deleted = 0'}",
                (int(rowid), zone_name)).fetchone()
        return int(done), int(total)

    # ------------------------------------------------------------------
    # Edits backfill (catalogs synced before migration 027)
    # ------------------------------------------------------------------
    def list_assets_for_edits(self, zone_name: str, after_rowid: int, limit: int) -> list[tuple[int, str, str, str]]:
        """``(rowid, asset_id, edited_checksum, edited_thumb_checksum)`` of the zone's edited photos and videos
        after ``after_rowid``.

        NOT INDEXED for the same reason as in ``list_assets_for_media_kinds``.
        """
        with self._lock:
            rows = self._conn.execute(
                "SELECT rowid AS rowid, asset_id, edited_checksum, edited_thumb_checksum FROM assets NOT INDEXED"
                f" WHERE source_id = 'icloud' AND zone_name = ? AND {_EDITED_SQL} AND rowid > ? ORDER BY rowid LIMIT ?",
                (zone_name, int(after_rowid), max(1, int(limit)))).fetchall()
        return [(int(r["rowid"]), str(r["asset_id"]), r["edited_checksum"], r["edited_thumb_checksum"]) for r in rows]

    def replace_edits(self, asset_id: str, old: tuple[str, str, bool], new: tuple[str, str, bool]) -> bool:
        """Store the ``edited_checksum``, ``edited_thumb_checksum`` and ``has_adjustments`` that a download found,
        unless a sync has changed them since."""
        with self._write() as cur:
            cur.execute("UPDATE assets SET edited_checksum = ?, edited_thumb_checksum = ?, has_adjustments = ?"
                        " WHERE source_id = 'icloud' AND asset_id = ?"
                        " AND edited_checksum = ? AND edited_thumb_checksum = ? AND has_adjustments = ?",
                        (*new, asset_id, *old))
            return cur.rowcount > 0

    def store_backfilled_edits(
        self, updates: Iterable[tuple[str, str, str, str, str]], *, zone_name: str, last_rowid: int, done: bool = False,
    ) -> int:
        """Store ``(asset_id, edited_checksum, edited_thumb_checksum, and both as they were before the lookup)``
        and advance the zone's cursor in one transaction. A photo that a download has corrected since stays
        as it is. Returns how many photos have another key now."""
        with self._write() as cur:
            before = _rows_written(cur)
            cur.executemany(
                """
                UPDATE assets SET edited_checksum = ?2, edited_thumb_checksum = ?3
                WHERE source_id = 'icloud' AND asset_id = ?1 AND has_adjustments = 1
                  AND edited_checksum = ?4 AND edited_thumb_checksum = ?5
                  AND (edited_checksum != ?2 OR edited_thumb_checksum != ?3)
                """,
                list(updates),
            )
            updated = _rows_written(cur) - before
            cur.execute(
                """
                UPDATE sync_zones
                SET edits_backfill_rowid = MAX(edits_backfill_rowid, ?),
                    edits_backfilled = CASE WHEN ? THEN 1 ELSE edits_backfilled END
                WHERE source_id = 'icloud' AND zone_name = ?
                """,
                (int(last_rowid), 1 if done else 0, zone_name),
            )
        return updated

    # ------------------------------------------------------------------
    # Asset details backfill (catalogs synced before migration 017)
    # ------------------------------------------------------------------
    def list_assets_for_details(
        self,
        zone_name: str,
        after_rowid: int,
        limit: int,
        source_id: str = "icloud",
    ) -> list[tuple[int, str, str]]:
        """``(rowid, asset_id, master_id)`` of the zone's live assets after ``after_rowid``.

        NOT INDEXED for the same reason as in ``list_assets_for_media_kinds``.
        """
        with self._lock:
            rows = self._conn.execute(
                """
                SELECT rowid AS rowid, asset_id, master_id FROM assets NOT INDEXED
                WHERE source_id = ? AND zone_name = ? AND is_deleted = 0 AND rowid > ?
                ORDER BY rowid ASC
                LIMIT ?
                """,
                (source_id, zone_name, int(after_rowid), max(1, int(limit))),
            ).fetchall()
        return [(int(r["rowid"]), str(r["asset_id"]), str(r["master_id"])) for r in rows]

    def store_backfilled_details(
        self,
        updates: Iterable[tuple[str, AssetDetails]],
        *,
        zone_name: str,
        last_rowid: int,
        done: bool = False,
        source_id: str = "icloud",
    ) -> None:
        """Store ``(asset_id, details)`` and advance the zone's cursor in one transaction."""
        with self._write() as cur:
            _upsert_details(cur, [(source_id, aid, details) for aid, details in updates])
            cur.execute(
                """
                UPDATE sync_zones
                SET details_backfill_rowid = MAX(details_backfill_rowid, ?),
                    details_backfilled = CASE WHEN ? THEN 1 ELSE details_backfilled END
                WHERE source_id = ? AND zone_name = ?
                """,
                (int(last_rowid), 1 if done else 0, source_id, zone_name),
            )

    # Who added the photos of a Shared Library (028, #43)
    def store_backfilled_contributors(self, contributors: dict[str, tuple[str, ...]], *, zone_name: str,
                                      last_rowid: int, done: bool = False) -> None:
        """Store ``asset_id -> user ids`` and advance the zone's cursor in one transaction."""
        with self._write() as cur:
            _store_contributors(cur, {asset_id: (zone_name, users) for asset_id, users in contributors.items()})
            cur.execute(
                """
                UPDATE sync_zones
                SET contributors_backfill_rowid = MAX(contributors_backfill_rowid, ?),
                    contributors_backfilled = CASE WHEN ? THEN 1 ELSE contributors_backfilled END
                WHERE source_id = 'icloud' AND zone_name = ?
                """,
                (int(last_rowid), 1 if done else 0, zone_name),
            )

    def owe_members(self, zone_name: str) -> None:
        """Have the zone's share record read."""
        with self._write() as cur:
            cur.execute("UPDATE sync_zones SET members_read = 0 WHERE source_id = 'icloud' AND zone_name = ?",
                        (zone_name,))

    def store_members(self, zone_name: str, members: Iterable[LibraryMember], me: str) -> None:
        """What the zone's share record says of its members; ``me``: the user's own id, or "".
        Somebody it doesn't list, or no longer names, keeps the name stored before."""
        with self._write() as cur:
            cur.executemany(
                """
                INSERT INTO library_members (user_id, given_name, family_name) VALUES (?, ?, ?)
                ON CONFLICT(user_id) DO UPDATE SET given_name = excluded.given_name, family_name = excluded.family_name
                """,
                [astuple(m) for m in members if m.given_name or m.family_name])
            if me:
                cur.execute("UPDATE library_members SET is_me = (user_id = ?1) WHERE is_me != (user_id = ?1)", (me,))
            cur.execute("UPDATE sync_zones SET members_read = 1 WHERE source_id = 'icloud' AND zone_name = ?",
                        (zone_name,))

    def drop_contributors_of_gone_photos(self) -> None:
        """As drop_faces_of_gone_photos, but from the few photos deleted to their rows: most photos
        of a Shared Library have some."""
        with self._write() as cur:
            cur.execute("DELETE FROM asset_contributors WHERE asset_row IN"
                        f" (SELECT a.rowid FROM assets a WHERE a.source_id = 'icloud' AND {_GONE_FOR_GOOD})")

    # People and their face crops (019). All of them are the iCloud library's.
    def owe_people(self, zone_name: str, *, from_start: bool = False) -> None:
        """Have the zone's people read, from where the last reading ended or from the start."""
        with self._write() as cur:
            cur.execute(
                """
                UPDATE sync_zones SET people_backfilled = 0,
                                      people_sync_token = CASE WHEN ? THEN NULL ELSE people_sync_token END
                WHERE source_id = 'icloud' AND zone_name = ?
                """,
                (from_start, zone_name),
            )

    def people_done(self, zone_name: str) -> None:
        with self._write() as cur:
            cur.execute("UPDATE sync_zones SET people_backfilled = 1 WHERE source_id = 'icloud' AND zone_name = ?",
                        (zone_name,))

    def store_people(self, people: Iterable[PersonRow], crops: Iterable[FaceCropRow]) -> None:
        """A crop whose checksum changed no longer counts as cached."""
        with self._write() as cur:
            cur.executemany(_UPSERT_PERSON_SQL, [astuple(p) for p in people])
            cur.executemany(_UPSERT_FACE_CROP_SQL, [astuple(c) for c in crops])

    def people_page_stored(self, zone_name: str, sync_token: str, crop_ids: Iterable[str]) -> list[str]:
        """Move the zone's position past a page. Returns those of its crops that aren't cached."""
        with self._write() as cur:
            missing = cur.execute("SELECT crop_id FROM face_crops WHERE source_id = 'icloud' AND cached = 0"
                                  " AND crop_id IN (SELECT value FROM json_each(?))",
                                  (json.dumps(list(crop_ids)),)).fetchall()
            cur.execute("UPDATE sync_zones SET people_sync_token = ? WHERE source_id = 'icloud' AND zone_name = ?",
                        (sync_token, zone_name))
        return [r[0] for r in missing]

    def people_named(self, record_names: Iterable[str]) -> tuple[list[str], list[str]]:
        """Of these record names, the people, and the crops together with all crops of those people."""
        names = json.dumps(list(record_names))
        with self._lock:
            people = self._conn.execute("SELECT person_id FROM people WHERE source_id = 'icloud'"
                                        " AND person_id IN (SELECT value FROM json_each(?))", (names,)).fetchall()
            crops = self._conn.execute("SELECT crop_id FROM face_crops WHERE source_id = 'icloud' AND"
                                       " (crop_id IN (SELECT value FROM json_each(?1))"
                                       "  OR person_id IN (SELECT value FROM json_each(?1)))", (names,)).fetchall()
        return [r[0] for r in people], [r[0] for r in crops]

    def shows_people(self, record_names: Iterable[str]) -> bool:
        """Whether any of these people, or of these crops' owners, has a name or was merged into
        someone who has. Nobody else is shown in the app."""
        with self._lock:
            return bool(self._conn.execute(
                "WITH RECURSIVE owner(id) AS (SELECT value FROM json_each(?1)"
                " UNION SELECT person_id FROM face_crops WHERE source_id = 'icloud'"
                "  AND crop_id IN (SELECT value FROM json_each(?1))"
                " UNION SELECT p.merge_target FROM owner JOIN people p ON p.source_id = 'icloud' AND p.person_id = owner.id"
                "  WHERE p.merge_target <> '')"
                " SELECT EXISTS (SELECT 1 FROM owner JOIN people p ON p.source_id = 'icloud' AND p.person_id = owner.id"
                "  WHERE p.full_name <> '' OR p.display_name <> '')", (json.dumps(list(record_names)),)).fetchone()[0])

    def delete_people(self, person_ids: Iterable[str], crop_ids: Iterable[str]) -> None:
        with self._write() as cur:
            cur.executemany("DELETE FROM people WHERE source_id = 'icloud' AND person_id = ?",
                            [(i,) for i in person_ids])
            cur.executemany("DELETE FROM face_crops WHERE source_id = 'icloud' AND crop_id = ?",
                            [(i,) for i in crop_ids])

    def uncached_face_crops(self, after: str, limit: int) -> list[str]:
        with self._lock:
            return [r[0] for r in self._conn.execute(
                "SELECT crop_id FROM face_crops WHERE source_id = 'icloud' AND cached = 0 AND crop_id > ?"
                " ORDER BY crop_id LIMIT ?", (after, limit))]

    def face_crop_cached(self, crop_id: str) -> None:
        with self._write() as cur:
            cur.execute("UPDATE face_crops SET cached = 1 WHERE source_id = 'icloud' AND crop_id = ?", (crop_id,))

    def face_crops_lost(self, zone_name: str) -> bool:
        """The cached files are gone (the user emptied the cache): the zone owes them, until
        all are back. Whether there were any."""
        with self._write() as cur:
            lost = cur.execute("UPDATE face_crops SET cached = 0 WHERE cached = 1").rowcount > 0
            if lost:
                cur.execute("UPDATE sync_zones SET people_backfilled = 0 WHERE source_id = 'icloud' AND zone_name = ?",
                            (zone_name,))
        return lost

    # The faces confirmed in Apple Photos (020)
    def owe_faces(self, zone_name: str, *, from_start: bool = False) -> None:
        """Have the zone's faces read, from where the last reading ended or from the start."""
        with self._write() as cur:
            cur.execute(
                """
                UPDATE sync_zones SET faces_backfilled = 0,
                                      faces_sync_token = CASE WHEN ? THEN NULL ELSE faces_sync_token END
                WHERE source_id = 'icloud' AND zone_name = ?
                """,
                (from_start, zone_name),
            )

    def faces_done(self, zone_name: str) -> None:
        with self._write() as cur:
            cur.execute("UPDATE sync_zones SET faces_backfilled = 1 WHERE source_id = 'icloud' AND zone_name = ?",
                        (zone_name,))

    def store_faces_page(self, zone_name: str, sync_token: str, faces: dict[str, list[AssetFace]],
                         deleted: Iterable[str] = ()) -> int:
        """Make each of these photos have exactly these faces, and move the zone's position past
        the page that said so. Returns how many photos that changed.

        A photo gone for good (deleted, and not in Recently Deleted) has none, whatever its record
        says: a Shared Library photo's record in the Personal zone may outlive it. The ``deleted``
        records lose theirs unless they are a photo that is live, whose deletion waits for the
        mass-delete guard (drop_faces_of_gone_photos), or in Recently Deleted; their faces may have
        come before the photo."""
        with self._write() as cur:
            gone = cur.execute(
                "SELECT value FROM json_each(?1) WHERE"
                " (value IN (SELECT value FROM json_each(?2)) AND NOT EXISTS (SELECT 1 FROM assets a"
                "  WHERE a.source_id = 'icloud' AND a.asset_id = value AND (a.is_deleted = 0 OR a.in_recently_deleted = 1)))"
                f" OR EXISTS (SELECT 1 FROM assets a WHERE a.source_id = 'icloud' AND a.asset_id = value AND {_GONE_FOR_GOOD})",
                (json.dumps(list(faces) + list(deleted)), json.dumps(list(deleted)))).fetchall()
            faces = faces | {r[0]: [] for r in gone}
            stored: dict[str, list[AssetFace]] = {}
            for asset_id, *face in cur.execute(
                    "SELECT asset_id, person_id, center_x, center_y, size, not_person_id FROM asset_faces"
                    " WHERE source_id = 'icloud' AND asset_id IN (SELECT value FROM json_each(?))"
                    " ORDER BY asset_id, n", (json.dumps(list(faces)),)):
                stored.setdefault(asset_id, []).append(AssetFace(*face))
            changed = [asset_id for asset_id, now in faces.items() if now != stored.get(asset_id, [])]
            cur.executemany("DELETE FROM asset_faces WHERE source_id = 'icloud' AND asset_id = ?",
                            [(asset_id,) for asset_id in changed])
            cur.executemany("INSERT INTO asset_faces (source_id, asset_id, n, person_id, center_x, center_y, size,"
                            " not_person_id) VALUES ('icloud', ?, ?, ?, ?, ?, ?, ?)",
                            [(asset_id, n, *astuple(face)) for asset_id in changed
                             for n, face in enumerate(faces[asset_id])])
            cur.execute("UPDATE sync_zones SET faces_sync_token = ? WHERE source_id = 'icloud' AND zone_name = ?",
                        (sync_token, zone_name))
        return len(changed)

    def drop_faces_of_gone_photos(self) -> int:
        """Drop the faces of photos that iCloud no longer has, not even in Recently Deleted. The
        photo's record needn't say so: a Shared Library photo's faces come from another record.
        Returns how many photos had any."""
        with self._write() as cur:  # one transaction: a sync may restore a photo meanwhile
            gone = cur.execute(  # from the few faces to their photos, not the other way round
                "SELECT DISTINCT f.asset_id FROM asset_faces f CROSS JOIN assets a"
                f" ON a.source_id = f.source_id AND a.asset_id = f.asset_id WHERE f.source_id = 'icloud' AND {_GONE_FOR_GOOD}"
            ).fetchall()
            cur.executemany("DELETE FROM asset_faces WHERE source_id = 'icloud' AND asset_id = ?",
                            [(r[0],) for r in gone])
        return len(gone)

    def record_cache_entry(self, cache_key: str, tier: str, rel_path: str, size_bytes: int, *,
                           make_way: bool = False) -> None:
        """Record a cached file as used now. ``make_way``: as used long ago, before anything the
        user opened, unless it is recorded already: then its last use stays."""
        used_ms = int(time.time() * 1000)
        if make_way:
            used_ms //= 1000
        with self._write() as cur:
            cur.execute(
                """
                INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(cache_key, tier) DO UPDATE SET
                    rel_path = excluded.rel_path,
                    size_bytes = excluded.size_bytes,
                    last_access_epoch_ms = max(excluded.last_access_epoch_ms, last_access_epoch_ms)
                """,
                (cache_key, tier, rel_path, size_bytes, used_ms),
            )

    # --- Upload queue (F3.7) -------------------------------------------------------------
    # Each waiting file has a placeholder asset (source 'upload', asset_id 'u<upload_id>')
    # so the grid shows it at its capture date; the UI draws it from the file itself. The
    # placeholder goes with the queue row.

    def enqueue_uploads(self, files: list[dict[str, Any]], *, hold: bool = False,
                        album_id: str | None = None, post_album_id: str | None = None) -> list[dict[str, Any]]:
        """Queue files, in order, each with its placeholder; returns the queue rows. ``post_album_id``:
        a Shared Album to post each photo to once iCloud holds it (#670)."""
        now_ms = int(time.time() * 1000)
        state = "held" if hold else "queued"
        rows = []
        with self._write() as cur:
            cur.execute("INSERT OR IGNORE INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads')")
            for i, f in enumerate(files):
                upload_id = cur.execute(
                    "INSERT INTO upload_queue (path, album_id, post_album_id, state, created_ms) VALUES (?, ?, ?, ?, ?)",
                    (f["path"], album_id, post_album_id, state, now_ms)).lastrowid
                pid = f"u{upload_id}"
                capture_ms, tz = int(f.get("capture_ms") or now_ms), int(f.get("tz_offset_sec") or 0)
                cur.execute(
                    "INSERT OR REPLACE INTO masters (source_id, master_id, filename, item_type, width, height)"
                    " VALUES ('upload', ?, ?, ?, ?, ?)",
                    (pid, Path(f["path"]).name, "video" if f.get("video") else "image",
                     int(f.get("width") or 0), int(f.get("height") or 0)))
                cur.execute(
                    "INSERT OR REPLACE INTO assets (source_id, asset_id, master_id, capture_epoch_ms, tz_offset_sec,"
                    " local_day, added_epoch_ms, media_kinds) VALUES ('upload', ?, ?, ?, ?, ?, ?, ?)",
                    (pid, pid, capture_ms, tz, compute_local_day(capture_ms, tz), now_ms + i,
                     1 if f.get("video") else 0))
                if album_id:
                    cur.execute(
                        "INSERT OR REPLACE INTO album_assets (source_id, album_id, asset_id, added_epoch_ms)"
                        " VALUES ('upload', ?, ?, ?)", (album_id, pid, now_ms))
                rows.append({"upload_id": upload_id, "path": f["path"], "album_id": album_id,
                             "state": state, "error_code": ""})
        return rows

    def upload_album(self, album_id: str) -> bool:
        """Whether uploads may target this album: a live user album (not a folder) of the Personal library."""
        with self._lock:
            row = self._conn.execute(
                "SELECT 1 FROM albums WHERE source_id = 'icloud' AND album_id = ? AND kind = 'album'"
                " AND is_deleted = 0 AND zone_name = 'PrimarySync'", (album_id,)).fetchone()
        return row is not None

    def takes_posts(self, album_id: str) -> bool:
        """Whether this is a live Shared Album that the last listing said the user may post to."""
        with self._lock:
            row = self._conn.execute(
                "SELECT 1 FROM albums WHERE source_id = 'icloud_shared' AND album_id = ? AND is_deleted = 0"
                " AND can_post = 1", (album_id,)).fetchone()
        return row is not None

    def stop_posts(self, album_id: str) -> None:
        """iCloud just said that this Shared Album takes no posts from the user, or is gone; the
        next listing says which."""
        with self._write() as cur:
            cur.execute("UPDATE albums SET can_post = 0 WHERE source_id = 'icloud_shared' AND album_id = ?",
                        (album_id,))

    def read_shared_album_again(self, album_id: str) -> None:
        """Have the next sync read this Shared Album, whatever change tag iCloud lists for it."""
        with self._write() as cur:
            cur.execute("UPDATE albums SET sync_tag = '' WHERE source_id = 'icloud_shared' AND album_id = ?",
                        (album_id,))

    def has_shared_album(self, album_id: str) -> bool:
        """Whether this is a live Shared Album."""
        with self._lock:
            row = self._conn.execute(
                "SELECT 1 FROM albums WHERE source_id = 'icloud_shared' AND album_id = ? AND is_deleted = 0",
                (album_id,)).fetchone()
        return row is not None

    def removable_posts(self, album_id: str, asset_ids: Iterable[str]) -> set[str]:
        """Those of these posts of a Shared Album that the user may take out of it."""
        with self._lock:
            return {asset_id for asset_id in asset_ids if self._conn.execute(
                "SELECT 1 FROM album_assets WHERE source_id = 'icloud_shared' AND album_id = ? AND asset_id = ?"
                " AND can_remove = 1", (album_id, asset_id)).fetchone()}

    def add_created_album(self, album_id: str, title: str) -> None:
        """A user album Chitra just created in iCloud, so it shows (and takes uploads) at once.

        Not through sync_albums_metadata. iCloud has the album before the catalog does, so another
        device's relation of it may already be behind the relations' position: then, or if that
        isn't known, the position is dropped and the next read starts over (#823). A read under way
        looks the album up when it meets its relations, and doesn't store its position over this
        (save_album_relations_position). A later album listing brings the same record; one that
        lags it leaves it alone unless iCloud says it is gone (#272).
        """
        now_ms = int(time.time() * 1000)
        with self._write() as cur:
            if not cur.execute("SELECT 1 FROM albums WHERE source_id = 'icloud' AND album_id = ?", (album_id,)).fetchone():
                seen = self._album_relations_seen_locked(cur)
                if seen is None or album_id in seen:
                    cur.execute("DELETE FROM sync_zones WHERE source_id = 'icloud' AND zone_name IN (?, ?)",
                                (ALBUM_RELATIONS_ZONE_KEY, ALBUM_RELATIONS_SEEN_KEY))
            cur.execute("INSERT OR IGNORE INTO albums (source_id, album_id, zone_name, kind, title, position,"
                        " updated_epoch_ms) VALUES ('icloud', ?, 'PrimarySync', 'album', ?, ?, ?)",
                        (album_id, title, now_ms, now_ms))

    def add_album_member(self, album_id: str, asset_id: str) -> None:
        """A photo Chitra just put in an album in iCloud. It awaits the album's listing, which can
        leave it out (#303): until one shows it, only ``merge_album_relations`` removes it.

        A Shared Library photo awaits nothing: no listing ever shows it or takes it out
        (``replace_album_members``), and its relations come with ``merge_album_relations``."""
        self.add_album_members(album_id, [asset_id])

    def add_album_members(self, album_id: str, asset_ids: Iterable[str]) -> None:
        """``add_album_member`` for several photos, in one transaction."""
        now_ms = int(time.time() * 1000)
        asset_ids = list(asset_ids)
        back: set[tuple[str, str, str]] = set()
        with self._write(on_rollback=lambda: self._removed_members.update(back)) as cur:
            if album_id in self._deleted_albums:
                return
            back.update(self._removed_members.intersection(("icloud", album_id, asset_id) for asset_id in asset_ids))
            self._forget_removals_locked(cur, back)
            cur.executemany("INSERT INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms,"
                            " awaiting_listing) VALUES ('icloud', ?1, ?2, 1024, ?3, NOT EXISTS (SELECT 1 FROM assets"
                            " WHERE source_id = 'icloud' AND asset_id = ?2 AND substr(zone_name, 1, 10) = 'SharedSync'))"
                            " ON CONFLICT(source_id, album_id, asset_id) DO UPDATE SET"
                            " awaiting_listing = excluded.awaiting_listing",
                            [(album_id, asset_id, now_ms) for asset_id in asset_ids])

    def remove_album_members(self, source_id: str, album_id: str, asset_ids: Iterable[str]) -> None:
        """Photos Chitra just took out of an album in iCloud. They stay in the library, or, if they were
        posts of a Shared Album, are gone for everyone.

        From here on no listing or relation page that is older than the removal, or lags it, puts
        them back, until they are added again: from Chitra (``add_album_members``) or, as iCloud
        says when asked, on another device (``let_back_in``). A post's id never returns, and it is in no
        other album, so it is marked deleted: the Shared Albums as a source show it no more either.
        """
        asset_ids = list(asset_ids)
        new: set[tuple[str, str, str]] = set()
        # If the catalog can't keep it, it still has the photos, and a listing may settle them.
        with self._write(on_rollback=lambda: self._removed_members.difference_update(new)) as cur:
            new.update({(source_id, album_id, asset_id) for asset_id in asset_ids} - self._removed_members)
            self._removed_members |= new
            cur.executemany("INSERT OR IGNORE INTO album_removals (source_id, album_id, asset_id) VALUES (?, ?, ?)",
                            list(new))
            cur.executemany("DELETE FROM album_assets WHERE source_id = ? AND album_id = ? AND asset_id = ?",
                            [(source_id, album_id, asset_id) for asset_id in asset_ids])
            if source_id == "icloud":
                cur.executemany("DELETE FROM album_adds_waiting WHERE album_id = ? AND asset_id = ?",
                                [(album_id, asset_id) for asset_id in asset_ids])
            else:
                self._mark_deleted(cur, source_id, asset_ids)
            self._refresh_one_album_summary_locked(cur, source_id, album_id)

    def _forget_removals_locked(self, cur: sqlite3.Cursor, members: set[tuple[str, str, str]]) -> None:
        self._removed_members -= members
        cur.executemany("DELETE FROM album_removals WHERE source_id = ? AND album_id = ? AND asset_id = ?",
                        list(members))

    def removed_here(self, members: Iterable[tuple[str, str]], source_id: str = "icloud") -> list[tuple[str, str]]:
        """Those of these (album, asset) that Chitra took out."""
        with self._lock:
            return [m for m in members if (source_id, *m) in self._removed_members] if self._removed_members else []

    def let_back_in(self, members: Iterable[tuple[str, str]]) -> None:
        """iCloud has these (album, asset) that Chitra took out: another device added them again."""
        back = {("icloud", *m) for m in members}
        if not back:
            return
        with self._write(on_rollback=lambda: self._removed_members.update(back)) as cur:
            self._forget_removals_locked(cur, back)

    def album_candidates(self, asset_ids: Iterable[str]) -> set[str]:
        """Those of these photos that a user album may take: live, not hidden, not reported
        deleted (a deletion waits in pending_deletions first), in the Personal or the Shared
        Library. A Shared Library photo also needs a record in the Personal zone, which only iCloud
        can tell (``add_batch_to_album``, #684). Shared Albums' photos are in another source."""
        with self._lock:
            return {asset_id for asset_id in asset_ids if self._conn.execute(
                "SELECT 1 FROM assets WHERE source_id = 'icloud' AND asset_id = ?"
                " AND (zone_name = 'PrimarySync' OR substr(zone_name, 1, 10) = 'SharedSync')"
                " AND is_deleted = 0 AND is_hidden = 0 AND NOT EXISTS (SELECT 1 FROM pending_deletions p"
                " WHERE p.source_id = 'icloud' AND p.asset_id = assets.asset_id)", (asset_id,)).fetchone()}

    def in_shared_library(self, asset_ids: Iterable[str]) -> set[str]:
        """Those of these photos that are in a Shared Library."""
        with self._lock:
            return {asset_id for asset_id in asset_ids if self._conn.execute(
                "SELECT 1 FROM assets WHERE source_id = 'icloud' AND asset_id = ?"
                " AND substr(zone_name, 1, 10) = 'SharedSync'", (asset_id,)).fetchone()}

    def wait_to_add(self, album_id: str, asset_ids: Iterable[str]) -> None:
        """Shared Library photos to add to this album once iCloud is ready for them (#686)."""
        now_ms = int(time.time() * 1000)
        with self._write() as cur:
            cur.executemany("INSERT OR IGNORE INTO album_adds_waiting (album_id, asset_id, queued_epoch_ms)"
                            " VALUES (?, ?, ?)", [(album_id, asset_id, now_ms) for asset_id in asset_ids])

    def waiting_adds(self) -> dict[str, list[str]]:
        """The photos waiting to be added, by album, each album's in the order they were added."""
        with self._lock:
            rows = self._conn.execute("SELECT album_id, asset_id FROM album_adds_waiting"
                                      " ORDER BY album_id, rowid").fetchall()
        waiting: dict[str, list[str]] = {}
        for album_id, asset_id in rows:
            waiting.setdefault(str(album_id), []).append(str(asset_id))
        return waiting

    def still_waiting(self, album_id: str, asset_ids: Iterable[str]) -> list[str]:
        """Those of these photos that still wait to be added to this album, in the order given."""
        with self._lock:
            return [asset_id for asset_id in asset_ids if self._conn.execute(
                "SELECT 1 FROM album_adds_waiting WHERE album_id = ? AND asset_id = ?",
                (album_id, asset_id)).fetchone()]

    def stop_waiting(self, album_id: str, asset_ids: Iterable[str]) -> None:
        with self._write() as cur:
            cur.executemany("DELETE FROM album_adds_waiting WHERE album_id = ? AND asset_id = ?",
                            [(album_id, asset_id) for asset_id in asset_ids])

    def clear_waiting_adds(self) -> None:
        with self._write() as cur:
            cur.execute("DELETE FROM album_adds_waiting")

    def members_awaiting_listing(self) -> list[tuple[str, str]]:
        """(album, asset) of each photo Chitra added that no listing has shown yet. Deleted photos
        are left out: they show in no album, and iCloud can still restore them to theirs."""
        with self._lock:
            rows = self._conn.execute(
                "SELECT aa.album_id, aa.asset_id FROM album_assets aa"
                " CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id"
                " WHERE aa.source_id = 'icloud' AND aa.awaiting_listing = 1 AND a.is_deleted = 0"
                " ORDER BY aa.album_id, aa.asset_id").fetchall()
        return [(str(r[0]), str(r[1])) for r in rows]

    def pending_uploads(self) -> list[dict[str, Any]]:
        with self._lock:
            rows = self._conn.execute(
                "SELECT upload_id, path, album_id, state, error_code FROM upload_queue ORDER BY upload_id"
            ).fetchall()
        return [dict(r) for r in rows]

    def next_queued_upload(self) -> dict[str, Any] | None:
        with self._lock:
            row = self._conn.execute(
                "SELECT upload_id, path, album_id, post_album_id, state, error_code FROM upload_queue"
                " WHERE state = 'queued' ORDER BY upload_id LIMIT 1").fetchone()
        return dict(row) if row is not None else None

    def set_upload_state(self, upload_id: int, state: str, error_code: str = "") -> None:
        with self._write() as cur:
            cur.execute("UPDATE upload_queue SET state = ?, error_code = ? WHERE upload_id = ?",
                        (state, error_code, upload_id))

    def requeue_uploads(self, upload_ids: Iterable[int] | None, *, from_state: str) -> list[dict[str, Any]]:
        """Move held or failed uploads (all of them when upload_ids is None) into the queue."""
        with self._write() as cur:
            if upload_ids is None:
                found = cur.execute("SELECT upload_id, path, album_id FROM upload_queue WHERE state = ?"
                                    " ORDER BY upload_id", (from_state,)).fetchall()
            else:  # one lookup per id: no SQL list length limit, and no reading rows nobody asked for
                found = (cur.execute("SELECT upload_id, path, album_id FROM upload_queue"
                                     " WHERE upload_id = ? AND state = ?", (i, from_state)).fetchone()
                         for i in sorted({int(i) for i in upload_ids}))
            moved = [dict(r) for r in found if r is not None]
            cur.executemany("UPDATE upload_queue SET state = 'queued', error_code = '' WHERE upload_id = ?",
                            [(r["upload_id"],) for r in moved])
        return [{**r, "state": "queued", "error_code": ""} for r in moved]

    def remove_uploads(self, upload_ids: Iterable[int]) -> list[dict[str, Any]]:
        """Forget uploads and their placeholders; returns the removed rows. Never touches the files."""
        ids = [int(i) for i in upload_ids]
        if not ids:
            return []
        with self._write() as cur:
            found = (cur.execute("SELECT upload_id, path, album_id FROM upload_queue WHERE upload_id = ?",
                                 (i,)).fetchone() for i in dict.fromkeys(ids))
            gone = [dict(r) for r in found if r is not None]
            keys = [(r["upload_id"],) for r in gone]
            cur.executemany("DELETE FROM upload_queue WHERE upload_id = ?", keys)
            for table, column in (("album_assets", "asset_id"), ("assets", "asset_id"), ("masters", "master_id")):
                cur.executemany(f"DELETE FROM {table} WHERE source_id = 'upload' AND {column} = 'u' || ?", keys)
        return gone

    def finish_upload(self, upload_id: int, asset_id: str) -> bool:
        """iCloud holds the upload's photo ``asset_id``: forget the upload and its placeholder, and if
        it was dropped on a Shared Album, have that photo wait to be posted there (#670). One
        transaction, so that a crash loses neither. False when the upload was gone already."""
        now_ms = int(time.time() * 1000)
        with self._write() as cur:
            row = cur.execute("SELECT post_album_id FROM upload_queue WHERE upload_id = ?", (upload_id,)).fetchone()
            if row is None:  # the library was cleared meanwhile
                return False
            cur.execute("DELETE FROM upload_queue WHERE upload_id = ?", (upload_id,))
            for table, column in (("album_assets", "asset_id"), ("assets", "asset_id"), ("masters", "master_id")):
                cur.execute(f"DELETE FROM {table} WHERE source_id = 'upload' AND {column} = 'u' || ?", (upload_id,))
            if row[0] and asset_id:
                cur.execute("INSERT OR IGNORE INTO shared_posts_waiting (album_id, asset_id, queued_epoch_ms)"
                            " VALUES (?, ?, ?)", (row[0], asset_id, now_ms))
        return True

    # --- Posts that wait for their upload (#670) ------------------------------------------

    def waiting_posts(self) -> dict[str, dict[str, int]]:
        """The photos waiting to be posted, by Shared Album, each album's in the order they were queued,
        with when each was queued."""
        with self._lock:
            rows = self._conn.execute("SELECT album_id, asset_id, queued_epoch_ms FROM shared_posts_waiting"
                                      " ORDER BY album_id, queued_epoch_ms, rowid").fetchall()
        waiting: dict[str, dict[str, int]] = {}
        for album_id, asset_id, queued_ms in rows:
            waiting.setdefault(str(album_id), {})[str(asset_id)] = int(queued_ms)
        return waiting

    def take_waiting_posts(self, album_id: str, asset_ids: Iterable[str]) -> set[str]:
        """Take these photos off the waiting list: right before a post is sent, which is what makes it
        never sent twice, or once settled. Returns those that were on it."""
        with self._write() as cur:
            return {asset_id for asset_id in asset_ids if cur.execute(
                "DELETE FROM shared_posts_waiting WHERE album_id = ? AND asset_id = ?",
                (album_id, asset_id)).rowcount}

    def wait_again(self, album_id: str, asset_id: str, queued_epoch_ms: int) -> None:
        """Put a photo taken off the waiting list back on it, where it was: its post was never sent.
        A row the same photo got meanwhile, from a later drop, stands for both."""
        with self._write() as cur:
            cur.execute("INSERT OR IGNORE INTO shared_posts_waiting (album_id, asset_id, queued_epoch_ms)"
                        " VALUES (?, ?, ?)", (album_id, asset_id, queued_epoch_ms))

    def drop_waiting_posts(self, album_id: str) -> list[str]:
        """None of the photos waiting for this Shared Album will be posted: returns those it had."""
        with self._write() as cur:
            dropped = [str(r[0]) for r in cur.execute(
                "SELECT asset_id FROM shared_posts_waiting WHERE album_id = ? ORDER BY queued_epoch_ms, rowid",
                (album_id,)).fetchall()]
            cur.execute("DELETE FROM shared_posts_waiting WHERE album_id = ?", (album_id,))
        return dropped

    def uploads_to_post(self, album_id: str) -> bool:
        """Whether files dropped on this Shared Album are still to be uploaded, the one uploading
        included: held for Undo or queued, not failed."""
        with self._lock:
            return self._conn.execute("SELECT 1 FROM upload_queue WHERE post_album_id = ?"
                                      " AND state IN ('held', 'queued') LIMIT 1", (album_id,)).fetchone() is not None

    def file_names(self, asset_ids: Iterable[str]) -> dict[str, str]:
        """The file names the catalog has for these photos of the iCloud library; none for one it lacks."""
        with self._lock:
            rows = ((asset_id, self._conn.execute(
                "SELECT m.filename FROM assets a JOIN masters m ON m.source_id = a.source_id"
                " AND m.master_id = a.master_id WHERE a.source_id = 'icloud' AND a.asset_id = ?",
                (asset_id,)).fetchone()) for asset_id in asset_ids)
            return {asset_id: str(row[0]) for asset_id, row in rows if row and row[0]}

    def in_catalog(self, asset_ids: Iterable[str]) -> set[str]:
        """Those of these photos of the iCloud library that the catalog has, whatever their state."""
        with self._lock:
            return {asset_id for asset_id in asset_ids if self._conn.execute(
                "SELECT 1 FROM assets WHERE source_id = 'icloud' AND asset_id = ?", (asset_id,)).fetchone()}
