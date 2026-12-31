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

static uint32_t sample(const uint32_t *src, uint32_t sw, uint32_t sh, uint32_t rx, uint32_t ry, uint32_t w, uint32_t h)
{
    if (sw == w && sh == h) return src[ry * sw + rx];
    int32_t fx = (int32_t)((2 * rx + 1) * sw * 128u / w) - 128, fy = (int32_t)((2 * ry + 1) * sh * 128u / h) - 128;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    uint32_t px = (uint32_t)fx >> 8, py = (uint32_t)fy >> 8, wx = (uint32_t)fx & 255, wy = (uint32_t)fy & 255;
    if (px > sw - 1) px = sw - 1;
    if (py > sh - 1) py = sh - 1;
    uint32_t qx = px + 1 > sw - 1 ? sw - 1 : px + 1, qy = py + 1 > sh - 1 ? sh - 1 : py + 1, r = 0;
    uint32_t a = src[py * sw + px], b = src[py * sw + qx], c = src[qy * sw + px], d = src[qy * sw + qx];
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t top = (a >> shift & 255) * (256 - wx) + (b >> shift & 255) * wx;
        uint32_t bottom = (c >> shift & 255) * (256 - wx) + (d >> shift & 255) * wx;
        r |= (top * (256 - wy) + bottom * wy + 32768) >> 16 << shift;
    }
    return r;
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
    for (int Y = y0; Y < y1; Y++)
        for (int X = x0; X < x1; X++) {
            uint32_t c = sample(src, (uint32_t)sw, (uint32_t)sh, (uint32_t)(X - x), (uint32_t)(Y - y), (uint32_t)w,
                                (uint32_t)h);
            uint32_t a = opacity > 255 ? 255u : (uint32_t)opacity, r = c & 0xffffff;
            if (radius) {
                int i = X - x, j = Y - y;
                if (w - 1 - i < i) i = w - 1 - i;
                if (h - 1 - j < j) j = h - 1 - j;
                a = (a * (uint32_t)coverage(i, j, radius) + 127) / 255;
            }
            uint32_t *d = &dst[(size_t)Y * (size_t)stride + X];
            if (a < 255) {
                r = 0;
                for (int shift = 0; shift <= 16; shift += 8)    /* mix() of gui/gfx.c */
                    r |= (((*d >> shift & 255) * (255 - a) + (c >> shift & 255) * a + 127) / 255) << shift;
            }
            *d = r;
        }
}
