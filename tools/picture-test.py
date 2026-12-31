#!/usr/bin/env python3
"""Compare the picture decoders of rust/c3pixel with Pillow.

Makes a few hundred files with Pillow (JPEG, PNG, BMP, GIF in every kind it can write, odd sizes included),
decodes them with the crate's example `pic2raw`, and compares the pixels. Lossless formats must be equal;
JPEG may differ a little, because the standard leaves rounding open.

Needs Python 3 with Pillow and numpy, and cargo. Host only; run it after changing a decoder:

    python3 tools/picture-test.py
"""

import io
import os
import random
import struct
import subprocess
import sys
import tempfile
import zlib
import hostsdk  # noqa: F401  (SDKROOT on macOS)

import numpy as np
from PIL import Image, ImageOps, JpegImagePlugin

CRATE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "rust", "c3pixel")
SIZES = [(1, 1), (7, 5), (8, 8), (17, 16), (33, 47), (100, 61), (257, 130)]
# Largest mean difference per channel for JPEG. Files with colour at a lower resolution are compared by
# brightness only: Pillow smooths the colour, c3pixel repeats it.
# At a smaller size, libjpeg leaves out some frequencies and differs more beside hard edges.
JPEG_MEAN, JPEG_MEAN_SMALL = 1.2, 2.0


def picture(w, h, alpha=False):
    """Smooth colours with a few hard edges, and noise-free so that JPEG keeps it close."""
    y, x = np.mgrid[0:h, 0:w]
    ch = [x * 255 // max(w - 1, 1), y * 255 // max(h - 1, 1), (x + y) * 255 // max(w + h - 2, 1)]
    ch[0] = np.where((x - w // 2) ** 2 + (y - h // 2) ** 2 < (min(w, h) // 4) ** 2, 230, ch[0])
    if alpha:
        ch.append(255 - (x * 7 + y * 3) % 256)
    return Image.fromarray(np.stack(ch, -1).astype(np.uint8), "RGBA" if alpha else "RGB")


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def raw_png(w, h, depth, colour, adam7, rng, trns=b"", palette=b""):
    """A PNG of random samples, for the kinds Pillow does not write: every depth, filter and Adam7."""
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour]
    passes = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]
    body = bytearray()
    for x0, y0, dx, dy in passes if adam7 else [(0, 0, 1, 1)]:
        pw, ph = (w - x0 + dx - 1) // dx, (h - y0 + dy - 1) // dy
        if pw <= 0 or ph <= 0:
            continue
        for _ in range(ph):
            body.append(rng.randrange(5))
            body += rng.randbytes((pw * channels * depth + 7) // 8)
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, depth, colour, 0, 0, adam7))
    if palette:
        out += chunk(b"PLTE", palette)
    if trns:
        out += chunk(b"tRNS", trns)
    packed = zlib.compress(bytes(body))
    cut = len(packed) // 2  # two IDAT chunks
    return out + chunk(b"IDAT", packed[:cut]) + chunk(b"IDAT", packed[cut:]) + chunk(b"IEND", b"")


def quantised(im, kind):
    """The picture that a run-length coded BMP is made from, and therefore what decoding it must give."""
    return im.quantize(200 if kind == "rle8" else 16)


def raw_bmp(im, kind):
    """The BMP kinds Pillow reads but does not write: run-length coded, 16-bit, top row first."""
    w, h = im.size
    palette, masks, flip = b"", b"", False
    if kind in ("rle8", "rle4"):
        im = quantised(im, kind)
        depth, method = (8, 1) if kind == "rle8" else (4, 2)
        palette = b"".join(bytes([b, g, r, 0]) for r, g, b in zip(*[iter(im.getpalette())] * 3))
        body = bytearray()
        for row in np.asarray(im)[::-1]:
            x = 0
            while x < w:
                run = 1
                while x + run < w and run < 255 and row[x + run] == row[x]:
                    run += 1
                if run == 1 and w - x >= 5:  # five pixels as they are, padded to a 16-bit boundary
                    v = [int(i) for i in row[x:x + 5]]
                    five = v + [0] if depth == 8 else [v[0] << 4 | v[1], v[2] << 4 | v[3], v[4] << 4, 0]
                    body += bytes([0, 5] + five)
                    x += 5
                else:
                    body += bytes([run, int(row[x]) * (1 if depth == 8 else 17)])
                    x += run
            body += b"\0\0"
        body += b"\0\1"
    else:
        depth, method = 16, 3 if kind == "565" else 0
        a = np.asarray(im).astype(int)
        r, g, b = a[..., 0] >> 3, a[..., 1], a[..., 2] >> 3
        v = r << 11 | g >> 2 << 5 | b if kind == "565" else r << 10 | g >> 3 << 5 | b
        flip = kind == "555-down"
        rows = v if flip else v[::-1]
        body = b"".join(row.astype("<u2").tobytes() + bytes(w % 2 * 2) for row in rows)
        if method == 3:
            masks = struct.pack("<III", 0xF800, 0x07E0, 0x001F)
    at = 14 + 40 + len(masks) + len(palette)
    height, colours = -h if flip else h, len(palette) // 4
    info = struct.pack("<IiiHHIIiiII", 40, w, height, 1, depth, method, len(body), 0, 0, colours, 0)
    return b"BM" + struct.pack("<IHHI", at + len(body), 0, 0, at) + info + masks + palette + bytes(body)


