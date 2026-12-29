#!/usr/bin/env python3
"""Build Chitra's bundled offline world basemap (CBM2) from Natural Earth + GeoNames.

Output: share/basemap/world.cbm — a pre-clipped, pre-simplified Web Mercator
vector pyramid (bathymetry, land, glaciers, urban areas, lakes, rivers, roads,
state/country borders), a grayscale JPEG shaded-relief land pyramid (z0/z2/z4),
and a global collision-free label table (countries, states, Natural Earth +
GeoNames cities500, oceans/seas, and major mountain ranges/deserts).

Usage (developer tool, not run by the build):

    uv run --no-project --with pyshp --with shapely --with numpy --with pillow \
        tools/basemap/build_basemap.py --src build/basemap-src --out share/basemap/world.cbm

With --tiles-from OLD.cbm only the labels are built, and the tiles are taken from that file.

File format (CBM2, little-endian unless noted):

    header   "CBM2" u16 version(=3) u8 extentShift u8 bufferShift
             u8 levelCount u8[levelCount] levels
             u32 labelOffset u32 labelLength
             u8 reliefLevelCount u8[reliefLevelCount] reliefLevels
    vec idx  per level: u32 tileCount, tileCount x (u32 key=x|y<<16, u32 off, u32 len)
    rel idx  per reliefLevel: u32 tileCount, tileCount x (u32 key=x|y<<16, u32 off, u32 len)
    chunks   vector tiles: qCompress() blobs (u32 BE rawLen + zlib)
             relief tiles: raw 256x256 grayscale JPEG blobs
             label blob:   u32 mainCount, u32 townCount and as many records, each group
                           by worldX: main labels, then the small towns, which are drawn
                           from z9 on or not at all (mask 0). Not compressed: unpacking
                           it took longer than all else when the map is opened
    record   u8 kind, u8 size, u16 zoomMask, u32 worldX, u32 worldY,
             u8 reach (of a city, from its center, in 0.1 km), u8 length, UTF-8 name
"""

from __future__ import annotations

import argparse
import difflib
import io
import math
import struct
import sys
import unicodedata
import zlib
from collections import defaultdict
from pathlib import Path

import numpy as np
import shapefile
import shapely
from PIL import Image
from shapely.geometry import shape as to_shape

Image.MAX_IMAGE_PIXELS = 250_000_000

VERSION = 3
EXTENT = 4096
BUFFER = 128
LEVELS = [0, 2, 4, 6]
RELIEF_LEVELS = [0, 2, 4]
RELIEF_TILE_PX = 256
MAX_LAT = 85.05112878
MAX_LABEL_ZOOM = 15

# A photo belongs to the city whose edge is nearest, not its center: else the outer districts of San
# Francisco would be Daly City's. The edge is a circle with room for the city's people, up to a limit,
# as the largest numbers count whole regions. Of the values tried, these keep the most photos inside
# large cities (93%, or 54% by center alone) while 99% of towns stay the nearest at their own center.
PEOPLE_PER_KM2 = 4000
MAX_REACH_KM = 12.0

# Layer ids shared with src/basemap.h.
(
    LAYER_BATHY_200,
    LAYER_BATHY_2000,
    LAYER_BATHY_4000,
    LAYER_LAND,
    LAYER_GLACIER,
    LAYER_URBAN,
    LAYER_LAKE,
    LAYER_RIVER,
    LAYER_ROAD,
    LAYER_STATE,
    LAYER_COUNTRY,
) = range(11)

POLYGON_LAYERS = {
    LAYER_BATHY_200,
    LAYER_BATHY_2000,
    LAYER_BATHY_4000,
    LAYER_LAND,
    LAYER_GLACIER,
    LAYER_URBAN,
    LAYER_LAKE,
}

# (layer id, shapefile, default min zoom, max pyramid level or None, kind fn)
LAYERS = [
    (LAYER_BATHY_200, "ne_10m_bathymetry_K_200", 0.0, 4, None),
    (LAYER_BATHY_2000, "ne_10m_bathymetry_I_2000", 0.0, 4, None),
    (LAYER_BATHY_4000, "ne_10m_bathymetry_G_4000", 0.0, 4, None),
    (LAYER_LAND, "ne_10m_land", 0.0, None, None),
    (LAYER_LAND, "ne_10m_minor_islands", 6.0, None, None),
    (LAYER_GLACIER, "ne_10m_glaciated_areas", 1.5, None, None),
    (LAYER_URBAN, "ne_10m_urban_areas", 4.5, None, None),
    (LAYER_LAKE, "ne_10m_lakes", 1.0, None, None),
    (LAYER_RIVER, "ne_10m_rivers_lake_centerlines", 4.5, None, None),
    (LAYER_ROAD, "ne_10m_roads", 5.0, None, "road"),
    (LAYER_STATE, "ne_10m_admin_1_states_provinces_lines", 3.5, None, None),
    (LAYER_COUNTRY, "ne_10m_admin_0_boundary_lines_land", 0.0, None, "border"),
]

