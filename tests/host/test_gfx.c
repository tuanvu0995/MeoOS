/* Host-side tests for gui/gfx.c: every drawing primitive must stay inside the surface and its clip
 * rectangle, wherever the shape lies, and the shapes with fast paths must give exactly the pixels of a
 * plain per-pixel reference. Run with tools/gfx-test.sh (needs only the build machine's C compiler).
 *
 * The surface sits in the middle of a larger buffer: guard rows above and below, guard columns left and
 * right (so the stride is larger than the width). Everything starts as the same pseudo-random pattern in
 * the buffer under test and in the reference buffer; after each drawing call the two whole buffers must be
 * equal, which catches a write into a guard, into another row and outside the clip rectangle alike. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "gfx.h"

#define W 37
#define H 29
#define GL 5                        /* guard columns left of the surface */
#define GR 8                        /* and right of it */
#define GT 40                       /* guard rows above */
#define GB 40                       /* and below */
#define STRIDE (GL + W + GR)
#define ROWS (GT + H + GB)

static uint32_t buf_a[ROWS * STRIDE], buf_r[ROWS * STRIDE], buf_0[ROWS * STRIDE];
static struct gfx_surface sa, sr;   /* under test, reference */
static int failed, checks;
static char what[160];              /* the call being checked, for the failure message */

static void reset(void)
{
    memcpy(buf_a, buf_0, sizeof(buf_a));
    memcpy(buf_r, buf_0, sizeof(buf_r));
    gfx_surface_init(&sa, buf_a + GT * STRIDE + GL, W, H, STRIDE);
    gfx_surface_init(&sr, buf_r + GT * STRIDE + GL, W, H, STRIDE);
}

static void clip_both(int x, int y, int w, int h)
{
    gfx_clip(&sa, x, y, w, h);
    gfx_clip(&sr, x, y, w, h);
}

/* The two buffers must be equal. A difference is one of three kinds, worst first: outside the surface (a
 * write into a guard: memory that is not the surface's), outside the clip rectangle, or a wrong pixel
 * inside it. The first few of each kind are printed with their place relative to the surface. */
static int kinds[3];
static void same(void)
{
    static const char *const name[3] = { "OUTSIDE THE SURFACE", "outside the clip rectangle", "wrong pixel inside the clip" };
    checks++;
    if (!memcmp(buf_a, buf_r, sizeof(buf_a))) return;
    failed++;
    int kind = 2, at = -1;
    for (int i = 0; i < ROWS * STRIDE; i++) {
        if (buf_a[i] == buf_r[i]) continue;
        int x = i % STRIDE - GL, y = i / STRIDE - GT;
        int k = (x < 0 || x >= W || y < 0 || y >= H) ? 0 : (x < sa.cx0 || x >= sa.cx1 || y < sa.cy0 || y >= sa.cy1) ? 1 : 2;
        if (at < 0 || k < kind) { kind = k; at = i; }
    }
    if (kinds[kind]++ < 5)
        printf("FAIL %s: pixel (%d, %d) is %08x, expected %08x: %s\n", what, at % STRIDE - GL, at / STRIDE - GT,
               (unsigned)buf_a[at], (unsigned)buf_r[at], name[kind]);
}

/* ---- the reference: one pixel at a time, with the arithmetic gfx.h promises ---- */
static uint32_t ref_isqrt(uint32_t v)
{
    uint32_t r = 0;
    while ((uint64_t)(r + 1) * (r + 1) <= v) r++;
    return r;
}

static uint32_t ref_mix(uint32_t d, uint32_t c, unsigned a)
{
    if (a >= 255) return c & 0xFFFFFF;
    if (!a) return d;
    unsigned ia = 255 - a;
    uint32_t r = (((d >> 16) & 255) * ia + ((c >> 16) & 255) * a + 127) / 255;
    uint32_t g = (((d >> 8) & 255) * ia + ((c >> 8) & 255) * a + 127) / 255;
    uint32_t b = ((d & 255) * ia + (c & 255) * a + 127) / 255;
    return r << 16 | g << 8 | b;
}

/* A pixel of the reference surface with coverage cov (0..255); never outside the clip rectangle */
static void ref_put(int x, int y, uint32_t color, unsigned cov)
{
    if (x < sr.cx0 || x >= sr.cx1 || y < sr.cy0 || y >= sr.cy1) return;
    unsigned a = ((color >> 24) * cov + 127) / 255;
    if (!a) return;
    uint32_t *p = &sr.px[y * sr.stride + x];
    *p = ref_mix(*p, color, a);
}

