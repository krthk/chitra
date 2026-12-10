-- 004: iCloud albums (user albums, folders, and Shared Albums) plus asset GPS coordinates
-- for the Map view. Existing databases upgrade in place; latitude/longitude stay NULL until
-- populated by sync or location backfill, so the partial geo index costs nothing on rows
-- without coordinates.
-- skip-if: SELECT 1 FROM pragma_table_info('assets') WHERE name = 'latitude'

CREATE TABLE IF NOT EXISTS albums (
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

CREATE TABLE IF NOT EXISTS album_assets (
    source_id TEXT NOT NULL,
    album_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,
    position INTEGER NOT NULL DEFAULT 0,
    added_epoch_ms INTEGER NOT NULL DEFAULT 0,
    is_key_asset INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, album_id, asset_id)
);

ALTER TABLE assets ADD COLUMN latitude REAL;
ALTER TABLE assets ADD COLUMN longitude REAL;

ALTER TABLE sync_zones ADD COLUMN locations_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN location_backfill_rowid INTEGER NOT NULL DEFAULT 0;

CREATE INDEX IF NOT EXISTS idx_albums_active
    ON albums (source_id, is_deleted, kind, parent_id, position, title COLLATE NOCASE);
CREATE INDEX IF NOT EXISTS idx_album_assets_album
    ON album_assets (source_id, album_id, position, asset_id);
CREATE INDEX IF NOT EXISTS idx_album_assets_asset
    ON album_assets (source_id, asset_id);
CREATE INDEX IF NOT EXISTS idx_assets_geo
    ON assets (is_deleted, is_hidden, latitude, longitude)
    WHERE latitude IS NOT NULL AND longitude IS NOT NULL;
