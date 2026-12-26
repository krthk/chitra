-- 020: the faces in photos that somebody confirmed or corrected in Apple Photos, as iCloud keeps
-- them in the photo's own record (CPLAsset.faces, #695). Few photos have any. Pets are left out.
-- Read on demand; nothing loads them into RAM. A photo's rows are replaced whenever its record
-- changes, and go when it no longer lists them, when the photo is gone for good (past Recently
-- Deleted and the mass-delete guard), and with the library.

CREATE TABLE asset_faces (
    source_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,                        -- assets.asset_id of the photo
    n INTEGER NOT NULL,                            -- its place among the record's faces of people, from 0
    person_id TEXT NOT NULL,                       -- CPLPerson recordName; may since be merged into another (people.merge_target)
    center_x REAL NOT NULL,                        -- of the face, 0..1 from the left of the picture
    center_y REAL NOT NULL,                        -- 0..1 from the top (iCloud counts from the bottom)
    size REAL NOT NULL,                            -- iCloud's number, a share of the picture
    not_person_id TEXT NOT NULL DEFAULT '',        -- whom somebody said this face is not
    PRIMARY KEY (source_id, asset_id, n)
) WITHOUT ROWID;

-- 0 while the zone's faces are still to be read, from faces_sync_token on (NULL: from the start).
ALTER TABLE sync_zones ADD COLUMN faces_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN faces_sync_token TEXT;
