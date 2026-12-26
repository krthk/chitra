-- 022: Shared Library photos the user added to an album of the Personal library before iCloud was
-- ready to put them there (#686). Such a photo needs a record in the Personal zone that an Apple
-- device makes some hours after the photo is taken; until a sync finds it, the add waits here, and
-- that sync sends it. Only for albums of the Personal library (`albums.source_id = 'icloud'`).
CREATE TABLE album_adds_waiting (
    album_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,
    queued_epoch_ms INTEGER NOT NULL,
    PRIMARY KEY (album_id, asset_id)
);  -- with a rowid: the order the photos were added in
