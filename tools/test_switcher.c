/* Host test for the window switcher (gui/switcher.c): layout, selection and scrolling, which pictures are kept,
 * downscaling, the backdrop, what draw() touches, and that every buffer is wiped and freed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "switcher.h"
#include "uitheme.h"

/* The drawing library leaves the top byte of a pixel to chance: compare colours without it */
#define RGB(c) ((c) & 0xFFFFFFu)

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

/* The allocator: counts what is out, checks that freed memory was wiped, and can be told to fail */
static size_t held;
static int blocks, budget = -1, dirty_frees;

static void *take(size_t n, void *arg)
{
    (void)arg;
    if (budget == 0) return NULL;
    if (budget > 0) budget--;
    void *p = malloc(n);
    memset(p, 0xAA, n);
    held += n;
    blocks++;
    return p;
}

static void give(void *p, size_t n, void *arg)
{
    (void)arg;
    for (size_t i = 0; i < n; i++)
        if (((const unsigned char *)p)[i]) { dirty_frees++; break; }
    held -= n;
    blocks--;
    free(p);
}

static struct switcher *open_n(int sw_w, int sw_h, int n)
{
    struct switcher_env env = { sw_w, sw_h, take, give, NULL, 0 };
    struct switcher *sw = switcher_open(&env, n);
    for (int i = 0; sw && i < n; i++) {
        struct switcher_item it = { 100 + i, "A window", "terminal", NULL, false };
        switcher_set_item(sw, i, &it);
    }
    return sw;
}

static uint32_t content[1000 * 800];

/* Give every wanted picture; returns how many were asked for */
static int fill(struct switcher *sw, bool visible_only)
{
    int n = 0, id;
    while ((id = switcher_next_wanted(sw, visible_only)) >= 0) {
        switcher_put_thumb(sw, id, content, 1000, 1000, 800);
        if (++n > 1000) break;
    }
    return n;
}

static int pictures(const struct switcher *sw, int count)
{
    int n = 0, w, h;
    for (int i = 0; i < count; i++) n += switcher_thumb_size(sw, 100 + i, &w, &h);
    return n;
}

static void test_layout(void)
{
    struct switcher_rect p, c, c2, d[SWITCHER_DIRTY_MAX];

    CHECK(!open_n(1920, 1080, 0));
    struct switcher *sw = open_n(1920, 1080, 4);
    p = switcher_panel(sw);
    CHECK(p.w == 16 + 4 * 192 + 3 * 6 && p.h == 16 + 146);
    CHECK(p.x == (1920 - p.w) / 2 && p.y == (1080 - p.h) / 2);
    CHECK(switcher_take_dirty(sw, d) >= 1 && d[0].w == 1920 && d[0].h == 1080);
    CHECK(switcher_take_dirty(sw, d) == 0);
    CHECK(switcher_cell(sw, 100, &c) && c.x == p.x + 8 && c.y == p.y + 8 && c.w == 192 && c.h == 146);
    switcher_close(sw);

    /* six columns and three rows at most; an incomplete last row starts at the left */
    sw = open_n(1920, 1080, 14);
    p = switcher_panel(sw);
    CHECK(p.w == 1198 && p.h == 466);
    CHECK(switcher_cell(sw, 100, &c) && switcher_cell(sw, 112, &c2) && c2.x == c.x && c2.y == c.y + 2 * 152);
    switcher_close(sw);

    /* a small screen holds fewer; a tiny one still one cell */
    sw = open_n(800, 600, 40);
    CHECK(switcher_panel(sw).w == 16 + 3 * 192 + 2 * 6 && switcher_panel(sw).h == 16 + 3 * 146 + 12);
    switcher_close(sw);
    sw = open_n(160, 120, 3);
    CHECK(switcher_panel(sw).w == 208 && switcher_panel(sw).h == 162);
    switcher_close(sw);
}

