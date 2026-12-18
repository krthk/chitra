-- 016: Recently Deleted (#24).
-- is_deleted = 1 has meant both "in iCloud's Recently Deleted" and "gone from iCloud for
-- good": a tombstone and a soft delete ended in the same state. in_recently_deleted marks
-- the rows iCloud is known to still hold in Recently Deleted; those are shown there once
-- they are deleted here too (a deletion the mass-delete guard holds leaves the photo live).
-- Rows deleted before this migration start at 0 and join the view when the next sync
-- lists them. Nothing is removed here or by the listing.
-- expunge_epoch_ms is the record's dateExpunged as iCloud sent it (0 = not sent).
ALTER TABLE assets ADD COLUMN in_recently_deleted INTEGER NOT NULL DEFAULT 0;
ALTER TABLE assets ADD COLUMN expunge_epoch_ms INTEGER NOT NULL DEFAULT 0;

-- The view, its sidebar count and the listing's reconciliation read only these rows.
CREATE INDEX idx_assets_recently_deleted
    ON assets (source_id, zone_name) WHERE in_recently_deleted != 0;
