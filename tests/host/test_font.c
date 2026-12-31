/* Host-side tests for the glyph lookup of gui/gfx.c and the atlas of gui/gfx_fontdata.c: every character the
 * faces promise is found, anything else gives '?', and the drawn box characters join across cells.
 * Run with tools/font-test.sh (needs only the build machine's C compiler). */
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include "gfx.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* What a terminal needs beyond Latin text, in the body and bold faces (tools/genfont.py, TERM and DRAWN) */
static const uint16_t singles[] = { 0x2190, 0x2191, 0x2192, 0x2193, 0x279c, 0x2026, 0x2022, 0x2013, 0x2014,
                                    0x2018, 0x2019, 0x201c, 0x201d, 0x25cf, 0x276f, 0x2713, 0x2717 };
/* Not in any face: Powerline, a private use code, CJK, an emoji, the cell after the block elements */
static const uint32_t absent[] = { 0xe0a0, 0xe0b0, 0xe0d4, 0xf000, 0x4e2d, 0x1f600, 0x25a0, 0x24ff, 0x10ffff };

#define CW 8
#define CH 20
#define W (3 * CW)
#define H (3 * CH)
static uint32_t px[W * H];
static struct gfx_surface surf;

static void clear(void) { gfx_surface_init(&surf, px, W, H, W); gfx_clear(&surf, 0xFF000000u); }
static bool lit(int x, int y) { return (px[y * W + x] & 0xFFFFFF) == 0xFFFFFF; }
static void put(int col, int row, uint32_t cp)             /* one character into cell (col, row), as UTF-8 */
{
    char s[4] = { (char)(0xE0 | (cp >> 12)), (char)(0x80 | ((cp >> 6) & 63)), (char)(0x80 | (cp & 63)), 0 };
    gfx_text(&surf, GFX_BODY, col * CW, row * CH, s, 0xFFFFFFFFu);
}

/* Lit pixels of a row (or a column) inside the three cells, as a count, and whether they form one run */
static int run_h(int y, bool *whole) { int n = 0; for (int x = 0; x < W; x++) n += lit(x, y); *whole = n == W; return n; }
static int run_v(int x, bool *whole) { int n = 0; for (int y = 0; y < H; y++) n += lit(x, y); *whole = n == H; return n; }

/* Three of `cp` side by side (or stacked) must make `lines` unbroken lines from edge to edge and nothing else */
static void joins(uint32_t cp, bool vertical, int lines)
{
    clear();
    for (int i = 0; i < 3; i++) put(vertical ? 1 : i, vertical ? i : 1, cp);
    int full = 0, partial = 0;
    for (int k = 0; k < (vertical ? W : H); k++) {
        bool whole;
        int n = vertical ? run_v(k, &whole) : run_h(k, &whole);
        if (whole) full++; else if (n) partial++;
    }
    CHECK(full == lines);
    CHECK(partial == 0);
}

/* The pixels on the edge between cell (1, 1) holding `a` and its neighbour holding `b` must be the same on both sides */
static void meets(uint32_t a, uint32_t b, bool below)
{
    clear();
    put(1, 1, a);
    put(below ? 1 : 2, below ? 2 : 1, b);
    int same = 0, any = 0;
    for (int k = 0; k < (below ? CW : CH); k++) {
        bool p = below ? lit(CW + k, 2 * CH - 1) : lit(2 * CW - 1, CH + k);
        bool q = below ? lit(CW + k, 2 * CH) : lit(2 * CW, CH + k);
        same += p == q; any += p;
    }
    CHECK(same == (below ? CW : CH));
    CHECK(any > 0);
}

