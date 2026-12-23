#!/usr/bin/env python3
"""Build Chitra's offline country and state/province outlines (CRG1) from Natural Earth.

Output: share/regions/world.crg, which src/regions.cpp uses to tell which country and
state a photo was taken in.

Usage (developer tool, not run by the build):

    uv run --no-project --with pyshp --with 'shapely>=2.1' --with numpy \
        python -I tools/regions/build_regions.py --src build/regions-src --out share/regions/world.crg

Only states are stored: Natural Earth's countries are exactly the union of their states,
so a country is the set of its states and the two can never disagree about a point. The
few pieces of a country that no state covers become states without a name.

The outlines are simplified together (as a coverage), so neighbours keep one shared
border with no gap or overlap, and every island survives as at least a tiny polygon.

File format (CRG1): "CRG1", then one qCompress() blob (u32 BE rawLen + zlib) of:

    varint countryCount, per country: names
    varint stateCount,   per state:   varint country, names, varint ringCount (largest first)
    per ring, in state order:         varint pointCount
    per point, in ring order:         zigzag varint dLon    (all points, then)
    per point, in ring order:         zigzag varint dLat

    names   varint count, count x (varint length, UTF-8); the first is the display name
            (empty: a nameless state), the rest are only searched for
    points  units of 1/1000 degree, each a delta from the previous point in the file.
            Rings aren't closed. A state is the even-odd fill of its rings, so holes and
            separate islands need no flags. Nothing crosses the antimeridian.
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from collections import defaultdict
from pathlib import Path

import numpy as np
import shapefile
import shapely
from shapely.geometry import shape as to_shape

SCALE = 1000  # units per degree: about 110 m, well below TOLERANCE
TOLERANCE = 0.015  # degrees; GEOS's coverage simplification takes the root of an area
MIN_PIECE = 1e-6  # square degrees (about 100 m x 100 m): below it, digitising noise

COUNTRIES = "ne_10m_admin_0_countries"
STATES = "ne_10m_admin_1_states_provinces"

# What people type that Natural Earth doesn't list as a name.
COUNTRY_ALIASES = {
    "USA": ["USA", "US"],
    "GBR": ["UK", "Great Britain", "Britain"],
    "ARE": ["UAE"],
}
# States whose English name in the source is a bigger place's: another state, or the city
# whose square mile this is.
STATE_NAMES = {
    "GBR-4809": ["City of London"],
    "USA-3556": ["District of Columbia", "Washington, D.C.", "Washington DC"],
    "GUY-679": ["Essequibo Islands-West Demerara"],
    "RUS-2399": ["Altai Krai"],
}


def read(src: Path, name: str):
    reader = shapefile.Reader(str(src / name / f"{name}.shp"), encoding="utf-8")
    return [(r.record.as_dict(), to_shape(r.shape.__geo_interface__)) for r in reader.iterShapeRecords()]


def unique(names) -> list[str]:
    return list(dict.fromkeys(n.strip() for n in names if n and n.strip()))


def country_names(rec) -> list[str]:
    # The display name matches the map's label (tools/basemap/build_basemap.py).
    name = "United States" if rec["NAME"] == "United States of America" else rec["NAME"]
    return unique([name, rec["NAME_LONG"], rec["NAME_EN"], rec["ADMIN"],
                   *COUNTRY_ALIASES.get(rec["ADM0_A3"], [])])


def state_names(rec) -> list[str]:
    if rec["adm1_code"] in STATE_NAMES:
        return STATE_NAMES[rec["adm1_code"]]
    english, local = rec["name_en"], rec["name"]
    # The display name matches the map's label (tools/basemap/build_basemap.py).
    display = english if english and len(english) <= 22 else (local or english)
    return unique([display, english, local]) or [""]


def load(src: Path):
    """[country names], [(country index, names, geometry)]"""
    countries = sorted(read(src, COUNTRIES), key=lambda c: c[0]["ADM0_A3"])
    index = {rec["ADM0_A3"]: i for i, (rec, _) in enumerate(countries)}

    # A city and the county around it often share a name: one state here, so that a
    # search for it finds both.
    merged = defaultdict(lambda: ([], []))
    for rec, geometry in read(src, STATES):
        names = state_names(rec)
        known, parts = merged[(index[rec["adm0_a3"]], names[0])]
        known += names
        parts.append(geometry)
    states = [(country, unique(names) or [""], shapely.coverage_union_all(parts))
              for (country, _), (names, parts) in sorted(merged.items())]

    covered = shapely.union_all([shapely.make_valid(g) for _, _, g in states])
    pieces = []
    for i, (_, geometry) in enumerate(countries):
        rest = shapely.make_valid(geometry).difference(covered)
        rest = [p for p in shapely.get_parts(rest) if p.geom_type == "Polygon" and p.area > MIN_PIECE]
        if rest:
            pieces.append((i, [""], shapely.union_all(rest)))
    return [country_names(rec) for rec, _ in countries], states, pieces


def simplify(states, pieces):
    # The pieces' borders don't share their neighbours' vertices, so they aren't part of
    # the coverage; they are few and tiny.
    outlines = np.array([g for _, _, g in states])
    if not shapely.coverage_is_valid(outlines):
        sys.exit("the states overlap or leave gaps; can't simplify them together")
    outlines = [*shapely.coverage_simplify(outlines, TOLERANCE),
                *(shapely.coverage_simplify([g], TOLERANCE)[0] for _, _, g in pieces)]
    out = [(country, names, g) for (country, names, _), g in zip([*states, *pieces], outlines)]

    def size(state):
        geometry = state[2]
        return geometry.area * np.cos(np.radians(geometry.representative_point().y))
    return sorted(out, key=size, reverse=True)


def ring_points(ring) -> np.ndarray:
    points = np.rint(shapely.get_coordinates(ring) * SCALE).astype(np.int64)
    points = points[np.any(points != np.roll(points, 1, axis=0), axis=1)]
    if len(np.unique(points, axis=0)) >= 3:
        return points
    # Smaller than a unit: keep it as a box around where it was.
    x0, y0, x1, y1 = np.array(ring.bounds) * SCALE
    x0, y0, x1, y1 = np.floor(x0), np.floor(y0), np.ceil(x1), np.ceil(y1)
    return np.array([[x0, y0], [x1, y0], [x1, y1], [x0, y1]], dtype=np.int64)


def varint(out: bytearray, v: int):
    while v > 0x7F:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)


def put_names(out: bytearray, names):
    varint(out, len(names))
    for name in names:
        utf8 = name.encode("utf-8")
        varint(out, len(utf8))
        out += utf8


def encode(countries, states) -> bytes:
    out = bytearray()
    varint(out, len(countries))
    for names in countries:
        put_names(out, names)
    varint(out, len(states))
    rings = []
    for country, names, geometry in states:
        own = [ring_points(r) for part in shapely.get_parts(geometry)
               for r in (part.exterior, *part.interiors)]
        varint(out, country)
        put_names(out, names)
        varint(out, len(own))
        rings += own
    for ring in rings:
        varint(out, len(ring))
    points = np.concatenate(rings)
    for axis in (0, 1):
        for delta in np.diff(points[:, axis], prepend=0).tolist():
            varint(out, delta << 1 if delta >= 0 else (-delta << 1) - 1)
    print(f"{len(countries)} countries, {len(states)} states, {len(rings)} rings, {len(points)} points")
    return b"CRG1" + struct.pack(">I", len(out)) + zlib.compress(bytes(out), 9)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--src", type=Path, required=True, help="folder with the unpacked Natural Earth datasets")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    countries, states, pieces = load(args.src)
    data = encode(countries, simplify(states, pieces))
    args.out.write_bytes(data)
    print(f"{args.out}: {len(data)} bytes")


if __name__ == "__main__":
    main()
