# Offline Basemap Generator

`share/basemap/world.cbm` is a bundled, public-domain offline world basemap built
from [Natural Earth](https://www.naturalearthdata.com/) 1:10m data. Chitra renders
Slippy Map tiles directly from it on worker threads with `QPainter`, so Places
works with zero network traffic and no third-party API keys.

The compiled `share/basemap/world.cbm` file is committed to the repository so
regular builds and distro packages do not need network access or Python GIS
libraries.

## Included Natural Earth 1:10m layers (Public Domain)

- Physical: `ne_10m_land`, `ne_10m_minor_islands`, `ne_10m_lakes`, `ne_10m_rivers_lake_centerlines`
- Cultural: `ne_10m_admin_0_boundary_lines_land`, `ne_10m_admin_0_countries` (labels),
  `ne_10m_admin_1_states_provinces_lines`, `ne_10m_admin_1_states_provinces` (labels),
  `ne_10m_populated_places` (labels), `ne_10m_urban_areas`, `ne_10m_roads`

## Regenerating `share/basemap/world.cbm`

```bash
mkdir -p build/basemap-src && cd build/basemap-src
for f in \
  physical/ne_10m_land \
  physical/ne_10m_minor_islands \
  physical/ne_10m_lakes \
  physical/ne_10m_rivers_lake_centerlines \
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
cd ../..

uv run --no-project --with pyshp --with shapely --with numpy \
  tools/basemap/build_basemap.py --src build/basemap-src --out share/basemap/world.cbm
```