int main(void)
{
    CHECK(gfx_font_advance(GFX_BODY) == CW && gfx_font_height(GFX_BODY) == CH);
    CHECK(gfx_font_advance(GFX_BOLD) == CW && gfx_font_height(GFX_BOLD) == CH);

    /* printable ASCII: every face, found by index, and it is the right glyph */
    for (int f = 0; f < GFX_FONT_COUNT; f++)
        for (uint32_t cp = 0x20; cp < 0x7f; cp++) {
            const struct gfx_glyph *g = gfx_glyph_find(f, cp, NULL);
            CHECK(g && g->cp == cp);
        }
    /* the terminal set: in the body and the bold face */
    for (int f = GFX_BODY; f <= GFX_BOLD; f++) {
        const uint8_t *bits = NULL;
        for (unsigned i = 0; i < sizeof(singles) / sizeof(singles[0]); i++) {
            const struct gfx_glyph *g = gfx_glyph_find(f, singles[i], &bits);
            CHECK(g && g->cp == singles[i] && bits && g->w && g->h);
        }
        for (uint32_t cp = 0x2500; cp <= 0x259f; cp++) {
            const struct gfx_glyph *g = gfx_glyph_find(f, cp, &bits);
            CHECK(g && g->cp == cp && bits && g->w && g->h);
            CHECK(g && g->x >= 0 && g->x + g->w <= CW);                             /* inside its cell */
            CHECK(g && g->y >= -(gfx_fonts[f].ascent + 1) && g->y + g->h <= gfx_fonts[f].descent + 1);
        }
        /* the bold face shows the body face's line characters: the very same bitmap */
        const uint8_t *b0, *b1;
        gfx_glyph_find(GFX_BODY, 0x2500, &b0); gfx_glyph_find(GFX_BOLD, 0x2500, &b1);
        CHECK(b0 == b1);
    }
    /* anything else: the glyph of '?', in every face, and no NULL */
    for (int f = 0; f < GFX_FONT_COUNT; f++) {
        const uint8_t *q, *bits;
        const struct gfx_glyph *qm = gfx_glyph_find(f, '?', &q);
        for (unsigned i = 0; i < sizeof(absent) / sizeof(absent[0]); i++) {
            const struct gfx_glyph *g = gfx_glyph_find(f, absent[i], &bits);
            CHECK(g == qm && bits == q);
        }
    }
    CHECK(gfx_glyph_find(GFX_SMALL, 0x2500, NULL)->cp == '?');      /* the small and large faces have no line characters */
    CHECK(gfx_glyph_find(GFX_LARGE, 0x2588, NULL)->cp == '?');
    CHECK(gfx_glyph_find(-1, 'A', NULL)->cp == 'A' && gfx_glyph_find(99, 'A', NULL)->cp == 'A');

    /* every Vietnamese letter is in every face, with room for two marks above it and one below */
    static const uint32_t viet[][2] = { { 0xc0, 0xc3 }, { 0xc8, 0xca }, { 0xcc, 0xcd }, { 0xd2, 0xd5 }, { 0xd9, 0xda },
        { 0xdd, 0xdd }, { 0xe0, 0xe3 }, { 0xe8, 0xea }, { 0xec, 0xed }, { 0xf2, 0xf5 }, { 0xf9, 0xfa }, { 0xfd, 0xfd },
        { 0x102, 0x103 }, { 0x110, 0x111 }, { 0x128, 0x129 }, { 0x168, 0x169 }, { 0x1a0, 0x1a1 }, { 0x1af, 0x1b0 },
        { 0x1ea0, 0x1ef9 } };
    for (int f = 0; f < GFX_FONT_COUNT; f++)
        for (unsigned i = 0; i < sizeof(viet) / sizeof(viet[0]); i++)
            for (uint32_t cp = viet[i][0]; cp <= viet[i][1]; cp++) {
                const struct gfx_glyph *g = gfx_glyph_find(f, cp, NULL);
                CHECK(g && g->cp == cp && g->w && g->h);
                int over = f == GFX_LARGE ? 0 : 1;      /* in the small sizes a few capitals reach one row higher */
                CHECK(g && g->y >= -(gfx_fonts[f].ascent + 1 + over) && g->y + g->h <= gfx_fonts[f].descent + 1);
            }

    /* the heavier face is a drop-in for the small one: the same cell and the same characters */
    const struct gfx_font *sm = &gfx_fonts[GFX_SMALL], *sb = &gfx_fonts[GFX_SEMIBOLD];
    CHECK(sb->advance == sm->advance && sb->ascent == sm->ascent && sb->descent == sm->descent && sb->count == sm->count);
    for (int i = 0; i < sm->count && i < sb->count; i++) CHECK(sm->glyphs[i].cp == sb->glyphs[i].cp);

    /* lines go on from cell to cell without a gap */
    joins(0x2500, false, 2); joins(0x2501, false, 4); joins(0x2550, false, 4);     /* light, heavy, double; rows */
    joins(0x2502, true, 2);  joins(0x2503, true, 4);  joins(0x2551, true, 4);      /* and columns */
    /* corners, tees and crossings meet the straight lines beside and below them */
    static const uint32_t to_right[] = { 0x250c, 0x2514, 0x251c, 0x252c, 0x2534, 0x253c, 0x256d, 0x2570 };
    static const uint32_t to_below[] = { 0x250c, 0x2510, 0x251c, 0x2524, 0x252c, 0x253c, 0x256d, 0x256e };
    for (unsigned i = 0; i < sizeof(to_right) / sizeof(to_right[0]); i++) meets(to_right[i], 0x2500, false);
    for (unsigned i = 0; i < sizeof(to_below) / sizeof(to_below[0]); i++) meets(to_below[i], 0x2502, true);
    meets(0x2554, 0x2550, false); meets(0x2554, 0x2551, true);                      /* double */
    meets(0x250f, 0x2501, false); meets(0x250f, 0x2503, true);                      /* heavy */
    /* a full block fills its cell and nothing outside it */
    clear(); put(1, 1, 0x2588);
    int n = 0, in = 0;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) if (lit(x, y)) { n++; in += x >= CW && x < 2 * CW && y >= CH && y < 2 * CH; }
    CHECK(n == CW * CH && in == n);

    printf("font: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