static unsigned ref_corner(int px, int py, int cx, int cy, int r)
{
    int dx = (px * 16 + 8) - cx * 16, dy = (py * 16 + 8) - cy * 16;
    int c = r * 16 - (int)ref_isqrt((uint32_t)(dx * dx + dy * dy)) + 8;
    return c <= 0 ? 0 : (c >= 16 ? 255 : (unsigned)c * 255 / 16);
}

static void ref_fill(int x, int y, int w, int h, uint32_t color)
{
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) ref_put(i, j, color, 255);
}

/* Coverage of pixel (i, j) by the rounded rectangle x, y, w, h with radius r (already limited to the shape) */
static unsigned ref_rr_cov(int i, int j, int x, int y, int w, int h, int r)
{
    if (i < x || i >= x + w || j < y || j >= y + h) return 0;
    bool top = j < y + r, bottom = j >= y + h - r;
    if (!r || (!top && !bottom)) return 255;
    int ccy = top ? y + r : y + h - r;                      /* may be negative: the shape can start above the surface */
    if (i < x + r) return ref_corner(i, j, x + r, ccy, r);
    if (i >= x + w - r) return ref_corner(i, j, x + w - r, ccy, r);
    return 255;
}

static void ref_rrect(int x, int y, int w, int h, int r, uint32_t color)
{
    if (w <= 0 || h <= 0 || !(color >> 24)) return;
    if (r <= 0) { ref_fill(x, y, w, h, color); return; }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int j = sr.cy0; j < sr.cy1; j++) for (int i = sr.cx0; i < sr.cx1; i++) {
        unsigned cov = ref_rr_cov(i, j, x, y, w, h, r);
        if (cov) ref_put(i, j, color, cov);
    }
}

static void ref_border(int x, int y, int w, int h, int r, int t, uint32_t color)
{
    if (w <= 2 * t || h <= 2 * t) { ref_rrect(x, y, w, h, r, color); return; }
    int ri = r > t ? r - t : 0, ro = r;
    if (ro * 2 > w) ro = w / 2;
    if (ro * 2 > h) ro = h / 2;
    for (int j = sr.cy0; j < sr.cy1; j++) for (int i = sr.cx0; i < sr.cx1; i++) {
        unsigned co = ref_rr_cov(i, j, x, y, w, h, ro);
        unsigned ci = ref_rr_cov(i, j, x + t, y + t, w - 2 * t, h - 2 * t, ri);
        if (co > ci) ref_put(i, j, color, co - ci);
    }
}

static int iabs(int v) { return v < 0 ? -v : v; }

static void ref_shadow(int x, int y, int w, int h, int r, int blur, int dy, uint32_t color)
{
    if (blur < 1 || w <= 0 || h <= 0) return;
    y += dy;
    int m = w < h ? w : h;
    if (r * 2 > m) r = m / 2;
    int hw2 = w * 8 - r * 16, hh2 = h * 8 - r * 16, mx = x * 16 + w * 8, my = y * 16 + h * 8;
    unsigned base = color >> 24;
    for (int j = sr.cy0; j < sr.cy1; j++) for (int i = sr.cx0; i < sr.cx1; i++) {
        if (i < x - blur || i >= x + w + blur || j < y - blur || j >= y + h + blur) continue;
        int qx = iabs(i * 16 + 8 - mx) - hw2, qy = iabs(j * 16 + 8 - my) - hh2;
        int d16 = (qx > 0 && qy > 0) ? (int)ref_isqrt((uint32_t)(qx * qx + qy * qy)) - r * 16 : (qx > qy ? qx : qy) - r * 16;
        if (d16 >= blur * 16) continue;
        unsigned f = (unsigned)(16 - (d16 <= 0 ? 0 : d16 / blur));
        ref_put(i, j, (color & 0xFFFFFF) | 0xFF000000u, base * f * f / 256);
    }
}

static void ref_blit(int dx, int dy, const struct gfx_surface *s, int sx, int sy, int w, int h)
{
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        int X = dx + i, Y = dy + j, SX = sx + i, SY = sy + j;
        if (SX < 0 || SY < 0 || SX >= s->w || SY >= s->h) continue;
        if (X < sr.cx0 || X >= sr.cx1 || Y < sr.cy0 || Y >= sr.cy1) continue;
        sr.px[Y * sr.stride + X] = s->px[SY * s->stride + SX];
    }
}

/* ---- the cases ---- */
static const int XS[] = { -60, -12, -3, 0, 1, 5, W - 9, W - 1, W, W + 4, W + 40 };
static const int YS[] = { -50, -9, -2, 0, 1, 4, H - 8, H - 1, H, H + 3, H + 30 };
static const int WS[] = { 1, 7, 16, W, W + 25 };
static const int HS[] = { 1, 7, 12, H, H + 25 };
static const int RS[] = { 0, 2, 7, 50 };
static const uint32_t COLORS[] = { 0xFF336699u, 0x80FFFFFFu };
static const int CLIPS[][4] = { { 0, 0, W, H }, { 3, 4, W - 9, H - 7 }, { W - 5, 0, 5, H }, { 0, H - 3, W, 3 }, { 10, 10, 0, 0 },
                                { -20, -20, W + 40, H + 40 } };
