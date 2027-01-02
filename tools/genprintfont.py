#!/usr/bin/env python3
"""Make the font that printed text is embedded with (third_party/fonts/JetBrainsMono-Regular-print.ttf.z).

Usage: tools/genprintfont.py JetBrainsMono-Regular.ttf

The result is a TrueType font cut down to the characters the system's screen font has (sdk/tools/genfont.py), without
hinting and layout tables, compressed with zlib. rust/printkit cuts it down again to the characters of one file.
JetBrains Mono is licensed under the SIL Open Font License 1.1 (third_party/fonts/JetBrainsMono-OFL.txt).
Needs fontTools."""
import io
import os
import sys
import zlib

from fontTools import subset
from fontTools.ttLib import TTFont

# the ranges of the screen font's body face (sdk/tools/genfont.py), and the combining marks of decomposed text
RANGES = [(0x20, 0x7e), (0xa0, 0x24f), (0x300, 0x36f), (0x1ea0, 0x1ef9), (0x2013, 0x2014), (0x2018, 0x201d),
          (0x2022, 0x2022), (0x2026, 0x2026), (0x2190, 0x2193), (0x2212, 0x2212), (0x2500, 0x259f),
          (0x25cf, 0x25cf), (0x2713, 0x2713), (0x2717, 0x2717), (0x276f, 0x276f), (0x279c, 0x279c)]

options = subset.Options()
options.hinting = False
options.layout_features = []
options.drop_tables += ['GDEF', 'GPOS', 'GSUB', 'STAT', 'gasp', 'DSIG']
options.name_IDs = [0, 1, 2, 6]
options.glyph_names = False
options.notdef_outline = True
font = TTFont(sys.argv[1], recalcTimestamp=False)
subsetter = subset.Subsetter(options)
subsetter.populate(unicodes=[c for lo, hi in RANGES for c in range(lo, hi + 1)])
subsetter.subset(font)
data = io.BytesIO()
font.save(data)
packed = zlib.compress(data.getvalue(), 9)
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'third_party', 'fonts',
                   'JetBrainsMono-Regular-print.ttf.z')
with open(out, 'wb') as f:
    f.write(packed)
print(f'{len(data.getvalue())} bytes, {len(packed)} compressed, {font["maxp"].numGlyphs} glyphs')
