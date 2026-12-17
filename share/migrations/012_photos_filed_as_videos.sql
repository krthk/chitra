-- 012: photos that earlier syncs filed as videos.
-- pyicloud calls any file type it has no table entry for a "movie", so WebP, AVIF, JPEG XL,
-- GIF and similar photos were catalogued as videos (#275). Sync now teaches pyicloud these
-- UTIs, but it only revisits a photo when iCloud changes its record, so fix the rows already
-- stored. A video never has one of these extensions.
UPDATE assets
SET media_kinds = media_kinds & ~1, duration_ms = 0
WHERE EXISTS (SELECT 1 FROM masters m
              WHERE m.source_id = assets.source_id AND m.master_id = assets.master_id
                AND m.item_type = 'video'
                AND (lower(m.filename) LIKE '%.webp'
                     OR lower(m.filename) LIKE '%.avif'
                     OR lower(m.filename) LIKE '%.jxl'
                     OR lower(m.filename) LIKE '%.gif'
                     OR lower(m.filename) LIKE '%.tif'
                     OR lower(m.filename) LIKE '%.tiff'
                     OR lower(m.filename) LIKE '%.bmp'
                     OR lower(m.filename) LIKE '%.jp2'
                     OR lower(m.filename) LIKE '%.j2k'
                     OR lower(m.filename) LIKE '%.jpf'
                     OR lower(m.filename) LIKE '%.jpx'
                     OR lower(m.filename) LIKE '%.psd'));

UPDATE masters
SET item_type = 'image'
WHERE item_type = 'video'
  AND (lower(filename) LIKE '%.webp'
       OR lower(filename) LIKE '%.avif'
       OR lower(filename) LIKE '%.jxl'
       OR lower(filename) LIKE '%.gif'
       OR lower(filename) LIKE '%.tif'
       OR lower(filename) LIKE '%.tiff'
       OR lower(filename) LIKE '%.bmp'
       OR lower(filename) LIKE '%.jp2'
       OR lower(filename) LIKE '%.j2k'
       OR lower(filename) LIKE '%.jpf'
       OR lower(filename) LIKE '%.jpx'
       OR lower(filename) LIKE '%.psd');