LABEL_COUNTRY, LABEL_STATE, LABEL_CITY, LABEL_MARINE, LABEL_LANDFORM = range(5)

LANDFORM_KEEP_CLASSES = {
    "mountain range",
    "range/mtn",
    "desert",
    "plateau",
    "plains",
    "basin",
    "peninsula",
    "tundra",
}


def log(*args):
    print(*args, file=sys.stderr, flush=True)


def field(rec, *names, default=None):
    for n in names:
        for k in (n, n.lower(), n.upper()):
            if k in rec:
                v = rec[k]
                if v not in (None, ""):
                    return v
    return default


def project_coords(coords: np.ndarray) -> np.ndarray:
    lon = coords[:, 0]
    lat = np.clip(coords[:, 1], -MAX_LAT, MAX_LAT)
    x = (lon + 180.0) / 360.0
    s = np.sin(np.radians(lat))
    y = 0.5 - np.log((1 + s) / (1 - s)) / (4 * math.pi)
    return np.column_stack([np.clip(x, 0.0, 1.0), np.clip(y, 0.0, 1.0)])


def project_point(lon: float, lat: float) -> tuple[float, float]:
    p = project_coords(np.array([[lon, lat]], dtype=float))
    return float(p[0, 0]), float(p[0, 1])


def road_kind(rec) -> int:
    t = (field(rec, "type", default="") or "").lower()
    if "ferry" in t:
        return 255
    if t in ("major highway", "beltway", "bypass") or field(rec, "expressway", default=0) == 1:
        return 0
    return 1


def border_kind(rec) -> int:
    t = (field(rec, "TYPE", "FEATURECLA", default="") or "").lower()
    return 1 if ("disputed" in t or "indefinite" in t or "claim" in t) else 0


def load_layers(src: Path):
    feats = []  # (layer, minzoom, max_level, kind, projected geometry)
    for layer, name, default_mz, max_level, kind_fn in LAYERS:
        path = src / name / f"{name}.shp"
        r = shapefile.Reader(str(path))
        n = 0
        for sr in r.iterShapeRecords():
            if not sr.shape.points:
                continue
            rec = sr.record.as_dict()
            mz = field(rec, "min_zoom", default=default_mz)
            try:
                mz = float(mz)
            except (TypeError, ValueError):
                mz = default_mz
            if mz < 0 or mz > 20:
                mz = default_mz

            # Clean zoom thresholds per layer
            if layer == LAYER_URBAN:
                mz = max(mz, 4.5)
            elif layer == LAYER_RIVER:
                mz = max(mz, 4.5)
            elif layer == LAYER_STATE:
                mz = max(mz, 3.5)
            elif layer == LAYER_GLACIER:
                mz = min(mz, 3.0) if field(rec, "scalerank", default=6) <= 3 else max(mz, 4.5)

            kind = 0
            if kind_fn == "road":
                kind = road_kind(rec)
                if kind == 0:
                    mz = max(mz, 5.0)
                elif kind == 1:
                    mz = max(mz, 8.0)
            elif kind_fn == "border":
                kind = border_kind(rec)
            if kind == 255:
                continue

            g = to_shape(sr.shape.__geo_interface__)
            g = shapely.transform(g, project_coords)
            if g.is_empty:
                continue
            if layer in POLYGON_LAYERS and not g.is_valid:
                g = shapely.make_valid(g)
            feats.append((layer, mz, max_level, kind, g))
            n += 1
        log(f"  {name}: {n} features")
    return feats


def zigzag(v: int) -> int:
    return (v << 1) ^ (v >> 63)


def varint(out: bytearray, v: int):
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)


