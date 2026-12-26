-- 021: which Shared Albums the user may post photos to (#632): their own, and those whose owner
-- lets subscribers post. Every listing of the Shared Albums sets it, so it is right after the
-- first sync. Always 0 for the albums and folders of the user's own library.
ALTER TABLE albums ADD COLUMN can_post INTEGER NOT NULL DEFAULT 0;
