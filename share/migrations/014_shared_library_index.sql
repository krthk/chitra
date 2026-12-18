-- 014: the library switcher counts Shared Library photos on every catalog update (#22).
-- No other index holds zone_name, so without this each count reads every photo's row.
-- Holding only Shared Library photos, it costs nothing in a library without one; Personal
-- Library numbers are the whole library's minus these. The zone range is what
-- librarySql() in catalogdb.cpp asks for: SQLite uses a partial index only for its own terms.
CREATE INDEX IF NOT EXISTS idx_assets_shared_library
    ON assets (local_day DESC, capture_epoch_ms DESC, is_favorite, media_kinds, added_epoch_ms,
               has_adjustments, latitude, longitude)
    WHERE zone_name >= 'SharedSync' AND zone_name < 'SharedSynd' AND is_deleted = 0 AND is_hidden = 0;
