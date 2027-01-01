-- 029: bursts (#29). iCloud's photo list names only the top photo of a burst, and the frames the user
-- picked. The other frames come with changes/zone alone, so a burst taken before the first sync was
-- one photo with no sign of the rest, and a later one filled the grid with every frame.

-- iCloud's burstId, the same for every frame of a burst; '' for any other photo.
ALTER TABLE assets ADD COLUMN burst_id TEXT NOT NULL DEFAULT '';
CREATE INDEX idx_assets_burst ON assets (burst_id) WHERE burst_id != '';

-- From here on assets.is_hidden is 0 for a photo with a tile of its own, 1 for one hidden in iCloud, and 2
-- for a frame folded under its burst's top photo. What reads `is_hidden = 0` leaves folded frames out, as it
-- must: the indexes above it stay as they are. The sidecar alone decides who is folded, and which frame is the
-- top photo (db.py, _fold_bursts).
ALTER TABLE assets ADD COLUMN burst_top INTEGER NOT NULL DEFAULT 0;

-- Zones synced before this step, and new ones after their crawl, get the other frames from a one-off,
-- resumable pass over changes/zone; the token is how far it got.
ALTER TABLE sync_zones ADD COLUMN bursts_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN bursts_sync_token TEXT;