def parts_of(g, polygon: bool):
    if g.is_empty:
        return
    gt = g.geom_type
    if gt in ("GeometryCollection", "MultiPolygon", "MultiLineString"):
        for sub in g.geoms:
            yield from parts_of(sub, polygon)
    elif gt == "Polygon":
        if polygon:
            yield np.asarray(g.exterior.coords)
            for ring in g.interiors:
                yield np.asarray(ring.coords)
    elif gt in ("LineString", "LinearRing"):
        if not polygon:
            yield np.asarray(g.coords)


def encode_feature(out: bytearray, layer, mz, kind, g, z, tx, ty) -> int:
    polygon = layer in POLYGON_LAYERS
    scale = (1 << z) * EXTENT
    encoded_parts = []
    for coords in parts_of(g, polygon):
        q = np.rint(coords[:, :2] * scale - np.array([tx * EXTENT, ty * EXTENT])).astype(np.int64)
        q = np.clip(q, -BUFFER, EXTENT + BUFFER)
        if len(q) > 1:
            keep = np.ones(len(q), dtype=bool)
            keep[1:] = np.any(q[1:] != q[:-1], axis=1)
            q = q[keep]
        if polygon and len(q) < 4:
            continue
        if not polygon and len(q) < 2:
            continue
        encoded_parts.append(q)
    if not encoded_parts:
        return 0
    out.append(layer)
    out.append(min(255, int(round(mz * 10))))
    out.append(kind)
    varint(out, len(encoded_parts))
    pts = 0
    for q in encoded_parts:
        varint(out, len(q))
        px = py = 0
        for x, y in q.tolist():
            varint(out, zigzag(x - px))
            varint(out, zigzag(y - py))
            px, py = x, y
        pts += len(q)
    return pts


def build_level(feats, level, next_level, stats):
    # Use tighter simplification at overview levels (z0/z2/z4) so HiDPI / 2x screens
    # never see coarse jagged coastlines when zoomed out.
    eff = (next_level + 1) if next_level is not None else 10
    px_world = 1.0 / (256.0 * (1 << eff))
    tol = 0.45 * px_world
    bathy_tol = 1.6 * px_world  # bathymetry contours are soft background fills
    min_area = (1.2 * px_world) ** 2
    max_mz = (next_level - 0.01) if next_level is not None else 99.0

    geoms, meta = [], []
    for layer, mz, max_lv, kind, g in feats:
        if max_lv is not None and level > max_lv:
            continue
        if mz > max_mz:
            continue
        is_bathy = layer in (LAYER_BATHY_200, LAYER_BATHY_2000, LAYER_BATHY_4000)
        area_cut = (min_area * 12.0) if is_bathy else min_area
        if layer in POLYGON_LAYERS and g.area < area_cut:
            continue
        sg = shapely.simplify(g, bathy_tol if is_bathy else tol, preserve_topology=layer in POLYGON_LAYERS)
        if sg.is_empty:
            continue
        if layer in POLYGON_LAYERS and sg.area < area_cut:
            continue
        geoms.append(sg)
        meta.append((layer, mz, kind))
    geoms = np.array(geoms, dtype=object)
    log(f"  level {level}: {len(geoms)} features after filter/simplify (tol {tol:.2e})")

    tiles = {}

    def split(idx: np.ndarray, gs: np.ndarray, z: int, x: int, y: int):
        if len(idx) == 0:
            return
        if z == level:
            out = bytearray()
            order = sorted(range(len(idx)), key=lambda i: (meta[idx[i]][0], meta[idx[i]][1]))
            for i in order:
                layer, mz, kind = meta[idx[i]]
                stats[layer] += encode_feature(out, layer, mz, kind, gs[i], z, x, y)
            if out:
                tiles[(x, y)] = out
            return
        cz = z + 1
        n = 1 << cz
        b = BUFFER / EXTENT / (1 << level)
        bounds = shapely.bounds(gs)
        for cy in (2 * y, 2 * y + 1):
            for cx in (2 * x, 2 * x + 1):
                x0, y0 = cx / n - b, cy / n - b
                x1, y1 = (cx + 1) / n + b, (cy + 1) / n + b
                hit = (bounds[:, 0] <= x1) & (bounds[:, 2] >= x0) & (bounds[:, 1] <= y1) & (bounds[:, 3] >= y0)
                if not hit.any():
                    continue
                sub = gs[hit]
                inside = (bounds[hit, 0] >= x0) & (bounds[hit, 2] <= x1) & (bounds[hit, 1] >= y0) & (bounds[hit, 3] <= y1)
                clipped = sub.copy()
                if (~inside).any():
                    clipped[~inside] = shapely.clip_by_rect(sub[~inside], x0, y0, x1, y1)
                nonempty = ~shapely.is_empty(clipped)
                split(idx[hit][nonempty], clipped[nonempty], cz, cx, cy)

    split(np.arange(len(geoms)), geoms, 0, 0, 0)
    return tiles


