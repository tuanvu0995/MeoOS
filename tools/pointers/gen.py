#!/usr/bin/env python3
"""Draw the pointer shapes: the SVG files beside this script into gui/cursor_art.c.

usage: python3 tools/pointers/gen.py

Needs rsvg-convert (librsvg) on the development computer. The C file it writes is committed, so building the
system needs neither. Every SVG is drawn on a 24 x 24 grid with its hot spot in the first comment; a soft
shadow is added here. Run it after changing a drawing and commit both."""
import math
import os
import re
import struct
import subprocess
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, '..', '..', 'gui', 'cursor_art.c')

# file name and enum name (sdk/include/win.h), in the order of the enum
SHAPES = [('arrow', 'DEFAULT'), ('text', 'TEXT'), ('text-vertical', 'TEXT_VERTICAL'), ('link', 'LINK'),
          ('context-menu', 'CONTEXT_MENU'), ('help', 'HELP'), ('progress', 'PROGRESS'), ('busy', 'BUSY'),
          ('cell', 'CELL'), ('crosshair', 'CROSSHAIR'), ('alias', 'ALIAS'), ('copy', 'COPY'), ('move', 'MOVE'),
          ('not-allowed', 'NOT_ALLOWED'), ('remove', 'REMOVE'), ('grab', 'GRAB'), ('grabbing', 'GRABBING'),
          ('zoom-in', 'ZOOM_IN'), ('zoom-out', 'ZOOM_OUT'), ('camera', 'CAMERA'),
          ('resize-column', 'RESIZE_COLUMN'), ('resize-row', 'RESIZE_ROW'), ('resize-e', 'RESIZE_E'),
          ('resize-ew', 'RESIZE_EW'), ('resize-ns', 'RESIZE_NS'), ('resize-nesw', 'RESIZE_NESW'),
          ('resize-nwse', 'RESIZE_NWSE')]
SPINNING = ('progress', 'busy')
SPIN_FRAMES = 12            # CURSOR_SPIN_FRAMES in gui/cursor_anim.h
LARGE_SCALE = 2.8           # CURSOR_LARGE_PERCENT in gui/cursor_anim.h
MARGIN = 4                  # pixels around the grid, room for the shadow
SHADOW_ALPHA, SHADOW_DOWN, SHADOW_SIGMA = 0.35, 1, 0.75     # pixels at scale 1
CURSOR_MAX = 64


def decode_png(data):
    """RGBA rows of an 8-bit, non-interlaced PNG, which is what rsvg-convert writes."""
    assert data[:8] == b'\x89PNG\r\n\x1a\n'
    at, idat = 8, b''
    while at < len(data):
        n, kind = struct.unpack('>I4s', data[at:at + 8])
        body = data[at + 8:at + 8 + n]
        if kind == b'IHDR':
            w, h, depth, color, _, _, interlace = struct.unpack('>IIBBBBB', body)
            assert (depth, color, interlace) == (8, 6, 0), 'not an 8-bit RGBA PNG'
        elif kind == b'IDAT':
            idat += body
        at += 12 + n
    raw, rows, prev = zlib.decompress(idat), [], bytearray(w * 4)
    for y in range(h):
        kind = raw[y * (w * 4 + 1)]
        line = bytearray(raw[y * (w * 4 + 1) + 1:(y + 1) * (w * 4 + 1)])
        for i in range(w * 4):
            a = line[i - 4] if i >= 4 else 0
            b = prev[i]
            c = prev[i - 4] if i >= 4 else 0
            if kind == 1:
                line[i] = (line[i] + a) & 255
            elif kind == 2:
                line[i] = (line[i] + b) & 255
            elif kind == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif kind == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append([tuple(line[x * 4:x * 4 + 4]) for x in range(w)])
        prev = line
    return rows


def render(body, scale):
    side = math.ceil(24 * scale) + 2 * MARGIN
    svg = ('<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d"><g transform="translate(%d,%d) '
           'scale(%g)">%s</g></svg>' % (side, side, MARGIN, MARGIN, scale, body))
    png = subprocess.run(['rsvg-convert', '-f', 'png'], input=svg.encode(), capture_output=True, check=True).stdout
    return decode_png(png)


