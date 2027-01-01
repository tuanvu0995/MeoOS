"""Box drawing (U+2500-257F) and block elements (U+2580-259F) for a fixed character cell, drawn by code.

    cell(cp, w, h) -> bytes of w * h coverage values (0-255), row by row, or None for another code point

These are not taken from the font: a line must reach the edge of its cell at exactly the pixels where the
line of the next cell starts, or frames drawn with them show gaps. Everything is laid out around the centre of
the cell (w // 2, h // 2). A light line is LIGHT pixels thick, a heavy one twice that, a double line is two
light strokes with a light gap between them. Used by sdk/tools/genfont.py; needs only the standard library.
"""
import math

LIGHT = 2

# Arms of the line characters as (up, right, down, left): 0 none, 1 light, 2 heavy, 3 double
ARMS = {
    0x2500: (0, 1, 0, 1), 0x2501: (0, 2, 0, 2), 0x2502: (1, 0, 1, 0), 0x2503: (2, 0, 2, 0),
    0x250c: (0, 1, 1, 0), 0x250d: (0, 2, 1, 0), 0x250e: (0, 1, 2, 0), 0x250f: (0, 2, 2, 0),
    0x2510: (0, 0, 1, 1), 0x2511: (0, 0, 1, 2), 0x2512: (0, 0, 2, 1), 0x2513: (0, 0, 2, 2),
    0x2514: (1, 1, 0, 0), 0x2515: (1, 2, 0, 0), 0x2516: (2, 1, 0, 0), 0x2517: (2, 2, 0, 0),
    0x2518: (1, 0, 0, 1), 0x2519: (1, 0, 0, 2), 0x251a: (2, 0, 0, 1), 0x251b: (2, 0, 0, 2),
    0x251c: (1, 1, 1, 0), 0x251d: (1, 2, 1, 0), 0x251e: (2, 1, 1, 0), 0x251f: (1, 1, 2, 0),
    0x2520: (2, 1, 2, 0), 0x2521: (2, 2, 1, 0), 0x2522: (1, 2, 2, 0), 0x2523: (2, 2, 2, 0),
    0x2524: (1, 0, 1, 1), 0x2525: (1, 0, 1, 2), 0x2526: (2, 0, 1, 1), 0x2527: (1, 0, 2, 1),
    0x2528: (2, 0, 2, 1), 0x2529: (2, 0, 1, 2), 0x252a: (1, 0, 2, 2), 0x252b: (2, 0, 2, 2),
    0x252c: (0, 1, 1, 1), 0x252d: (0, 1, 1, 2), 0x252e: (0, 2, 1, 1), 0x252f: (0, 2, 1, 2),
    0x2530: (0, 1, 2, 1), 0x2531: (0, 1, 2, 2), 0x2532: (0, 2, 2, 1), 0x2533: (0, 2, 2, 2),
    0x2534: (1, 1, 0, 1), 0x2535: (1, 1, 0, 2), 0x2536: (1, 2, 0, 1), 0x2537: (1, 2, 0, 2),
    0x2538: (2, 1, 0, 1), 0x2539: (2, 1, 0, 2), 0x253a: (2, 2, 0, 1), 0x253b: (2, 2, 0, 2),
    0x253c: (1, 1, 1, 1), 0x253d: (1, 1, 1, 2), 0x253e: (1, 2, 1, 1), 0x253f: (1, 2, 1, 2),
    0x2540: (2, 1, 1, 1), 0x2541: (1, 1, 2, 1), 0x2542: (2, 1, 2, 1), 0x2543: (2, 1, 1, 2),
    0x2544: (2, 2, 1, 1), 0x2545: (1, 1, 2, 2), 0x2546: (1, 2, 2, 1), 0x2547: (2, 2, 1, 2),
    0x2548: (1, 2, 2, 2), 0x2549: (2, 1, 2, 2), 0x254a: (2, 2, 2, 1), 0x254b: (2, 2, 2, 2),
    0x2550: (0, 3, 0, 3), 0x2551: (3, 0, 3, 0),
    0x2552: (0, 3, 1, 0), 0x2553: (0, 1, 3, 0), 0x2554: (0, 3, 3, 0),
    0x2555: (0, 0, 1, 3), 0x2556: (0, 0, 3, 1), 0x2557: (0, 0, 3, 3),
    0x2558: (1, 3, 0, 0), 0x2559: (3, 1, 0, 0), 0x255a: (3, 3, 0, 0),
    0x255b: (1, 0, 0, 3), 0x255c: (3, 0, 0, 1), 0x255d: (3, 0, 0, 3),
    0x255e: (1, 3, 1, 0), 0x255f: (3, 1, 3, 0), 0x2560: (3, 3, 3, 0),
    0x2561: (1, 0, 1, 3), 0x2562: (3, 0, 3, 1), 0x2563: (3, 0, 3, 3),
    0x2564: (0, 3, 1, 3), 0x2565: (0, 1, 3, 1), 0x2566: (0, 3, 3, 3),
    0x2567: (1, 3, 0, 3), 0x2568: (3, 1, 0, 1), 0x2569: (3, 3, 0, 3),
    0x256a: (1, 3, 1, 3), 0x256b: (3, 1, 3, 1), 0x256c: (3, 3, 3, 3),
    0x2574: (0, 0, 0, 1), 0x2575: (1, 0, 0, 0), 0x2576: (0, 1, 0, 0), 0x2577: (0, 0, 1, 0),
    0x2578: (0, 0, 0, 2), 0x2579: (2, 0, 0, 0), 0x257a: (0, 2, 0, 0), 0x257b: (0, 0, 2, 0),
    0x257c: (0, 2, 0, 1), 0x257d: (1, 0, 2, 0), 0x257e: (0, 1, 0, 2), 0x257f: (2, 0, 1, 0),
}
# Dashed lines: (vertical, weight, dashes in one cell)
DASHED = {
    0x2504: (False, 1, 3), 0x2505: (False, 2, 3), 0x2506: (True, 1, 3), 0x2507: (True, 2, 3),
    0x2508: (False, 1, 4), 0x2509: (False, 2, 4), 0x250a: (True, 1, 4), 0x250b: (True, 2, 4),
    0x254c: (False, 1, 2), 0x254d: (False, 2, 2), 0x254e: (True, 1, 2), 0x254f: (True, 2, 2),
}
# Rounded corners: the arms they join, as (down, right) signs of the two arms seen from the centre
ARCS = {0x256d: (1, 1), 0x256e: (1, -1), 0x256f: (-1, -1), 0x2570: (-1, 1)}
# Quadrants: upper left 1, upper right 2, lower left 4, lower right 8
QUADRANTS = {0x2596: 4, 0x2597: 8, 0x2598: 1, 0x2599: 1 | 4 | 8, 0x259a: 1 | 8, 0x259b: 1 | 2 | 4,
             0x259c: 1 | 2 | 8, 0x259d: 2, 0x259e: 2 | 4, 0x259f: 2 | 4 | 8}
