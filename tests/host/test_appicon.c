/* Host-side tests for lib/appicon.c: the format check, the system icons, and what appicon_draw() puts on a
 * surface for both formats and for the letter tile, at every interface size. Run: tools/appicon-test.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "appicon.h"
#include "gfx.h"
#include "uitheme.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static const int sizes[] = { 16, 24, 32, 48, 96 };

/* ---- stand-in for the surface: a canvas that keeps the pixels put on it, clipped ---- */
#define W 160
#define H 160
static uint32_t canvas[H][W];
static int fills;
static struct gfx_surface surface = { .w = W, .h = H, .cx1 = W, .cy1 = H };

int gfx_px(int v, int percent) { int n = v * percent + 50; return n / 100 - (n % 100 < 0); }

void gfx_image_real(struct gfx_surface *s, int x, int y, int w, int h, const uint32_t *argb)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int px = x + i, py = y + j;
            if (px < s->cx0 || px >= s->cx1 || py < s->cy0 || py >= s->cy1 || !(argb[j * w + i] >> 24)) continue;
            canvas[py][px] = argb[j * w + i];
            fills++;
        }
}

static void draw(int x, int y, int size, const void *icon, size_t len, const char *id, const char *name)
{
    memset(canvas, 0, sizeof(canvas));
    fills = 0;
    appicon_draw(&surface, x, y, size, icon, len, id, name);
}

/* Is the canvas the v3 icon's picture of size number i at (x, y), and nothing else? */
static int shows(const uint8_t *icon, int i, int x, int y)
{
    int n = sizes[i], at = 0;
    for (int k = 0; k < i; k++) at += sizes[k] * sizes[k];
    for (int j = 0; j < H; j++)
        for (int k = 0; k < W; k++) {
            uint32_t want = 0;
            if (k >= x && k < x + n && j >= y && j < y + n) {
                const uint8_t *c = icon + 8 + 4 * icon[8 + 1024 + at + (j - y) * n + (k - x)];
                if (c[3]) want = (uint32_t)c[3] << 24 | (uint32_t)c[2] << 16 | (uint32_t)c[1] << 8 | c[0];
            }
            if (canvas[j][k] != want) return 0;
        }
    return 1;
}

/* A valid format 2 icon, teal, with one dark pixel at (5, 5) of the 16 px mask */
static void v2_icon(uint8_t *b)
{
    memset(b, 0, APPICON_V2_BYTES);
    memcpy(b, APPICON_MAGIC, 4);
    b[4] = 2;
    b[5] = 2;
    b[8 + (5 * 16 + 5) / 2] = 5;                                /* x 5 is odd: the low half */
}

static void test_system_icons(void)
{
    static const char *const names[] = {
        "explorer", "terminal", "editor", "lara", "taskmgr", "keyapp", "prefs", "software", "calculator", "paint",
        "help", "video", "music", "photos", "archiver", "notes", "stickynotes", "calendar", "clock", "camera",
        "capture", "voicerecorder", "disks", "pdf", "trash", "contacts", "mail", "mediacodecs", "installer", "search", "sample", "item-folder", "item-documents", "item-downloads",
        "item-pictures", "item-music", "item-videos", "item-text", "item-code", "item-image", "item-audio",
        "item-video", "item-archive", "item-package", "item-pdf", "item-unknown", "item-drive", "item-usb",
        "item-network",
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const void *icon = appicon_builtin(names[i]);
        CHECK(icon && !appicon_check(icon, APPICON_BYTES));
    }
    CHECK(appicon_art()->count == sizeof(names) / sizeof(names[0]));
    CHECK(!appicon_builtin("nothing") && !appicon_builtin(NULL) && !appicon_builtin("explore"));
}

static void test_check(void)
{
    static uint8_t b[APPICON_BYTES + 1];
    memcpy(b, appicon_builtin("explorer"), APPICON_BYTES);
    CHECK(appicon_check(b, APPICON_BYTES) == 0);
    CHECK(appicon_check(b, APPICON_BYTES - 1) && appicon_check(b, APPICON_BYTES + 1) && appicon_check(b, APPICON_V2_BYTES));
    CHECK(appicon_check(NULL, APPICON_BYTES) && appicon_check(b, 0));
    static const int header[] = { 0, 4, 5, 6, 7, 8, 11 };      /* magic, version, reserved, color 0 */
    for (unsigned i = 0; i < sizeof(header) / sizeof(header[0]); i++) {
        b[header[i]] ^= 1;
        CHECK(appicon_check(b, APPICON_BYTES));
        b[header[i]] ^= 1;
    }
    b[8 + 1024] = 1;                                            /* the corner of the 16 px picture: outside the tile */
    CHECK(appicon_check(b, APPICON_BYTES));
    b[8 + 1024] = 0;
    b[APPICON_BYTES - 1] = 1;                                   /* the other corner, of the 96 px picture */
    CHECK(appicon_check(b, APPICON_BYTES));

    static uint8_t old[APPICON_V2_BYTES + 1];
    v2_icon(old);
    CHECK(appicon_check(old, APPICON_V2_BYTES) == 0);
    CHECK(appicon_check(old, APPICON_V2_BYTES - 1) && appicon_check(old, APPICON_V2_BYTES + 1));
    old[5] = APPICON_ACCENTS;
    CHECK(appicon_check(old, APPICON_V2_BYTES));
}