# ---------------------------------------------------------------------------
# Shaded Relief Pyramid (GRAY_50M_SR.tif -> Web Mercator grayscale JPEG tiles)

def build_relief_pyramid(src: Path):
    tif_path = src / "GRAY_50M_SR" / "GRAY_50M_SR.tif"
    if not tif_path.exists():
        log("  GRAY_50M_SR.tif not found; skipping shaded relief")
        return [{} for _ in RELIEF_LEVELS]

    log("  loading GRAY_50M_SR.tif")
    arr = np.asarray(Image.open(tif_path).convert("L"), dtype=np.uint8)
    H, W = arr.shape
    # Natural Earth GRAY_50M_SR uses ~204 for flat plains/ocean; normalize contrast slightly
    # so terrain ridges/valleys pop subtly when blended over land in both dark & light themes.
    median_val = float(np.median(arr))
    log(f"  relief raster {W}x{H}, median={median_val:.1f}")

    relief_levels = []
    for lv in RELIEF_LEVELS:
        n = 1 << lv
        tiles = {}
        # Precompute pixel-center y -> latitude -> source row once per tile row
        ys_local = (np.arange(RELIEF_TILE_PX, dtype=np.float64) + 0.5) / RELIEF_TILE_PX
        xs_local = (np.arange(RELIEF_TILE_PX, dtype=np.float64) + 0.5) / RELIEF_TILE_PX

        for ty in range(n):
            wy = (ty + ys_local) / n
            lat = np.degrees(np.arctan(np.sinh(math.pi * (1.0 - 2.0 * wy))))
            sy = np.clip(((90.0 - lat) / 180.0) * (H - 1), 0.0, H - 1.0001)
            y0 = sy.astype(np.int32)
            y1 = np.minimum(y0 + 1, H - 1)
            fy = (sy - y0)[:, None]

            for tx in range(n):
                wx = (tx + xs_local) / n
                lon = wx * 360.0 - 180.0
                sx = np.clip(((lon + 180.0) / 360.0) * (W - 1), 0.0, W - 1.0001)
                x0 = sx.astype(np.int32)
                x1 = np.minimum(x0 + 1, W - 1)
                fx = (sx - x0)[None, :]

                # Bilinear sample
                c00 = arr[y0[:, None], x0[None, :]].astype(np.float32)
                c01 = arr[y0[:, None], x1[None, :]].astype(np.float32)
                c10 = arr[y1[:, None], x0[None, :]].astype(np.float32)
                c11 = arr[y1[:, None], x1[None, :]].astype(np.float32)
                sampled = (c00 * (1 - fx) + c01 * fx) * (1 - fy) + (c10 * (1 - fx) + c11 * fx) * fy

                # Skip completely flat ocean/ice tiles (std < 1.2)
                if float(np.std(sampled)) < 1.2:
                    continue

                # Center around 128 so Renderer can compute (gray - 128) cleanly for light/dark shading
                centered = np.clip(128.0 + (sampled - median_val) * 2.1, 0.0, 255.0).astype(np.uint8)
                buf = io.BytesIO()
                Image.fromarray(centered, mode="L").save(buf, format="JPEG", quality=76, optimize=True)
                tiles[(tx, ty)] = buf.getvalue()

        sz = sum(len(v) for v in tiles.values())
        log(f"  relief level {lv}: {len(tiles)}/{n*n} tiles, {sz / 1e6:.2f} MB")
        relief_levels.append(tiles)
    return relief_levels


# ---------------------------------------------------------------------------
# Labels (Natural Earth Countries, States, Populated Places, Marine, Landforms + GeoNames cities500)

SMALL_TOWN = 4

LABEL_FONT_PX = {
    (LABEL_COUNTRY, 0): 14, (LABEL_COUNTRY, 1): 12, (LABEL_COUNTRY, 2): 11,
    (LABEL_STATE, 0): 11,
    (LABEL_CITY, 0): 13, (LABEL_CITY, 1): 12, (LABEL_CITY, 2): 11, (LABEL_CITY, 3): 11,
    (LABEL_CITY, SMALL_TOWN): 11,
    (LABEL_MARINE, 0): 13, (LABEL_MARINE, 1): 11,
    (LABEL_LANDFORM, 0): 11, (LABEL_LANDFORM, 1): 10,
}


