-- 025: files dropped on a Shared Album (#670, Q73). They upload to the Personal library first, the one
-- place that keeps the full-quality file, and are posted to the album after. The queue row keeps the
-- album to post to; once iCloud holds the photo, its post waits here until the upload queue has nothing
-- left to send, or a sync. Only for Shared Albums (`albums.source_id = 'icloud_shared'`).
ALTER TABLE upload_queue ADD COLUMN post_album_id TEXT;
CREATE TABLE shared_posts_waiting (
    album_id TEXT NOT NULL,
    asset_id TEXT NOT NULL,
    queued_epoch_ms INTEGER NOT NULL,
    PRIMARY KEY (album_id, asset_id)
);  -- posted in the order they were queued (queued_epoch_ms, then rowid)
