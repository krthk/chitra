"""SQLite WAL catalog writer shared between chitra-sync and the C++ Qt UI."""

from __future__ import annotations

import datetime as dt
import hashlib
import json
import sqlite3
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable

SCHEMA_SQL = """
CREATE TABLE IF NOT EXISTS sources (
    source_id TEXT PRIMARY KEY,
    kind TEXT NOT NULL,
    label TEXT NOT NULL,
    config_json TEXT NOT NULL DEFAULT '{}',
    last_opened_epoch_ms INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS sync_zones (
    source_id TEXT NOT NULL,
    zone_name TEXT NOT NULL,
    sync_token TEXT,
    total_remote_count INTEGER NOT NULL DEFAULT 0,
    initial_crawl_done INTEGER NOT NULL DEFAULT 0,
    last_sync_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, zone_name)
);

CREATE TABLE IF NOT EXISTS masters (
    source_id TEXT NOT NULL,
    master_id TEXT NOT NULL,
    filename TEXT NOT NULL DEFAULT '',
    item_type TEXT NOT NULL DEFAULT 'image',
    width INTEGER NOT NULL DEFAULT 0,
    height INTEGER NOT NULL DEFAULT 0,
    original_checksum TEXT NOT NULL DEFAULT '',
    thumb_checksum TEXT NOT NULL DEFAULT '',
    medium_checksum TEXT NOT NULL DEFAULT '',
    resources_json TEXT NOT NULL DEFAULT '{}',
    is_deleted INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, master_id)
);

CREATE TABLE IF NOT EXISTS assets (
    source_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,
    zone_name TEXT NOT NULL DEFAULT '',
    master_id TEXT NOT NULL DEFAULT '',
    capture_epoch_ms INTEGER NOT NULL DEFAULT 0,
    tz_offset_sec INTEGER NOT NULL DEFAULT 0,
    local_day INTEGER NOT NULL DEFAULT 0,
    added_epoch_ms INTEGER NOT NULL DEFAULT 0,
    is_favorite INTEGER NOT NULL DEFAULT 0,
    is_hidden INTEGER NOT NULL DEFAULT 0,
    is_deleted INTEGER NOT NULL DEFAULT 0,
    is_live_photo INTEGER NOT NULL DEFAULT 0,
    has_adjustments INTEGER NOT NULL DEFAULT 0,
    edited_checksum TEXT NOT NULL DEFAULT '',
    local_path TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (source_id, asset_id)
);

CREATE TABLE IF NOT EXISTS cache_entries (
    cache_key TEXT NOT NULL,
    tier TEXT NOT NULL,
    rel_path TEXT NOT NULL,
    size_bytes INTEGER NOT NULL DEFAULT 0,
    last_access_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (cache_key, tier)
);

CREATE INDEX IF NOT EXISTS idx_assets_active_sort
    ON assets (is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
CREATE INDEX IF NOT EXISTS idx_assets_source_sort
    ON assets (source_id, is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
CREATE INDEX IF NOT EXISTS idx_assets_fav_sort
    ON assets (is_favorite, is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
CREATE INDEX IF NOT EXISTS idx_cache_tier_lru
    ON cache_entries (tier, last_access_epoch_ms ASC);
"""


def sharded_rel_path(tier: str, cache_key: str, ext: str) -> str:
    """Match C++ CacheManager::shardedRelPath byte-for-byte."""
    tier_dir = {"thumb": "thumbs", "display": "display", "original": "originals"}.get(tier, "thumbs")
    safe_ext = "".join(ch for ch in ext.strip().lower().lstrip(".") if ch.isalnum()) or "bin"
    digest = hashlib.sha256(cache_key.encode("utf-8")).hexdigest()
    return f"{tier_dir}/{digest[:2]}/{digest[2:4]}/{digest}.{safe_ext}"