static void test_selection(void)
{
    struct switcher_rect c, d[SWITCHER_DIRTY_MAX];
    struct switcher *sw = open_n(1920, 1080, 27);       /* 6 columns, 5 rows of which the last holds 3 */

    CHECK(switcher_selected_id(sw) == 100);
    switcher_take_dirty(sw, d);
    switcher_step(sw, SWITCHER_NEXT);
    CHECK(switcher_selected_id(sw) == 101);
    CHECK(switcher_take_dirty(sw, d) == 2 && d[0].w == 192 && d[1].w == 192);
    switcher_step(sw, SWITCHER_PREV);
    switcher_step(sw, SWITCHER_PREV);                   /* wraps to the last, and scrolls to it */
    CHECK(switcher_selected_id(sw) == 126 && switcher_cell(sw, 126, &c) && !switcher_cell(sw, 100, &c));
    CHECK(switcher_take_dirty(sw, d) >= 1);
    switcher_step(sw, SWITCHER_NEXT);
    CHECK(switcher_selected_id(sw) == 100 && switcher_cell(sw, 100, &c));

    switcher_step(sw, SWITCHER_UP);
    CHECK(switcher_selected_id(sw) == 100);
    switcher_step(sw, SWITCHER_DOWN);
    CHECK(switcher_selected_id(sw) == 106);
    switcher_select(sw, 123);                           /* row 3, column 5 */
    switcher_step(sw, SWITCHER_DOWN);                   /* the last row has no column 5 */
    CHECK(switcher_selected_id(sw) == 126);
    switcher_step(sw, SWITCHER_DOWN);
    CHECK(switcher_selected_id(sw) == 126);
    switcher_step(sw, SWITCHER_UP);
    CHECK(switcher_selected_id(sw) == 120);
    switcher_select(sw, 999);
    CHECK(switcher_selected_id(sw) == 120);

    /* the wheel scrolls rows and takes the selection along */
    switcher_select(sw, 101);
    switcher_wheel(sw, 1);
    CHECK(switcher_selected_id(sw) == 107 && !switcher_cell(sw, 101, &c));
    switcher_wheel(sw, 100);
    CHECK(switcher_selected_id(sw) == 113 && switcher_cell(sw, 126, &c));
    switcher_wheel(sw, -100);
    CHECK(switcher_selected_id(sw) == 113 && switcher_cell(sw, 100, &c));

    /* hit test: inside a cell, in a gap, outside */
    CHECK(switcher_cell(sw, 108, &c) && switcher_hit(sw, c.x, c.y) == 108);
    CHECK(switcher_hit(sw, c.x + c.w - 1, c.y + c.h - 1) == 108);
    CHECK(switcher_hit(sw, c.x + c.w, c.y) == -1 && switcher_hit(sw, 0, 0) == -1);

    /* removing: before the selection, the selected one, down to nothing */
    switcher_select(sw, 108);
    switcher_remove(sw, 103);
    CHECK(switcher_count(sw) == 26 && switcher_selected_id(sw) == 108);
    switcher_remove(sw, 108);
    CHECK(switcher_selected_id(sw) == 109);
    switcher_select(sw, 126);
    switcher_remove(sw, 126);
    CHECK(switcher_selected_id(sw) == 125 && switcher_cell(sw, 125, &c));
    for (int i = 0; i < 27; i++) switcher_remove(sw, 100 + i);
    CHECK(switcher_count(sw) == 0 && switcher_selected_id(sw) == -1 && switcher_panel(sw).w == 0);
    switcher_step(sw, SWITCHER_NEXT);
    switcher_wheel(sw, 1);
    CHECK(switcher_next_wanted(sw, false) == -1 && switcher_hit(sw, 960, 540) == -1);
    switcher_close(sw);
}

