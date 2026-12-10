-- 006: CPLAsset duration is already milliseconds. Version 005 multiplied it by
-- 1000, including in its backfill. Repair that derived metadata offline once.
-- Local video metadata never passed through the iCloud parser.
UPDATE assets
SET duration_ms = CAST((duration_ms + 500) / 1000 AS INTEGER)
WHERE source_id = 'icloud' AND duration_ms > 0
  AND EXISTS (SELECT 1 FROM masters m
              WHERE m.source_id = assets.source_id AND m.master_id = assets.master_id
                AND m.item_type = 'video');

-- The old 48-hour bound rejected valid clips longer than 172.8 seconds. Retry
-- unknown runtimes with the existing resumable video-only backfill. Keep library
-- tokens/crawl progress and known durations, including while offline.
UPDATE sync_zones
SET durations_backfilled = 0, duration_backfill_rowid = 0
WHERE source_id = 'icloud'
  AND EXISTS (SELECT 1 FROM assets a JOIN masters m
              ON m.source_id = a.source_id AND m.master_id = a.master_id
              WHERE a.source_id = sync_zones.source_id AND a.zone_name = sync_zones.zone_name
                AND a.is_deleted = 0 AND a.duration_ms = 0 AND m.item_type = 'video');
