#!/usr/bin/env python3
"""Build Chitra's other place names and its outlines of parks, islands, lakes and coasts (CPL1).

Output: share/places/world.cpl, which src/places.cpp uses to find what the command line's
--place names when it is neither a country, a state nor a city's name on the offline map.

Usage (developer tool, not run by the build):

    uv run --no-project --with pyshp --with 'shapely>=2.1' --with numpy \
        python -I tools/places/build_places.py --src build/places-src \
        --basemap share/basemap/world.cbm --out share/places/world.cpl

Cities: the English names and abbreviations GeoNames has for each city, at the position and
under the name the offline map gives that city, so that Bombay and Mumbai find the same photos.
Cities of 50,000 the map leaves out for being next to a larger one (Brooklyn, Delft) are here too.
Features: Natural Earth outlines, widened a little (MARGIN_KM), because photos of a lake are
taken from its shore and coastlines are simplified.

File format (CPL1): "CPL1", then one qCompress() blob (u32 BE rawLen + zlib) of:

    names kinds (what features can be: "island", "lake", ...)
    varint cityCount,    per city, best known first:    names, zigzag varint lon, lat
    varint featureCount, per feature, best known first: varint kind, names, varint ringCount
    per ring, in feature order:       varint pointCount
    per point, in ring order:         zigzag varint dLon    (all points, then)
    per point, in ring order:         zigzag varint dLat

    names   varint count, count x (varint length, UTF-8). The first is the display name; a
            city's is the map's own
    lon, lat in units of 1/1000 degree
    points  units of 1/200 degree, each a delta from the previous point in the file. Rings
            aren't closed, have no holes and don't overlap within a feature. Nothing crosses
            the antimeridian.
"""

from __future__ import annotations

import argparse
import math
import re
import struct
import sys
import unicodedata
import zlib
from collections import defaultdict
from pathlib import Path

import numpy as np
import shapefile
import shapely
from shapely.geometry import shape as to_shape

SCALE = 1000  # units per degree, for cities
OUTLINE_SCALE = 200  # about 550 m, within what MARGIN_KM leaves over TOLERANCE_KM
KM_PER_DEGREE = 111.32
MARGIN_KM = {"area": 3.0, "lake": 13.0, "point": 16.0}
# Simplified by less than the margin, so that the outline still holds the original.
TOLERANCE_KM = {"area": 2.2, "lake": 4.0, "point": 2.2}
LABEL_CITY = 2  # in the basemap (tools/basemap/build_basemap.py)

PARKS = "ne_10m_parks_and_protected_lands"
REGIONS = "ne_10m_geography_regions_polys"
LAKES = "ne_10m_lakes"

# US National Park Service designations, written out.
PARK_TYPES = {"NP": "National Park", "NP & PRES": "National Park", "N PRES": "National Preserve",
              "NM": "National Monument", "NS": "National Seashore", "NL": "National Lakeshore",
              "NRA": "National Recreation Area"}
MIN_UNMAPPED = 50000  # people in a city the map leaves out

# What people type that GeoNames doesn't have as an English name, by its id.
CITY_ALIASES = {
    "1816670": ["Peking"],
    "1185241": ["Dacca"],
    "1259229": ["Poona"],
    "706483": ["Kharkov"],
    "702550": ["Lvov"],
}
# Natural Earth's feature classes. The rest are an "area".
KINDS = {"Island": "island", "Island group": "island", "Range/mtn": "mountains", "Foothills": "mountains",
         "Coast": "coast", "Pen/cape": "peninsula", "Peninsula": "peninsula", "Desert": "desert", "Lake": "lake"}
# The continents leave out their islands (Europe has no Great Britain): worse than no answer.
SKIPPED = {"Continent", "Dragons-be-here"}
APOSTROPHES = re.compile("['‘’`ʻʼ]")


def fold(name: str) -> str:
    """As placeKey() in src/placedata.h."""
    decomposed = unicodedata.normalize("NFKD", " ".join(name.split()))
    return "".join(c for c in decomposed if not unicodedata.category(c).startswith("M")).casefold()


def unique(names) -> list[str]:
    """Without repeats, and with the plain spelling of Hawai'i and L.A."""
    out = {}
    for name in names:
        name = " ".join((name or "").split())
        for spelling in (name, APOSTROPHES.sub("", name), re.sub(r"\b(\w)\.(?=\w\.|$|\s)", r"\1", name)):
            if len(spelling) > 1:
                out.setdefault(fold(spelling), spelling)
    return list(out.values())


# --- Cities