def make(folder):
    """Yield (path, exact, source) for every file; source is None where Pillow's reading is the reference."""
    rng = random.Random(1)
    n = 0

    def put(data, ext, exact, source=None):
        nonlocal n
        n += 1
        path = os.path.join(folder, f"{n:04}.{ext}")
        with open(path, "wb") as f:
            f.write(data)
        return path, exact, source

    def save(im, ext, exact, **kw):
        b = io.BytesIO()
        im.save(b, {"jpg": "JPEG"}.get(ext, ext.upper()), **kw)
        return put(b.getvalue(), ext, exact)

    for w, h in SIZES:
        rgb, rgba = picture(w, h), picture(w, h, True)
        kinds = [rgb, rgb.convert("L"), rgb.convert("1"), rgb.quantize(16), rgb.quantize(200)]
        for im in kinds + [rgba, rgba.convert("LA")]:
            yield save(im, "png", True)
        for im in kinds:
            yield save(im, "bmp", True)
        yield save(rgba, "bmp", True)
        for kind in ("rle8", "rle4", "555", "565", "555-down"):
            # Pillow (seen in 11.3) drops a pixel of an odd-length literal run in RLE4, so run-length files are
            # compared with the picture they were made from, not with what Pillow reads back.
            source = quantised(rgb, kind) if kind.startswith("rle") else None
            yield put(raw_bmp(rgb, kind), "bmp", True, source)
        for im in kinds[1:]:
            yield save(im, "gif", True)
        yield save(rgb.quantize(8), "gif", True, transparency=3)
        for colour, depths in {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}.items():
            for depth in depths:
                for adam7 in (0, 1):
                    pal = rng.randbytes(3 << depth) if colour == 3 else b""
                    yield put(raw_png(w, h, depth, colour, adam7, rng, palette=pal), "png", depth < 16)
        yield put(raw_png(w, h, 8, 3, 0, rng, rng.randbytes(90), rng.randbytes(768)), "png", True)
        for progressive in (False, True):
            for q in (30, 90):
                for sub in (0, 1, 2):
                    yield save(rgb, "jpg", False, quality=q, subsampling=sub, progressive=progressive)
                yield save(rgb.convert("L"), "jpg", False, quality=q, progressive=progressive)
            yield save(rgb, "jpg", False, quality=95, progressive=progressive, restart_marker_blocks=2)
            yield save(rgb, "jpg", False, quality=95, progressive=progressive, keep_rgb=True)
        for turn in range(1, 9):
            exif = Image.Exif()
            exif[0x0112] = turn
            yield save(rgb, "jpg", False, quality=95, subsampling=0, exif=exif)


def ours(path):
    with open(path + ".raw", "rb") as f:
        w, h, alpha = struct.unpack("<III", f.read(12))
        px = np.frombuffer(f.read(), "<u4").reshape(h, w)
    return np.stack([px >> 16 & 255, px >> 8 & 255, px & 255, px >> 24 if alpha else px * 0 + 255], -1).astype(int)


def theirs(path, shrink):
    im = Image.open(path)
    if im.mode.startswith("I"):  # 16-bit grey: keep the high byte
        a = np.asarray(im).astype(int) >> 8
        return np.stack([a, a, a, a * 0 + 255], -1)
    if shrink > 1:
        im.draft(im.mode, (im.width // shrink, im.height // shrink))  # libjpeg's own smaller sizes
    im = ImageOps.exif_transpose(im)
    return np.asarray(im.convert("RGBA")).astype(int)


def main():
    subprocess.run(["cargo", "build", "--release", "--example", "pic2raw"], cwd=CRATE, check=True)
    tool = os.path.join(CRATE, "target", "release", "examples", "pic2raw")
    bad = 0
    worst = {1: 0, 2: 0, 4: 0, 8: 0}
    with tempfile.TemporaryDirectory() as folder:
        files = list(make(folder))
        for shrink in worst:
            paths = [p for p, _, _ in files if shrink == 1 or p.endswith("jpg")]
            out = subprocess.run([tool, str(shrink)] + paths, capture_output=True, text=True, check=True).stdout
            failed = [line for line in out.splitlines() if not line.startswith("ok ")]
            bad += len(failed)
            print("\n".join(failed), end="")
            for path, exact, source in files:
                if path not in paths or any(path in f for f in failed):
                    continue
                if min(Image.open(path).size) < 16 * (shrink - 1):
                    continue
                a = ours(path)
                b = theirs(path, shrink) if source is None else np.asarray(source.convert("RGBA")).astype(int)
                if a.shape != b.shape:
                    print(f"{path} 1/{shrink}: size {a.shape}, Pillow {b.shape}")
                    bad += 1
                    continue
                seen = (a[..., 3:] > 0) | (b[..., 3:] > 0)  # the colour of an invisible pixel is anything
                diff = np.abs(a - b) * seen
                # 16-bit samples: Pillow and c3pixel round differently.
                if exact and diff.any() or not exact and path.endswith("png") and diff.max() > 1:
                    im = Image.open(path)
                    print(f"{path}: {im.mode} {im.size} {im.info.keys()} differs by up to {diff.max()}")
                    bad += 1
                elif path.endswith("jpg"):
                    if JpegImagePlugin.get_sampling(Image.open(path)) > 0:
                        diff = np.abs((a - b)[..., :3] @ [0.299, 0.587, 0.114])
                    worst[shrink] = max(worst[shrink], diff.mean())
                    if diff.mean() > (JPEG_MEAN if shrink == 1 else JPEG_MEAN_SMALL):
                        print(f"{path} 1/{shrink}: mean difference {diff.mean():.2f} {b.shape}")
                        bad += 1
        print(f"{len(files)} files, {bad} problems; largest JPEG mean difference per size: "
              + ", ".join(f"1/{s} {v:.2f}" for s, v in worst.items()))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