def shadowed(img, scale):
    """The picture over its shadow: black, moved down and blurred."""
    side = len(img)
    down, sigma = round(SHADOW_DOWN * scale), SHADOW_SIGMA * scale
    reach = math.ceil(2 * sigma)
    kernel = [math.exp(-i * i / (2 * sigma * sigma)) for i in range(-reach, reach + 1)]
    kernel = [k / sum(kernel) for k in kernel]

    def at(rows, x, y):
        return rows[y][x] if 0 <= x < side and 0 <= y < side else 0.0

    moved = [[img[y - down][x][3] / 255 if y >= down else 0.0 for x in range(side)] for y in range(side)]
    across = [[sum(k * at(moved, x + i - reach, y) for i, k in enumerate(kernel)) for x in range(side)]
              for y in range(side)]
    blur = [[sum(k * at(across, x, y + i - reach) for i, k in enumerate(kernel)) for x in range(side)]
            for y in range(side)]
    out = []
    for y in range(side):
        row = []
        for x in range(side):
            r, g, b, a = img[y][x]
            top, under = a / 255, SHADOW_ALPHA * blur[y][x]
            alpha = top + under * (1 - top)
            if round(alpha * 255) == 0:
                row.append(0)
                continue
            r, g, b = (min(255, round(c * top / alpha)) for c in (r, g, b))     # the shadow is black
            row.append(round(alpha * 255) << 24 | r << 16 | g << 8 | b)
        out.append(row)
    return out


def draw(name, scale=1.0):
    """(w, h, hot_x, hot_y, [frame pixels]) of a shape, all frames cut to the same box."""
    with open(os.path.join(HERE, name + '.svg'), encoding='utf-8') as f:
        text = f.read()
    hot = [float(v) for v in re.search(r'<!-- hotspot ([\d.]+) ([\d.]+) -->', text).groups()]
    body = re.search(r'<svg[^>]*>(.*)</svg>', text, re.S).group(1)
    frames = []
    for i in range(SPIN_FRAMES if name in SPINNING else 1):
        turned = body.replace('rotate(0 ', 'rotate(%d ' % (i * 360 // SPIN_FRAMES)) if name in SPINNING else body
        frames.append(shadowed(render(turned, scale), scale))
    side = len(frames[0])
    xs = [x for f in frames for y in range(side) for x in range(side) if f[y][x] >> 24]
    ys = [y for f in frames for y in range(side) for x in range(side) if f[y][x] >> 24]
    x0, y0, w, h = min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1
    assert w <= CURSOR_MAX and h <= CURSOR_MAX, '%s is %dx%d' % (name, w, h)
    hx, hy = int(MARGIN + hot[0] * scale) - x0, int(MARGIN + hot[1] * scale) - y0
    assert 0 <= hx < w and 0 <= hy < h, '%s: hot spot outside the picture' % name
    return w, h, hx, hy, [[f[y][x] for y in range(y0, y0 + h) for x in range(x0, x0 + w)] for f in frames]


def array(name, frames):
    px = [p for f in frames for p in f]
    lines = ['    ' + ' '.join('0x%08X,' % p if p else '0,' for p in px[i:i + 12]) for i in range(0, len(px), 12)]
    return 'static const uint32_t %s[] = {\n%s\n};\n' % (name, '\n'.join(lines))


def main():
    arrays, rows, total = [], [], 0
    for name, enum in SHAPES:
        w, h, hx, hy, frames = draw(name)
        symbol = 'px_' + name.replace('-', '_')
        arrays.append(array(symbol, frames))
        rows.append('    [WIN_CURSOR_%s] = { %d, %d, %d, %d, %d, %s },' % (enum, w, h, hx, hy, len(frames), symbol))
        total += 4 * w * h * len(frames)
    w, h, hx, hy, frames = draw('arrow', LARGE_SCALE)
    arrays.append(array('px_large', frames))
    total += 4 * w * h
    with open(OUT, 'w', encoding='utf-8') as f:
        f.write('/* Generated by tools/pointers/gen.py from the drawings beside it. Do not edit.\n'
                ' * %d bytes of pixels. */\n#include "cursor_art.h"\n\n' % total)
        f.write('\n'.join(arrays))
        f.write('\nconst struct cursor_art cursor_arts[WIN_CURSOR_COUNT] = {\n%s\n};\n' % '\n'.join(rows))
        f.write('\nconst struct cursor_art cursor_art_large = { %d, %d, %d, %d, 1, px_large };\n' % (w, h, hx, hy))
    print('%s: %d bytes of pixels, large arrow %dx%d' % (os.path.relpath(OUT), total, w, h))
    return 0


if __name__ == '__main__':
    sys.exit(main())
