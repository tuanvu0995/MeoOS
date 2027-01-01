/* Host test of drivers/display_core.c: the rectangle copy and the plain-framebuffer backend */
#include <stdlib.h>
#include <string.h>
#include "display.h"
#include "test.h"

#define W 37
#define H 21

static uint32_t src[H][W], dst[H][W + 3];       /* the destination has a larger pitch */

static void fill(void)
{
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) src[y][x] = 0x00102030u + (uint32_t)(y * 256 + x);
    memset(dst, 0xEE, sizeof(dst));
}

/* Every destination pixel inside one of the (clipped) rectangles equals the source, every other is untouched */
static int matches(const struct display_rect *r, int n, int swapped)
{
    for (int y = 0; y < H; y++) for (int x = 0; x < W + 3; x++) {
        int in = 0;
        for (int i = 0; i < n; i++) if (x >= r[i].x0 && x < r[i].x1 && y >= r[i].y0 && y < r[i].y1 && x < W) in = 1;
        uint32_t s = x < W ? src[y][x] : 0;
        if (swapped) s = (s & 0xFF00FF00u) | (s >> 16 & 0xFF) | (s & 0xFF) << 16;
        if (dst[y][x] != (in ? s : 0xEEEEEEEEu)) return 0;
    }
    return 1;
}

/* A native driver, as a module registers it */
static int presents, wakes, restores;
static struct display nat;
static void nat_present(const void *s, int pitch, const struct display_rect *r, int n) { presents++; }
static bool nat_presented(uint32_t mark, uint64_t *when_us, void (*wake)(void))
{
    *when_us = 1234;
    return mark == 1;
}
static uint32_t nat_mark(void) { return 7; }
static void *nat_draw_begin(uint32_t *age, void (*wake)(void)) { return dst; }
static void nat_draw_end(void) { }
static const struct display *nat_open(void) { return &nat; }
static void nat_restore(bool final) { restores++; nat.mode.front = dst; }
static bool nat_flips(bool set, bool on, uint32_t *frames, uint32_t *lost)
{
    if (set) nat.caps = on ? DISPLAY_CAP_VSYNC : 0;
    if (frames) *frames = 5;
    return true;
}
static int nat_brightness(int percent) { return percent < 0 ? 40 : percent; }
static const struct display_native native_driver = { nat_open, nat_restore, nat_flips, nat_brightness };
static void woken(void) { wakes++; }

static void native_test(void)
{
    uint64_t when = 0;
    uint32_t frames = 0, age;
    SECTION("a native driver that registers, and is lost");
    nat.present = nat_present;
    nat.mark = nat_mark;
    nat.presented = nat_presented;
    nat.draw_begin = nat_draw_begin;
    nat.draw_end = nat_draw_end;
    CHECK(display_native_register(&native_driver) && !display_native_register(&native_driver));
    CHECK(!display_native_flips(false, false, &frames, NULL));          /* it does not have the screen yet */
    CHECK(display_brightness(-1) == -1);
    const struct display *d = display_open_native(NULL);
    CHECK(d && !d->cursor_set && !d->try_present && d->mark() == 7);
    if (!d) return;
    d->present(src, 4, NULL, 0);
    CHECK(presents == 1 && d->draw_begin(&age, woken) == dst);
    CHECK(display_native_flips(true, true, &frames, NULL) && frames == 5 && d->caps == DISPLAY_CAP_VSYNC);
    CHECK(display_brightness(-1) == 40 && display_brightness(70) == 70);
    CHECK(d->presented(1, &when, woken) && when == 1234 && !d->presented(2, &when, woken));
    CHECK(!d->mode.front);
    display_restore_firmware(false);
    CHECK(restores == 1 && d->mode.front == (void *)dst);     /* seen through the wrapper */

    display_module_lost(&nat, sizeof(nat));                             /* some other module */
    CHECK(!display_native_is_lost() && wakes == 0);
    display_module_lost(&native_driver, sizeof(native_driver));
    display_module_lost(&native_driver, sizeof(native_driver));
    CHECK(display_native_is_lost() && wakes == 1);                      /* who waited is woken, once */
    when = 0;
    CHECK(d->presented(2, &when, woken) && when == 1234);               /* nothing is waited for any more */
    d->present(src, 4, NULL, 0);
    d->draw_end();
    display_restore_firmware(true);
    CHECK(presents == 1 && restores == 1 && !d->draw_begin(&age, woken) && d->mark() == 0);
    CHECK(!display_native_flips(false, false, NULL, NULL) && !display_open_native(NULL) && display_brightness(-1) == -1);
}

