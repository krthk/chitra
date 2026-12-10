-- 005: video runtimes for the grid tiles. iCloud keeps a video's length in the
-- CPLAsset `duration` field; sync now stores it in milliseconds (0 = unknown).
-- Catalogs synced before this step get their videos' runtimes from a one-off,
-- resumable, video-only backfill that the sidecar tracks per zone.
-- skip-if: SELECT 1 FROM pragma_table_info('assets') WHERE name = 'duration_ms'

ALTER TABLE assets ADD COLUMN duration_ms INTEGER NOT NULL DEFAULT 0;

ALTER TABLE sync_zones ADD COLUMN durations_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN duration_backfill_rowid INTEGER NOT NULL DEFAULT 0;
