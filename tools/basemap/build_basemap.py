#!/usr/bin/env python3
"""Build Chitra's bundled offline world basemap from Natural Earth 1:10m data.

The output (share/basemap/world.cbm) is a small pyramid of pre-clipped,
pre-simplified vector tiles plus a global label table. Chitra draws map tiles
from it with QPainter, so the map works with no network and no API key.

Usage (developer tool, not run by the build):

    uv run --no-project --with pyshp --with shapely --with numpy \
        tools/basemap/build_basemap.py --src build/basemap-src --out share/basemap/world.cbm

--src must contain the unzipped Natural Earth 10m layers listed in LAYERS and
LABEL_SOURCES (see tools/basemap/README.md for the download commands).

File format (all integers little-endian unless noted):

    header   "CBM1" u16 version u8 extent u8 buffer u8 levelCount u8[levelCount] levels
             u32 labelOffset u32 labelLength
    per level: u32 tileCount, then tileCount x (u32 key = x | y << 16, u32 offset, u32 length)
             sorted by key
    chunks   qCompress() blobs: u32 big-endian raw length + zlib stream

A tile chunk is a sequence of features until the end of the blob:

    u8 layer, u8 minZoom*10, u8 kind, varint partCount,
    per part: varint pointCount, pointCount x (zigzag varint dx, zigzag varint dy)

Coordinates are tile-local in [-buffer, extent + buffer]; deltas restart at 0,0
for each part. Polygon parts are rings filled with the odd-even rule.

The label blob is a sequence of records:

    u8 kind, u8 sizeClass, u16 zoomMask, u32 worldX, u32 worldY, u8 nameLen, utf8 name

worldX/worldY are Web Mercator world coordinates scaled to 2^32. Bit z of zoomMask
says the label is shown at integer zoom z (bit MAX_LABEL_ZOOM covers all deeper zooms).
"""

from __future__ import annotations

import argparse
import math
import struct
import sys
import zlib
from collections import defaultdict
from pathlib import Path

import numpy as np
import shapefile
import shapely
from shapely.geometry import shape as to_shape

VERSION = 1
EXTENT = 4096
BUFFER = 128
LEVELS = [0, 2, 4, 6]
MAX_LAT = 85.05112878
MAX_LABEL_ZOOM = 15

# Layer ids shared with src/basemap.cpp.
LAYER_LAND, LAYER_URBAN, LAYER_LAKE, LAYER_RIVER, LAYER_ROAD, LAYER_STATE, LAYER_COUNTRY = range(7)
POLYGON_LAYERS = {LAYER_LAND, LAYER_URBAN, LAYER_LAKE}

# (layer id, shapefile, default min zoom, kind function)
LAYERS = [
    (LAYER_LAND, "ne_10m_land", 0.0, None),
    (LAYER_LAND, "ne_10m_minor_islands", 6.5, None),
    (LAYER_URBAN, "ne_10m_urban_areas", 4.0, None),
    (LAYER_LAKE, "ne_10m_lakes", 1.0, None),
    (LAYER_RIVER, "ne_10m_rivers_lake_centerlines", 2.0, None),
    (LAYER_ROAD, "ne_10m_roads", 5.0, "road"),
    (LAYER_STATE, "ne_10m_admin_1_states_provinces_lines", 2.0, None),
    (LAYER_COUNTRY, "ne_10m_admin_0_boundary_lines_land", 0.0, "border"),
]

LABEL_COUNTRY, LABEL_STATE, LABEL_CITY = range(3)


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
    feats = []  # (layer, minzoom, kind, projected geometry)
    for layer, name, default_mz, kind_fn in LAYERS:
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
            # Keep continental views clean: urban polygons at z5+, highways at z5+, secondary roads at z7+.
            if layer == LAYER_URBAN:
                mz = max(mz, 4.5)
            kind = 0
            if kind_fn == "road":
                kind = road_kind(rec)
                if kind == 0:
                    mz = max(mz, 5.0)
                elif kind == 1:
                    mz = max(mz, 7.0)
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
            feats.append((layer, mz, kind, g))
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
    """Yield coordinate arrays (rings for polygons, lines otherwise)."""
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
    # Simplify for the deepest zoom this level is drawn at (a level-z tile is
    # drawn up to 2x, so next_level is the effective zoom); the top level keeps
    # detail for ~z10 because it is overzoomed to street zooms.
    eff = next_level if next_level is not None else 10
    px_world = 1.0 / (256.0 * (1 << eff))
    tol = 0.6 * px_world
    min_area = (1.5 * px_world) ** 2
    max_mz = (next_level - 0.01) if next_level is not None else 99.0

    geoms, meta = [], []
    for layer, mz, kind, g in feats:
        if mz > max_mz:
            continue
        if layer in POLYGON_LAYERS and g.area < min_area:
            continue
        sg = shapely.simplify(g, tol, preserve_topology=layer in POLYGON_LAYERS)
        if sg.is_empty:
            continue
        if layer in POLYGON_LAYERS and sg.area < min_area:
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
            # Draw order: polygons first (land, urban, lakes), then lines.
            order = sorted(range(len(idx)), key=lambda i: (meta[idx[i]][0], meta[idx[i]][1]))
            for i in order:
                layer, mz, kind = meta[idx[i]]
                stats[layer] += encode_feature(out, layer, mz, kind, gs[i], z, x, y)
            if out:
                tiles[(x, y)] = out
            return
        cz = z + 1
        n = 1 << cz
        b = BUFFER / EXTENT / (1 << level)  # buffer in world units at the target level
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
# Labels