int main(void)
{
    const struct display_rect full = { 0, 0, W, H };

    SECTION("display_copy_rects");
    fill();
    display_copy_rects(dst, sizeof(dst[0]), src, sizeof(src[0]), W, H, NULL, 0);
    CHECK(matches(&full, 1, 0));
    fill();
    struct display_rect some[3] = { { 2, 3, 10, 8 }, { 5, 5, 20, 6 }, { 30, 15, 37, 21 } };     /* two of them overlap */
    display_copy_rects(dst, sizeof(dst[0]), src, sizeof(src[0]), W, H, some, 3);
    CHECK(matches(some, 3, 0));
    fill();
    struct display_rect wild[4] = { { -5, -5, 4, 4 }, { 30, 18, 100, 100 }, { 8, 8, 8, 12 }, { 50, 2, 60, 4 } };  /* clipped, empty, outside */
    display_copy_rects(dst, sizeof(dst[0]), src, sizeof(src[0]), W, H, wild, 4);
    CHECK(matches(wild, 4, 0));

    SECTION("display_fb_open rejects bad descriptions");
    struct display_fb_info fb = { .base = dst, .width = W, .height = H, .pitch = sizeof(dst[0]), .format = DISPLAY_XRGB8888 };
    struct display_fb_info bad = fb;
    bad.base = NULL;            CHECK(!display_fb_open(&bad, "x"));
    bad = fb; bad.pitch = W * 4 - 4; CHECK(!display_fb_open(&bad, "x"));
    bad = fb; bad.pitch = W * 4 + 2; CHECK(!display_fb_open(&bad, "x"));
    bad = fb; bad.format = 0x1234;   CHECK(!display_fb_open(&bad, "x"));
    bad = fb; bad.width = 0;         CHECK(!display_fb_open(&bad, "x"));

    SECTION("plain framebuffer, XRGB");
    const struct display *d = display_fb_open(&fb, "test");
    CHECK(d && d->mode.width == W && d->mode.height == H && d->mode.pitch == (int)sizeof(dst[0]));
    CHECK(d && d->mode.front == dst && d->mode.format == DISPLAY_XRGB8888);
    CHECK(d && d->caps == 0 && !d->wait_vsync && !d->cursor_set && !d->cursor_move && !d->cursor_hide);
    fill();
    d->present(src, sizeof(src[0]), some, 3);
    CHECK(matches(some, 3, 0));
    fill();
    d->present(src, sizeof(src[0]), NULL, 0);
    CHECK(matches(&full, 1, 0));
    fill();
    d->present(dst, sizeof(dst[0]), NULL, 0);           /* the caller drew into the visible buffer itself */
    CHECK(matches(NULL, 0, 0));

    SECTION("plain framebuffer, XBGR (red and blue swapped while copying)");
    fb.format = DISPLAY_XBGR8888;
    d = display_fb_open(&fb, "test");
    CHECK(d && d->mode.front == NULL && d->mode.format == DISPLAY_XRGB8888);
    fill();
    d->present(src, sizeof(src[0]), wild, 4);
    CHECK(matches(wild, 4, 1));
    fill();
    d->present(src, sizeof(src[0]), NULL, 0);
    CHECK(matches(&full, 1, 1));

    SECTION("display_open without any backend linked");
    CHECK(display_open(800, 600) == NULL);
    d = display_fb_open(&fb, "test");
    CHECK(display_open_native(d) == d);                /* no native driver linked: the early one stays */
    native_test();
    return test_end("display_test");
}
