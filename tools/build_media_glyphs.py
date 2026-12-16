#!/usr/bin/env python3
"""Regenerate the in-tree media glyphs: uv run --with fonttools --no-project tools/build_media_glyphs.py.

fontTools is a developer-only asset generator, not a build/runtime dependency.
Contours are our own 16-unit icons (tile photo/video, sidebar media types); the shared font uses Qt's already
loaded text renderer rather than per-tile painters or image-loader threads.
"""
from pathlib import Path
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.pens.transformPen import TransformPen


def icon(video=False):
    raw = TTGlyphPen(None)
    pen = TransformPen(raw, (64, 0, 0, -64, 0, 1024))

    def polygon(points):
        pen.moveTo(points[0])
        for point in points[1:]:
            pen.lineTo(point)
        pen.closePath()

    def frame(x, y, w, h):
        polygon([(x, y), (x+w, y), (x+w, y+h), (x, y+h)])
        t = 1.5
        polygon([(x+t, y+t), (x+t, y+h-t), (x+w-t, y+h-t), (x+w-t, y+t)])

    if video:
        frame(0.5, 3.5, 10, 9)
        polygon([(10, 6), (15, 4), (15, 12), (10, 10)])
    else:
        frame(1, 2, 14, 12)
        polygon([(4, 5), (6, 5), (6, 7), (4, 7)])
        # Thick joined mountain silhouette, with the interior left transparent.
        polygon([(2, 12), (6, 8), (9, 11), (11, 9), (14, 12),
                 (13, 13), (11, 11), (9, 13), (6, 10), (3, 13)])
    return raw.glyph()


def sidebar_icon(kind):
    """Sidebar media type icons (16-unit grid, y down), drawn as outlines like the tile glyphs."""
    import math
    raw = TTGlyphPen(None)
    pen = TransformPen(raw, (64, 0, 0, -64, 0, 1024))

    def polygon(points):
        pen.moveTo(points[0])
        for point in points[1:]:
            pen.lineTo(point)
        pen.closePath()

    def frame(x, y, w, h, t=1.5):
        polygon([(x, y), (x+w, y), (x+w, y+h), (x, y+h)])
        polygon([(x+t, y+t), (x+t, y+h-t), (x+w-t, y+h-t), (x+w-t, y+t)])

    def circle(cx, cy, r, n=24, hole=False):
        pts = [(cx + r * math.cos(2 * math.pi * i / n), cy + r * math.sin(2 * math.pi * i / n)) for i in range(n)]
        polygon(pts[::-1] if hole else pts)

    def ring(cx, cy, r, t=1.5):
        circle(cx, cy, r)
        circle(cx, cy, r - t, hole=True)

    def ticks(cx, cy, r0, r1, n, w, skip=()):
        for i in range(n):
            if i in skip:
                continue
            a = 2 * math.pi * i / n - math.pi / 2
            dx, dy = math.cos(a), math.sin(a)
            px, py = -dy * w / 2, dx * w / 2
            polygon([(cx + dx*r0 + px, cy + dy*r0 + py), (cx + dx*r1 + px, cy + dy*r1 + py),
                     (cx + dx*r1 - px, cy + dy*r1 - py), (cx + dx*r0 - px, cy + dy*r0 - py)])

    if kind == 'live':  # Live Photos: a dot, a ring, and a dotted outer ring
        circle(8, 8, 2)
        ring(8, 8, 4.8, 1.3)
        for i in range(12):
            a = 2 * math.pi * i / 12
            circle(8 + 7.1 * math.cos(a), 8 + 7.1 * math.sin(a), 0.75, n=8)
    elif kind == 'portrait':  # Portrait: a head and shoulders
        circle(8, 5.5, 3)
        pts = [(8 + 6 * math.cos(math.pi + math.pi * i / 12), 15 + 6 * math.sin(math.pi + math.pi * i / 12) * 0.85)
               for i in range(13)]
        polygon(pts)
    elif kind == 'panorama':  # Panoramas: a wide strip bent like a sweep of the camera
        top = [(1 + 14 * i / 8, 4.5 - 1.6 * math.sin(math.pi * i / 8)) for i in range(9)]
        bottom = [(15 - 14 * i / 8, 12.5 - 1.6 * math.sin(math.pi * i / 8)) for i in range(9)]
        polygon(top + bottom)
        itop = [(2.5 + 11 * i / 8, 6 - 1.3 * math.sin(math.pi * i / 8)) for i in range(9)]
        ibottom = [(13.5 - 11 * i / 8, 11 - 1.3 * math.sin(math.pi * i / 8)) for i in range(9)]
        polygon((itop + ibottom)[::-1])
    elif kind == 'timelapse':  # Time-lapse: a ring of dashes
        ticks(8, 8, 4.5, 7.5, 12, 1.4)
    elif kind == 'slomo':  # Slo-mo: a ring of dashes, long on one side and dots on the other
        ticks(8, 8, 4.5, 7.5, 16, 1.3, skip=range(5, 16))
        for i in range(5, 16):
            a = 2 * math.pi * i / 16 - math.pi / 2
            circle(8 + 6.4 * math.cos(a), 8 + 6.4 * math.sin(a), 0.7, n=8)
    elif kind == 'burst':  # Bursts: stacked frames
        frame(5, 5, 10, 10)
        polygon([(1, 1), (11, 1), (11, 3.5), (3.5, 3.5), (3.5, 11), (1, 11)])
    elif kind == 'screenshot':  # Screenshots: a phone with selection corners
        frame(4, 1, 8, 14)
        polygon([(6.5, 12), (9.5, 12), (9.5, 13), (6.5, 13)])
    elif kind == 'animated':  # Animated: a frame with a play mark
        frame(1, 2, 14, 12)
        polygon([(6, 5), (11, 8), (6, 11)])
    return raw.glyph()


