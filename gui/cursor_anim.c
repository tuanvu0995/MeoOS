/* The motion of the pointer: see cursor_anim.h. Pure logic, tested by tools/test_cursor.c. */
#include "cursor_anim.h"

void cursor_anim_shape(struct cursor_anim *a, int shape, uint32_t now)
{
    if (a->shape == shape) return;
    a->shape = (uint8_t)shape;
    a->growing = true;
    a->grow_at = now;
}

void cursor_anim_press(struct cursor_anim *a, uint32_t now)
{
    a->pressed = true;
    a->press_at = now;
}

void cursor_anim_refuse(struct cursor_anim *a, uint32_t now)
{
    a->refused = true;
    a->refuse_at = now;
}

void cursor_anim_motion(struct cursor_anim *a, int x, bool held, uint32_t now)
{
    int step = x - a->last_x, dir = step > 0 ? 1 : step < 0 ? -1 : 0;
    int before = a->last_x;
    a->last_x = x;
    if (held) { a->turns = 0; a->dir = 0; return; }
    if (!dir) return;
    if (dir == a->dir) return;
    /* the stroke that ends here went from turn_x to the last place */
    int leg = (before - a->turn_x) * a->dir;
    if (a->dir && leg >= CURSOR_SHAKE_LEG_PX) {
        a->turns = a->turns && now - a->turn_at <= CURSOR_SHAKE_GAP_MS ? a->turns + 1 : 1;
        a->turn_at = now;
        if (a->turns >= CURSOR_SHAKE_TURNS) {
            a->turns = CURSOR_SHAKE_TURNS;
            if (!a->large) { a->large = true; a->large_at = now; }
            a->large_end = now + CURSOR_SHAKE_HOLD_MS;
        }
    } else if (a->dir) {
        a->turns = 0;               /* a short stroke: ordinary movement */
    }
    a->dir = dir;
    a->turn_x = before;
}

uint32_t cursor_anim_next(const struct cursor_anim *a, int shape_frames, uint32_t now)
{
    if (a->large) {                             /* growing or shrinking by steps, or held at its size */
        int32_t held = (int32_t)(a->large_end - now);
        bool full = (int)((now - a->large_at) / CURSOR_STEP_MS) + 1 >= CURSOR_LARGE_STEPS;
        return full && held > 0 ? (uint32_t)held : CURSOR_STEP_MS;
    }
    if (a->growing || a->pressed || a->refused) return CURSOR_STEP_MS;
    if (shape_frames > 1) return CURSOR_SPIN_STEP_MS - now % CURSOR_SPIN_STEP_MS;
    return UINT32_MAX;
}

struct cursor_look cursor_anim_look(struct cursor_anim *a, int shape_frames, uint32_t now)
{
    static const int8_t shake[] = { -1, 1, -1, 1, -1, 1, -1, 0 };      /* of CURSOR_REFUSE_PX, fading */
    struct cursor_look l = { .shape = a->shape, .size = 100 };
    if (shape_frames > 1) l.frame = (uint8_t)(now / CURSOR_SPIN_STEP_MS % (uint32_t)shape_frames);
    if (a->growing) {
        uint32_t t = (now - a->grow_at) / CURSOR_STEP_MS * CURSOR_STEP_MS;
        if (t >= CURSOR_GROW_MS) a->growing = false;
        else l.size = (uint8_t)(CURSOR_GROW_FROM + (100 - CURSOR_GROW_FROM) * (int)t / CURSOR_GROW_MS);
    }
    if (a->pressed) {
        uint32_t t = (now - a->press_at) / CURSOR_STEP_MS * CURSOR_STEP_MS;
        if (t >= CURSOR_PRESS_MS) a->pressed = false;
        else {
            int half = CURSOR_PRESS_MS / 2, in = (int)t < half ? (int)t : CURSOR_PRESS_MS - (int)t;
            l.size = (uint8_t)(l.size * (100 - (100 - CURSOR_PRESS_TO) * in / half) / 100);
        }
    }
    if (a->refused) {
        uint32_t t = now - a->refuse_at;
        if (t >= CURSOR_REFUSE_MS) a->refused = false;
        else {
            int i = (int)(t * sizeof(shake) / CURSOR_REFUSE_MS);
            l.dx = (int8_t)(shake[i] * (i < 5 ? CURSOR_REFUSE_PX : CURSOR_REFUSE_PX - 1));
        }
    }
    if (a->large) {
        int up = (int)((now - a->large_at) / CURSOR_STEP_MS) + 1;
        int32_t over = (int32_t)(now - a->large_end);              /* correct across a wrap of the clock */
        int down = over < 0 ? CURSOR_LARGE_STEPS : CURSOR_LARGE_STEPS - 1 - over / CURSOR_STEP_MS;
        int step = up < down ? up : down;
        if (step > CURSOR_LARGE_STEPS) step = CURSOR_LARGE_STEPS;
        if (step <= 0) { a->large = false; a->turns = 0; }
        else l = (struct cursor_look){ .shape = a->shape, .size = 100, .large = (uint8_t)step };
    }
    return l;
}

void cursor_scale(const uint32_t *src, int sw, int sh, uint32_t *dst, int max, int num, int den, int *dw, int *dh)
{
    int w = (sw * num + den - 1) / den, h = (sh * num + den - 1) / den;
    if (w > max) w = max;
    if (h > max) h = max;
    *dw = w;
    *dh = h;
    for (int y = 0; y < h; y++) {
        /* the middle of the pixel in the source, in 1/256 pixels */
        int v = (y * 2 + 1) * den * 128 / num - 128;
        if (v < 0) v = 0;
        int y0 = v >> 8, fy = v & 255;
        for (int x = 0; x < w; x++) {
            int u = (x * 2 + 1) * den * 128 / num - 128;
            if (u < 0) u = 0;
            int x0 = u >> 8, fx = u & 255;
            uint32_t a = 0, r = 0, g = 0, b = 0, weight = 0;    /* a: 0..255 x 65536; colours x their weight */
            for (int k = 0; k < 4; k++) {
                int px = x0 + (k & 1), py = y0 + (k >> 1);
                if (px >= sw || py >= sh) continue;         /* outside: transparent */
                uint32_t c = src[py * sw + px];
                uint32_t wa = (uint32_t)((k & 1 ? fx : 256 - fx) * (k >> 1 ? fy : 256 - fy)) * (c >> 24);
                a += wa;
                weight += wa >> 8;
                r += (wa >> 8) * (c >> 16 & 255);
                g += (wa >> 8) * (c >> 8 & 255);
                b += (wa >> 8) * (c & 255);
            }
            uint32_t out = 0;
            if (weight && (a + 32768) >> 16)
                out = ((a + 32768) >> 16) << 24 | (r / weight) << 16 | (g / weight) << 8 | b / weight;
            dst[y * w + x] = out;
        }
    }
}
