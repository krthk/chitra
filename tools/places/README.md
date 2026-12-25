# Other place names, and outlines of parks, islands, lakes and coasts (CPL1)

`share/places/world.cpl` holds what the command line's `--place` looks a name up in when it
is no country, state or city label of the offline map:

- **Cities:** other English names, former names and common abbreviations of cities (Bombay,
  Bangalore, NYC), from [GeoNames](https://www.geonames.org/) (CC BY 4.0), and the cities of
  50,000 or more that the map leaves out for being next to a larger one (Brooklyn, Delft).
- **Features:** outlines of islands, lakes, coasts, mountains, deserts and US national parks,
  from [Natural Earth](https://www.naturalearthdata.com/) 1:10m (public domain).

`src/places.cpp` reads it. It is embedded in the program and read only on first use.

The file is committed, so regular builds and distro packages need neither network access
nor Python GIS libraries. The format is described at the top of `build_places.py`.

## Committed artifact provenance

- **Output file:** `share/places/world.cpl` (238,045 bytes)
- **SHA-256:** `1aacaed442b81c6b57ad3221e6d407762ec2ec7da8767043780023df29e23305`
- **Sources:** GeoNames `cities15000` and `alternateNamesV2`, downloaded 2026-12-24, and
  Natural Earth 5.0.0 `ne_10m_geography_regions_polys`, `ne_10m_lakes` and
  `ne_10m_parks_and_protected_lands`. GeoNames changes daily, so a new download gives a
  slightly different file. The same sources give the same file:
  `cities15000.txt` `3a0ae592ee38ecaa…`, `alternateNamesV2.zip` `2625723b3948030f…` (SHA-256).
- When regenerating the file, or `share/basemap/world.cbm` (whose city labels it names),
  update this section.

## Limits

- Outlines are widened, because photos are taken beside things and coastlines are
  simplified: 3 km around land features and parks, 13 km around lakes, and a circle of 16 km
  for the smaller parks that Natural Earth only has as a point.
- Parks are those of the US National Park Service. Small islands (Capri, Santorini) and
  stretches of coast like Big Sur aren't in the source.
- Abbreviations are kept only for major cities: GeoNames also has codes for districts.
- The continents are left out: their outlines miss their islands.

## Regenerating

```bash
mkdir -p build/places-src && cd build/places-src
for f in physical/ne_10m_geography_regions_polys physical/ne_10m_lakes \
  cultural/ne_10m_parks_and_protected_lands; do
  curl -fsSL -o "$(basename "$f").zip" "https://naciscdn.org/naturalearth/10m/$f.zip"
  unzip -oq "$(basename "$f").zip" -d "$(basename "$f")"
done
for f in cities15000 alternateNamesV2; do
  curl -fsSL -o "$f.zip" "https://download.geonames.org/export/dump/$f.zip"
  unzip -oq "$f.zip" "$f.txt"
done
cd ../..

uv run --no-project --with pyshp --with 'shapely>=2.1' --with numpy \
  python -I tools/places/build_places.py --src build/places-src \
  --basemap share/basemap/world.cbm --out share/places/world.cpl
```