def map_cities(basemap: Path):
    """(name, size class, lat, lon) of the offline map's city labels, but for its small towns."""
    raw = basemap.read_bytes()
    offset, length = struct.unpack_from("<II", raw, 9 + raw[8])
    if struct.unpack_from("<H", raw, 4) != (3,):
        sys.exit(f"{basemap} isn't a version 3 map")
    labels, at, out = raw[offset:offset + length], 8, []
    for _ in range(struct.unpack_from("<I", labels)[0]):
        kind, size, _, x, y, _, length = struct.unpack_from("<BBHIIBB", labels, at)
        at += 14
        if kind == LABEL_CITY:
            lat = math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * y / 2**32))))
            out.append((labels[at:at + length].decode(), size, lat, x / 2**32 * 360 - 180))
        at += length
    return out


def load_cities(src: Path, basemap: Path):
    """[names, lon, lat], the largest city first."""
    cities = {}
    with (src / "cities15000.txt").open(encoding="utf-8") as file:
        for line in file:
            cols = line.rstrip("\n").split("\t")
            if int(cols[14] or 0) >= 15000:  # as on the map
                cities[cols[0]] = (cols[1], cols[2], float(cols[4]), float(cols[5]), int(cols[14]))
    english = defaultdict(set)
    any_language = defaultdict(set)  # only to recognise the map's label
    with (src / "alternateNamesV2.txt").open(encoding="utf-8") as file:
        for line in file:
            _, city, language, name, _, short, colloquial, *_ = line.rstrip("\n").split("\t")
            if city not in cities:
                continue
            if language in ("en", "abbr") or (not language and short and colloquial):
                english[city].add(name)
            if len(language) <= 3:  # not a link, a postcode or an airport
                any_language[city].add(fold(name))

    near = defaultdict(list)
    for label in map_cities(basemap):
        near[round(label[2] * 4), round(label[3] * 4)].append(label)
    out, missing = [], 0
    for city, (name, ascii_name, lat, lon, population) in cities.items():
        known = any_language[city] | {fold(name), fold(ascii_name)}
        spots = [label for i in (-1, 0, 1) for j in (-1, 0, 1)
                 for label in near[round(lat * 4) + i, round(lon * 4) + j] if fold(label[0]) in known]
        shown, size = name, 3
        if spots:
            shown, size, lat, lon = min(
                spots, key=lambda s: math.hypot(s[2] - lat, (s[3] - lon) * math.cos(math.radians(lat))))
        elif population >= MIN_UNMAPPED:
            missing += 1
        else:
            continue
        # GeoNames also has codes that only the locals know: abbreviations are for major cities.
        names = unique([shown, name, ascii_name, *CITY_ALIASES.get(city, []),
                        *sorted(n for n in english[city] if size <= 1 or not is_abbreviation(n))])
        if len(names) > 1 or not spots:
            out.append((population, city, names, lon, lat))
    out.sort(key=lambda c: (-c[0], int(c[1])))
    print(f"{len(out)} cities with {sum(len(c[2]) - 1 for c in out)} other names; {missing} are missing from the map")
    return [c[2:] for c in out]


def is_abbreviation(name: str) -> bool:
    return len(name) <= 3 and name.isupper()


# --- Features

def read(path: Path):
    reader = shapefile.Reader(str(path), encoding="utf-8", encodingErrors="replace")
    for r in reader.iterShapeRecords():
        if r.shape.points:
            yield {k.lower(): v for k, v in r.record.as_dict().items()}, to_shape(r.shape.__geo_interface__)


def park_features(src: Path):
    for stem, margin in ((f"{PARKS}_area", "area"), (f"{PARKS}_point", "point")):
        for rec, geometry in read(src / PARKS / f"{stem}.shp"):
            match = re.fullmatch(r"(.+?)\s+(NP & PRES|N PRES|NP|NM|NS|NL|NRA)", rec["unit_name"].strip())
            # As points, only the national parks: a monument is often named after something else.
            if match and (margin == "area" or match[2].startswith("NP")):
                full = f"{match[1]} {PARK_TYPES[match[2]]}"
                yield "park", [full, match[1]], rec["scalerank"], geometry, margin


def region_features(src: Path):
    for rec, geometry in read(src / REGIONS / f"{REGIONS}.shp"):
        name, english = rec["name"] or "", rec["name_en"] or ""
        if rec["featurecla"] in SKIPPED or not (name or english):
            continue
        full = re.sub(r"\bIs\.", "Islands", re.sub(r"\bI\.", "Island", name))
        if full.isupper():
            full = english or full.title()
        names = [english or full, full, rec["namealt"]]
        if rec["featurecla"] == "Island" and not re.search(r"\b(island|isle)", " ".join(names[:2]), re.I):
            names.append(f"{names[0]} Island")  # tells it from the towns called Flores or Trinidad
        yield KINDS.get(rec["featurecla"], "area"), names, rec["scalerank"], geometry, "area"


