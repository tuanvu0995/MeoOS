#!/usr/bin/env python3
"""Render the system icons in drawings.py to PNG strips. Run it only after a drawing changes, and commit the result.

  render.py OUTPUT_DIR        writes <id>.png for each app, item-<kind>.png for files and folders, and letters.png

Needs Chrome or Chromium and the JetBrains Mono font. The build does not need them: it reads the PNG files.
A strip is 216x96 px: 16, 24, 32, 48 and 96 px side by side. letters.png holds the first letters for apps without an
icon: one row for each size, 36 cells (A-Z, 0-9), white on transparent. A cell covers the tile from 1/4 to 3/4 across and from 1/4 to 7/8 down.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import drawings
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
from c3icon import SIZES, STRIP, read_png, write_png      # noqa: E402

ALIASES = ('System Settings', 'Updates')            # other names for the same picture
LETTERS = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'


def shoot(html, width, height):
    browser = next((b for b in map(shutil.which, ('google-chrome', 'chromium', 'chromium-browser')) if b), None)
    if browser is None:
        sys.exit('render.py: Chrome or Chromium not found')
    with tempfile.TemporaryDirectory() as tmp:
        page, shot = Path(tmp, 'page.html'), Path(tmp, 'shot.png')
        page.write_text('<meta charset="utf-8"><body style="margin: 0">' + html)
        subprocess.run([browser, '--headless', '--no-sandbox', '--disable-gpu', '--hide-scrollbars', '--force-device-scale-factor=1',
                        '--default-background-color=00000000', f'--window-size={width},{height}', f'--screenshot={shot}', page.as_uri()],
                       check=True, capture_output=True, timeout=120)
        return read_png(shot)[2]


def at(x, y, svg):
    return f'<div style="position: absolute; left: {x}px; top: {y}px">{svg}</div>'


def main(out):
    out.mkdir(parents=True, exist_ok=True)
    icons = {n.lower().replace(' ', ''): (drawings.app, n) for n in drawings.APPS if n not in ALIASES}
    icons |= {f'item-{k}': (drawings.item, k) for k in drawings.FILES}
    names, height = list(icons), STRIP[1]
    for first in range(0, len(names), 40):              # a picture may be 4096 px high at most
        part, html = names[first:first + 40], ''
        for row, (draw, name) in enumerate(icons[n] for n in part):
            for i, s in enumerate(SIZES):
                html += at(sum(SIZES[:i]), row * height, draw(name, s))
        rows = shoot(html, STRIP[0], len(part) * height)
        for row, name in enumerate(part):
            write_png(out / f'{name}.png', rows[row * height:(row + 1) * height])

    html, top, places = '', 0, []
    for s in SIZES:
        for i, c in enumerate(LETTERS):
            html += at(i * s, top, drawings.letter_glyph(c, s))
        places.append((s, top))
        top += s
    rows, sheet, width = shoot(html, len(LETTERS) * max(SIZES), top), [], len(LETTERS) * max(SIZES) // 2
    for s, y in places:
        for line in rows[y + s // 4:y + s * 7 // 8]:
            cells = [p for i in range(len(LETTERS)) for p in line[i * s + s // 4:i * s + s * 3 // 4]]
            sheet.append(cells + [(0, 0, 0, 0)] * (width - len(cells)))
    write_png(out / 'letters.png', sheet)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(Path(sys.argv[1]))
