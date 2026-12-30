-- 027: the files of a photo as edited (#678). iCloud keeps them on the photo's own record and those
-- as taken on its master, and until now Chitra showed the latter. The thumbnail's key was the
-- master's alone; copies of a photo can share a master and differ in their edits, so an edited one
-- has its own here ('' when it has none: the master's holds). edited_checksum stays the key of the
-- medium size, and names the edited file from now on.
-- The keys of photos synced before this step still name the files as taken. They, and what is cached
-- under them, stay until the sidecar has asked iCloud for the right ones: a one-off, resumable pass
-- it tracks per zone, like 017's.
ALTER TABLE assets ADD COLUMN edited_thumb_checksum TEXT NOT NULL DEFAULT '';
ALTER TABLE sync_zones ADD COLUMN edits_backfilled INTEGER NOT NULL DEFAULT 0;
ALTER TABLE sync_zones ADD COLUMN edits_backfill_rowid INTEGER NOT NULL DEFAULT 0;
