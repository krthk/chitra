-- 026: a number that moves with every write to what the app shows (#824). When a sync ends the app
-- reads the grid, the album list, the map and the photos without a preview again, because a changed
-- row keeps its rowid and a write may come from another process; while the number stands still it
-- already has them. Triggers move it, so no writer can forget to. `PRAGMA data_version` can't
-- serve: it also moves with every sync's own bookkeeping and every download.
-- A table that one of those reads starts to use needs its three triggers here.
CREATE TABLE catalog_revision (revision INTEGER NOT NULL);
INSERT INTO catalog_revision VALUES (1);

CREATE TRIGGER assets_insert_moves_revision AFTER INSERT ON assets
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER assets_update_moves_revision AFTER UPDATE ON assets
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER assets_delete_moves_revision AFTER DELETE ON assets
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER masters_insert_moves_revision AFTER INSERT ON masters
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER masters_update_moves_revision AFTER UPDATE ON masters
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER masters_delete_moves_revision AFTER DELETE ON masters
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER albums_insert_moves_revision AFTER INSERT ON albums
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER albums_update_moves_revision AFTER UPDATE ON albums
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER albums_delete_moves_revision AFTER DELETE ON albums
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER album_assets_insert_moves_revision AFTER INSERT ON album_assets
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER album_assets_update_moves_revision AFTER UPDATE ON album_assets
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER album_assets_delete_moves_revision AFTER DELETE ON album_assets
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER sources_insert_moves_revision AFTER INSERT ON sources
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER sources_update_moves_revision AFTER UPDATE ON sources
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER sources_delete_moves_revision AFTER DELETE ON sources
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER people_insert_moves_revision AFTER INSERT ON people
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER people_update_moves_revision AFTER UPDATE ON people
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER people_delete_moves_revision AFTER DELETE ON people
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER face_crops_insert_moves_revision AFTER INSERT ON face_crops
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER face_crops_update_moves_revision AFTER UPDATE ON face_crops
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER face_crops_delete_moves_revision AFTER DELETE ON face_crops
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

CREATE TRIGGER pending_deletions_insert_moves_revision AFTER INSERT ON pending_deletions
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER pending_deletions_update_moves_revision AFTER UPDATE ON pending_deletions
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER pending_deletions_delete_moves_revision AFTER DELETE ON pending_deletions
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;

-- Of cache entries these reads look at two. A photo whose preview was removed needs one again, and one that
-- iCloud listed no picture for is passed over until its thumbnail is there: with no checksum to go by, that
-- is stored under the photo's own name.
CREATE TRIGGER preview_delete_moves_revision AFTER DELETE ON cache_entries WHEN OLD.tier = 'preview'
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
CREATE TRIGGER unlisted_thumb_insert_moves_revision AFTER INSERT ON cache_entries
WHEN NEW.tier = 'thumb' AND NEW.cache_key GLOB 'icloud|*'
BEGIN UPDATE catalog_revision SET revision = revision + 1; END;
