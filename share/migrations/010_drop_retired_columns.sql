-- 010: drop columns nothing reads any more.
-- sync_zones' location and runtime backfill cursors served catalogs synced before 004
-- and 005 stored coordinates and runtimes; every v0.1 release crawl stores both directly.
ALTER TABLE sync_zones DROP COLUMN locations_backfilled;
ALTER TABLE sync_zones DROP COLUMN location_backfill_rowid;
ALTER TABLE sync_zones DROP COLUMN durations_backfilled;
ALTER TABLE sync_zones DROP COLUMN duration_backfill_rowid;
