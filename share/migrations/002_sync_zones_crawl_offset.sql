-- 002: remember how far the initial crawl got, so an interrupted crawl resumes
-- there instead of starting again. Replaces the ad-hoc ALTER TABLE both processes
-- ran on every open in v0.1.
--
-- Most databases v0.1 created before versioning already have the column, and
-- SQLite has no ADD COLUMN IF NOT EXISTS, so the runner skips this step when the
-- guard below returns a row.
-- skip-if: SELECT 1 FROM pragma_table_info('sync_zones') WHERE name = 'crawl_offset'

ALTER TABLE sync_zones ADD COLUMN crawl_offset INTEGER NOT NULL DEFAULT 0;
