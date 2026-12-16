-- 009: the sidebar counts Recently Added and Edited on every catalog update (#15).
-- Partial indexes over visible photos let those counts, and the new-photos count,
-- read only the matching rows instead of the whole table.
CREATE INDEX IF NOT EXISTS idx_assets_added
    ON assets (added_epoch_ms, source_id) WHERE is_deleted = 0 AND is_hidden = 0;
CREATE INDEX IF NOT EXISTS idx_assets_edited
    ON assets (source_id) WHERE has_adjustments != 0 AND is_deleted = 0 AND is_hidden = 0;
