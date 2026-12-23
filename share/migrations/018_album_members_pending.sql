-- 018: which user albums still have their members to read from iCloud (#432).
-- The members of every album used to be read again whenever any album changed, from the first
-- album after an interruption. Now sync sets this on the albums a change names and clears it
-- together with storing an album's members, so only those are read and a pass goes on where it
-- stopped. Every album starts at 1: the next album pass after the upgrade reads each once.
-- Shared Albums and folders don't use it (a Shared Album's sync_tag does the same job).
ALTER TABLE albums ADD COLUMN members_pending INTEGER NOT NULL DEFAULT 1;