def wrap_ocean_name(name: str) -> str:
    words = name.split()
    if len(words) >= 3 and len(name) > 15:
        mid = len(words) // 2
        return " ".join(words[:mid]) + "\n" + " ".join(words[mid:])
    return name


def label_box(kind, size_class, text):
    px = LABEL_FONT_PX[(kind, size_class)]
    lines = text.split("\n")
    max_len = max(len(ln) for ln in lines)
    factor = 0.84 if kind in (LABEL_COUNTRY, LABEL_MARINE) else 0.68
    w = max_len * px * factor + 14
    h = len(lines) * (px + 4) + 6
    if kind == LABEL_CITY:
        return (-w / 2, -h - 4, w / 2, 5)
    return (-w / 2, -h / 2, w / 2, h / 2)


# Neighborhoods, and places nobody lives in any more. Only small towns are held to it: of the larger places,
# GeoNames also has cities in their own right as neighborhoods (Navi Mumbai, Ichikawa).
NOT_TOWNS = {"PPLX", "PPLQ", "PPLW", "PPLH", "PPLCH"}


def reach_km(population: int) -> float:
    return min(MAX_REACH_KM, math.sqrt(population / (math.pi * PEOPLE_PER_KM2)))


def fold(name: str) -> str:
    plain = "".join(c for c in unicodedata.normalize("NFKD", name) if not unicodedata.combining(c))
    return plain.lower().replace("-", " ").strip()


def alike(a: str, b: str) -> bool:
    """Two spellings of a name: Obluchye and Obluch'ye, not Lisburn and Coalisland."""
    a, b = ("".join(c for c in fold(name) if c.isalnum()) for name in (a, b))
    return difflib.SequenceMatcher(None, a, b).ratio() >= 0.7


def load_geonames(src: Path):
    towns = []
    with (src / "cities500.txt").open(encoding="utf-8") as f:
        for line in f:
            cols = line.rstrip("\n").split("\t")
            name = cols[1].strip()
            if not name or len(name) > 40:
                continue
            towns.append(dict(name=name, names={fold(n) for n in (name, cols[2], *cols[3].split(","))},
                              lat=float(cols[4]), lon=float(cols[5]), code=cols[7], pop=int(cols[14] or 0), used=False))
    return towns


def match_natural_earth(labels, geonames):
    """Finds the GeoNames entry of each Natural Earth city (Munich is München there), for its people and
    so that it isn't added again."""
    grid = defaultdict(list)
    for town in geonames:
        if not town["used"]:
            grid[round(town["lat"] * 4), round(town["lon"] * 4)].append(town)
    unknown = 0
    for label in labels:
        if label["kind"] != LABEL_CITY or "reach" in label:
            continue
        lat, lon = label["lat"], label["lon"]
        across = min(720, math.ceil(1 / max(0.01, math.cos(math.radians(lat)))))
        near = []
        for i in (-1, 0, 1):
            for j in range(-across, across + 1):
                for town in grid.get((round(lat * 4) + i, round(lon * 4) + j), ()):
                    near.append((111.2 * math.hypot(town["lat"] - lat, (town["lon"] - lon) * math.cos(math.radians(lat))), town))
        same = [t for km, t in near if km < 25 and fold(label["name"]) in t["names"]] or [
            t for km, t in near if km < 5 and alike(label["name"], t["name"])]
        town = max(same, key=lambda t: t["pop"], default=None)
        if town:
            town["used"] = True
        else:
            unknown += 1
        label["reach"] = reach_km(town["pop"] if town else 0)
    log(f"  Natural Earth: {unknown} cities aren't in GeoNames")


