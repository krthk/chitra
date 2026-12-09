-- 001: the catalog schema as Chitra v0.1 first shipped it.
--
-- Every statement is IF NOT EXISTS, so this step is also safe on a database that
-- v0.1 created before schema versioning existed (user_version 0): it only fills in
-- whatever that database is missing, such as an index only the UI used to create.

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

CREATE INDEX IF NOT EXISTS idx_assets_active_localday
    ON assets (is_deleted, is_hidden, local_day DESC, capture_epoch_ms DESC, asset_id DESC);
CREATE INDEX IF NOT EXISTS idx_assets_active_sort
    ON assets (is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
CREATE INDEX IF NOT EXISTS idx_assets_source_sort
    ON assets (source_id, is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
CREATE INDEX IF NOT EXISTS idx_assets_fav_sort
    ON assets (is_favorite, is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
CREATE INDEX IF NOT EXISTS idx_cache_tier_lru
    ON cache_entries (tier, last_access_epoch_ms ASC);