#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

static void shapes(void)
{
    for (int c = 0; c < N(CLIPS); c++) for (int xi = 0; xi < N(XS); xi++) for (int yi = 0; yi < N(YS); yi++)
    for (int wi = 0; wi < N(WS); wi++) for (int hi = 0; hi < N(HS); hi++) for (int ci = 0; ci < N(COLORS); ci++) {
        int x = XS[xi], y = YS[yi], w = WS[wi], h = HS[hi];
        uint32_t col = COLORS[ci];
        const int *cl = CLIPS[c];

        reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
        snprintf(what, sizeof(what), "gfx_fill(%d, %d, %d, %d, %08x) clip %d,%d %dx%d", x, y, w, h, (unsigned)col, cl[0], cl[1], cl[2], cl[3]);
        gfx_fill(&sa, x, y, w, h, col); ref_fill(x, y, w, h, col); same();

        for (int ri = 0; ri < N(RS); ri++) {
            int r = RS[ri];
            reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
            snprintf(what, sizeof(what), "gfx_rrect(%d, %d, %d, %d, r %d, %08x) clip %d,%d %dx%d", x, y, w, h, r, (unsigned)col, cl[0], cl[1], cl[2], cl[3]);
            gfx_rrect(&sa, x, y, w, h, r, col); ref_rrect(x, y, w, h, r, col); same();

            for (int t = 1; t <= 3; t += 2) {
                reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
                snprintf(what, sizeof(what), "gfx_rrect_border(%d, %d, %d, %d, r %d, t %d, %08x) clip %d,%d %dx%d", x, y, w, h, r, t, (unsigned)col, cl[0], cl[1], cl[2], cl[3]);
                gfx_rrect_border(&sa, x, y, w, h, r, t, col); ref_border(x, y, w, h, r, t, col); same();
            }
            if (ci == 0 && (ri == 0 || ri == 2)) for (int blur = 1; blur <= 14; blur += 13) {
                reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
                snprintf(what, sizeof(what), "gfx_shadow(%d, %d, %d, %d, r %d, blur %d, dy 4) clip %d,%d %dx%d", x, y, w, h, r, blur, cl[0], cl[1], cl[2], cl[3]);
                gfx_shadow(&sa, x, y, w, h, r, blur, 4, 0x6E000000u); ref_shadow(x, y, w, h, r, blur, 4, 0x6E000000u); same();
            }
        }
    }
}

static void blits(void)
{
    static uint32_t src_px[23 * 17 + 5];
    struct gfx_surface src;
    for (int i = 0; i < N(src_px); i++) src_px[i] = 0x00A00000u + (uint32_t)i * 2654435761u % 0xFFFFu;
    gfx_surface_init(&src, src_px, 20, 17, 23);            /* stride larger than width here too */
    static const int SXS[] = { -7, 0, 3, 19, 25 }, SWS[] = { 1, 6, 20, 60 };
    for (int c = 0; c < N(CLIPS); c++) for (int xi = 0; xi < N(XS); xi++) for (int yi = 0; yi < N(YS); yi++)
    for (int si = 0; si < N(SXS); si++) for (int wi = 0; wi < N(SWS); wi++) {
        const int *cl = CLIPS[c];
        int dx = XS[xi], dy = YS[yi], sx = SXS[si], sy = SXS[(si + 2) % N(SXS)] / 2, w = SWS[wi], h = SWS[(wi + 1) % N(SWS)];
        reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
        snprintf(what, sizeof(what), "gfx_blit(to %d, %d from %d, %d size %dx%d) clip %d,%d %dx%d", dx, dy, sx, sy, w, h, cl[0], cl[1], cl[2], cl[3]);
        gfx_blit(&sa, dx, dy, &src, sx, sy, w, h); ref_blit(dx, dy, &src, sx, sy, w, h); same();
    }
}

/* Lines, gradients and text have no fast path to compare: they only have to stay inside the clip rectangle.
 * The reference buffer gets the result copied in for the pixels inside the clip, so "same" checks the rest. */
static void inside_only(void)
{
    for (int j = sa.cy0; j < sa.cy1; j++) for (int i = sa.cx0; i < sa.cx1; i++) sr.px[j * sr.stride + i] = sa.px[j * sa.stride + i];
    same();
}

