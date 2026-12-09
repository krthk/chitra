-- 003: early v0.1 builds stored videos as item_type 'movie' and took their
-- thumbnail checksums from the video streams instead of the JPEG posters.
-- Rename them to 'video', point thumb/medium (and the asset's edited derivative)
-- at the poster images recorded in resources_json, and drop that stale metadata.
-- Replaces chitra-sync's startup migrate_legacy_movies(). Idempotent: once no
-- 'movie' rows are left, every statement here matches nothing.

DROP TABLE IF EXISTS temp.m003_movies;

CREATE TEMP TABLE m003_movies AS
SELECT
    source_id,
    master_id,
    CASE WHEN json_valid(resources_json) THEN COALESCE(
        NULLIF(CAST(json_extract(resources_json, '$.thumb_image.checksum') AS TEXT), ''),
        NULLIF(CAST(json_extract(resources_json, '$.thumb_image.fileChecksum') AS TEXT), ''),
        '') ELSE '' END AS thumb_cs,
    CASE WHEN json_valid(resources_json) THEN COALESCE(
        NULLIF(CAST(json_extract(resources_json, '$.medium_image.checksum') AS TEXT), ''),
        NULLIF(CAST(json_extract(resources_json, '$.medium_image.fileChecksum') AS TEXT), ''),
        '') ELSE '' END AS medium_cs
FROM masters
WHERE LOWER(item_type) = 'movie';

-- Assets first: the masters update below clears the rows this one matches on.
UPDATE assets
SET edited_checksum = (
    SELECT CASE WHEN m.medium_cs != '' THEN m.medium_cs ELSE m.thumb_cs END
    FROM temp.m003_movies AS m
    WHERE m.source_id = assets.source_id AND m.master_id = assets.master_id
)
WHERE EXISTS (
    SELECT 1 FROM temp.m003_movies AS m
    WHERE m.source_id = assets.source_id AND m.master_id = assets.master_id
      AND (m.thumb_cs != '' OR m.medium_cs != '')
);

UPDATE masters
SET item_type = 'video',
    thumb_checksum = COALESCE((
        SELECT CASE WHEN m.thumb_cs != '' THEN m.thumb_cs WHEN m.medium_cs != '' THEN m.medium_cs END
        FROM temp.m003_movies AS m
        WHERE m.source_id = masters.source_id AND m.master_id = masters.master_id
    ), thumb_checksum),
    medium_checksum = COALESCE((
        SELECT CASE WHEN m.medium_cs != '' THEN m.medium_cs WHEN m.thumb_cs != '' THEN m.thumb_cs END
        FROM temp.m003_movies AS m
        WHERE m.source_id = masters.source_id AND m.master_id = masters.master_id
    ), medium_checksum),
    resources_json = '{}'
WHERE LOWER(item_type) = 'movie';

DROP TABLE temp.m003_movies;
