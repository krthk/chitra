-- 030: photos from before 1970 (#628). A capture time below zero was taken for no date, as zero is, so
-- they were stored without a day and sat with the undated photos. What db.py's compute_local_day() gives them.
UPDATE assets
SET local_day = CAST(strftime('%Y%m%d', (capture_epoch_ms + tz_offset_sec * 1000) / 1000.0, 'unixepoch') AS INTEGER)
WHERE capture_epoch_ms < 0 AND local_day = 0
  AND MIN(capture_epoch_ms, capture_epoch_ms + tz_offset_sec * 1000) >= -62135596800000; -- year 1
