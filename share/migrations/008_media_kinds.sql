-- 008: media types for the sidebar (Videos, Live Photos, Portrait, Panoramas, ...).
-- assets.media_kinds is a bitmask that sync derives from iCloud's asset records; the
-- bits are listed in docs/architecture.md. Videos and Live Photos are already known, so
-- this step sets their bits. Catalogs synced before this step get the other bits from
-- a one-off, resumable backfill that the sidecar tracks per zone, like 005's runtimes.
-- skip-if: SELECT 1 FROM pragma_table_info('assets') WHERE name = 'media_kinds'

ALTER TABLE assets ADD COLUMN media_kinds INTEGER NOT NULL DEFAULT 0;

UPDATE assets
SET media_kinds = (CASE WHEN is_live_photo != 0 THEN 2 ELSE 0 END)
    | (CASE WHEN EXISTS (SELECT 1 FROM masters m
                         WHERE m.source_id = assets.source_id
                           AND m.master_id = assets.master_id
                           AND m.item_type = 'video') THEN 1 ELSE 0 END)
WHERE is_live_photo != 0
   OR EXISTS (SELECT 1 FROM masters m
              WHERE m.source_id = assets.source_id
                AND m.master_id = assets.master_id
                AND m.item_type = 'video');

-- The sidebar counts every kind on each catalog update: a GROUP BY over this partial
-- index reads only photos that have a kind (CatalogDb::countMediaKinds).
CREATE INDEX IF NOT EXISTS idx_assets_media_kinds
    ON assets (media_kinds, source_id) WHERE media_kinds != 0 AND is_deleted = 0 AND is_hidden = 0;

ALTER TABLE sync_zones ADD COLUMN media_kinds_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN media_kinds_backfill_rowid INTEGER NOT NULL DEFAULT 0;
