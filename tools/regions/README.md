# Country and state outlines (CRG2)

`share/regions/world.crg` holds simplified outlines of every country and state/province,
built from [Natural Earth](https://www.naturalearthdata.com/) 1:10m (public domain).
`src/regions.cpp` uses it to tell which country and state a photo was taken in, for the
command line's `--place`, `country` and `region`. It is embedded in the program and read
only on first use. Names are in English only.

It also has groups of them, which have no outline of their own: continents, the Americas, the parts of
continents that the United Nations count (Southeast Asia, Northern Europe), and the nations and other parts of a
country that Natural Earth has as map units (England, Zanzibar). Each is a list of its countries, or of its states of one country,
and where to centre the map for it. They come from attributes of the same two sources, by general rules: a group is left out when it has one member
or all the states of its country, or when a country or state is shown by its name.

The file is committed, so regular builds and distro packages need neither network access
nor Python GIS libraries. The format is described at the top of `build_regions.py`.

## Committed artifact provenance

- **Output file:** `share/regions/world.crg` (1,128,737 bytes)
- **SHA-256:** `8a62d7642fdf26589149ee71100367d8adc1122a0de833b0d66e6d592b5e852f`
- **Sources:** Natural Earth 5.1.1 `ne_10m_admin_0_countries` and
  `ne_10m_admin_1_states_provinces`.
- When regenerating the file, update this section.

## Limits

- Of the 29,208 cities on the offline map, simplification moves 9 to a neighbouring
  country and at most 38 to another state.
- Countries are Natural Earth's: overseas départements are part of France, while Puerto
  Rico, Hong Kong and Greenland are entries of their own. Vatican City is a token about
  100 m wide.
- A city and the county around it that share a name (Cork, Kyiv) are one state.
- A country is in one continent, the one Natural Earth gives it: all of Russia is in Europe, all of Turkey in Asia.
- Not in the source, so not groups: Scandinavia, the Middle East, the Balkans, and the regions of Italy, France and Spain
  (Tuscany, Provence), whose states are the provinces and départements.

## Regenerating

```bash
mkdir -p build/regions-src && cd build/regions-src
for f in ne_10m_admin_0_countries ne_10m_admin_1_states_provinces; do
  curl -fsSL -o "$f.zip" "https://naciscdn.org/naturalearth/10m/cultural/$f.zip"
  unzip -oq "$f.zip" -d "$f"
done
cd ../..

uv run --no-project --with pyshp --with 'shapely>=2.1' --with numpy \
  python -I tools/regions/build_regions.py --src build/regions-src --out share/regions/world.crg
```
