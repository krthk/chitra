-- 023: which posts of a Shared Album the user may take out of it (#669): every one in an album of
-- their own, else those they posted. Set when an album's posts are read, so every Shared Album is
-- read once more after the upgrade: an empty sync_tag matches none that iCloud lists. Always 0 for
-- the user's own albums, where every photo may be taken out.
ALTER TABLE album_assets ADD COLUMN can_remove INTEGER NOT NULL DEFAULT 0;
UPDATE albums SET sync_tag = '' WHERE source_id = 'icloud_shared';
