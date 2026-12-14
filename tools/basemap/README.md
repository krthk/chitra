# Offline Basemap Generator (CBM2)

`share/basemap/world.cbm` is a bundled offline world basemap built from
[Natural Earth](https://www.naturalearthdata.com/) 1:10m vectors + 1:50m shaded
relief (Public Domain) and [GeoNames](https://www.geonames.org/) `cities15000`
(CC BY 4.0). Chitra embeds it uncompressed in `.rodata` (demand-paged, 0 startup
RSS), renders DPI-matched raster tiles with `QPainter` on worker threads, and
draws crisp screen-space labels and offline place search/reverse-geocoding from
the bundled label table.

The compiled `share/basemap/world.cbm` file is committed to the repository so
regular builds and distro packages do not need network access or Python GIS
libraries.

## Committed artifact provenance

- **Output file:** `share/basemap/world.cbm` (9,833,005 bytes)
- **SHA-256:** `d18e06a04c1503092128072a5915e07f3b02416a581db97a783677f22c9ea601`
- **Sources:** Natural Earth 1:10m vectors + 1:50m `GRAY_50M_SR` raster (Public Domain) and GeoNames `cities15000` (CC BY 4.0), built with `tools/basemap/build_basemap.py`.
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
- **GeoNames `cities15000` (CC BY 4.0):** ~34k cities and towns with population
  >= 15,000, deduplicated against Natural Earth populated places for `z7+`
  labels, offline place search, and reverse geocoding. Attribution
  (`Natural Earth · GeoNames`) is shown in the map view.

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
curl -fsSL -o cities15000.zip "https://download.geonames.org/export/dump/cities15000.zip"
unzip -oq cities15000.zip
cd ../..

uv run --no-project --with pyshp --with shapely --with numpy --with pillow \
  tools/basemap/build_basemap.py --src build/basemap-src --out share/basemap/world.cbm
```
