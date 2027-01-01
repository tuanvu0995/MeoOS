/* Places for window pictures (winlayers.h). A new picture goes to the origin, or right of or below another one:
 * the first such position that is free. With a dozen windows this is a few thousand comparisons, and there is no
 * free list that could fragment. winlayers_blend() is the shader's arithmetic (tools/venus/composer.comp) for the
 * CPU: any change to one is made to both. */
#include "winlayers.h"
#include <stddef.h>

static struct winlayer places[WINLAYERS_MAX];
static int room_w, room_h;

void winlayers_reset(int w, int h)
{
    room_w = w;
    room_h = h;
    for (int i = 0; i < WINLAYERS_MAX; i++) places[i] = (struct winlayer){ 0 };
}

struct winlayer *winlayers_at(int i) { return places[i].id ? &places[i] : NULL; }

struct winlayer *winlayers_find(int id)
{
    for (int i = 0; i < WINLAYERS_MAX; i++)
        if (id && places[i].id == id) return &places[i];
    return NULL;
}

void winlayers_drop(int id)
{
    struct winlayer *p = winlayers_find(id);
    if (p) *p = (struct winlayer){ 0 };
}

static bool is_free(int x, int y, int w, int h)
{
    if (w > room_w - x || h > room_h - y) return false;
    for (int i = 0; i < WINLAYERS_MAX; i++) {
        const struct winlayer *o = &places[i];
        if (o->id && x < o->x + o->w && o->x < x + w && y < o->y + o->h && o->y < y + h) return false;
    }
    return true;
}

struct winlayer *winlayers_place(int id, int w, int h)
{
    struct winlayer *p = winlayers_find(id);
    if (p && p->w == w && p->h == h) return p;
    winlayers_drop(id);
    if (!id || w <= 0 || h <= 0) return NULL;
    struct winlayer *entry = NULL;
    for (int i = 0; i < WINLAYERS_MAX && !entry; i++)
        if (!places[i].id) entry = &places[i];
    if (!entry) return NULL;
    for (int c = 0; c < 1 + 2 * WINLAYERS_MAX; c++) {
        int x = 0, y = 0;
        if (c) {
            const struct winlayer *o = &places[(c - 1) / 2];
            if (!o->id) continue;
            x = (c & 1) ? o->x + o->w : o->x;
            y = (c & 1) ? o->y : o->y + o->h;
        }
        if (!is_free(x, y, w, h)) continue;
        *entry = (struct winlayer){ .id = id, .x = x, .y = y, .w = w, .h = h };
        return entry;
    }
    return NULL;
}

bool winlayers_pack(const struct winlayer *want, int n, int w, int h)
{
    winlayers_reset(w, h);
    if (n > WINLAYERS_MAX) return false;
    const struct winlayer *tall[WINLAYERS_MAX];
    for (int i = 0, k; i < n; i++) {
        for (k = i; k > 0 && tall[k - 1]->h < want[i].h; k--) tall[k] = tall[k - 1];
        tall[k] = &want[i];
    }
    for (int i = 0; i < n; i++)
        if (!winlayers_place(tall[i]->id, tall[i]->w, tall[i]->h)) return false;
    return true;
}

bool winlayers_fits(const struct winlayer *want, int n, int w, int h)
{
    static struct winlayer kept[WINLAYERS_MAX];     /* one caller: the display server, with its lock */
    int kept_w = room_w, kept_h = room_h;
    for (int i = 0; i < WINLAYERS_MAX; i++) kept[i] = places[i];
    bool fit = winlayers_pack(want, n, w, h);
    for (int i = 0; i < WINLAYERS_MAX; i++) places[i] = kept[i];
    room_w = kept_w;
    room_h = kept_h;
    return fit;
}

/* Where the pixels of one row or column are read: floor((2 * i + 1) * from * 128 / to) - 128 in 1/256 pixels, for
 * i, i + 1, ... by additions, because a division per pixel is most of the work of a large window */
