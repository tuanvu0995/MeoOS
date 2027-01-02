/* Host tests for the interface sizes (include/gfx.h, docs/graphics/ui-scale.md): the rounding, that neighbours meet, that
 * a damaged rectangle rounded outwards covers what is drawn in it, that text keeps its columns, and the
 * sample pictures. Run with tools/ui-scale-test.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "ui_sheet.h"
#include "gfx_atlas.h"
#include "lzunpack.h"

static const int SIZES[] = { 90, 100, 125, 150 };
static int failed, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { if (failed++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

#define W 400
#define H 160
static uint32_t pa[W * H], pb[W * H];

static struct gfx_surface surface(uint32_t *px, int w, int h, int percent)
{
    struct gfx_surface s;
    gfx_surface_init(&s, px, w, h, w);
    gfx_set_scale(&s, percent);
    return s;
}

/* The glyph of an ASCII character in a face of another size (they are the first glyphs of every face) */
static const struct gfx_glyph *scaled_glyph(const struct gfx_font *face, char c, const uint8_t **bits)
{
    const struct gfx_glyph *g = &face->glyphs[c - 0x20];
    *bits = face->bits + g->off;
    return g;
}

/* The unpacker on its own: what it takes, and that it stays inside its buffers for anything else. Every buffer is
 * exactly as large as said, so that the address sanitizer sees a byte too many. */
static bool unpack_copy(const uint8_t *in, size_t n, size_t size, uint8_t *keep)
{
    uint8_t *a = malloc(n ? n : 1), *b = malloc(size ? size : 1);
    memcpy(a, in, n);
    bool ok = lz_unpack(a, n, b, size);
    if (keep) memcpy(keep, b, size);
    free(a); free(b);
    return ok;
}

static void unpacker(void)
{
    static const uint8_t good[] = { 2, 'a', 'b', 'c', 0x80 | 4, 3, 0, 0x80 | 1, 1, 0 };     /* abc abcabca aaaa */
    uint8_t out[14];
    CHECK(unpack_copy(good, sizeof(good), 14, out) && !memcmp(out, "abcabcabcaaaaa", 14), "a known input");
    CHECK(unpack_copy(good, 0, 0, NULL), "nothing from nothing");
    for (size_t n = 0; n < sizeof(good); n++) CHECK(!unpack_copy(good, n, 14, NULL), "cut short at %zu", n);
    CHECK(!unpack_copy(good, sizeof(good), 13, NULL) && !unpack_copy(good, sizeof(good), 15, NULL), "another size");
    static const uint8_t far[] = { 0, 'a', 0x80, 2, 0 }, zero[] = { 0, 'a', 0x80, 0, 0 }, first[] = { 0x80, 1, 0 };
    CHECK(!unpack_copy(far, sizeof(far), 4, NULL), "a copy from before the start");
    CHECK(!unpack_copy(zero, sizeof(zero), 4, NULL), "a distance of 0");
    CHECK(!unpack_copy(first, sizeof(first), 3, NULL), "a copy first");
    srand(1);
    for (int i = 0; i < 20000; i++) {                       /* random and damaged input: only must not stray */
        uint8_t bad[64];
        size_t n = (size_t)(rand() % 65);
        for (size_t j = 0; j < n; j++) bad[j] = (uint8_t)rand();
        unpack_copy(bad, n, (size_t)(rand() % 300), NULL);
        memcpy(bad, good, sizeof(good));
        bad[rand() % sizeof(good)] ^= (uint8_t)(1 << rand() % 8);
        unpack_copy(bad, sizeof(good), 14, NULL);
        checks++;
    }
}

/* Every block of the image unpacks to what the build tool packed; it is then what the tests below draw with */
static void load_atlases(void)
{
    for (int i = 0; i < GFX_ATLAS_BLOCKS; i++) {
        const struct gfx_packed *p = gfx_atlas_block(i);
        uint8_t *b = malloc(p->raw);
        CHECK(gfx_atlas_unpack(i, b), "block %d", i);
        uint32_t sum = 2166136261u;
        for (uint32_t j = 0; j < p->raw; j++) sum = (sum ^ b[j]) * 16777619u;
        CHECK(sum == p->sum, "block %d is not what was packed", i);
        CHECK(!unpack_copy(p->data, p->packed - 1, p->raw, NULL) && !unpack_copy(p->data, p->packed / 2, p->raw, NULL), "block %d cut short", i);
        gfx_atlas_publish(i, b);
    }
}

/* An icon added to the table and not to the packed block would shift every mask after it */
static void icons_in_step(void)
{
    CHECK(icon_scaled_bytes() == gfx_packed_icons.raw, "the scaled icons hold %u bytes, the table wants %u: run genicons.py --scaled",
          (unsigned)gfx_packed_icons.raw, icon_scaled_bytes());
}

