-- 028: who added each photo of an iCloud Shared Library (#43): the photo's own record names them
-- (CPLAsset.contributors, nearly always one), and the library's share record has the members' names.
-- Read on demand, for one photo; nothing loads them into RAM. Only the names are kept of a member:
-- no email address, phone number or token of the share.

-- Whoever a photo or a share record named. Rows stay when somebody leaves, as their photos do.
CREATE TABLE library_members (
    member INTEGER PRIMARY KEY,             -- short, for a row per photo
    user_id TEXT NOT NULL UNIQUE,           -- iCloud's userRecordName
    given_name TEXT NOT NULL DEFAULT '',    -- both '' while no share record has named them
    family_name TEXT NOT NULL DEFAULT '',
    is_me INTEGER NOT NULL DEFAULT 0        -- 1 for the user of this library
);

-- Keyed by the photo's rowid in assets, as asset_towns is: a tenth of the size its id would take.
-- A row of assets is deleted only for an upload's placeholder, which has no contributors, and when the
-- library is removed, after these. A photo's rows are replaced with its record, and go when the
-- photo is gone for good.
CREATE TABLE asset_contributors (
    asset_row INTEGER NOT NULL,             -- assets.rowid
    member INTEGER NOT NULL,                -- library_members.member
    PRIMARY KEY (asset_row, member)
) WITHOUT ROWID;

-- Zones synced before this step get their rows from a one-off, resumable pass, like 017's.
ALTER TABLE sync_zones ADD COLUMN contributors_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN contributors_backfill_rowid INTEGER NOT NULL DEFAULT 0;
-- 0 while the zone's share record is to be read: not read yet, changed, or a photo named somebody new.
ALTER TABLE sync_zones ADD COLUMN members_read INTEGER NOT NULL DEFAULT 0;