struct walk { uint32_t at, rest, step, step_rest, to, last; };

static struct walk walk_from(uint32_t i, uint32_t from, uint32_t to)
{
    uint64_t v = (uint64_t)(2 * i + 1) * from * 128u;
    return (struct walk){ (uint32_t)(v / to), (uint32_t)(v % to), from * 256u / to, from * 256u % to, to, from - 1 };
}

/* The pixel before the place, the one after it, and the weight of the second (0 to 255) */
static inline uint32_t walk_next(struct walk *k, uint32_t *p, uint32_t *q)
{
    uint32_t f = k->at < 128 ? 0 : k->at - 128;
    *p = f >> 8 > k->last ? k->last : f >> 8;
    *q = *p + 1 > k->last ? k->last : *p + 1;
    k->at += k->step;
    k->rest += k->step_rest;
    if (k->rest >= k->to) k->rest -= k->to, k->at++;
    return f & 255;
}

/* A piece of a source row stretched across, in 1/256 of a level: red and blue in the halves of 'rb', green in 'g'.
 * Two rows of it lie on the stack, so the window is drawn in columns of PIECE pixels. */
#define PIECE 64
struct piece { int row; uint64_t rb[PIECE]; uint32_t g[PIECE]; };

static void piece_fill(struct piece *o, const uint32_t *src, int sw, int row, struct walk k, int n)
{
    const uint32_t *line = &src[(size_t)row * (size_t)sw];
    o->row = row;
    for (int i = 0; i < n; i++) {
        uint32_t p, q, wx = walk_next(&k, &p, &q), vx = 256 - wx, a = line[p], b = line[q];
        uint32_t rb = (a & 0xff00ff) * vx + (b & 0xff00ff) * wx;
        o->rb[i] = (uint64_t)(rb >> 16) << 32 | (rb & 0xffff);
        o->g[i] = (a >> 8 & 255) * vx + (b >> 8 & 255) * wx;
    }
}

/* Between two such rows, rounded once at the end as the shader does */
static inline uint32_t between(const struct piece *up, const struct piece *low, int i, uint32_t wy)
{
    uint64_t rb = up->rb[i] * (256 - wy) + low->rb[i] * wy + 0x800000008000ull;
    uint32_t g = up->g[i] * (256 - wy) + low->g[i] * wy + 32768;
    return ((uint32_t)(rb >> 32) & 0xff0000) | (g >> 8 & 0xff00) | ((uint32_t)rb >> 16);
}

static int coverage(int i, int j, int radius)       /* i, j: from the nearer side and top or bottom */
{
    if (i >= radius || j >= radius) return 255;
    int yy = (radius - 1 - j) * 16 + 8, rr = radius * 16, root = 0;
    for (int bit = 1 << 15; bit; bit >>= 1)
        if (rr * rr > yy * yy && (int64_t)(root + bit) * (root + bit) <= rr * rr - yy * yy) root += bit;
    int c = i * 16 + 8 - (rr - root) + 8;
    return c <= 0 ? 0 : c >= 16 ? 255 : c * 255 / 16;
}

