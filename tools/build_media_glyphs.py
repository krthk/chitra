#!/usr/bin/env python3
"""Regenerate the two in-tree media glyphs: uv run --with fonttools --no-project tools/build_media_glyphs.py.

fontTools is a developer-only asset generator, not a build/runtime dependency.
Contours are our own 16-unit photo/video icons; the shared font uses Qt's already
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


fb = FontBuilder(1024, isTTF=True)
fb.setupGlyphOrder(['.notdef', 'photo', 'video'])
fb.setupCharacterMap({0xE000: 'photo', 0xE001: 'video'})
fb.setupGlyf({'.notdef': TTGlyphPen(None).glyph(), 'photo': icon(), 'video': icon(True)})
fb.setupHorizontalMetrics({name: (1024, 0) for name in ['.notdef', 'photo', 'video']})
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
