-- 015: deletions iCloud reported that the catalog has not followed (F2.14, the mass-delete guard).
-- Sync records each one here, in the transaction that precedes saving the sync position past it,
-- and decides once it has read every zone: a normal number is applied, too many are held for the
-- user. A row goes when its deletion is applied or iCloud reports the photo live again, so a
-- photo listed here is always still visible.
CREATE TABLE pending_deletions (
    source_id  TEXT NOT NULL,
    asset_id   TEXT NOT NULL,
    held       INTEGER NOT NULL DEFAULT 0,  -- 0: a sync is still counting; 1: waits for the user
    PRIMARY KEY (source_id, asset_id)
) WITHOUT ROWID;