static void rounding(void)
{
    for (int k = 0; k < 4; k++) {
        int p = SIZES[k];
        for (int v = -500; v <= 500; v++) {
            int r = gfx_px(v, p);
            CHECK(gfx_px_floor(v, p) <= r && r <= gfx_px_ceil(v, p), "px(%d, %d)", v, p);
            CHECK(gfx_px_ceil(v, p) - gfx_px_floor(v, p) <= 1, "floor and ceil of %d at %d", v, p);
            CHECK(gfx_px(v + 1, p) >= r, "not monotonic at %d, %d", v, p);
            CHECK(p != 100 || r == v, "100 %% moves %d", v);
        }
    }
    CHECK(gfx_line_px(1, 90) == 1 && gfx_line_px(1, 100) == 1 && gfx_line_px(1, 125) == 1 && gfx_line_px(1, 150) == 2, "a 1 px line");
    CHECK(gfx_line_px(0, 90) == 1, "a line is never 0");
    struct gfx_surface s = surface(pa, W, H, 100);
    CHECK(s.scale == 0, "100 is stored as 0");
    gfx_set_scale(&s, 133);
    CHECK(s.scale == 0, "a size without atlases means 100");
}

/* The pixels of the surface that are not black, as a box; empty: x1 <= x0 */
static void drawn(const uint32_t *px, int *x0, int *y0, int *x1, int *y1)
{
    *x0 = W; *y0 = H; *x1 = 0; *y1 = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (px[y * W + x]) {
                if (x < *x0) *x0 = x;
                if (y < *y0) *y0 = y;
                if (x + 1 > *x1) *x1 = x + 1;
                if (y + 1 > *y1) *y1 = y + 1;
            }
}

/* Neighbouring rectangles neither overlap nor leave a gap, wherever they are and however wide (2 and more) */
static void tiling(void)
{
    for (int k = 0; k < 4; k++)
        for (int w = 2; w <= 17; w++)
            for (int x = 0; x < 40; x++) {
                struct gfx_surface s = surface(pa, W, H, SIZES[k]);
                gfx_clear(&s, 0);
                gfx_fill(&s, x, 3, w, 5, 0xFF0000FF);
                int ax0, ay0, ax1, ay1, bx0, by0, bx1, by1;
                drawn(pa, &ax0, &ay0, &ax1, &ay1);
                gfx_clear(&s, 0);
                gfx_rrect(&s, x + w, 3, w, 5, 0, 0xFF00FF00);
                drawn(pa, &bx0, &by0, &bx1, &by1);
                CHECK(ax1 == bx0, "gap or overlap at %d %%: x %d w %d: %d, %d", SIZES[k], x, w, ax1, bx0);
                gfx_clear(&s, 0);
                gfx_fill(&s, 3, x, 5, w, 0xFF0000FF);
                drawn(pa, &ax0, &ay0, &ax1, &ay1);
                CHECK(ay0 == gfx_px(x, SIZES[k]) && ay1 == gfx_px(x + w, SIZES[k]), "rows at %d %%: %d %d", SIZES[k], x, w);
            }
}

/* A line of 1 keeps its whole thickness next to what is drawn from the following logical pixel on, even after it,
 * and over what was drawn up to it before; it stays inside its damage */
static void lines(void)
{
    enum { LONG = 400, ACROSS = 4 };
    const uint32_t line = 0xFFFFFFFF, area = 0xFF0000FF;
    for (int k = 0; k < 4; k++)
        for (int level = 0; level < 2; level++)
            for (int before = 0; before < 2; before++)
                for (int v = 0; v <= 200; v++) {
                    int p = SIZES[k];
                    struct gfx_surface s = surface(pa, level ? ACROSS : LONG, level ? LONG : ACROSS, p);
                    gfx_clear(&s, 0);
                    for (int step = 0; step < 2; step++) {
                        bool is_line = step == before;              /* before: the area first, then the line */
                        int at = is_line ? v : before ? 0 : v + 1, len = is_line ? 1 : before ? v : LONG;
                        gfx_fill(&s, level ? 0 : at, level ? at : 0, level ? ACROSS : len, level ? len : ACROSS,
                                 is_line ? line : area);
                    }
                    int first = LONG, n = 0;
                    for (int i = 0; i < LONG; i++)
                        if (pa[level ? i * ACROSS : i] == (line & 0xFFFFFF)) { if (i < first) first = i; n++; }
                    CHECK(n == gfx_line_px(1, p) && first >= gfx_px_floor(v, p) && first + n <= gfx_px_ceil(v + 1, p),
                          "%s line %d at %d %%, area %s: %d pixels from %d", level ? "level" : "upright", v, p,
                          before ? "before" : "after", n, first);
                }
}

