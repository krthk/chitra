-- 011: files waiting to upload to iCloud Photos (F3.7, Q29).
-- A row lives from the moment the UI hands a file to the sidecar until iCloud holds it,
-- or the user discards it, so pending work survives restarts, crashes and lost sessions.
-- 'held' rows wait out the UI's Undo window; 'queued' rows upload oldest first; a 'failed'
-- row waits for an explicit retry.
CREATE TABLE upload_queue (
    upload_id   INTEGER PRIMARY KEY AUTOINCREMENT,
    path        TEXT NOT NULL,
    album_id    TEXT,
    state       TEXT NOT NULL DEFAULT 'queued' CHECK (state IN ('held', 'queued', 'failed')),
    error_code  TEXT NOT NULL DEFAULT '',
    created_ms  INTEGER NOT NULL
);
-- While a file waits, the grid shows it as a placeholder: an asset of source 'upload'
-- whose asset_id is 'u' || upload_id, added by the sidecar with its queue row.