def load_labels(src: Path):
    labels = []

    # 1. Countries
    r = shapefile.Reader(str(src / "ne_10m_admin_0_countries" / "ne_10m_admin_0_countries.shp"))
    for rec in r.iterRecords():
        rec = rec.as_dict()
        name = field(rec, "NAME", "NAME_EN")
        if name == "United States of America":
            name = "United States"
        lx, ly = field(rec, "LABEL_X"), field(rec, "LABEL_Y")
        if not name or lx is None or ly is None:
            continue
        minz = float(field(rec, "MIN_LABEL", default=2))
        maxz = float(field(rec, "MAX_LABEL", default=7))
        lr = int(field(rec, "LABELRANK", default=5))
        size = 0 if lr <= 2 else (1 if lr <= 4 else 2)
        wx, wy = project_point(float(lx), float(ly))
        labels.append(dict(kind=LABEL_COUNTRY, size=size, name=name, wx=wx, wy=wy,
                           minz=minz, maxz=maxz, prio=(0, lr, minz)))

    # 2. Marine labels (Oceans, Seas, Bays, Gulfs)
    marine_path = src / "ne_10m_geography_marine_polys" / "ne_10m_geography_marine_polys.shp"
    if marine_path.exists():
        r = shapefile.Reader(str(marine_path))
        for sr in r.iterShapeRecords():
            if not sr.shape.points:
                continue
            rec = sr.record.as_dict()
            fcla = (field(rec, "featurecla", default="") or "").lower()
            name = field(rec, "label", "name_en", "name")
            if not name:
                continue
            srk = int(field(rec, "scalerank", default=6))
            minz = float(field(rec, "min_label", default=3.0))
            maxz = float(field(rec, "max_label", default=7.0))
            if srk > 5 and fcla != "ocean":
                continue
            g = to_shape(sr.shape.__geo_interface__)
            pt = g.representative_point()
            wx, wy = project_point(pt.x, pt.y)
            is_ocean = fcla == "ocean"
            disp = wrap_ocean_name(name.strip().upper()) if is_ocean else name.strip().upper()
            size = 0 if is_ocean else 1
            if is_ocean:
                minz = min(minz, 1.0)
                maxz = min(maxz, 5.5)
            labels.append(dict(kind=LABEL_MARINE, size=size, name=disp, wx=wx, wy=wy,
                               minz=minz, maxz=maxz, prio=(1 if is_ocean else 4, srk, minz)))

    # 3. Landform labels (Major Mountain Ranges, Deserts, Plateaus)
    reg_path = src / "ne_10m_geography_regions_polys" / "ne_10m_geography_regions_polys.shp"
    if reg_path.exists():
        r = shapefile.Reader(str(reg_path))
        for sr in r.iterShapeRecords():
            if not sr.shape.points:
                continue
            rec = sr.record.as_dict()
            fcla = (field(rec, "FEATURECLA", default="") or "").lower()
            if fcla not in LANDFORM_KEEP_CLASSES:
                continue
            srk = int(field(rec, "SCALERANK", default=8))
            if srk > 3:
                continue
            name = field(rec, "LABEL", "NAME_EN", "NAME")
            if not name:
                continue
            minz = max(2.0, float(field(rec, "MIN_LABEL", default=3.0)))
            maxz = min(7.5, float(field(rec, "MAX_LABEL", default=7.0)))
            g = to_shape(sr.shape.__geo_interface__)
            pt = g.representative_point()
            wx, wy = project_point(pt.x, pt.y)
            size = 0 if srk <= 1 else 1
            labels.append(dict(kind=LABEL_LANDFORM, size=size, name=name.strip().upper(), wx=wx, wy=wy,
                               minz=minz, maxz=maxz, prio=(5, srk, minz)))

    # 4. States / Provinces
    r = shapefile.Reader(str(src / "ne_10m_admin_1_states_provinces" / "ne_10m_admin_1_states_provinces.shp"))
    for rec in r.iterRecords():
        rec = rec.as_dict()
        name_en = field(rec, "name_en")
        name_short = field(rec, "name")
        name = name_en if (name_en and len(name_en) <= 22) else (name_short or name_en)
        lon, lat = field(rec, "longitude"), field(rec, "latitude")
        if not name or lon is None or lat is None:
            continue
        minz = max(3.5, float(field(rec, "min_label", default=6)))
        maxz = float(field(rec, "max_label", default=11))
        if minz > 10:
            continue
        wx, wy = project_point(float(lon), float(lat))
        lr = int(field(rec, "labelrank", default=5))
        labels.append(dict(kind=LABEL_STATE, size=0, name=name, wx=wx, wy=wy,
                           minz=minz, maxz=maxz, prio=(3, lr, minz)))

    # 5. Natural Earth Populated Places (major/regional cities)
    ne_city_grid = defaultdict(list)  # spatial hash for deduplicating GeoNames
    r = shapefile.Reader(str(src / "ne_10m_populated_places" / "ne_10m_populated_places.shp"))
    for rec in r.iterRecords():
        rec = rec.as_dict()
        name = field(rec, "NAME_EN", "NAME")
        lon, lat = field(rec, "LONGITUDE"), field(rec, "LATITUDE")
        if not name or lon is None or lat is None:
            continue
        lon_f, lat_f = float(lon), float(lat)
        minz = float(field(rec, "MIN_ZOOM", default=7))
        sr = int(field(rec, "SCALERANK", default=8))
        pop = int(field(rec, "POP_MAX", default=0) or 0)
        size = 0 if sr <= 2 else (1 if sr <= 5 else 2)
        cls = 2 if sr <= 3 else 6
        wx, wy = project_point(lon_f, lat_f)
        labels.append(dict(kind=LABEL_CITY, size=size, name=name, wx=wx, wy=wy,
                           minz=minz, maxz=99.0, prio=(cls, sr, -pop), lat=lat_f, lon=lon_f))
        ne_city_grid[(int(round(lat_f * 4)), int(round(lon_f * 4)))].append((lat_f, lon_f, name.lower()))

    # 6. GeoNames towns and suburbs of 15,000 or more, but for those next to a Natural Earth city
    geonames = load_geonames(src)
    geo_added = 0
    for town in geonames:
        if town["pop"] < 15000:
            continue
        lat_f, lon_f, pop = town["lat"], town["lon"], town["pop"]
        near = [c for i in (-1, 0, 1) for j in (-1, 0, 1)
                for c in ne_city_grid.get((round(lat_f * 4) + i, round(lon_f * 4) + j), ())]
        if any(d2 < 0.012 or (d2 < 0.08 and name == town["name"].lower())
               for d2, name in (((lat_f - la) ** 2 + ((lon_f - lo) * math.cos(math.radians(lat_f))) ** 2, name)
                                for la, lo, name in near)):
            continue
        town["used"] = True
        minz = 7.0 if pop >= 200000 else (8.0 if pop >= 60000 else 9.0)
        wx, wy = project_point(lon_f, lat_f)
        labels.append(dict(kind=LABEL_CITY, size=2 if pop >= 100000 else 3, name=town["name"], wx=wx, wy=wy,
                           minz=minz, maxz=99.0, prio=(7, 0 if pop >= 100000 else 1, -pop), reach=reach_km(pop)))
        geo_added += 1
    log(f"  GeoNames: added {geo_added} non-duplicate cities/towns")

    match_natural_earth(labels, geonames)

    # 7. All other towns. They come last, so they never take the room of a label above.
    small = 0
    for town in geonames:
        if town["used"] or town["code"] in NOT_TOWNS:
            continue
        pop = town["pop"]
        minz = 9.0 if pop >= 15000 else (10.0 if pop >= 5000 else (11.0 if pop >= 1000 else 12.0))
        wx, wy = project_point(town["lon"], town["lat"])
        labels.append(dict(kind=LABEL_CITY, size=SMALL_TOWN, name=town["name"], wx=wx, wy=wy,
                           minz=minz, maxz=99.0, prio=(8, 0, -pop), reach=reach_km(pop)))
        small += 1
    log(f"  GeoNames: added {small} small towns")

    labels.sort(key=lambda l: l["prio"])
    return labels


