#!/usr/bin/env python3
"""Regenerates the JPEG fixtures in this folder with an encoder that is not ours (libjpeg through Pillow).

    python3 make.py          # needs Pillow; writes the .jpg files beside this script

The files are committed, so the tests need neither Python nor Pillow. The picture is 52 x 38 (not a multiple
of any MCU size): smooth gradients, one sharp-edged coloured rectangle and a little texture."""
import os
from PIL import Image

W, H = 52, 38
img = Image.new("RGB", (W, H))
seed = 7
for y in range(H):
    for x in range(W):
        seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
        n = (seed >> 16) % 9
        px = (40 + 4 * x + n, 30 + 5 * y, 220 - 3 * x - 2 * y + n)
        if 30 <= x < 44 and 8 <= y < 22:
            px = (230, 60 + n, 40)
        img.putpixel((x, y), tuple(max(0, min(255, v)) for v in px))

here = os.path.dirname(os.path.abspath(__file__))
def save(name, picture=img, **kw):
    picture.save(os.path.join(here, name), "JPEG", **kw)

save("pil-444.jpg", quality=90, subsampling=0)
save("pil-422.jpg", quality=90, subsampling=1)
save("pil-420.jpg", quality=90, subsampling=2)
save("pil-gray.jpg", picture=img.convert("L"), quality=90)
save("pil-420-restart.jpg", quality=85, subsampling=2, restart_marker_blocks=2)
save("pil-422-restart-rows.jpg", quality=85, subsampling=1, restart_marker_rows=1)
save("pil-444-optimized.jpg", quality=75, subsampling=0, optimize=True)   # its own Huffman tables
save("pil-420-q30.jpg", quality=30, subsampling=2)
save("pil-progressive.jpg", quality=90, progressive=True)                 # must be refused as unsupported
img.convert("CMYK").save(os.path.join(here, "pil-cmyk.jpg"), "JPEG", quality=90)   # must be refused too
