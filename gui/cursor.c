/* The pointer's picture: the art of its shape (cursor_art.c), moved as cursor_anim.c says, blended into the
 * scene or handed to a hardware cursor. See cursor.h. */
#include "c3os.h"
#include "cursor.h"
#include "cursor_anim.h"
#include "cursor_art.h"

static struct {
    struct cursor_anim anim;
    struct cursor_look look;            /* of the current picture */
    bool valid, hidden;
    const uint32_t *px;                 /* the current picture: in the art, or in `scaled` */
    int w, h, hot_x, hot_y;
} cur;
static uint32_t scaled[CURSOR_MAX * CURSOR_MAX];
static const uint32_t nothing;       /* one clear pixel: what a hidden pointer is, also to a hardware cursor */

void cursor_press(uint32_t now) { cursor_anim_press(&cur.anim, now); }
void cursor_release(uint32_t now) { if (cur.anim.shape == WIN_CURSOR_NOT_ALLOWED) cursor_anim_refuse(&cur.anim, now); }
void cursor_refuse(uint32_t now) { cursor_anim_refuse(&cur.anim, now); }
void cursor_moved(int x, bool held, uint32_t now) { cursor_anim_motion(&cur.anim, x, held, now); }
void cursor_invalidate(void) { cur.valid = false; }

static struct cursor_look look_at(int shape, uint32_t now)
{
    cursor_anim_shape(&cur.anim, shape, now);
    return cursor_anim_look(&cur.anim, cursor_arts[shape].frames, now);
}

bool cursor_due(int shape, uint32_t now)
{
    if (shape == CURSOR_HIDDEN) return !cur.valid || !cur.hidden;
    struct cursor_look l = look_at(shape, now);
    return !cur.valid || cur.hidden || !cursor_look_equal(l, cur.look);
}

uint32_t cursor_next_ms(int shape, uint32_t now)
{
    if (shape == CURSOR_HIDDEN) return UINT32_MAX;
    uint32_t ms = cursor_anim_next(&cur.anim, cursor_arts[shape].frames, now);
    return ms ? ms : 1;
}

static int size_pct = 100;

void cursor_set_scale(int percent)
{
    size_pct = percent;
    cursor_invalidate();
}

bool cursor_render(int shape, uint32_t now)
{
    if (shape == CURSOR_HIDDEN) {
        if (cur.valid && cur.hidden) return false;
        cur.px = &nothing;
        cur.w = cur.h = 1;
        cur.hot_x = cur.hot_y = 0;
        cur.valid = cur.hidden = true;
        return true;
    }
    struct cursor_look l = look_at(shape, now);
    if (cur.valid && !cur.hidden && cursor_look_equal(l, cur.look)) return false;
    const struct cursor_art *a = &cursor_arts[l.shape];
    int num = l.size, den = 100;
    if (l.large) {                      /* from the large picture down: sharp at its full size */
        a = &cursor_art_large;
        den = CURSOR_LARGE_PERCENT;
        num = 100 + (CURSOR_LARGE_PERCENT - 100) * l.large / CURSOR_LARGE_STEPS;
    }
    const uint32_t *px = a->px + (size_t)l.frame * a->w * a->h;
    if (size_pct != 100) { num *= size_pct; den *= 100; }           /* the interface size */
    cur.w = a->w; cur.h = a->h;
    cur.hot_x = a->hot_x * num / den - (size_pct == 100 ? l.dx : gfx_px(l.dx, size_pct));
    cur.hot_y = a->hot_y * num / den;
    if (num != den) {
        cursor_scale(px, a->w, a->h, scaled, CURSOR_MAX, num, den, &cur.w, &cur.h);
        px = scaled;
    }
    cur.px = px;
    cur.look = l;
    cur.valid = true;
    cur.hidden = false;
    return true;
}

struct display_rect cursor_area(int x, int y, int w, int h)
{
    struct display_rect r = { x - cur.hot_x, y - cur.hot_y, x - cur.hot_x + cur.w, y - cur.hot_y + cur.h };
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > w) r.x1 = w;
    if (r.y1 > h) r.y1 = h;
    if (r.x1 <= r.x0 || r.y1 <= r.y0) r = (struct display_rect){ 0, 0, 0, 0 };
    return r;
}

void cursor_paint(struct gfx_surface *s, int x, int y, struct display_rect clip)
{
    int left = x - cur.hot_x, top = y - cur.hot_y;
    struct display_rect r = cursor_area(x, y, s->w, s->h);
    if (r.x0 < clip.x0) r.x0 = clip.x0;
    if (r.y0 < clip.y0) r.y0 = clip.y0;
    if (r.x1 > clip.x1) r.x1 = clip.x1;
    if (r.y1 > clip.y1) r.y1 = clip.y1;
    for (int j = r.y0; j < r.y1; j++) {
        const uint32_t *from = &cur.px[(j - top) * cur.w];
        uint32_t *to = &s->px[j * s->stride];
        for (int i = r.x0; i < r.x1; i++) {
            uint32_t c = from[i - left], a = c >> 24;
            if (!a) continue;
            if (a == 255) { to[i] = c & 0xFFFFFF; continue; }
            uint32_t d = to[i], k = 255 - a;
            /* red and blue together, green alone; x / 255 as (x + (x >> 8)) >> 8 after adding one half */
            uint32_t rb = (c & 0xFF00FF) * a + (d & 0xFF00FF) * k + 0x800080;
            uint32_t g = (c & 0x00FF00) * a + (d & 0x00FF00) * k + 0x008000;
            rb = (rb + (rb >> 8 & 0xFF00FF)) >> 8 & 0xFF00FF;
            g = (g + (g >> 8 & 0x00FF00)) >> 8 & 0x00FF00;
            to[i] = rb | g;
        }
    }
}

bool cursor_upload(const struct display *d)
{
    return d->cursor_set(cur.px, cur.w, cur.h, cur.hot_x, cur.hot_y);
}