def place_labels(labels):
    for l in labels:
        l["mask"] = 0
    for z in range(0, MAX_LABEL_ZOOM + 1):
        world = 256.0 * (1 << z)
        cell = 64.0
        grid = defaultdict(list)
        placed = 0
        for l in labels:
            if l["minz"] >= z + 1 or l["maxz"] < z:
                continue
            bx0, by0, bx1, by1 = label_box(l["kind"], l["size"], l["name"])
            x, y = l["wx"] * world, l["wy"] * world
            box = (x + bx0 - 5, y + by0 - 4, x + bx1 + 5, y + by1 + 4)
            cx0, cy0 = int(box[0] // cell), int(box[1] // cell)
            cx1, cy1 = int(box[2] // cell), int(box[3] // cell)
            hit = False
            for gx in range(cx0, cx1 + 1):
                for gy in range(cy0, cy1 + 1):
                    for o in grid.get((gx, gy), ()):
                        if box[0] < o[2] and box[2] > o[0] and box[1] < o[3] and box[3] > o[1]:
                            hit = True
                            break
                    if hit:
                        break
                if hit:
                    break
            if hit:
                continue
            for gx in range(cx0, cx1 + 1):
                for gy in range(cy0, cy1 + 1):
                    grid[(gx, gy)].append(box)
            l["mask"] |= 1 << z
            placed += 1
        log(f"  labels z{z}: {placed}")
    return [l for l in labels if l["mask"] or l["size"] == SMALL_TOWN]


def encode_labels(labels) -> bytes:
    labels = sorted(labels, key=lambda l: (l["size"] == SMALL_TOWN, l["wx"]))
    towns = sum(l["size"] == SMALL_TOWN for l in labels)
    out = bytearray(struct.pack("<II", len(labels) - towns, towns))
    for l in labels:
        name = l["name"].encode("utf-8")
        wx = min(0xFFFFFFFF, int(round(l["wx"] * 2**32)))
        wy = min(0xFFFFFFFF, int(round(l["wy"] * 2**32)))
        out += struct.pack("<BBHIIBB", l["kind"], l["size"], l["mask"], wx, wy, round(l.get("reach", 0) * 10), len(name))
        out += name
    return bytes(out)


def qcompress(raw: bytes) -> bytes:
    return struct.pack(">I", len(raw)) + zlib.compress(raw, 9)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--tiles-from", type=Path, help="build only the labels; take the tiles from this file")
    args = ap.parse_args()

    if args.tiles_from:
        old = args.tiles_from.read_bytes()
        at = 9 + old[8]
        offset, length = struct.unpack_from("<II", old, at)
        if old[:4] != b"CBM2" or offset + length != len(old):
            sys.exit(f"{args.tiles_from} isn't a map whose labels come last")
        blob = encode_labels(place_labels(load_labels(args.src)))
        data = bytearray(old[:offset]) + blob
        struct.pack_into("<H", data, 4, VERSION)
        struct.pack_into("<I", data, at + 4, len(blob))
        args.out.write_bytes(data)
        log(f"wrote {args.out} ({len(data) / 1e6:.2f} MB)")
        return

    log("loading vector layers")
    feats = load_layers(args.src)

    level_tiles = []
    layer_points = defaultdict(int)
    for i, level in enumerate(LEVELS):
        nxt = LEVELS[i + 1] if i + 1 < len(LEVELS) else None
        stats = defaultdict(int)
        tiles = build_level(feats, level, nxt, stats)
        level_tiles.append({k: qcompress(bytes(v)) for k, v in tiles.items()})
        size = sum(len(v) for v in level_tiles[-1].values())
        log(f"  level {level}: {len(tiles)} tiles, {size / 1e6:.2f} MB")
        for k, v in stats.items():
            layer_points[k] += v

    log("building shaded relief pyramid")
    relief_tiles = build_relief_pyramid(args.src)

    log("placing labels")
    labels = place_labels(load_labels(args.src))
    label_blob = encode_labels(labels)
    log(f"  {len(labels)} labels, {len(label_blob) / 1e6:.2f} MB")

    header = bytearray(b"CBM2")
    header += struct.pack("<HBBB", VERSION, EXTENT.bit_length() - 1, BUFFER.bit_length() - 1, len(LEVELS))
    header += bytes(LEVELS)
    label_fixup = len(header)
    header += struct.pack("<II", 0, 0)
    header += struct.pack("<B", len(RELIEF_LEVELS))
    header += bytes(RELIEF_LEVELS)

    index_len = sum(4 + 12 * len(t) for t in level_tiles) + sum(4 + 12 * len(t) for t in relief_tiles)
    offset = len(header) + index_len
    index = bytearray()
    blobs = []

    for tiles in level_tiles:
        index += struct.pack("<I", len(tiles))
        for (x, y) in sorted(tiles, key=lambda k: k[0] | (k[1] << 16)):
            blob = tiles[(x, y)]
            index += struct.pack("<III", x | (y << 16), offset, len(blob))
            blobs.append(blob)
            offset += len(blob)

    for tiles in relief_tiles:
        index += struct.pack("<I", len(tiles))
        for (x, y) in sorted(tiles, key=lambda k: k[0] | (k[1] << 16)):
            blob = tiles[(x, y)]
            index += struct.pack("<III", x | (y << 16), offset, len(blob))
            blobs.append(blob)
            offset += len(blob)

    struct.pack_into("<II", header, label_fixup, offset, len(label_blob))
    data = bytes(header) + bytes(index) + b"".join(blobs) + label_blob

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    log(f"wrote {args.out} ({len(data) / 1e6:.2f} MB)")


if __name__ == "__main__":
    main()