static void test_draw_v3(void)
{
    const uint8_t *icon = appicon_builtin("terminal");
    for (int i = 0; i < 5; i++) {
        draw(8, 8, sizes[i], icon, APPICON_BYTES, "terminal", "Terminal");
        CHECK(shows(icon, i, 8, 8));
        /* clipped at every edge: what is inside the surface is the same picture */
        int n = sizes[i];
        int at[4][2] = { { -n / 2, 8 }, { 8, -n / 2 }, { W - n / 2, 8 }, { 8, H - n / 2 } };
        for (int e = 0; e < 4; e++) {
            draw(at[e][0], at[e][1], n, icon, APPICON_BYTES, "terminal", NULL);
            CHECK(shows(icon, i, at[e][0], at[e][1]));
        }
    }
    draw(8, 8, 15, icon, APPICON_BYTES, "terminal", NULL);
    CHECK(fills == 0);
}

/* How far the canvas reaches from (0, 0) */
static void extent(int *w, int *h)
{
    *w = *h = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (canvas[y][x]) { if (x + 1 > *w) *w = x + 1; if (y + 1 > *h) *h = y + 1; }
}

/* An icon whose every size is opaque color 1 inside the tile; where 'half' is set, every second pixel of the
 * 96 px picture is transparent */
static void flat_icon(uint8_t *b, uint32_t argb, int half)
{
    memset(b, 0, APPICON_BYTES);
    memcpy(b, APPICON_MAGIC, 4);
    b[4] = APPICON_VERSION;
    b[8 + 4] = argb & 255; b[8 + 5] = argb >> 8 & 255; b[8 + 6] = argb >> 16 & 255; b[8 + 7] = argb >> 24;
    const uint8_t *tile = appicon_art()->tile;
    for (int i = 0; i < APPICON_PIXELS; i++) b[8 + 1024 + i] = tile[i] != 0;
    if (half)
        for (int y = 0; y < 96; y++)
            for (int x = y & 1; x < 96; x += 2) b[APPICON_BYTES - 96 * 96 + y * 96 + x] = 0;
}

static void test_scaled(void)
{
    static uint8_t icon[APPICON_BYTES];
    memcpy(icon, appicon_builtin("terminal"), sizeof(icon));
    static const int exact[][3] = { { 150, 16, 1 }, { 150, 32, 3 }, { 150, 64, 4 }, { 125, 0, 0 } };
    for (int k = 0; k < 3; k++) {                               /* a stored size in real pixels: one for one */
        surface.scale = exact[k][0];
        draw(0, 0, exact[k][1], icon, sizeof(icon), "terminal", NULL);
        CHECK(shows(icon, exact[k][2], 0, 0));
    }
    static const int cases[][3] = { { 90, 32, 29 }, { 125, 16, 20 }, { 125, 32, 40 }, { 125, 64, 80 }, { 100, 20, 20 },
                                    { 100, 64, 64 }, { 150, 96, 144 } };    /* the last one is enlarged */
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        surface.scale = cases[k][0];
        flat_icon(icon, 0xFF336699, 0);
        draw(0, 0, cases[k][1], icon, sizeof(icon), "flat", NULL);
        int w, h, n = cases[k][2];
        extent(&w, &h);
        CHECK(w == n && h == n && canvas[n / 2][n / 2] == 0xFF336699 && canvas[0][0] >> 24 < 64);    /* a faint corner */
    }
    surface.scale = 125;                                        /* the place is scaled too */
    draw(8, 16, 32, icon, sizeof(icon), "flat", NULL);
    CHECK(canvas[20 + 20][10 + 20] == 0xFF336699 && canvas[20 + 20][9] == 0 && canvas[19][10 + 20] == 0);

    surface.scale = 100;                                        /* averaged with alpha: the color stays */
    flat_icon(icon, 0xFFFF0000, 1);
    draw(0, 0, 64, icon, sizeof(icon), "half", NULL);
    CHECK((canvas[32][32] & 0xFFFFFF) == 0xFF0000);
    CHECK((canvas[32][32] >> 24) > 90 && (canvas[32][32] >> 24) < 170);
    uint32_t first = canvas[32][32];
    draw(0, 0, 64, icon, sizeof(icon), "half", NULL);          /* kept from before: the same */
    CHECK(canvas[32][32] == first);
    flat_icon(icon, 0xFF00FF00, 0);                             /* the same buffer, another icon */
    draw(0, 0, 64, icon, sizeof(icon), "half", NULL);
    CHECK(canvas[32][32] == 0xFF00FF00);
    for (int size = 20; size < 120; size++) {                   /* many sizes: old ones make room */
        draw(0, 0, size, icon, sizeof(icon), "flat", NULL);
        CHECK(canvas[size / 2][size / 2] == 0xFF00FF00);
    }
    surface.scale = 0;
}