static void test_pictures(void)
{
    enum { N = 60 };                                    /* 10 rows of 6 */
    int w, h;
    struct switcher *sw = open_n(1920, 1080, N);
    CHECK(switcher_next_wanted(sw, true) == 100);
    CHECK(fill(sw, true) == 18 && pictures(sw, N) == 18);
    CHECK(fill(sw, false) == 6 && pictures(sw, N) == 24);       /* and the row below */
    switcher_wheel(sw, 3);                                      /* rows 3 to 5: rows 2 to 6 are kept */
    CHECK(pictures(sw, N) == 12);
    CHECK(fill(sw, false) == 18 && pictures(sw, N) == SWITCHER_THUMBS_MAX);
    CHECK(blocks == 1 + SWITCHER_THUMBS_MAX);

    /* sizes keep the aspect and never grow */
    CHECK(switcher_thumb_size(sw, 118, &w, &h) && w == 137 && h == 110);    /* 1000 x 800 */
    switcher_put_thumb(sw, 118, content, 1000, 1000, 200);
    CHECK(switcher_thumb_size(sw, 118, &w, &h) && w == 176 && h == 35);
    switcher_put_thumb(sw, 118, content, 1000, 90, 60);
    CHECK(switcher_thumb_size(sw, 118, &w, &h) && w == 90 && h == 60);
    switcher_put_thumb(sw, 118, content, 1000, 1, 800);
    CHECK(switcher_thumb_size(sw, 118, &w, &h) && w == 1 && h == 110);

    /* nothing to show: the icon stays and the id is not asked for again */
    switcher_put_thumb(sw, 118, NULL, 0, 0, 0);
    CHECK(!switcher_thumb_size(sw, 118, &w, &h) && switcher_next_wanted(sw, false) == -1);

    /* a private window gets none, and loses the one it had */
    struct switcher_item secret = { 119, "Keys", "keyapp", NULL, true };
    CHECK(switcher_thumb_size(sw, 119, &w, &h));
    switcher_set_item(sw, 19, &secret);
    CHECK(!switcher_thumb_size(sw, 119, &w, &h) && switcher_next_wanted(sw, false) == -1);
    switcher_put_thumb(sw, 119, content, 1000, 1000, 800);
    CHECK(!switcher_thumb_size(sw, 119, &w, &h));
    switcher_put_thumb(sw, 100, content, 1000, 1000, 800);      /* far from the view: ignored */
    CHECK(!switcher_thumb_size(sw, 100, &w, &h));

    /* no memory for one picture */
    struct switcher_item plain = { 119, "Keys", "keyapp", NULL, false };
    switcher_set_item(sw, 19, &plain);
    budget = 0;
    CHECK(switcher_put_thumb(sw, 119, content, 1000, 1000, 800) == -1 && switcher_next_wanted(sw, false) == -1);
    budget = -1;
    switcher_close(sw);
    CHECK(blocks == 0 && held == 0);

    /* and none for the switcher itself */
    budget = 0;
    CHECK(!open_n(800, 600, 3));
    budget = -1;
}