/* Whatever is drawn inside a logical rectangle stays inside that rectangle rounded outwards */
static void damage(void)
{
    static const char *const WHAT[] = { "line across", "line down", "fill", "rrect", "border", "cells", "gradient", "icon", "app icon", "text" };
    for (int k = 0; k < 4; k++)
        for (int what = 0; what < 10; what++)
            for (int x = 0; x < 24; x++) {
                int p = SIZES[k], w = 40, h = 40, y = x;
                if (what == 0) h = 1;
                if (what == 1) w = 1;
                if (what == 7) w = h = 12;
                if (what == 8) w = h = 32;
                if (what == 9) { w = 16; h = gfx_font_height(GFX_BODY); }
                struct gfx_surface s = surface(pa, W, H, p);
                gfx_clear(&s, 0);
                switch (what) {
                case 0: case 1: case 2: gfx_fill(&s, x, y, w, h, 0xFFFFFFFF); break;
                case 3: gfx_rrect(&s, x, y, w, h, 4, 0xFFFFFFFF); break;
                case 4: gfx_rrect_border(&s, x, y, w, h, 4, 1, 0xFFFFFFFF); break;
                case 5: gfx_cells(&s, x, y, w, h, 0xFFFFFFFF); break;
                case 6: gfx_gradient_v(&s, x, y, w, h, 0xFFFFFFFF, 0xFFFFFFFF); break;
                case 7: icon12(&s, "gear", x, y, 0xFFFFFFFF); break;
                case 8: appicon_draw(&s, x, y, 32, appicon_builtin("prefs"), APPICON_BYTES, "prefs", "prefs"); break;
                case 9: gfx_text(&s, GFX_BODY, x, y, "HI", 0xFFFFFFFF); break;
                }
                int x0, y0, x1, y1;
                drawn(pa, &x0, &y0, &x1, &y1);
                CHECK(x1 > x0, "%s at %d %% draws nothing", WHAT[what], p);
                CHECK(x0 >= gfx_px_floor(x, p) && y0 >= gfx_px_floor(y, p) && x1 <= gfx_px_ceil(x + w, p) && y1 <= gfx_px_ceil(y + h, p),
                      "%s at %d %% leaves its damage: %d,%d %d,%d for %d,%d %dx%d", WHAT[what], p, x0, y0, x1, y1, x, y, w, h);
            }
}

/* Redrawing one damaged rectangle of a finished picture gives the finished picture again */
static void redraw(void)
{
    static uint32_t full[SHEET_W * 3 / 2 * SHEET_H * 3 / 2], part[SHEET_W * 3 / 2 * SHEET_H * 3 / 2];
    for (int k = 0; k < 4; k++) {
        int p = SIZES[k], w = SHEET_W * p / 100, h = SHEET_H * p / 100;
        struct gfx_surface a = surface(full, w, h, p), b = surface(part, w, h, p);
        draw_sheet(&a);
        for (int n = 0; n < 60; n++) {
            int x = (n * 97) % 600, y = (n * 53) % 370, dw = 1 + n % 40, dh = 1 + n % 23;
            for (int i = 0; i < w * h; i++) part[i] = full[i];
            for (int j = gfx_px_floor(y, p); j < gfx_px_ceil(y + dh, p) && j < h; j++)
                for (int i = gfx_px_floor(x, p); i < gfx_px_ceil(x + dw, p) && i < w; i++) part[j * w + i] = 0x00FF00FF;
            gfx_clip_base(&b, x, y, x + dw, y + dh);
            draw_sheet(&b);
            gfx_clip_base(NULL, 0, 0, 0, 0);
            long wrong = 0;
            for (int i = 0; i < w * h; i++) wrong += part[i] != full[i];
            CHECK(!wrong, "redraw of %d,%d %dx%d at %d %%: %ld pixels differ", x, y, dw, dh, p, wrong);
        }
    }
}

/* A text's width is its logical width, and each character stays at its logical column */
static void columns(void)
{
    for (int k = 0; k < 4; k++)
        for (int f = 0; f < GFX_FONT_COUNT; f++) {
            int p = SIZES[k], a = gfx_font_advance(f);
            struct gfx_surface s = surface(pa, W, H, p);
            CHECK(gfx_text(&s, f, 0, 0, "abc", 0xFFFFFFFF) == 3 * a && gfx_text_width(f, "abc") == 3 * a, "width of face %d", f);
            for (int col = 0; col < 12; col++) {
                char text[16];
                for (int i = 0; i < col; i++) text[i] = ' ';
                text[col] = 'H'; text[col + 1] = 0;
                gfx_clear(&s, 0);
                gfx_text(&s, f, 1, 2, text, 0xFFFFFFFF);
                int x0, y0, x1, y1;
                drawn(pa, &x0, &y0, &x1, &y1);
                CHECK(x0 >= gfx_px(1 + col * a, p) - 1 && x1 <= gfx_px(1 + (col + 1) * a, p) + 1,
                      "face %d at %d %%: column %d is at %d..%d, its cell at %d..%d", f, p, col, x0, x1,
                      gfx_px(1 + col * a, p), gfx_px(1 + (col + 1) * a, p));
            }
        }
}