SIDEBAR = ['live', 'portrait', 'panorama', 'timelapse', 'slomo', 'burst', 'screenshot', 'animated']


def gear():
    """Preferences: a gear with eight teeth around a hole (16-unit grid, y down)."""
    import math
    raw = TTGlyphPen(None)
    pen = TransformPen(raw, (64, 0, 0, -64, 0, 1024))

    def polygon(points):
        pen.moveTo(points[0])
        for point in points[1:]:
            pen.lineTo(point)
        pen.closePath()

    outline = []
    for i in range(8):  # each tooth: two points on the rim, two at the tip
        base = 2 * math.pi * i / 8
        for angle, r in ((-0.30, 5.6), (-0.16, 7.5), (0.16, 7.5), (0.30, 5.6)):
            outline.append((8 + r * math.cos(base + angle), 8 + r * math.sin(base + angle)))
    polygon(outline)
    hole = [(8 + 2.4 * math.cos(2 * math.pi * i / 24), 8 + 2.4 * math.sin(2 * math.pi * i / 24)) for i in range(24)]
    polygon(hole[::-1])
    return raw.glyph()


fb = FontBuilder(1024, isTTF=True)
names = ['.notdef', 'photo', 'video'] + SIDEBAR + ['gear']
fb.setupGlyphOrder(names)
# U+E000 photo, U+E001 video, then the sidebar's media types from U+E002 in SIDEBAR order,
# then U+E00A the Preferences gear.
fb.setupCharacterMap({0xE000: 'photo', 0xE001: 'video', **{0xE002 + i: k for i, k in enumerate(SIDEBAR)},
                      0xE00A: 'gear'})
fb.setupGlyf({'.notdef': TTGlyphPen(None).glyph(), 'photo': icon(), 'video': icon(True),
              **{k: sidebar_icon(k) for k in SIDEBAR}, 'gear': gear()})
fb.setupHorizontalMetrics({name: (1024, 0) for name in names})
fb.setupHorizontalHeader(ascent=1024, descent=0)
fb.setupNameTable({'familyName': 'Chitra Media', 'styleName': 'Regular',
                   'uniqueFontIdentifier': 'ChitraMedia-Regular',
                   'fullName': 'Chitra Media Regular', 'psName': 'ChitraMedia-Regular',
                   'version': 'Version 1.000'})
fb.setupOS2(sTypoAscender=1024, sTypoDescender=0, usWinAscent=1024, usWinDescent=0)
fb.setupPost()
fb.setupMaxp()
fb.font['head'].created = fb.font['head'].modified = 3406620153  # reproducible asset
fb.font.recalcTimestamp = False
fb.save(Path(__file__).resolve().parents[1] / 'src/glyphs/media.ttf')
