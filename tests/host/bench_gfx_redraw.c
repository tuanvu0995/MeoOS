/* How long the drawing library takes for the redraw of a desktop of translucent windows: shadows, translucent
 * panels and title bars, text, icons with alpha and coverage masks, at 100 % and 150 %. Built by tools/gfx-test.sh
 * once as for the kernel (64-bit word loops) and once as for user space (with user/lib/gfx_simd.c). */
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include "gfx.h"

enum { W = 1280, H = 800 };
static uint32_t px[W * H], icon[48 * 48];
static uint8_t mask[24 * 24];

static void redraw(struct gfx_surface *s)
{
    gfx_clip_reset(s);
    gfx_gradient_v(s, 0, 0, W, H, 0xFF203040u, 0xFF405060u);
    for (int k = 0; k < 6; k++) {
        int x = 40 + k * 140, y = 30 + k * 60, w = 520, h = 400;
        gfx_shadow(s, x, y, w, h, 10, 24, 6, 0x60000000u);
        gfx_rrect(s, x, y, w, h, 10, 0xE8F4F4F4u);                       /* translucent window */
        gfx_fill(s, x, y, w, 36, 0xC0E0E0E8u);                          /* title bar */
        gfx_text(s, GFX_BODY, x + 16, y + 10, "A window with a translucent title", 0xFF202020u);
        gfx_fill(s, x + 12, y + 48, 160, h - 60, 0x40000000u);           /* side bar */
        for (int l = 0; l < 16; l++)
            gfx_text(s, GFX_BODY, x + 184, y + 50 + l * 20, "The quick brown fox jumps over the lazy dog 0123", 0xFF303030u);
        for (int i = 0; i < 6; i++) {
            gfx_image_real(s, x + 20, y + 56 + i * 56, 48, 48, icon);
            gfx_mask_real(s, x + 80, y + 68 + i * 56, 24, 24, mask, 0xFF3070C0u);
        }
    }
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(void)
{
    for (int i = 0; i < 48 * 48; i++) {
        int x = i % 48 - 24, y = i / 48 - 24, d = x * x + y * y;
        icon[i] = d < 400 ? (uint32_t)(255 - d / 2) << 24 | 0x2080C0u : 0;   /* a round icon with a soft edge */
    }
    for (int i = 0; i < 24 * 24; i++) mask[i] = (uint8_t)((i * 37) & 0xFF);
    struct gfx_surface s;
    gfx_surface_init(&s, px, W, H, W);
    for (int scale = 100; scale <= 150; scale += 50) {
        gfx_set_scale(&s, scale);
        double best = 1e9;
        for (int r = 0; r < 40; r++) {
            double t = now();
            redraw(&s);
            if (now() - t < best) best = now() - t;
        }
        printf("redraw %d %%: %.2f ms\n", scale, best * 1e3);
    }
    return 0;
}
