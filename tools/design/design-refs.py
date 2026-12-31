#!/usr/bin/env python3
"""Render the reference images of the approved design.

Reads the design boards of the design page (project/*.dc.html),
renders each with headless Chrome at 1:1 and writes
  <out>/<theme>/<board>.png              the whole board
  <out>/<theme>/<board>--<window>.png    one image per window on the board
  <out>/index.json                       name, theme, size and source rectangle

The OS draws its font on an 8 px (body) and 7 px (small) advance; the boards
use 13 px and 12 px text, so the two sizes are set to 13.333 px and 11.667 px
here to give the same advances.

Needs: Google Chrome or Chromium, the JetBrains Mono font installed, Pillow.
Usage: design-refs.py <project-dir> <out-dir> [--chrome PATH]
"""
import json, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
from PIL import Image

CHROMES = ("google-chrome", "chromium", "chromium-browser",
           "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome")
SECTION = re.compile(r'<section style="position: absolute; left: (-?\d+)px; top: (-?\d+)px; '
                     r'width: (\d+)px; height: (\d+)px;.*?white-space: nowrap; font-size: [\d.]+px; '
                     r'color: [^"]+">([^<]*)</div>', re.S)
ROOT = re.compile(r'<div style="width: (\d+)px; height: (\d+)px; position: relative')

def slug(s):
    return re.sub(r'[^a-z0-9]+', '-', s.lower()).strip('-') or 'window'

def find_chrome(arg):
    for c in ([arg] if arg else []) + list(CHROMES):
        if c and (os.path.exists(c) or subprocess.run(["which", c], capture_output=True).returncode == 0):
            return c
    sys.exit("design-refs: no Chrome found; pass --chrome PATH")

def render(chrome, src, out, fn):
    """Render one board; return its index entries."""
    found = []
    board = fn[:-len(".dc.html")]
    theme = "light" if board.endswith("Light") else "dark"
    html = open(os.path.join(src, fn), encoding="utf-8").read()
    body = html[html.index("</helmet>") + 9:html.index("</x-dc>")]
    body = body.replace("font-size: 13px", "font-size: 13.333px").replace("font-size: 12px", "font-size: 11.667px")
    m = ROOT.search(body)
    w, h = int(m.group(1)), int(m.group(2))
    os.makedirs(os.path.join(out, theme), exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        page = os.path.join(tmp, "b.html")
        open(page, "w", encoding="utf-8").write(
            '<!DOCTYPE html><html><head><meta charset="utf-8"><style>body{margin:0}</style></head><body>'
            + body + "</body></html>")
        png = os.path.join(out, theme, board + ".png")
        subprocess.run([chrome, "--headless=new", "--no-sandbox", "--disable-gpu", "--hide-scrollbars",
                        "--force-device-scale-factor=1", f"--window-size={w},{h}",
                        f"--screenshot={png}", "file://" + page],
                       check=True, capture_output=True, timeout=120)
    img = Image.open(png).convert("RGB")
    if img.size != (w, h):
        img = img.crop((0, 0, w, h)); img.save(png)
    found.append({"name": board, "theme": theme, "w": w, "h": h, "file": f"{theme}/{board}.png"})
    seen = {}
    for x, y, ww, hh, title in SECTION.findall(body):
        x, y, ww, hh = int(x), int(y), int(ww), int(hh)
        s = slug(title); seen[s] = seen.get(s, 0) + 1
        if seen[s] > 1:
            s += f"-{seen[s]}"
        box = (max(x, 0), max(y, 0), min(x + ww, w), min(y + hh, h))
        name = f"{board}--{s}"
        img.crop(box).save(os.path.join(out, theme, name + ".png"))
        found.append({"name": name, "theme": theme, "w": box[2] - box[0], "h": box[3] - box[1],
                      "file": f"{theme}/{name}.png", "board": board, "at": [box[0], box[1]],
                      "title": title})
    return found

def main():
    a = sys.argv[1:]
    chrome = None
    if "--chrome" in a:
        i = a.index("--chrome"); chrome = a[i + 1]; del a[i:i + 2]
    if len(a) != 2:
        sys.exit(__doc__)
    src, out = a
    chrome = find_chrome(chrome)
    boards = sorted(f for f in os.listdir(src) if f.endswith(".dc.html"))
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        index = [e for part in pool.map(lambda f: render(chrome, src, out, f), boards) for e in part]
    json.dump(index, open(os.path.join(out, "index.json"), "w"), indent=1)
    print(f"design-refs: {len(index)} images in {out}")

if __name__ == "__main__":
    main()
