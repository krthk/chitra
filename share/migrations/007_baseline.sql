-- 007: the schema every v0.1 release shipped, as one step.
-- Migrations 001-007 were squashed into this file in December 2026. A new catalog runs
-- it and lands at user_version 7; a catalog a v0.1 release created is already at 7 and
-- skips it. Catalogs at 1-6 predate the first release and are refused (schemamigrations,
-- chitra_sync.schema). Later steps are numbered 008 onward.

CREATE TABLE sources (
    source_id TEXT PRIMARY KEY,
    kind TEXT NOT NULL,
    label TEXT NOT NULL,
    config_json TEXT NOT NULL DEFAULT '{}',
    last_opened_epoch_ms INTEGER NOT NULL DEFAULT 0,
    account_id TEXT NOT NULL DEFAULT ''
);

CREATE TABLE sync_zones (
    source_id TEXT NOT NULL,
    zone_name TEXT NOT NULL,
    sync_token TEXT,
    total_remote_count INTEGER NOT NULL DEFAULT 0,
    initial_crawl_done INTEGER NOT NULL DEFAULT 0,
    last_sync_epoch_ms INTEGER NOT NULL DEFAULT 0,
    crawl_offset INTEGER NOT NULL DEFAULT 0,
    locations_backfilled INTEGER NOT NULL DEFAULT 0,
    location_backfill_rowid INTEGER NOT NULL DEFAULT 0,
    durations_backfilled INTEGER NOT NULL DEFAULT 0,
    duration_backfill_rowid INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, zone_name)
);

CREATE TABLE masters (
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

CREATE TABLE assets (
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
    latitude REAL,
    longitude REAL,
    duration_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, asset_id)
);

CREATE TABLE cache_entries (
    cache_key TEXT NOT NULL,
    tier TEXT NOT NULL,
    rel_path TEXT NOT NULL,
    size_bytes INTEGER NOT NULL DEFAULT 0,
    last_access_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (cache_key, tier)
);

CREATE TABLE albums (
    source_id TEXT NOT NULL,
    album_id TEXT NOT NULL,
    zone_name TEXT NOT NULL DEFAULT '',
    kind TEXT NOT NULL DEFAULT 'album',
    title TEXT NOT NULL DEFAULT '',
    parent_id TEXT NOT NULL DEFAULT '',
    position INTEGER NOT NULL DEFAULT 0,
    sort_ascending INTEGER NOT NULL DEFAULT 1,
    cover_asset_id TEXT NOT NULL DEFAULT '',
    item_count INTEGER NOT NULL DEFAULT 0,
    sync_tag TEXT NOT NULL DEFAULT '',
    is_deleted INTEGER NOT NULL DEFAULT 0,
    updated_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, album_id)
);

CREATE TABLE album_assets (
    source_id TEXT NOT NULL,
    album_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,
    position INTEGER NOT NULL DEFAULT 0,
    added_epoch_ms INTEGER NOT NULL DEFAULT 0,
    is_key_asset INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, album_id, asset_id)
);

CREATE INDEX idx_album_assets_album
    ON album_assets (source_id, album_id, position, asset_id);

CREATE INDEX idx_album_assets_asset
    ON album_assets (source_id, asset_id);

CREATE INDEX idx_albums_active
    ON albums (source_id, is_deleted, kind, parent_id, position, title COLLATE NOCASE);

CREATE INDEX idx_assets_active_localday
    ON assets (is_deleted, is_hidden, local_day DESC, capture_epoch_ms DESC, asset_id DESC);

CREATE INDEX idx_assets_active_sort
    ON assets (is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);

CREATE INDEX idx_assets_fav_sort
    ON assets (is_favorite, is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);

CREATE INDEX idx_assets_geo
    ON assets (is_deleted, is_hidden, latitude, longitude)
    WHERE latitude IS NOT NULL AND longitude IS NOT NULL;

CREATE INDEX idx_assets_source_sort
    ON assets (source_id, is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);

CREATE INDEX idx_cache_tier_lru
    ON cache_entries (tier, last_access_epoch_ms ASC);
