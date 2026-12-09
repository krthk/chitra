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
    crawl_offset INTEGER NOT NULL DEFAULT 0,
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
    crawl_offset: int = 0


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
            cols = {
                row["name"]
                for row in self._conn.execute("PRAGMA table_info(sync_zones);").fetchall()
            }
            if "crawl_offset" not in cols:
                self._conn.execute(
                    "ALTER TABLE sync_zones ADD COLUMN crawl_offset INTEGER NOT NULL DEFAULT 0;"
                )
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
                SELECT zone_name, sync_token, total_remote_count, initial_crawl_done,
                       last_sync_epoch_ms, crawl_offset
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
        source_id: str = "icloud",
    ) -> None:
        now_ms = int(time.time() * 1000)
        token_expr = (
            "COALESCE(sync_zones.sync_token, excluded.sync_token)"
            if preserve_sync_token
            else "COALESCE(excluded.sync_token, sync_zones.sync_token)"
        )
        offset_expr = "excluded.crawl_offset" if crawl_offset is not None else "sync_zones.crawl_offset"
        with self._lock:
            self._conn.execute(
                f"""
                INSERT INTO sync_zones (
                    source_id, zone_name, sync_token, total_remote_count,
                    initial_crawl_done, last_sync_epoch_ms, crawl_offset
                )
                VALUES (?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(source_id, zone_name) DO UPDATE SET
                    sync_token = {token_expr},
                    total_remote_count = excluded.total_remote_count,
                    initial_crawl_done = excluded.initial_crawl_done,
                    last_sync_epoch_ms = excluded.last_sync_epoch_ms,
                    crawl_offset = {offset_expr}
                """,
                (
                    source_id,
                    zone_name,
                    sync_token,
                    total_remote_count,
                    1 if initial_crawl_done else 0,
                    now_ms,
                    int(crawl_offset or 0),
                ),
            )
            self._conn.commit()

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
        """Insert or update a batch of assets and masters in a single WAL transaction using executemany.

        Returns ``(changed_active, changed_deleted)`` reflecting only rows that were actually
        inserted or modified.
        """
        batch = list(rows)
        if not batch:
            if zone_name is not None and crawl_offset is not None:
                now_ms = int(time.time() * 1000)
                with self._lock:
                    self._conn.execute(
                        """
                        UPDATE sync_zones
                        SET crawl_offset = MAX(crawl_offset, ?), last_sync_epoch_ms = ?
                        WHERE source_id = ? AND zone_name = ?
                        """,
                        (int(crawl_offset), now_ms, source_id, zone_name),
                    )
                    self._conn.commit()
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
            )
            for r in batch
        ]

        with self._lock:
            cur = self._conn.cursor()
            cur.execute("BEGIN IMMEDIATE;")
            try:
                before_masters = self._conn.total_changes
                cur.executemany(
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
                        resources_json = '{}',
                        is_deleted = excluded.is_deleted
                    WHERE
                        (excluded.filename != '' AND excluded.filename IS NOT masters.filename)
                        OR excluded.item_type IS NOT masters.item_type
                        OR (excluded.width > 0 AND excluded.width IS NOT masters.width)
                        OR (excluded.height > 0 AND excluded.height IS NOT masters.height)
                        OR (excluded.original_checksum != '' AND excluded.original_checksum IS NOT masters.original_checksum)
                        OR (excluded.thumb_checksum != '' AND excluded.thumb_checksum IS NOT masters.thumb_checksum)
                        OR (excluded.medium_checksum != '' AND excluded.medium_checksum IS NOT masters.medium_checksum)
                        OR excluded.is_deleted IS NOT masters.is_deleted
                    """,
                    master_params,
                )
                master_changes = self._conn.total_changes - before_masters

                before_assets = self._conn.total_changes
                cur.executemany(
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
                    WHERE
                        excluded.zone_name IS NOT assets.zone_name
                        OR excluded.master_id IS NOT assets.master_id
                        OR excluded.capture_epoch_ms IS NOT assets.capture_epoch_ms
                        OR excluded.tz_offset_sec IS NOT assets.tz_offset_sec
                        OR excluded.local_day IS NOT assets.local_day
                        OR excluded.is_favorite IS NOT assets.is_favorite
                        OR excluded.is_hidden IS NOT assets.is_hidden
                        OR excluded.is_deleted IS NOT assets.is_deleted
                        OR excluded.is_live_photo IS NOT assets.is_live_photo
                        OR excluded.has_adjustments IS NOT assets.has_adjustments
                        OR excluded.edited_checksum IS NOT assets.edited_checksum
                    """,
                    asset_params,
                )
                asset_changes = self._conn.total_changes - before_assets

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
                self._conn.commit()
            except Exception:
                self._conn.rollback()
                raise

        total_changed = max(asset_changes, master_changes)
        if total_changed == 0:
            return (0, 0)
        deleted_in_batch = sum(1 for r in batch if r.is_deleted)
        changed_deleted = min(deleted_in_batch, total_changed)
        return (total_changed - changed_deleted, changed_deleted)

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

    def lookup_assets_zone_batch(
        self, asset_ids: Iterable[str], source_id: str = "icloud"
    ) -> dict[str, dict[str, Any]]:
        unique_ids = list(dict.fromkeys(aid for aid in asset_ids if aid))
        if not unique_ids:
            return {}
        results: dict[str, dict[str, Any]] = {}
        with self._lock:
            for start in range(0, len(unique_ids), 500):
                chunk = unique_ids[start : start + 500]
                placeholders = ",".join("?" for _ in chunk)
                rows = self._conn.execute(
                    f"""
                    SELECT a.asset_id, a.zone_name, a.master_id, a.edited_checksum,
                           m.filename, m.item_type, m.thumb_checksum, m.medium_checksum, m.original_checksum
                    FROM assets a
                    LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
                    WHERE a.source_id = ? AND a.asset_id IN ({placeholders})
                    """,
                    [source_id, *chunk],
                ).fetchall()
                for row in rows:
                    results[str(row["asset_id"])] = dict(row)
        return results

    def migrate_legacy_movies(self) -> int:
        """Migrate legacy item_type='movie' rows to 'video' and repair poster checksums from resources_json."""
        with self._lock:
            rows = self._conn.execute(
                """
                SELECT source_id, master_id, thumb_checksum, medium_checksum, resources_json
                FROM masters
                WHERE LOWER(item_type) = 'movie'
                """
            ).fetchall()
            if not rows:
                return 0

            master_updates: list[tuple[str, str, str, str]] = []
            asset_updates: list[tuple[str, str, str]] = []
            for row in rows:
                source_id = str(row["source_id"])
                master_id = str(row["master_id"])
                thumb_cs = str(row["thumb_checksum"] or "")
                med_cs = str(row["medium_checksum"] or "")
                raw_json = str(row["resources_json"] or "{}")

                repaired_thumb = thumb_cs
                repaired_med = med_cs
                repaired_edited: str | None = None
                try:
                    meta = json.loads(raw_json)
                except Exception:
                    meta = {}

                if isinstance(meta, dict):
                    thumb_img = meta.get("thumb_image")
                    med_img = meta.get("medium_image")
                    thumb_img_cs = (
                        str(thumb_img.get("checksum") or thumb_img.get("fileChecksum") or "")
                        if isinstance(thumb_img, dict)
                        else ""
                    )
                    med_img_cs = (
                        str(med_img.get("checksum") or med_img.get("fileChecksum") or "")
                        if isinstance(med_img, dict)
                        else ""
                    )
                    if thumb_img_cs or med_img_cs:
                        repaired_thumb = thumb_img_cs or med_img_cs
                        repaired_med = med_img_cs or thumb_img_cs
                        repaired_edited = repaired_med

                master_updates.append((repaired_thumb, repaired_med, source_id, master_id))
                if repaired_edited is not None:
                    asset_updates.append((repaired_edited, source_id, master_id))

            cur = self._conn.cursor()
            cur.execute("BEGIN IMMEDIATE;")
            try:
                cur.executemany(
                    """
                    UPDATE masters
                    SET item_type = 'video',
                        thumb_checksum = ?,
                        medium_checksum = ?,
                        resources_json = '{}'
                    WHERE source_id = ? AND master_id = ?
                    """,
                    master_updates,
                )
                if asset_updates:
                    cur.executemany(
                        """
                        UPDATE assets
                        SET edited_checksum = ?
                        WHERE source_id = ? AND master_id = ?
                        """,
                        asset_updates,
                    )
                self._conn.commit()
            except Exception:
                self._conn.rollback()
                raise
            return len(master_updates)

    def list_cache_entries_for_tiers(self, tiers: tuple[str, ...]) -> list[tuple[str, str, str]]:
        if not tiers:
            return []
        placeholders = ",".join("?" for _ in tiers)
        with self._lock:
            rows = self._conn.execute(
                f"SELECT cache_key, tier, rel_path FROM cache_entries WHERE tier IN ({placeholders})",
                list(tiers),
            ).fetchall()
        return [(str(r["cache_key"]), str(r["tier"]), str(r["rel_path"])) for r in rows]

    def delete_cache_entries(self, keys: Iterable[tuple[str, str]]) -> int:
        batch = list(keys)
        if not batch:
            return 0
        with self._lock:
            cur = self._conn.cursor()
            cur.execute("BEGIN IMMEDIATE;")
            try:
                before = self._conn.total_changes
                cur.executemany(
                    "DELETE FROM cache_entries WHERE cache_key = ? AND tier = ?",
                    batch,
                )
                deleted = self._conn.total_changes - before
                self._conn.commit()
            except Exception:
                self._conn.rollback()
                raise
        return deleted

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
