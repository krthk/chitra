-- 023: the town each photo is named by (#744): the city or town the info panel names it after, from
-- the offline map, so the search field can read the towns of the library as places. Derived data the
-- app fills on a worker thread (src/townnames.cpp) and may empty at any time: deleting it loses
-- nothing. A row holds the location it was named from and counts only for a photo exactly there, so
-- a photo that moved is no town's until it is named again. Keyed by the photo's rowid in assets, a
-- lookup several times cheaper than by its id: should SQLite give that rowid to another photo, the
-- row counts for it only at the same location, which has the same town.

CREATE TABLE asset_towns (
    asset_row INTEGER PRIMARY KEY, -- assets.rowid
    latitude REAL NOT NULL,
    longitude REAL NOT NULL,
    town TEXT NOT NULL -- '' when no town of the map is near enough: named, and not again
);

CREATE INDEX idx_asset_towns_town ON asset_towns (town);

-- One row: which map the names come from. Another map (a new world.cbm) empties asset_towns.
CREATE TABLE asset_towns_map (
    digest TEXT NOT NULL
);
