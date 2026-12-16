-- 010: drop what retired features left behind.
-- sync_zones' location and runtime backfill cursors served catalogs synced before 004
-- and 005 stored coordinates and runtimes; every v0.1 release crawl stores both directly.
ALTER TABLE sync_zones DROP COLUMN locations_backfilled;
ALTER TABLE sync_zones DROP COLUMN location_backfill_rowid;
ALTER TABLE sync_zones DROP COLUMN durations_backfilled;
ALTER TABLE sync_zones DROP COLUMN duration_backfill_rowid;

-- The parked local-folder prototype (F0.7) is gone. Remove what it left in catalogs that
-- turned it on: its sources, their photos and the thumbnails it cached for them (keyed by
-- the master's thumb checksum, else "source|asset"). The folders themselves are untouched.
DELETE FROM cache_entries WHERE tier = 'thumb' AND cache_key IN (
    SELECT CASE WHEN m.thumb_checksum != '' THEN m.thumb_checksum ELSE a.source_id || '|' || a.asset_id END
    FROM assets a LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id
    WHERE a.source_id IN (SELECT source_id FROM sources WHERE kind = 'local'));
DELETE FROM album_assets WHERE source_id IN (SELECT source_id FROM sources WHERE kind = 'local');
DELETE FROM albums WHERE source_id IN (SELECT source_id FROM sources WHERE kind = 'local');
DELETE FROM assets WHERE source_id IN (SELECT source_id FROM sources WHERE kind = 'local');
DELETE FROM masters WHERE source_id IN (SELECT source_id FROM sources WHERE kind = 'local');
DELETE FROM sync_zones WHERE source_id IN (SELECT source_id FROM sources WHERE kind = 'local');
DELETE FROM sources WHERE kind = 'local';

-- assets.local_path only ever named a file in one of those folders.
ALTER TABLE assets DROP COLUMN local_path;