void winlayers_blend(uint32_t *dst, int stride, const int clip[4], const uint32_t *src, int sw, int sh,
                     int x, int y, int w, int h, int opacity, int radius)
{
    if (w <= 0 || h <= 0 || sw <= 0 || sh <= 0 || opacity <= 0) return;
    int x0 = x > clip[0] ? x : clip[0], y0 = y > clip[1] ? y : clip[1];
    int x1 = x + w < clip[2] ? x + w : clip[2], y1 = y + h < clip[3] ? y + h : clip[3];
    if (x0 >= x1 || y0 >= y1) return;
    const bool same = sw == w && sh == h;
    const uint32_t full = opacity > 255 ? 255u : (uint32_t)opacity;
    for (int left = x0; left < x1; left += PIECE) {
        const int n = x1 - left < PIECE ? x1 - left : PIECE;
        const struct walk across = walk_from((uint32_t)(left - x), (uint32_t)sw, (uint32_t)w);
        struct walk down = walk_from((uint32_t)(y0 - y), (uint32_t)sh, (uint32_t)h);
        struct piece one, two, *up = &one, *low = &two;
        one.row = two.row = -1;
        for (int Y = y0; Y < y1; Y++) {
            uint32_t *d = &dst[(size_t)Y * (size_t)stride + left], p, q, wy = walk_next(&down, &p, &q);
            const uint32_t *line = &src[(size_t)p * (size_t)sw + (left - x)];       /* of a picture of the same size */
            if (!same) {
                if (up->row != (int)p) {                        /* the lower row is often the next upper one */
                    struct piece *t = up;
                    up = low;
                    low = t;
                    if (up->row != (int)p) piece_fill(up, src, sw, (int)p, across, n);
                }
                if (low->row != (int)q) piece_fill(low, src, sw, (int)q, across, n);
            }
            int j = Y - y;
            if (h - 1 - j < j) j = h - 1 - j;
            if (full == 255 && j >= radius) {                   /* most rows: nothing to mix */
                if (same) for (int i = 0; i < n; i++) d[i] = line[i] & 0xffffff;
                else for (int i = 0; i < n; i++) d[i] = between(up, low, i, wy);
                continue;
            }
            for (int i = 0; i < n; i++) {
                uint32_t c = same ? line[i] & 0xffffff : between(up, low, i, wy), a = full, r = 0;
                if (j < radius) {
                    int k = left + i - x;
                    if (w - 1 - k < k) k = w - 1 - k;
                    a = (a * (uint32_t)coverage(k, j, radius) + 127) / 255;
                }
                for (int shift = 0; shift <= 16; shift += 8)    /* mix() of gui/gfx.c */
                    r |= (((d[i] >> shift & 255) * (255 - a) + (c >> shift & 255) * a + 127) / 255) << shift;
                d[i] = r;
            }
        }
    }
}

void winlayers_zoom(uint32_t *dst, int stride, const int clip[4], const uint32_t *src, int sw, int sh,
                    int x, int y, int w, int h, int opacity, int radius)
{
    if (w <= 0 || h <= 0 || sw <= 0 || sh <= 0 || opacity <= 0) return;
    int x0 = x > clip[0] ? x : clip[0], y0 = y > clip[1] ? y : clip[1];
    int x1 = x + w < clip[2] ? x + w : clip[2], y1 = y + h < clip[3] ? y + h : clip[3];
    if (x0 >= x1) return;
    /* source steps in 16.16, from the middle of the first pixel */
    uint32_t dx = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)w), dy = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)h);
    uint32_t a = opacity > 255 ? 255u : (uint32_t)opacity;
    for (int Y = y0; Y < y1; Y++) {
        const uint32_t *from = &src[(size_t)(((uint64_t)(Y - y) * dy + dy / 2) >> 16) * (size_t)sw];
        uint32_t *row = &dst[(size_t)Y * (size_t)stride];
        int j = Y - y;
        if (h - 1 - j < j) j = h - 1 - j;
        uint64_t at = (uint64_t)(x0 - x) * dx + dx / 2;
        for (int X = x0; X < x1; X++, at += dx) {
            uint32_t c = from[at >> 16] & 0xffffff, k = a;
            if (j < radius) {                   /* only the rows of the corners */
                int i = X - x;
                if (w - 1 - i < i) i = w - 1 - i;
                k = (k * (uint32_t)coverage(i, j, radius) + 127) / 255;
            }
            if (k < 255) {                      /* two channels at a time */
                uint32_t d = row[X], f = k + (k >> 7);
                c = ((((d & 0xff00ff) * (256 - f) + (c & 0xff00ff) * f) >> 8) & 0xff00ff) |
                    ((((d & 0x00ff00) * (256 - f) + (c & 0x00ff00) * f) >> 8) & 0x00ff00);
            }
            row[X] = c;
        }
    }
}