static void test_downscale_and_draw(void)
{
    enum { W = 800, H = 600 };
    static uint32_t screen[W * H], out[W * H], again[W * H];
    struct gfx_surface src, dst;
    struct switcher_rect c, d[SWITCHER_DIRTY_MAX];
    gfx_surface_init(&src, screen, W, H, W);
    gfx_surface_init(&dst, out, W, H, W);

    for (int i = 0; i < 1000 * 800; i++) content[i] = 0x00336699u;
    for (int i = 0; i < W * H; i++) screen[i] = 0xFF204060u;
    struct switcher *sw = open_n(W, H, 2);
    fill(sw, true);

    /* icon and title are one group, centred under the picture: "A window" is 8 x 7 px, the group 78 */
    switcher_draw(sw, &dst, NULL, true);
    CHECK(switcher_cell(sw, 101, &c));
    int ly = c.y + 8 + 110 + 6 + 8, left = -1;
    for (int x = c.x; x < c.x + c.w && left < 0; x++)
        if (RGB(out[ly * W + x]) != RGB(UI_DS_DARK_BAR_BG)) left = x - c.x;
    CHECK(left >= (192 - 78) / 2 && left <= (192 - 78) / 2 + 1);

    /* without a backdrop only the panel is drawn */
    for (int i = 0; i < W * H; i++) out[i] = 0x11111111u;
    switcher_draw(sw, &dst, NULL, true);
    struct switcher_rect p = switcher_panel(sw);
    CHECK(RGB(out[0]) == RGB(0x11111111u) && RGB(out[p.y * W + p.x]) == RGB(UI_DS_DARK_LINE));
    CHECK(RGB(out[(p.y + 3) * W + p.x + 3]) == RGB(UI_DS_DARK_BAR_BG));

    /* the picture: the content's colour in the middle of the box; the selected cell is pink around it */
    CHECK(switcher_cell(sw, 100, &c));
    CHECK(RGB(out[(c.y + 8 + 55) * W + c.x + 8 + 88]) == RGB(0xFF336699u));
    CHECK(RGB(out[(c.y + 2) * W + c.x + 2]) == RGB(UI_DS_PINK));
    CHECK(switcher_cell(sw, 101, &c) && RGB(out[(c.y + 2) * W + c.x + 2]) == RGB(UI_DS_DARK_BAR_BG));
    switcher_draw(sw, &dst, NULL, false);
    CHECK(RGB(out[(p.y + 3) * W + p.x + 3]) == RGB(UI_DS_LIGHT_BAR_BG));

    /* a flat screen stays flat through the blur and back */
    switcher_blur(sw, &src);
    CHECK(switcher_take_dirty(sw, d) == 1 && d[0].w == W);
    switcher_draw(sw, &dst, NULL, true);
    CHECK(RGB(out[0]) == RGB(0xFF204060u) && RGB(out[W * H - 1]) == RGB(0xFF204060u));
    CHECK(RGB(out[(p.y - 1) * W + 400]) == RGB(0xFF204060u));

    /* a hard edge comes out soft, and only rises */
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) screen[y * W + x] = x < 400 ? 0xFF000000u : 0xFFFFFFFFu;
    switcher_blur(sw, &src);
    switcher_draw(sw, &dst, NULL, true);
    int between = 0, falls = 0;
    for (int x = 1; x < W; x++) {
        int v = out[x] & 255, u = out[x - 1] & 255;
        between += v > 0 && v < 255;
        falls += v < u;
    }
    CHECK((out[0] & 255) == 0 && (out[W - 1] & 255) == 255 && between >= 24 && between <= 48 && !falls);

    /* clipped drawing touches the clip only, gives the same pixels, and restores the surface's clip */
    struct switcher_rect clip = { p.x - 20, p.y - 20, 100, 60 };
    for (int i = 0; i < W * H; i++) again[i] = 0x11111111u;
    gfx_surface_init(&dst, again, W, H, W);
    switcher_draw(sw, &dst, &clip, true);
    int wrong = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            bool in = x >= clip.x && x < clip.x + clip.w && y >= clip.y && y < clip.y + clip.h;
            wrong += again[y * W + x] != (in ? out[y * W + x] : 0x11111111u);
        }
    CHECK(!wrong && dst.cx0 == 0 && dst.cy0 == 0 && dst.cx1 == W && dst.cy1 == H);
    switcher_close(sw);

    /* long and odd titles, and many rows with a scroll thumb: nothing outside the screen */
    sw = open_n(W, H, 40);
    const char *title = "A very long title of a window that cannot fit \xE2\x80\xA6 \xC3\xA9\xC3\xA9";
    struct switcher_item it = { 100, title, "", NULL, false };
    switcher_set_item(sw, 0, &it);
    gfx_surface_init(&dst, out, W, H, W);
    switcher_draw(sw, &dst, NULL, true);
    p = switcher_panel(sw);
    /* the thumb, at the top: its track leaves as much of the panel free above and below as the cells do */
    CHECK(RGB(out[(p.y + 8) * W + p.x + p.w - 4]) == RGB(UI_DS_DARK_LINE));
    CHECK(RGB(out[(p.y + 7) * W + p.x + p.w - 4]) == RGB(UI_DS_DARK_BAR_BG));
    CHECK(RGB(out[(p.y + p.h - 9) * W + p.x + p.w - 4]) == RGB(UI_DS_DARK_BAR_BG));
    switcher_wheel(sw, 100);
    switcher_draw(sw, &dst, NULL, true);
    CHECK(RGB(out[(p.y + p.h - 9) * W + p.x + p.w - 4]) == RGB(UI_DS_DARK_LINE));         /* at the bottom */
    CHECK(RGB(out[(p.y + p.h - 8) * W + p.x + p.w - 4]) == RGB(UI_DS_DARK_BAR_BG));
    switcher_close(sw);
}

int main(void)
{
    test_layout();
    test_selection();
    test_pictures();
    test_downscale_and_draw();
    CHECK(blocks == 0 && held == 0 && dirty_frees == 0);
    printf("switcher: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
