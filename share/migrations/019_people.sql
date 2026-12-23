-- 019: the people iCloud Photos knows, and the reference face crop(s) it keeps of each (#446).
-- Read on demand; nothing loads them into RAM. iCloud doesn't say which photos a person is in.
-- Only a deletion iCloud reports, or removing the library, deletes rows. The type columns hold
-- iCloud's own numbers, whose meaning is unmapped.

CREATE TABLE people (
    source_id TEXT NOT NULL,
    person_id TEXT NOT NULL,                       -- CPLPerson recordName
    full_name TEXT NOT NULL DEFAULT '',            -- both names are '' for most people
    display_name TEXT NOT NULL DEFAULT '',
    person_type INTEGER NOT NULL DEFAULT 0,
    verified_type INTEGER NOT NULL DEFAULT 0,
    detection_type INTEGER,                        -- NULL = iCloud didn't say
    merge_target TEXT NOT NULL DEFAULT '',         -- the person_id this one was merged into
    manual_sort_order INTEGER NOT NULL DEFAULT 0,
    modified_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, person_id)
) WITHOUT ROWID;

CREATE TABLE face_crops (
    source_id TEXT NOT NULL,
    crop_id TEXT NOT NULL,                         -- CPLFaceCrop recordName; names the cached file too
    person_id TEXT NOT NULL DEFAULT '',            -- may arrive before its person does
    crop_type INTEGER NOT NULL DEFAULT 0,
    checksum TEXT NOT NULL DEFAULT '',
    size_bytes INTEGER NOT NULL DEFAULT 0,
    cached INTEGER NOT NULL DEFAULT 0,             -- 1 while the file with this checksum is in faces/
    modified_epoch_ms INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (source_id, crop_id)
) WITHOUT ROWID;

CREATE INDEX idx_face_crops_person ON face_crops (source_id, person_id);

-- 0 while the zone's people are still to be read, from people_sync_token on (NULL: from the start).
ALTER TABLE sync_zones ADD COLUMN people_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN people_sync_token TEXT;
