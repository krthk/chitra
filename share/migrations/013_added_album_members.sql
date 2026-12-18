-- 013: album members Chitra added that iCloud's album listing hasn't shown yet (#303).
-- iCloud can store a photo's place in an album and still leave it out of the album's photo
-- listing. While this is 1, the listing's silence doesn't remove the photo: album sync looks the
-- relation up by name and removes it only once iCloud says it is gone. The first listing that
-- shows the photo rewrites its row, with 0.
ALTER TABLE album_assets ADD COLUMN awaiting_listing INTEGER NOT NULL DEFAULT 0;

-- Nearly always empty, so album sync finds these rows without reading every membership.
CREATE INDEX idx_album_assets_awaiting
    ON album_assets (source_id, album_id, asset_id) WHERE awaiting_listing = 1;