LABEL_FONT_PX = {  # (kind, sizeClass) -> pixel size; mirrored in src/basemap.cpp
    (LABEL_COUNTRY, 0): 13, (LABEL_COUNTRY, 1): 12, (LABEL_COUNTRY, 2): 11,
    (LABEL_STATE, 0): 11,
    (LABEL_CITY, 0): 13, (LABEL_CITY, 1): 12, (LABEL_CITY, 2): 11,
}


def label_box(kind, size_class, text):
    px = LABEL_FONT_PX[(kind, size_class)]
    w = len(text) * px * (0.78 if kind == LABEL_COUNTRY else 0.66) + 12
    h = px + 8
    if kind == LABEL_CITY:  # dot at the anchor, text centered just above it
        return (-w / 2, -h - 4, w / 2, 5)
    return (-w / 2, -h / 2, w / 2, h / 2)


def load_labels(src: Path):
    labels = []  # dicts: kind, size, name, wx, wy, minz, maxz, prio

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

    r = shapefile.Reader(str(src / "ne_10m_admin_1_states_provinces" / "ne_10m_admin_1_states_provinces.shp"))
    for rec in r.iterRecords():
        rec = rec.as_dict()
        name_en = field(rec, "name_en")
        name_short = field(rec, "name")
        name = name_en if (name_en and len(name_en) <= 22) else (name_short or name_en)
        lon, lat = field(rec, "longitude"), field(rec, "latitude")
        if not name or lon is None or lat is None:
            continue
        minz = float(field(rec, "min_label", default=6))
        maxz = float(field(rec, "max_label", default=11))
        if minz > 10:
            continue
        wx, wy = project_point(float(lon), float(lat))
        lr = int(field(rec, "labelrank", default=5))
        labels.append(dict(kind=LABEL_STATE, size=0, name=name, wx=wx, wy=wy,
                           minz=minz, maxz=maxz, prio=(2, lr, minz)))

    r = shapefile.Reader(str(src / "ne_10m_populated_places" / "ne_10m_populated_places.shp"))
    for rec in r.iterRecords():
        rec = rec.as_dict()
        name = field(rec, "NAME_EN", "NAME")
        lon, lat = field(rec, "LONGITUDE"), field(rec, "LATITUDE")
        if not name or lon is None or lat is None:
            continue
        minz = float(field(rec, "MIN_ZOOM", default=7))
        sr = int(field(rec, "SCALERANK", default=8))
        pop = int(field(rec, "POP_MAX", default=0) or 0)
        size = 0 if sr <= 2 else (1 if sr <= 5 else 2)
        cls = 1 if sr <= 3 else 3  # major cities outrank state names
        wx, wy = project_point(float(lon), float(lat))
        labels.append(dict(kind=LABEL_CITY, size=size, name=name, wx=wx, wy=wy,
                           minz=minz, maxz=99.0, prio=(cls, sr, -pop)))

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
            # A level-z tile is drawn at zooms [z, z+1); show a label if it is
            # eligible anywhere in that range (fractional NE min zooms).
            if l["minz"] >= z + 1 or l["maxz"] < z:
                continue
            bx0, by0, bx1, by1 = label_box(l["kind"], l["size"], l["name"])
            x, y = l["wx"] * world, l["wy"] * world
            box = (x + bx0 - 4, y + by0 - 3, x + bx1 + 4, y + by1 + 3)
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
    return [l for l in labels if l["mask"]]


def encode_labels(labels) -> bytes:
    out = bytearray()
    for l in labels:
        name = l["name"].encode("utf-8")[:255]
        wx = min(0xFFFFFFFF, int(round(l["wx"] * 2**32)))
        wy = min(0xFFFFFFFF, int(round(l["wy"] * 2**32)))
        out += struct.pack("<BBHIIB", l["kind"], l["size"], l["mask"], wx, wy, len(name))
        out += name
    return bytes(out)


def qcompress(raw: bytes) -> bytes:
    return struct.pack(">I", len(raw)) + zlib.compress(raw, 9)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    log("loading layers")
    feats = load_layers(args.src)

    level_tiles = []
    layer_points = defaultdict(int)
    for i, level in enumerate(LEVELS):
        nxt = LEVELS[i + 1] if i + 1 < len(LEVELS) else None
        stats = defaultdict(int)
        tiles = build_level(feats, level, nxt, stats)
        level_tiles.append({k: qcompress(bytes(v)) for k, v in tiles.items()})
        size = sum(len(v) for v in level_tiles[-1].values())
        log(f"  level {level}: {len(tiles)} tiles, {size / 1e6:.2f} MB, points {dict(stats)}")
        for k, v in stats.items():
            layer_points[k] += v

    log("placing labels")
    labels = place_labels(load_labels(args.src))
    label_blob = qcompress(encode_labels(labels))
    log(f"  {len(labels)} labels, {len(label_blob) / 1e6:.2f} MB")

    header = bytearray(b"CBM1")
    header += struct.pack("<HBBB", VERSION, EXTENT.bit_length() - 1, BUFFER.bit_length() - 1, len(LEVELS))
    header += bytes(LEVELS)
    label_fixup = len(header)
    header += struct.pack("<II", 0, 0)
    index_len = sum(4 + 12 * len(t) for t in level_tiles)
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
    struct.pack_into("<II", header, label_fixup, offset, len(label_blob))
    data = bytes(header) + bytes(index) + b"".join(blobs) + label_blob

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    names = ["land", "urban", "lake", "river", "road", "state", "country"]
    log("points per layer (all levels): " + ", ".join(f"{names[k]}={v}" for k, v in sorted(layer_points.items())))
    log(f"wrote {args.out} ({len(data) / 1e6:.2f} MB)")


if __name__ == "__main__":
    main()
