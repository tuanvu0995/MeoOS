#!/usr/bin/env python3
"""Make the small files in tests/fixtures/pictures and expected.txt beside them, used by tests/pictures.rs.

expected.txt has one line per file whose pixels are exact: name, width, height and the CRC-32 of the pixels as
Pillow decodes them (R, G, B, A bytes; invisible pixels as four zeros). Needs Pillow and numpy; run it only to
add a file, the results are in the repository. The wide comparison with Pillow is tools/picture-test.py, whose
generator this uses.
"""

import importlib.util
import os
import random
import zlib

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "pictures")
spec = importlib.util.spec_from_file_location("pt", os.path.join(HERE, "../../../../tools/picture-test.py"))
pt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pt)


def main():
    os.makedirs(OUT, exist_ok=True)
    rng = random.Random(7)
    rgb, rgba = pt.picture(19, 13), pt.picture(19, 13, True)
    pal = rgb.quantize(16)
    path = lambda name: os.path.join(OUT, name)
    rgb.save(path("rgb.png"))
    rgba.save(path("rgba.png"))
    rgb.save(path("rgb.bmp"))
    rgba.save(path("rgba.bmp"))
    pal.save(path("palette.bmp"))
    pal.save(path("palette.gif"))
    second = pt.picture(19, 13).transpose(Image.Transpose.FLIP_TOP_BOTTOM).quantize(16)
    pal.save(path("two-frames.gif"), save_all=True, append_images=[second], duration=70, loop=0)
    kinds = [("grey1", 1, 0, 0), ("adam7", 8, 2, 1), ("adam7-palette2", 2, 3, 1)]
    for name, depth, colour, adam7 in kinds:
        data = pt.raw_png(19, 13, depth, colour, adam7, rng, palette=rng.randbytes(3 << depth) if colour == 3 else b"")
        with open(path(name + ".png"), "wb") as f:
            f.write(data)
    for kind in ("rle8", "rle4", "565"):
        with open(path(kind + ".bmp"), "wb") as f:
            f.write(pt.raw_bmp(rgb, kind))
    exif = Image.Exif()
    exif[0x0112] = 6
    exif[0x0110] = "Test camera"
    exact = sorted(n for n in os.listdir(OUT) if n.endswith(("png", "bmp", "gif")))
    for sub, name in [(0, "444"), (2, "420")]:
        for progressive in (False, True):
            rgb.save(path(f"{'progressive' if progressive else 'baseline'}-{name}.jpg"), quality=80, subsampling=sub,
                     progressive=progressive)
    rgb.save(path("turned.jpg"), quality=80, exif=exif)
    with open(path("expected.txt"), "w") as f:
        for name in exact:
            px = np.asarray(Image.open(path(name)).convert("RGBA")).copy()
            px[px[..., 3] == 0] = 0
            f.write(f"{name} {px.shape[1]} {px.shape[0]} {zlib.crc32(px.tobytes()):08x}\n")


if __name__ == "__main__":
    main()
