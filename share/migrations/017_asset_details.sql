-- 017: per-asset details that sync reads from iCloud's records and nothing loads into RAM:
-- camera EXIF (from the master's mediaMetaDataEnc), keywords, burst flags and the usage
-- signals Photos keeps (views, plays, shares). Read on demand by asset, or queried by
-- camera. Zero or NULL means iCloud didn't say. Catalogs synced before this step get their
-- rows from a one-off, resumable backfill that the sidecar tracks per zone, like 008's
-- media types.

CREATE TABLE asset_details (
    source_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,
    camera_make TEXT NOT NULL DEFAULT '',
    camera_model TEXT NOT NULL DEFAULT '',
    lens_model TEXT NOT NULL DEFAULT '',
    focal_length REAL NOT NULL DEFAULT 0,          -- mm, physical
    focal_length_35mm INTEGER NOT NULL DEFAULT 0,  -- mm, 35 mm equivalent
    f_number REAL NOT NULL DEFAULT 0,
    exposure_time REAL NOT NULL DEFAULT 0,         -- seconds
    iso INTEGER NOT NULL DEFAULT 0,
    exposure_bias REAL,                            -- EV; NULL when not recorded
    altitude REAL,                                 -- metres; negative below sea level
    direction REAL,                                -- degrees clockwise from north
    view_count INTEGER NOT NULL DEFAULT 0,
    play_count INTEGER NOT NULL DEFAULT 0,
    share_count INTEGER NOT NULL DEFAULT 0,
    last_viewed_epoch_ms INTEGER NOT NULL DEFAULT 0,
    last_shared_epoch_ms INTEGER NOT NULL DEFAULT 0,
    burst_flags INTEGER NOT NULL DEFAULT 0,
    keywords TEXT NOT NULL DEFAULT '',             -- JSON array of strings; '' when none
    PRIMARY KEY (source_id, asset_id)
) WITHOUT ROWID;

ALTER TABLE sync_zones ADD COLUMN details_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN details_backfill_rowid INTEGER NOT NULL DEFAULT 0;