def compute_local_day(capture_epoch_ms: int, tz_offset_sec: int) -> int:
    """Return YYYYMMDD in the photo's capture-local timezone."""
    if capture_epoch_ms <= 0:
        return 0
    tz = dt.timezone(dt.timedelta(seconds=tz_offset_sec))
    local_dt = dt.datetime.fromtimestamp(capture_epoch_ms / 1000.0, tz=tz)
    return local_dt.year * 10000 + local_dt.month * 100 + local_dt.day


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


@dataclass
class ZoneState:
    zone_name: str
    sync_token: str | None
    total_remote_count: int
    initial_crawl_done: bool
    last_sync_epoch_ms: int


class SyncDatabase:
    """Thread-safe SQLite WAL writer for chitra-sync."""

    def __init__(self, db_path: Path) -> None:
        self.db_path = db_path
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._conn = sqlite3.connect(str(self.db_path), timeout=10.0, check_same_thread=False)
        self._conn.row_factory = sqlite3.Row
        with self._lock:
            self._conn.execute("PRAGMA journal_mode = WAL;")
            self._conn.execute("PRAGMA synchronous = NORMAL;")
            self._conn.execute("PRAGMA busy_timeout = 5000;")
            self._conn.execute("PRAGMA foreign_keys = ON;")
            self._conn.executescript(SCHEMA_SQL)
            self._conn.commit()

    def close(self) -> None:
        with self._lock:
            try:
                self._conn.execute("PRAGMA wal_checkpoint(PASSIVE);")
            except sqlite3.Error:
                pass
            self._conn.close()

    def ensure_icloud_source(self, redacted_apple_id: str) -> None:
        cfg = json.dumps({"appleId": redacted_apple_id})
        with self._lock:
            self._conn.execute(
                """
                INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms)
                VALUES ('icloud', 'icloud', 'iCloud Photos', ?, 0)
                ON CONFLICT(source_id) DO UPDATE SET config_json = excluded.config_json
                """,
                (cfg,),
            )
            self._conn.commit()

    def get_zone_state(self, zone_name: str, source_id: str = "icloud") -> ZoneState | None:
        with self._lock:
            row = self._conn.execute(
                """
                SELECT zone_name, sync_token, total_remote_count, initial_crawl_done, last_sync_epoch_ms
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
        )

    def upsert_zone_state(
        self,
        zone_name: str,
        *,
        sync_token: str | None,
        total_remote_count: int,
        initial_crawl_done: bool,
        source_id: str = "icloud",
    ) -> None:
        now_ms = int(time.time() * 1000)
        with self._lock:
            self._conn.execute(
                """
                INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done, last_sync_epoch_ms)
                VALUES (?, ?, ?, ?, ?, ?)
                ON CONFLICT(source_id, zone_name) DO UPDATE SET
                    sync_token = COALESCE(excluded.sync_token, sync_zones.sync_token),
                    total_remote_count = excluded.total_remote_count,
                    initial_crawl_done = excluded.initial_crawl_done,
                    last_sync_epoch_ms = excluded.last_sync_epoch_ms
                """,
                (source_id, zone_name, sync_token, total_remote_count, 1 if initial_crawl_done else 0, now_ms),
            )
            self._conn.commit()

    def upsert_asset_batch(self, rows: Iterable[AssetRow]) -> tuple[int, int]:
        """Insert or update a batch of assets and masters in a single WAL transaction."""
        batch = list(rows)
        if not batch:
            return (0, 0)
        deleted = 0
        with self._lock:
            cur = self._conn.cursor()
            cur.execute("BEGIN IMMEDIATE;")
            try:
                for r in batch:
                    # Never store expiring signed URLs in resources_json.
                    safe_meta = json.dumps(r.resources_meta, separators=(",", ":"))
                    cur.execute(
                        """
                        INSERT INTO masters (
                            source_id, master_id, filename, item_type, width, height,
                            original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted
                        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                        ON CONFLICT(source_id, master_id) DO UPDATE SET
                            filename = CASE WHEN excluded.filename != '' THEN excluded.filename ELSE masters.filename END,
                            item_type = excluded.item_type,
                            width = CASE WHEN excluded.width > 0 THEN excluded.width ELSE masters.width END,
                            height = CASE WHEN excluded.height > 0 THEN excluded.height ELSE masters.height END,
                            original_checksum = CASE WHEN excluded.original_checksum != '' THEN excluded.original_checksum ELSE masters.original_checksum END,
                            thumb_checksum = CASE WHEN excluded.thumb_checksum != '' THEN excluded.thumb_checksum ELSE masters.thumb_checksum END,
                            medium_checksum = CASE WHEN excluded.medium_checksum != '' THEN excluded.medium_checksum ELSE masters.medium_checksum END,
                            resources_json = excluded.resources_json,
                            is_deleted = excluded.is_deleted
                        """,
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
                            safe_meta,
                            1 if r.is_deleted else 0,
                        ),
                    )
                    cur.execute(
                        """
                        INSERT INTO assets (
                            source_id, asset_id, zone_name, master_id,
                            capture_epoch_ms, tz_offset_sec, local_day, added_epoch_ms,
                            is_favorite, is_hidden, is_deleted, is_live_photo,
                            has_adjustments, edited_checksum, local_path
                        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, '')
                        ON CONFLICT(source_id, asset_id) DO UPDATE SET
                            zone_name = excluded.zone_name,
                            master_id = excluded.master_id,
                            capture_epoch_ms = excluded.capture_epoch_ms,
                            tz_offset_sec = excluded.tz_offset_sec,
                            local_day = excluded.local_day,
                            is_favorite = excluded.is_favorite,
                            is_hidden = excluded.is_hidden,
                            is_deleted = excluded.is_deleted,
                            is_live_photo = excluded.is_live_photo,
                            has_adjustments = excluded.has_adjustments,
                            edited_checksum = excluded.edited_checksum
                        """,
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
                        ),
                    )
                    if r.is_deleted:
                        deleted += 1
                self._conn.commit()
            except Exception:
                self._conn.rollback()
                raise
        return (len(batch) - deleted, deleted)

    def mark_asset_deleted(self, asset_id: str, source_id: str = "icloud") -> None:
        with self._lock:
            self._conn.execute(
                "UPDATE assets SET is_deleted = 1 WHERE source_id = ? AND asset_id = ?",
                (source_id, asset_id),
            )
            self._conn.commit()

    def mark_master_deleted(self, master_id: str, source_id: str = "icloud") -> int:
        with self._lock:
            self._conn.execute(
                "UPDATE masters SET is_deleted = 1 WHERE source_id = ? AND master_id = ?",
                (source_id, master_id),
            )
            cur = self._conn.execute(
                "UPDATE assets SET is_deleted = 1 WHERE source_id = ? AND master_id = ?",
                (source_id, master_id),
            )
            self._conn.commit()
            return cur.rowcount

    def lookup_asset_zone(self, asset_id: str, source_id: str = "icloud") -> dict[str, Any] | None:
        with self._lock:
            row = self._conn.execute(
                """
                SELECT a.asset_id, a.zone_name, a.master_id, a.edited_checksum,
                       m.filename, m.item_type, m.thumb_checksum, m.medium_checksum, m.original_checksum
                FROM assets a
                LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                WHERE a.source_id = ? AND a.asset_id = ?
                """,
                (source_id, asset_id),
            ).fetchone()
        return dict(row) if row is not None else None

    def record_cache_entry(self, cache_key: str, tier: str, rel_path: str, size_bytes: int) -> None:
        now_ms = int(time.time() * 1000)
        with self._lock:
            self._conn.execute(
                """
                INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(cache_key, tier) DO UPDATE SET
                    rel_path = excluded.rel_path,
                    size_bytes = excluded.size_bytes,
                    last_access_epoch_ms = excluded.last_access_epoch_ms
                """,
                (cache_key, tier, rel_path, size_bytes, now_ms),
            )
            self._conn.commit()