/* Every face at every size: capitals are as high as the size says, to a row, and two letters or digits next to
 * each other in the narrowest cells have no pixel that both ink solidly */
static void letters(void)
{
    static const char AL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    for (int k = 0; k < GFX_SCALED_COUNT; k++)
        for (int f = 0; f < GFX_FONT_COUNT; f++) {
            int p = k == 0 ? 90 : k == 1 ? 125 : 150;
            const struct gfx_font *face = &gfx_fonts_scaled[k][f];
            const uint8_t *abits, *bbits;
            int high = -gfx_glyph_find(f, 'H', NULL)->y, real = -scaled_glyph(face, 'H', &abits)->y;
            CHECK(abs(real * 100 - high * p) <= 100, "face %d at %d %%: capitals %d rows, %d at 100 %%", f, p, real, high);
            for (const char *a = AL; *a; a++)
                for (const char *b = AL; *b; b++) {
                    const struct gfx_glyph *g = scaled_glyph(face, *a, &abits), *h = scaled_glyph(face, *b, &bbits);
                    int cell = gfx_font_advance(f) * p / 100, solid = 0;
                    for (int y = 0; y < g->h; y++)
                        for (int x = 0; x < g->w; x++) {
                            int i = g->x + x - cell - h->x, j = g->y + y - h->y;
                            if (i >= 0 && i < h->w && j >= 0 && j < h->h) solid += abits[y * g->w + x] > 96 && bbits[j * h->w + i] > 96;
                        }
                    CHECK(!solid, "face %d at %d %%: %c runs into %c", f, p, *a, *b);
                }
        }
}

/* The horizontal box lines of neighbouring cells join */
static void boxes(void)
{
    for (int k = 0; k < 4; k++) {
        int p = SIZES[k];
        struct gfx_surface s = surface(pa, W, H, p);
        gfx_clear(&s, 0);
        gfx_text(&s, GFX_BODY, 3, 0, "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80", 0xFFFFFFFF);
        int x0, y0, x1, y1;
        drawn(pa, &x0, &y0, &x1, &y1);
        CHECK(x0 == gfx_px(3, p) && x1 == gfx_px(3 + 7 * 8, p), "box line at %d %%: %d..%d", p, x0, x1);
        for (int x = x0; x < x1; x++) CHECK(pa[y0 * W + x], "box line at %d %% has a hole at %d", p, x);
    }
}

static void identity(void)
{
    static uint32_t a[SHEET_W * SHEET_H], b[SHEET_W * SHEET_H];
    struct gfx_surface s = surface(a, SHEET_W, SHEET_H, 100), t = surface(b, SHEET_W, SHEET_H, 100);
    t.scale = 100;                                  /* written as a number, not by gfx_set_scale */
    draw_sheet(&s);
    draw_sheet(&t);
    long wrong = 0;
    for (int i = 0; i < SHEET_W * SHEET_H; i++) wrong += a[i] != b[i];
    CHECK(!wrong, "scale 100 differs from scale 0 in %ld pixels", wrong);
}

/* dir/sheet-<percent>.ppm */
static void write_sheets(const char *dir)
{
    static uint32_t px[SHEET_W * 3 / 2 * SHEET_H * 3 / 2];
    for (int k = 0; k < 4; k++) {
        int p = SIZES[k], w = SHEET_W * p / 100, h = SHEET_H * p / 100;
        struct gfx_surface s = surface(px, w, h, p);
        draw_sheet(&s);
        char path[1024];
        snprintf(path, sizeof(path), "%s/sheet-%d.ppm", dir, p);
        FILE *f = fopen(path, "wb");
        if (!f) { perror(path); exit(2); }
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; i++) { uint8_t c[3] = { px[i] >> 16, px[i] >> 8, px[i] }; fwrite(c, 1, 3, f); }
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    unpacker();
    load_atlases();
    icons_in_step();
    rounding();
    tiling();
    lines();
    damage();
    redraw();
    columns();
    boxes();
    letters();
    identity();
    if (argc > 1) write_sheets(argv[1]);
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