static void test_draw_v2(void)
{
    static uint8_t buffer[APPICON_BYTES];                       /* as pkg_icon() hands it out: zeros behind */
    v2_icon(buffer);
    const uint8_t *tile = appicon_art()->tile;
    draw(0, 0, 16, buffer, sizeof(buffer), "old", "Old");
    CHECK(canvas[8][8] == (0xFF000000u | (UI_DS_TEAL & 0xFFFFFF)));
    CHECK(canvas[5][5] == (0xFF000000u | (UI_DS_APP_ICON_DARK & 0xFFFFFF)));
    CHECK(canvas[0][0] == 0 && canvas[0][8] >> 24 == tile[8]);
    for (int i = 1; i < 5; i++) {                               /* every size draws, inside its square */
        draw(0, 0, sizes[i], buffer, sizeof(buffer), "old", "Old");
        int n = sizes[i];
        CHECK((canvas[n / 2][n / 2] & 0xFFFFFF) == (UI_DS_TEAL & 0xFFFFFF) && !canvas[n][0] && !canvas[0][n]);
    }
}

/* The letter tile of (id, name) at 32 px equals that of (other id of the same color pair, letter) */
static int same_tile(const char *id, const char *name, const char *id2, const char *name2)
{
    static uint32_t first[H][W];
    draw(0, 0, 32, NULL, 0, id, name);
    memcpy(first, canvas, sizeof(first));
    draw(0, 0, 32, NULL, 0, id2, name2);
    return !memcmp(first, canvas, sizeof(first));
}

static void test_letter(void)
{
    CHECK(appicon_gradient_for("ab") == ('a' + 'b') % 6 && appicon_gradient_for(NULL) == 0);
    draw(0, 0, 96, NULL, 0, "f", "Files");                     /* 'f' = 102: pair 0, blue */
    CHECK((canvas[0][48] & 0xFF0000) > (canvas[95][48] & 0xFF0000) && canvas[0][0] == 0);
    int white = 0;
    for (int y = 24; y < 84; y++)
        for (int x = 24; x < 72; x++) white += (canvas[y][x] & 0xFFFFFF) == 0xFFFFFF;
    CHECK(white > 40);
    CHECK(same_tile("ab", "x", "ab", "X"));                     /* upper case */
    CHECK(!same_tile("ab", "x", "ab", "y"));
    CHECK(same_tile("ab", "\xc3\xa9t\xc3\xa9", "ab", "a"));     /* not A-Z or 0-9: the first such of the id */
    CHECK(same_tile("ab", "", "ab", NULL) && same_tile("ab", NULL, "ab", "a"));

    /* a buffer shorter than its format says is not read past its end (the sanitizer watches), nor is a bad one used */
    const uint8_t *icon = appicon_builtin("terminal");
    static const size_t shorter[] = { 1, APPICON_HEADER, APPICON_V2_BYTES, APPICON_BYTES - 1 };
    for (unsigned i = 0; i < sizeof(shorter) / sizeof(shorter[0]); i++) {
        uint8_t *cut = malloc(shorter[i]);
        memcpy(cut, icon, shorter[i]);
        draw(0, 0, 32, cut, shorter[i], "ab", "a");
        uint32_t corner = canvas[16][2];
        draw(0, 0, 32, NULL, 0, "ab", "a");
        CHECK(corner == canvas[16][2]);
        free(cut);
    }
    static uint8_t bad[APPICON_BYTES];
    memcpy(bad, icon, sizeof(bad));
    bad[8 + 1024] = 1;
    draw(0, 0, 32, bad, sizeof(bad), "ab", "a");
    CHECK(!shows(bad, 2, 0, 0));
}

int main(void)
{
    test_system_icons();
    test_check();
    test_draw_v3();
    test_draw_v2();
    test_scaled();
    test_letter();
    printf("appicon: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
