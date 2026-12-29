# Offline Basemap Generator (CBM2)

`share/basemap/world.cbm` is a bundled offline world basemap built from
[Natural Earth](https://www.naturalearthdata.com/) 1:10m vectors + 1:50m shaded
relief (Public Domain) and [GeoNames](https://www.geonames.org/) `cities500`
(CC BY 4.0). Chitra embeds it uncompressed in `.rodata` (demand-paged, 0 startup
RSS), renders DPI-matched raster tiles with `QPainter` on worker threads, and
draws crisp screen-space labels and offline place search/reverse-geocoding from
the bundled label table.

The compiled `share/basemap/world.cbm` file is committed to the repository so
regular builds and distro packages do not need network access or Python GIS
libraries.

## Committed artifact provenance

- **Output file:** `share/basemap/world.cbm` (14,861,364 bytes)
- **SHA-256:** `b7a0c4e232541643777118a0cf019d41cfacc0acffb4268e7f273602cfcc0697`
- **Sources:** Natural Earth 1:10m vectors + 1:50m `GRAY_50M_SR` raster (Public Domain) and GeoNames `cities500` (CC BY 4.0), downloaded 2026-12-29
  (`cities500.txt` SHA-256 `f275796daf43bfa7…`), built with `tools/basemap/build_basemap.py`. The labels were last built alone,
  with `--tiles-from`.
- When regenerating `world.cbm`, record the updated output SHA-256 and upstream dataset release date here.

## Included datasets

- **Natural Earth 1:10m Physical (Public Domain):** `ne_10m_land`,
  `ne_10m_minor_islands`, `ne_10m_lakes`, `ne_10m_rivers_lake_centerlines`,
  `ne_10m_glaciated_areas`, `ne_10m_bathymetry_K_200`, `ne_10m_bathymetry_I_2000`,
  `ne_10m_bathymetry_G_4000`, `ne_10m_geography_marine_polys` (ocean/sea labels),
  `ne_10m_geography_regions_polys` (mountain range/desert labels).
- **Natural Earth 1:50m Raster (Public Domain):** `GRAY_50M_SR` shaded relief
  (reprojected to Web Mercator grayscale JPEG tiles at `z = 0, 2, 4`).
- **Natural Earth 1:10m Cultural (Public Domain):**
  `ne_10m_admin_0_boundary_lines_land`, `ne_10m_admin_0_countries` (labels),
  `ne_10m_admin_1_states_provinces_lines`, `ne_10m_admin_1_states_provinces` (labels),
  `ne_10m_populated_places` (labels), `ne_10m_urban_areas`, `ne_10m_roads`.
- **GeoNames `cities500` (CC BY 4.0):** ~220k cities and towns with population
  >= 500 or a seat of local government, without those that are in Natural Earth's
  populated places, for `z7+` labels, offline place search, and reverse geocoding.
  Of the ~199k *small towns*, neighborhoods and abandoned or historical places are left out,
  by GeoNames' feature codes. The small towns (under 15,000, or right next to a Natural Earth city)
  are drawn from `z9` on, where they leave the other labels their room. Attribution
  (`Natural Earth · GeoNames`) is shown in the map view.

## Which city a photo is named after

The one whose edge is nearest, not its center: with this many towns, the outer districts of
a large city are often closer to the center of the next town. Each city has a *reach*, a
circle with room for its people at 4,000 per km², at most 12 km. Of the values tried, these
kept the most photos inside large cities (93%, or 54% by center alone) while 99% of the
towns stayed the nearest at their own center. A small town well inside a large city's reach
gives its photos to that city.

## Regenerating `share/basemap/world.cbm`

```bash
mkdir -p build/basemap-src && cd build/basemap-src
for f in \
  physical/ne_10m_land \
  physical/ne_10m_minor_islands \
  physical/ne_10m_lakes \
  physical/ne_10m_rivers_lake_centerlines \
  physical/ne_10m_glaciated_areas \
  physical/ne_10m_geography_marine_polys \
  physical/ne_10m_geography_regions_polys \
  physical/ne_10m_bathymetry_K_200 \
  physical/ne_10m_bathymetry_I_2000 \
  physical/ne_10m_bathymetry_G_4000 \
  cultural/ne_10m_admin_0_boundary_lines_land \
  cultural/ne_10m_admin_0_countries \
  cultural/ne_10m_admin_1_states_provinces_lines \
  cultural/ne_10m_admin_1_states_provinces \
  cultural/ne_10m_populated_places \
  cultural/ne_10m_urban_areas \
  cultural/ne_10m_roads; do
  curl -fsSL -o "$(basename "$f").zip" "https://naciscdn.org/naturalearth/10m/$f.zip"
  unzip -oq "$(basename "$f").zip" -d "$(basename "$f")"
done
curl -fsSL -o GRAY_50M_SR.zip "https://naciscdn.org/naturalearth/50m/raster/GRAY_50M_SR.zip"
unzip -oq GRAY_50M_SR.zip -d GRAY_50M_SR
curl -fsSL -o cities500.zip "https://download.geonames.org/export/dump/cities500.zip"
unzip -oq cities500.zip
cd ../..

uv run --no-project --with pyshp --with shapely --with numpy --with pillow \
  tools/basemap/build_basemap.py --src build/basemap-src --out share/basemap/world.cbm
```

To build only the labels (under a minute), for which GeoNames, `ne_10m_populated_places`, the two
`ne_10m_admin_*` label sources and the two `ne_10m_geography_*_polys` are enough, add
`--tiles-from share/basemap/world.cbm`.