SHADES = {0x2591: 64, 0x2592: 128, 0x2593: 191}      # an even tone, so that shaded cells join without a pattern seam


def strokes(weight, c):
    """The pixel ranges, across the line, of a line of the given weight centred on c."""
    t = LIGHT
    if weight == 1:
        return [(c - t // 2, c - t // 2 + t)]
    if weight == 2:
        return [(c - t, c + t)]
    if weight == 3:
        return [(c - t - t // 2, c - t // 2), (c + t // 2, c + t // 2 + t)]
    return []


class Cell:
    def __init__(self, w, h):
        self.w, self.h, self.px = w, h, bytearray(w * h)

    def fill(self, x0, x1, y0, y1, v=255):
        for y in range(max(y0, 0), min(y1, self.h)):
            for x in range(max(x0, 0), min(x1, self.w)):
                self.px[y * self.w + x] = max(self.px[y * self.w + x], v)

    def sample(self, inside, n=4):
        """Coverage from n x n samples per pixel of a shape given as inside(x, y)."""
        for y in range(self.h):
            for x in range(self.w):
                hit = sum(inside(x + (i + 0.5) / n, y + (j + 0.5) / n) for j in range(n) for i in range(n))
                self.px[y * self.w + x] = max(self.px[y * self.w + x], hit * 255 // (n * n))


def lines(c, up, right, down, left):
    """Straight arms from the edges to the centre. A stroke ends at the far side of what crosses it, so corners
    are square and closed; a stroke of a double line that has a double arm on its own side ends at the near
    stroke of that arm, which leaves the inside of a double corner or crossing open."""
    cx, cy = c.w // 2, c.h // 2
    v, h = max(up, down), max(left, right)
    vs, hs = strokes(v, cx), strokes(h, cy)
    vx0, vx1 = (vs[0][0], vs[-1][1]) if vs else (cx, cx)
    hy0, hy1 = (hs[0][0], hs[-1][1]) if hs else (cy, cy)
    for k, (a, b) in enumerate(strokes(up, cx)):
        turn = up == 3 and h == 3 and (left if k == 0 else right)
        c.fill(a, b, 0, hs[0][1] if turn else hy1)
    for k, (a, b) in enumerate(strokes(down, cx)):
        turn = down == 3 and h == 3 and (left if k == 0 else right)
        c.fill(a, b, hs[-1][0] if turn else hy0, c.h)
    for k, (a, b) in enumerate(strokes(left, cy)):
        turn = left == 3 and v == 3 and (up if k == 0 else down)
        c.fill(0, vs[0][1] if turn else vx1, a, b)
    for k, (a, b) in enumerate(strokes(right, cy)):
        turn = right == 3 and v == 3 and (up if k == 0 else down)
        c.fill(vs[-1][0] if turn else vx0, c.w, a, b)


def dashed(c, vertical, weight, n):
    """n dashes along the cell, each followed by a gap, so that the pattern goes on evenly in the next cell."""
    length = c.h if vertical else c.w
    (a, b), = strokes(weight, c.w // 2 if vertical else c.h // 2)
    for i in range(n):
        s, e = i * length // n, (i + 1) * length // n
        gap = max(1, (e - s) // 3)
        if vertical:
            c.fill(a, b, s, e - gap)
        else:
            c.fill(s, e - gap, a, b)


def arc(c, sy, sx):
    """A light corner whose two arms are joined by a quarter circle."""
    cx, cy, half = c.w / 2, c.h / 2, LIGHT / 2
    r = c.w / 2 - 1                                     # radius of the centre line of the stroke
    ox, oy = cx + sx * r, cy + sy * r                   # centre of the circle

    def inside(x, y):
        if (x - ox) * sx <= 0 and (y - oy) * sy <= 0:   # the quadrant of the circle that holds the bend
            return abs(math.hypot(x - ox, y - oy) - r) <= half
        if (y - oy) * sy > 0 and abs(x - cx) <= half:   # the vertical arm, beyond the bend
            return True
        return (x - ox) * sx > 0 and abs(y - cy) <= half

    c.sample(inside)


def diagonal(c, rising, falling):
    """Corner to corner lines; they continue in the cells diagonally next to this one."""
    w, h, half = c.w, c.h, 0.75
    norm = math.hypot(w, h)

    def inside(x, y):
        d1 = abs(h * x + w * y - w * h) / norm          # distance from the line (w, 0) - (0, h)
        d2 = abs(h * x - w * y) / norm                  # and from (0, 0) - (w, h)
        return (rising and d1 <= half) or (falling and d2 <= half)

    c.sample(inside)


def block(c, cp):
    w, h = c.w, c.h
    eighth_h = lambda n: (h * n + 4) // 8               # height of n eighths, rounded
    eighth_w = lambda n: (w * n + 4) // 8
    if cp == 0x2580:
        c.fill(0, w, 0, h // 2)                         # upper half
    elif 0x2581 <= cp <= 0x2588:
        c.fill(0, w, h - eighth_h(cp - 0x2580), h)      # lower one eighth ... full block
    elif 0x2589 <= cp <= 0x258f:
        c.fill(0, eighth_w(0x2590 - cp), 0, h)          # left seven eighths ... left one eighth
    elif cp == 0x2590:
        c.fill(w // 2, w, 0, h)                         # right half
    elif cp in SHADES:
        c.fill(0, w, 0, h, SHADES[cp])
    elif cp == 0x2594:
        c.fill(0, w, 0, eighth_h(1))                    # upper one eighth
    elif cp == 0x2595:
        c.fill(w - eighth_w(1), w, 0, h)                # right one eighth
    else:
        q = QUADRANTS[cp]
        for bit, x0, y0 in ((1, 0, 0), (2, w // 2, 0), (4, 0, h // 2), (8, w // 2, h // 2)):
            if q & bit:
                c.fill(x0, x0 + w // 2 if x0 == 0 else w, y0, y0 + h // 2 if y0 == 0 else h)


def cell(cp, w, h):
    if not 0x2500 <= cp <= 0x259f:
        return None
    c = Cell(w, h)
    if cp in ARMS:
        lines(c, *ARMS[cp])
    elif cp in DASHED:
        dashed(c, *DASHED[cp])
    elif cp in ARCS:
        arc(c, *ARCS[cp])
    elif 0x2571 <= cp <= 0x2573:
        diagonal(c, cp != 0x2572, cp != 0x2571)
    else:
        block(c, cp)
    return bytes(c.px)