static void bounded(void)
{
    for (int c = 0; c < N(CLIPS); c++) for (int xi = 0; xi < N(XS); xi++) for (int yi = 0; yi < N(YS); yi++) {
        const int *cl = CLIPS[c];
        int x = XS[xi], y = YS[yi];
        reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
        snprintf(what, sizeof(what), "gfx_line(%d, %d -> %d, %d) clip %d,%d %dx%d", x, y, W - x, H - y, cl[0], cl[1], cl[2], cl[3]);
        gfx_line(&sa, x, y, W - x, H - y, 3, 0xFF112233u); inside_only();
        reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
        snprintf(what, sizeof(what), "gfx_gradient_v(%d, %d, 30, 25) clip %d,%d %dx%d", x, y, cl[0], cl[1], cl[2], cl[3]);
        gfx_gradient_v(&sa, x, y, 30, 25, 0xFF102030u, 0xFFE0D0C0u); inside_only();
        for (int f = 0; f < GFX_FONT_COUNT; f++) {
            reset(); clip_both(cl[0], cl[1], cl[2], cl[3]);
            snprintf(what, sizeof(what), "gfx_text(font %d at %d, %d) clip %d,%d %dx%d", f, x, y, cl[0], cl[1], cl[2], cl[3]);
            gfx_text(&sa, f, x, y, "Wg|_Aj", 0xFF000000u); inside_only();
        }
    }
}

/* What the display server uses: a base clip that survives gfx_clip_reset, and the two "holes" */
static void display_server_helpers(void)
{
    for (int xi = 0; xi < N(XS); xi++) for (int yi = 0; yi < N(YS); yi++) for (int wi = 0; wi < N(WS); wi++) {
        int x = XS[xi], y = YS[yi], w = WS[wi], h = HS[wi];

        /* base clip: drawing after a reset stays inside it */
        reset();
        gfx_clip_base(&sa, 6, 5, W - 4, H - 6);
        gfx_clip_reset(&sa);
        clip_both(0, 0, W, H);
        gfx_clip(&sr, 6, 5, W - 4 - 6, H - 6 - 5);
        snprintf(what, sizeof(what), "gfx_clip_base then gfx_rrect(%d, %d, %d, %d, r 7)", x, y, w, h);
        gfx_rrect(&sa, x, y, w, h, 7, 0xFF336699u); ref_rrect(x, y, w, h, 7, 0xFF336699u);
        gfx_clip_base(NULL, 0, 0, 0, 0);
        sa.cx0 = sr.cx0; sa.cy0 = sr.cy0; sa.cx1 = sr.cx1; sa.cy1 = sr.cy1;    /* for the message of same() */
        same();

        /* shadow hole: the shadow without the pixels of the hole */
        reset();
        gfx_shadow_hole(&sa, 8, 7, 25, 20);
        snprintf(what, sizeof(what), "gfx_shadow_hole then gfx_shadow(%d, %d, %d, %d, r 7, blur 14)", x, y, w, h);
        gfx_shadow(&sa, x, y, w, h, 7, 14, 4, 0x6E000000u);
        gfx_shadow_hole(NULL, 0, 0, 0, 0);
        ref_shadow(x, y, w, h, 7, 14, 4, 0x6E000000u);
        for (int j = 7; j < 20; j++) for (int i = 8; i < 25; i++) sr.px[j * sr.stride + i] = buf_0[(GT + j) * STRIDE + GL + i];
        same();

        /* fill hole: gfx_rrect may leave the hole alone or fill it, but nothing else may differ. The hole is
         * ended by a blit, after which the two buffers are compared outside the hole only. */
        reset();
        gfx_fill_hole(&sa, 8, 7, 25, 20);
        snprintf(what, sizeof(what), "gfx_fill_hole then gfx_rrect(%d, %d, %d, %d, r 7)", x, y, w, h);
        gfx_rrect(&sa, x, y, w, h, 7, 0xFF336699u);
        gfx_fill_hole(NULL, 0, 0, 0, 0);
        ref_rrect(x, y, w, h, 7, 0xFF336699u);
        for (int j = 7; j < 20; j++) for (int i = 8; i < 25; i++) sr.px[j * sr.stride + i] = sa.px[j * sa.stride + i];
        same();
    }
}

int main(void)
{
    uint32_t v = 0x12345678u;
    for (int i = 0; i < ROWS * STRIDE; i++) { v = v * 1664525u + 1013904223u; buf_0[i] = v & 0x00FFFFFFu; }
    shapes();
    blits();
    bounded();
    display_server_helpers();
    printf("gfx: %d checks, %d failed (%d wrote outside the surface, %d outside the clip rectangle, %d drew a wrong pixel)\n",
           checks, failed, kinds[0], kinds[1], kinds[2]);
    return failed ? 1 : 0;
}
