#!/usr/bin/env python3
"""Compare a screenshot of the OS with a reference image of the design.

  design-check.py REF.png SHOT.png [--at X,Y] [--ignore X,Y,W,H]... [--out DIFF.png]

REF is an image written by tools/design/design-refs.py. SHOT is a QEMU screenshot;
--at gives the top left corner of the checked part inside SHOT (default 0,0), and
the part must have the size of REF. --ignore (in REF coordinates) leaves out an
area whose content is not fixed, such as a clock.

Two kinds of pixels are judged differently:
  exact  pixels in a straight run of at least 24 px of one colour in the
         reference: areas, borders, separators, bars. They must have the same
         colour in the screenshot (each channel within 2).
  soft   text, icons, curves and the pixels touching them. Browsers and the OS
         smooth these differently, so they are compared in 16 x 16 cells: the
         cell must fit best at its own place (not 1 px to any side), and its
         remaining difference must be small.

Result: PASS when no exact pixel and no soft cell differs.
Exit code 0 = PASS, 1 = FAIL, 2 = wrong use or sizes. A failed check prints the
rectangles that differ and, with --out, writes the screenshot part with the
differing pixels in red.
"""
import sys
import numpy as np
from PIL import Image, ImageFilter

TOL, RUN, CELL = 2, 24, 16
CELL_DIFF = 0.45   # largest difference of a soft cell, as a share of its contrast
SHIFT_GAIN = 0.80  # a neighbour position this much better means the cell is shifted
INK, INK_DIFF = 48, 0.15  # text colour: size of the compared area, allowed difference

def runs(img, axis):
    """Length of the one-colour run each pixel belongs to, along one axis."""
    a = img if axis == 1 else img.transpose(1, 0, 2)
    h, w = a.shape[:2]
    out = np.zeros((h, w), int)
    for y in range(h):
        cut = np.nonzero((a[y, 1:] != a[y, :-1]).any(1))[0] + 1
        edges = np.concatenate(([0], cut, [w]))
        out[y] = np.repeat(np.diff(edges), np.diff(edges))
    return out if axis == 1 else out.T

def grow(mask, r):
    img = Image.fromarray((mask * 255).astype(np.uint8))
    return np.asarray(img.filter(ImageFilter.MaxFilter(2 * r + 1))) > 0

def main():
    a = sys.argv[1:]
    at, ignore, out = (0, 0), [], None
    try:
        while "--at" in a:
            i = a.index("--at"); at = tuple(int(v) for v in a[i + 1].split(",")); del a[i:i + 2]
        while "--ignore" in a:
            i = a.index("--ignore"); ignore.append(tuple(int(v) for v in a[i + 1].split(","))); del a[i:i + 2]
        if "--out" in a:
            i = a.index("--out"); out = a[i + 1]; del a[i:i + 2]
        ref_path, shot_path = a
    except (ValueError, IndexError):
        print(__doc__); return 2
    ref = np.asarray(Image.open(ref_path).convert("RGB")).astype(np.int16)
    shot_img = Image.open(shot_path).convert("RGB")
    h, w = ref.shape[:2]
    if at[0] + w > shot_img.width or at[1] + h > shot_img.height:
        print(f"design-check: {shot_path} is {shot_img.width}x{shot_img.height}; "
              f"a {w}x{h} part at {at[0]},{at[1]} does not fit"); return 2
    shot = np.asarray(shot_img.crop((at[0], at[1], at[0] + w, at[1] + h))).astype(np.int16)

    soft = grow(np.maximum(runs(ref, 0), runs(ref, 1)) < RUN, 1)
    keep = np.ones((h, w), bool)
    for x, y, ww, hh in ignore:
        keep[y:y + hh, x:x + ww] = False
    bad = ~soft & keep & (np.abs(shot - ref).max(2) > TOL)
    n_exact = int(bad.sum())

    pad = np.pad(shot, ((1, 1), (1, 1), (0, 0)), mode="edge")
    diff = {(dx, dy): np.abs(pad[1 + dy:1 + dy + h, 1 + dx:1 + dx + w] - ref).sum(2)
            for dy in (-1, 0, 1) for dx in (-1, 0, 1)}
    n_soft = n_cells = n_ink = 0
    for y in range(0, h, CELL):
        for x in range(0, w, CELL):
            box = (slice(y, y + CELL), slice(x, x + CELL))
            m = soft[box] & keep[box]
            if m.sum() < 8:
                continue
            n_cells += 1
            px = ref[box][m]
            back = np.median(ref[box].reshape(-1, 3), axis=0)
            contrast = max(float(np.abs(px - back).sum()), 60.0 * 4)
            here = float(diff[0, 0][box][m].sum())
            best = min(float(d[box][m].sum()) for k, d in diff.items() if k != (0, 0))
            if here > CELL_DIFF * contrast or (here > 0.15 * contrast and best < SHIFT_GAIN * here):
                bad[box] |= m
                n_soft += 1
    # Smoothing spreads the colour of a glyph but keeps its sum, so the summed
    # difference from the background tells a wrong text colour or weight.
    for y in range(0, h, INK):
        for x in range(0, w, INK):
            box = (slice(y, y + INK), slice(x, x + INK))
            m = soft[box] & keep[box]
            if m.sum() < 60:
                continue
            back = np.median(ref[box].reshape(-1, 3), axis=0)
            want, got = (ref[box][m] - back).sum(0), (shot[box][m] - back).sum(0)
            size = float(np.abs(ref[box][m] - back).sum())
            if size > 6000 and float(np.abs(want - got).sum()) > INK_DIFF * size:
                bad[box] |= m
                n_ink += 1
    ok = not bad.any()
    print(f"{'PASS' if ok else 'FAIL'}  {ref_path}  exact pixels differing: {n_exact}"
          f"  soft cells differing: {n_soft} of {n_cells}  text colour areas differing: {n_ink}")
    if not ok:
        cells = sorted({(int(y) // CELL, int(x) // CELL) for y, x in zip(*np.nonzero(bad))})
        for cy, cx in cells[:40]:
            y, x = cy * CELL, cx * CELL
            r, s = ref[y, x], shot[y, x]
            print(f"  differs near x={x} y={y}: design #{r[0]:02X}{r[1]:02X}{r[2]:02X}"
                  f"  screen #{s[0]:02X}{s[1]:02X}{s[2]:02X}")
        if len(cells) > 40:
            print(f"  ... and {len(cells) - 40} more areas")
        if out:
            o = shot.astype(np.uint8).copy(); o[bad] = (255, 0, 0)
            Image.fromarray(o).save(out)
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main())