def lake_features(src: Path):
    for rec, geometry in read(src / LAKES / f"{LAKES}.shp"):
        name, english = rec["name"] or "", rec["name_en"] or ""
        if not (name or english):
            continue
        names = [name or english]
        # The English name leaves out the word: "Geneva" for Lake Geneva, "Nicaragua" for Lago de Nicaragua.
        if english and not re.search(r"\b(lake|reservoir|sea|bay|lagoon|loch|lough|ozero)\b", f"{name} {english}", re.I):
            names.append(f"Lake {english}")
        # Tahoe and Titicaca are said alone; Woods (Lake of the Woods) and Reindeer (Reindeer Lake) aren't.
        if fold(english) not in fold(name) or (rec["scalerank"] <= 3 and re.match(r"(Lake|Lago) (?!of )", name)):
            names.append(english)
        yield "lake", names, rec["scalerank"], geometry, "lake"


def outline(geometry, margin: str):
    """The geometry widened by a margin and simplified, without holes, in -180..180."""
    def stretch(g, factor):
        return shapely.transform(g, lambda p: p * [factor, 1.0])

    south, north = geometry.bounds[1], geometry.bounds[3]
    squeeze = max(0.1, math.cos(math.radians((south + north) / 2)))
    wide = stretch(shapely.make_valid(geometry), squeeze).buffer(MARGIN_KM[margin] / KM_PER_DEGREE, quad_segs=3)
    wide = stretch(wide.simplify(TOLERANCE_KM[margin] / KM_PER_DEGREE), 1 / squeeze)
    turns = [shapely.transform(wide, lambda p, turn=turn: p + [turn, 0.0]).intersection(shapely.box(-180, -90, 180, 90))
             for turn in (0.0, -360.0, 360.0)]
    parts = [shapely.Polygon(p.exterior) for p in shapely.get_parts(turns) for p in shapely.get_parts(p)
             if p.geom_type == "Polygon" and p.area > 1e-5]
    return shapely.union_all(parts)


def load_features(src: Path):
    """[(kind, names, geometry)], the best known first"""
    merged = defaultdict(list)
    for feature in (*park_features(src), *region_features(src), *lake_features(src)):
        kind, names, _, geometry, _ = feature
        # Some come in pieces, each a record; the same name far away is another place.
        same = merged[kind, fold(names[0])]
        for pieces in same:
            if kind != "lake" and pieces[0][3].distance(geometry) < 5:
                pieces.append(feature)
                break
        else:
            same.append([feature])
    out = []
    for pieces in (p for same in merged.values() for p in same):
        geometry = shapely.union_all([outline(g, margin) for *_, g, margin in pieces])
        size = geometry.area * math.cos(math.radians(geometry.representative_point().y))
        names = unique(n for piece in pieces for n in piece[1])
        out.append((min(p[2] for p in pieces), -size, pieces[0][0], names, geometry))
    out.sort(key=lambda f: (*f[:2], f[3]))
    return [f[2:] for f in out]


# --- Encoding

def varint(out: bytearray, v: int):
    while v > 0x7F:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)


def zigzag(out: bytearray, v: int):
    varint(out, v << 1 if v >= 0 else (-v << 1) - 1)


def put_names(out: bytearray, names):
    varint(out, len(names))
    for name in names:
        utf8 = name.encode("utf-8")
        varint(out, len(utf8))
        out += utf8


def ring_points(polygon) -> np.ndarray:
    points = np.rint(shapely.get_coordinates(polygon.exterior) * OUTLINE_SCALE).astype(np.int64)
    return points[np.any(points != np.roll(points, 1, axis=0), axis=1)]


def encode(cities, features) -> bytes:
    out = bytearray()
    kinds = sorted({kind for kind, _, _ in features})
    put_names(out, kinds)
    varint(out, len(cities))
    for names, lon, lat in cities:
        put_names(out, names)
        zigzag(out, round(lon * SCALE))
        zigzag(out, round(lat * SCALE))
    names_size = len(out)
    varint(out, len(features))
    rings = []
    for kind, names, geometry in features:
        own = [ring_points(part) for part in shapely.get_parts(geometry)]
        varint(out, kinds.index(kind))
        put_names(out, names)
        varint(out, len(own))
        rings += own
    for ring in rings:
        varint(out, len(ring))
    points = np.concatenate(rings)
    for axis in (0, 1):
        for delta in np.diff(points[:, axis], prepend=0).tolist():
            zigzag(out, delta)
    print(f"{len(features)} features, {len(rings)} rings, {len(points)} points")
    print(f"compressed: city names {len(zlib.compress(out[:names_size], 9))} bytes, "
          f"features {len(zlib.compress(out[names_size:], 9))} bytes")
    return b"CPL1" + struct.pack(">I", len(out)) + zlib.compress(bytes(out), 9)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--src", type=Path, required=True, help="folder with the unpacked GeoNames and Natural Earth data")
    ap.add_argument("--basemap", type=Path, required=True, help="the offline map whose cities get other names")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    data = encode(load_cities(args.src, args.basemap), load_features(args.src))
    args.out.write_bytes(data)
    print(f"{args.out}: {len(data)} bytes")


if __name__ == "__main__":
    main()
