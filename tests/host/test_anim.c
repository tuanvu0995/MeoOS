/* Host tests for gui/anim.c and gui/winanim.c. Run through tools/anim-test.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "anim.h"
#include "winanim.h"
#include "winlayers.h"

static int setting = 1;
int setting_get_int(const char *key, int def) { (void)def; return strcmp(key, "ui.animations") ? 0 : setting; }

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const struct anim_pose frame = { 100, 50, 400, 300, 0 };
static const struct anim_pose chip = { 40, 0, 24, 24, 0 };

static void start(struct anim_set *s, int id, enum anim_kind kind, uint64_t now)
{
    struct anim_pose from, to;
    anim_poses(kind, frame, kind == ANIM_MINIMIZE || kind == ANIM_RESTORE ? &chip : NULL, &from, &to);
    CHECK(anim_start(s, id, kind, from, to, now));
}

static struct anim_step one_step(struct anim_set *s, uint64_t now)
{
    struct anim_step out[ANIM_MAX];
    CHECK(anim_step(s, now, out) == 1);
    return out[0];
}

static void test_curves(void)
{
    for (int c = ANIM_EASE_IN; c <= ANIM_EASE_IN_OUT; c++) {
        CHECK(anim_ease((enum anim_curve)c, 0) == 0);
        CHECK(anim_ease((enum anim_curve)c, ANIM_ONE) == ANIM_ONE);
        CHECK(anim_ease((enum anim_curve)c, ANIM_ONE * 2) == ANIM_ONE);
        uint32_t prev = 0;
        int drops = 0;
        for (uint32_t p = 0; p <= ANIM_ONE; p++) {
            uint32_t v = anim_ease((enum anim_curve)c, p);
            if (v < prev || v > ANIM_ONE) drops++;
            prev = v;
        }
        CHECK(drops == 0);
    }
    CHECK(anim_ease(ANIM_EASE_OUT, ANIM_ONE / 2) > ANIM_ONE / 2);
    CHECK(anim_ease(ANIM_EASE_IN, ANIM_ONE / 2) < ANIM_ONE / 2);
}

static void test_enable(void)
{
    setting = 1; CHECK(anim_enabled());
    setting = 0; CHECK(!anim_enabled());
    setting = 1;
}

static void test_run_and_idle(void)
{
    struct anim_set s = { 0 };
    struct anim_step out[ANIM_MAX];
    CHECK(!anim_active(&s));
    CHECK(anim_step(&s, 1000, out) == 0);

    start(&s, 7, ANIM_OPEN, 1000);
    CHECK(anim_active(&s) && anim_running(&s, 7) && !anim_running(&s, 8));
    struct anim_step a = one_step(&s, 1000);
    CHECK(a.pose.alpha == 0 && a.pose.w < frame.w && !a.done);
    struct anim_step b = one_step(&s, 17000);
    CHECK(b.pose.alpha > 0 && b.pose.w > a.pose.w && !memcmp(&b.prev, &a.pose, sizeof(a.pose)));
    struct anim_step c = one_step(&s, 5000000);                 /* a late frame ends it at the target */
    CHECK(c.done && c.pose.alpha == 255 && c.pose.x == frame.x && c.pose.w == frame.w && c.pose.h == frame.h);
    CHECK(!anim_active(&s));
    CHECK(anim_step(&s, 6000000, out) == 0);

    start(&s, 7, ANIM_OPEN, 1000);
    CHECK(one_step(&s, 500).pose.alpha == 0);                   /* a time before the start is the start */
}

static void test_reversal(void)
{
    struct anim_set s = { 0 };
    start(&s, 1, ANIM_OPEN, 0);
    struct anim_step a = one_step(&s, 40000);
    start(&s, 1, ANIM_CLOSE, 40000);                            /* turned back after 40 ms */
    struct anim_step b = one_step(&s, 40000);
    CHECK(!memcmp(&b.pose, &a.pose, sizeof(a.pose)));           /* no jump */
    CHECK(!one_step(&s, 79000).done);
    struct anim_step c = one_step(&s, 80000);                   /* the way back takes the same 40 ms */
    CHECK(c.done && c.pose.alpha == 0 && c.kind == ANIM_CLOSE);

    start(&s, 1, ANIM_MINIMIZE, 0);                             /* another kind: its full time, no jump */
    a = one_step(&s, 100000);
    start(&s, 1, ANIM_CLOSE, 100000);
    b = one_step(&s, 100000);
    CHECK(!memcmp(&b.pose, &a.pose, sizeof(a.pose)));
    CHECK(!one_step(&s, 259000).done);
    CHECK(one_step(&s, 260000).done);

    start(&s, 1, ANIM_OPEN, 0);                                 /* the same request again does not restart */
    one_step(&s, 80000);
    start(&s, 1, ANIM_OPEN, 80000);
    CHECK(one_step(&s, 200000).done);               /* opening takes 200 ms */
}

static void test_input(void)
{
    struct anim_set s = { 0 };
    CHECK(anim_takes_input(&s, 1));
    static const struct { enum anim_kind kind; bool input; } t[] = {
        { ANIM_OPEN, true }, { ANIM_CLOSE, false }, { ANIM_MINIMIZE, false }, { ANIM_RESTORE, true },
        { ANIM_MAXIMIZE, true }, { ANIM_UNMAXIMIZE, true },
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        anim_cancel_all(&s);
        start(&s, 1, t[i].kind, 0);
        CHECK(anim_takes_input(&s, 1) == t[i].input);
    }
}

static void test_table_and_cancel(void)
{
    struct anim_set s = { 0 };
    struct anim_pose last, from = frame, to = frame;
    for (int i = 1; i <= ANIM_MAX; i++) start(&s, i, ANIM_OPEN, 0);
    CHECK(!anim_start(&s, 99, ANIM_OPEN, from, to, 0));          /* full */
    start(&s, 1, ANIM_CLOSE, 0);                                /* a running one can still be redirected */
    CHECK(anim_cancel(&s, 2, &last) && last.alpha == 0);
    CHECK(!anim_cancel(&s, 2, &last));
    CHECK(anim_start(&s, 99, ANIM_OPEN, from, to, 0));          /* a slot is free again */
    anim_cancel_all(&s);
    CHECK(!anim_active(&s));
}

static void test_poses(void)
{
    struct anim_pose from, to;
    anim_poses(ANIM_MINIMIZE, frame, &chip, &from, &to);
    CHECK(from.alpha == 255 && from.w == frame.w && to.alpha == 0 && to.x == chip.x && to.w == chip.w);
    anim_poses(ANIM_RESTORE, frame, &chip, &from, &to);
    CHECK(from.alpha == 0 && from.x == chip.x && to.alpha == 255 && to.w == frame.w);
    anim_poses(ANIM_MAXIMIZE, frame, &chip, &from, &to);
    CHECK(from.alpha == 255 && to.alpha == 255 && from.w == chip.w && to.w == frame.w);
    anim_poses(ANIM_OPEN, frame, NULL, &from, &to);
    CHECK(from.w == 340 && from.h == 255 && from.x == 130 && from.alpha == 0 && to.w == frame.w);
}

/* The page allocator of the pictures, counted: every picture given to winanim is freed exactly once */
static int live_pics;
void *win_px_alloc(size_t bytes) { live_pics++; return malloc(bytes); }
void win_px_free(void *px, size_t bytes) { (void)bytes; live_pics--; free(px); }
int kprintf(const char *fmt, ...) { (void)fmt; return 0; }

static struct winanim_pic sized(int w, int h) { return (struct winanim_pic){ .px = winanim_pic_alloc(w, h), .w = w, .h = h }; }
static struct winanim_pic picture(void) { return sized(8, 8); }
static const struct winanim_pic no_picture = { .px = NULL };

static void test_pictures(void)
{
    struct display_rect r[WINANIM_RECTS], last;
    CHECK(winanim_on());                                        /* with or without a composer */
    CHECK(!winanim_active() && winanim_frame(0, r) == 0);

    CHECK(winanim_start(1, ANIM_CLOSE, frame, NULL, picture(), 0));
    CHECK(winanim_active() && winanim_running(1) && live_pics == 1);
    CHECK(winanim_frame(0, r) == 2);                            /* the pose left and the pose drawn */
    CHECK(winanim_frame(80000, r) == 2 && live_pics == 1);
    CHECK(r[0].x0 == frame.x && r[0].x1 == frame.x + frame.w && r[1].x0 > r[0].x0);
    CHECK(winanim_frame(160000, r) == 2);                       /* done: the picture goes with it */
    CHECK(!winanim_active() && live_pics == 0 && winanim_frame(176000, r) == 0);

    CHECK(winanim_start(1, ANIM_MAXIMIZE, frame, &chip, picture(), 0));
    CHECK(winanim_start(1, ANIM_UNMAXIMIZE, chip, &frame, picture(), 16000));       /* replaced, not added */
    CHECK(live_pics == 1);
    CHECK(winanim_start(1, ANIM_MINIMIZE, frame, &chip, no_picture, 32000));        /* the window draws itself */
    CHECK(live_pics == 0);
    CHECK(winanim_cancel(1, &last) && !winanim_cancel(1, &last));

    for (int i = 1; i <= ANIM_MAX; i++) CHECK(winanim_start(i, ANIM_CLOSE, frame, NULL, picture(), 0));
    CHECK(!winanim_start(99, ANIM_CLOSE, frame, NULL, picture(), 0));               /* full: freed at once */
    CHECK(live_pics == ANIM_MAX);
    CHECK(winanim_cancel(2, &last) && live_pics == ANIM_MAX - 1);
    winanim_cancel_all();
    CHECK(!winanim_active() && live_pics == 0);

}

/* The lock or a prompt comes up in the middle of a transition: it ends before the next frame, its layer and
 * picture are gone, and none starts while that stays up */
static void test_secure_gate(void)
{
    struct winanim_now now[ANIM_MAX];
    struct display_rect r[WINANIM_RECTS];
    CHECK(!winanim_gate(true, false, 100, 60));
    CHECK(winanim_start(1, ANIM_CLOSE, frame, NULL, sized(60, 40), 0));
    CHECK(winanim_frame(80000, r) == 2);                        /* half way */
    CHECK(!winanim_gate(true, false, 100, 60) && winanim_list(now) == 1);
    CHECK(winanim_gate(true, true, 100, 60));                   /* the prompt: draw all, by the CPU */
    CHECK(!winanim_active() && winanim_list(now) == 0 && live_pics == 0);
    CHECK(winanim_frame(96000, r) == 0);
    CHECK(!winanim_gate(true, true, 100, 60));                  /* nothing left to end */
    CHECK(!winanim_gate(false, false, 0, 0));
    /* the CPU composes: no room to fit into; a composer that appears or goes ends what runs */
    CHECK(winanim_start(1, ANIM_OPEN, frame, &chip, sized(400, 300), 0));
    CHECK(!winanim_gate(false, false, 100, 60) && winanim_running(1));
    CHECK(winanim_gate(true, false, 100, 60) && !winanim_running(1) && live_pics == 0);
    CHECK(winanim_start(1, ANIM_OPEN, frame, NULL, sized(40, 30), 0));
    setting = 0;
    CHECK(winanim_gate(true, false, 100, 60) && !winanim_on() && live_pics == 0);
    setting = 1;
}

/* Every picture has a place of its own in the composer's room; one that finds none starts no transition */
static void test_places(void)
{
    struct winanim_now now[ANIM_MAX];
    winanim_set_room(100, 60);
    CHECK(winanim_start(1, ANIM_CLOSE, frame, NULL, sized(60, 40), 0));
    CHECK(winanim_start(2, ANIM_CLOSE, frame, NULL, sized(40, 60), 0));    /* right of the first */
    CHECK(winanim_start(3, ANIM_CLOSE, frame, NULL, sized(60, 20), 0));    /* below the first */
    CHECK(!winanim_start(4, ANIM_CLOSE, frame, NULL, sized(10, 10), 0));   /* no room left: freed */
    CHECK(live_pics == 3 && winanim_list(now) == 3 && !winanim_running(4));
    CHECK(now[0].pic.x == 0 && now[0].pic.y == 0 && now[1].pic.x == 60 && now[1].pic.y == 0);
    CHECK(now[2].pic.x == 0 && now[2].pic.y == 40);
    CHECK(winanim_start(1, ANIM_MAXIMIZE, frame, &chip, sized(60, 40), 0));    /* its own place is free */
    winanim_cancel_all();
    CHECK(!winanim_start(1, ANIM_CLOSE, frame, NULL, sized(101, 10), 0) && live_pics == 0);
    winanim_set_room(0, 0);
}

/* The window room of a layer per window: places do not overlap, do not move and are reused */
static void test_layer_places(void)
{
    winlayers_reset(100, 200);
    struct winlayer *a = winlayers_place(1, 60, 50), *b = winlayers_place(2, 40, 50), *c = winlayers_place(3, 100, 100);
    CHECK(a && a->x == 0 && a->y == 0);
    CHECK(b && b->x == 60 && b->y == 0);
    CHECK(c && c->x == 0 && c->y == 50);
    c->drawn = 7;
    CHECK(winlayers_place(3, 100, 100) == c && c->drawn == 7);      /* the same size keeps place and picture */
    CHECK(!winlayers_place(4, 100, 60));                            /* only 50 rows are left */
    CHECK(!winlayers_place(4, 101, 1) && !winlayers_place(0, 1, 1));
    winlayers_drop(1);
    CHECK(!winlayers_find(1) && winlayers_find(2) == b);
    CHECK((a = winlayers_place(4, 60, 50)) && a->x == 0 && a->y == 0 && !a->drawn);
    CHECK(!winlayers_place(2, 70, 60) && !winlayers_find(2));       /* a new size gives the old place up */
    /* packing anew, and asking whether it would fit without moving anything */
    const struct winlayer want[2] = { { .id = 5, .w = 100, .h = 40 }, { .id = 6, .w = 100, .h = 90 } };
    b = winlayers_find(3);
    CHECK(!winlayers_fits(want, 2, 100, 129) && winlayers_fits(want, 2, 100, 130) && winlayers_find(3) == b);
    CHECK(winlayers_pack(want, 2, 100, 130) && winlayers_find(6)->y == 0 && winlayers_find(5)->y == 90);
    winlayers_reset(0, 0);
    CHECK(!winlayers_find(5) && !winlayers_place(1, 1, 1) && winlayers_fits(want, 0, 0, 0));
}

/* The CPU's version of a layer: a copy at full size and opacity, nothing in a rounded corner, half a fade */
static void test_layer_blend(void)
{
    uint32_t src[16 * 16], dst[16 * 16];
    for (int i = 0; i < 16 * 16; i++) src[i] = 0x808080, dst[i] = 0;
    const int all[4] = { 0, 0, 16, 16 };
    winlayers_blend(dst, 16, all, src, 16, 16, 0, 0, 16, 16, 255, 8);
    CHECK(dst[0] == 0 && dst[8 * 16 + 8] == 0x808080);
    winlayers_blend(dst, 16, all, src, 16, 16, 0, 0, 16, 16, 0, 0);
    CHECK(dst[0] == 0);
    winlayers_blend(dst, 16, all, src, 16, 16, 0, 0, 8, 8, 128, 0);
    CHECK(dst[0] == 0x404040);
}

/* One pixel of a stretched picture by the arithmetic of tools/venus/composer.comp, written as it stands there */
static uint32_t plain_sample(const uint32_t *src, int sw, int sh, int rx, int ry, int w, int h)
{
    int fx = (2 * rx + 1) * sw * 128 / w - 128, fy = (2 * ry + 1) * sh * 128 / h - 128;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    int px = fx >> 8, py = fy >> 8, qx = px + 1 < sw ? px + 1 : sw - 1, qy = py + 1 < sh ? py + 1 : sh - 1;
    uint32_t wx = (uint32_t)fx & 255, wy = (uint32_t)fy & 255, r = 0;
    for (int s = 0; s <= 16; s += 8) {
        uint32_t top = (src[py * sw + px] >> s & 255) * (256 - wx) + (src[py * sw + qx] >> s & 255) * wx;
        uint32_t low = (src[qy * sw + px] >> s & 255) * (256 - wx) + (src[qy * sw + qx] >> s & 255) * wx;
        r |= (top * (256 - wy) + low * wy + 32768) >> 16 << s;
    }
    return r;
}

/* The walk without divisions gives the composer's pixels at every size, also where drawing begins inside */
static void test_layer_stretch(void)
{
    static const int size[][4] = { { 64, 40, 80, 50 }, { 64, 40, 96, 60 }, { 64, 40, 57, 36 }, { 64, 40, 64, 50 },
                                   { 64, 40, 80, 40 }, { 1, 1, 9, 7 }, { 63, 37, 101, 11 }, { 64, 40, 64, 40 } };
    static uint32_t src[64 * 40], dst[110 * 70];
    uint32_t seed = 1;
    for (int i = 0; i < 64 * 40; i++) src[i] = seed = seed * 1664525u + 1013904223u;
    src[0] = src[1] = 0xffffffff;
    for (unsigned n = 0; n < sizeof size / sizeof size[0]; n++)
        for (int from = 0; from <= 5; from += 5) {
            const int *z = size[n], clip[4] = { 3 + from, 2 + from, 3 + z[2] - from, 2 + z[3] - from };
            int bad = 0;
            for (int i = 0; i < 110 * 70; i++) dst[i] = 0x123456;
            winlayers_blend(dst, 110, clip, src, z[0], z[1], 3, 2, z[2], z[3], 255, 0);
            for (int y = 0; y < 70; y++)
                for (int x = 0; x < 110; x++) {
                    bool in = x >= clip[0] && x < clip[2] && y >= clip[1] && y < clip[3];
                    uint32_t want = in ? plain_sample(src, z[0], z[1], x - 3, y - 2, z[2], z[3]) : 0x123456;
                    bad += dst[y * 110 + x] != want;
                }
            CHECK(bad == 0);
        }
}

/* Opening from the place that was pressed: starts there, invisible, and ends as the window */
static void test_open_from_point(void)
{
    struct anim_pose from, to;
    anim_poses(ANIM_OPEN, frame, &chip, &from, &to);
    CHECK(from.x == chip.x && from.y == chip.y && from.w == chip.w && from.h == chip.h && from.alpha == 0);
    CHECK(to.x == frame.x && to.w == frame.w && to.alpha == 255);
}

/* The CPU's zoom: the same places as the blend, inside the clip only */
static void test_layer_zoom(void)
{
    uint32_t src[16 * 16], dst[16 * 16];
    for (int i = 0; i < 16 * 16; i++) src[i] = 0x808080, dst[i] = 0;
    const int all[4] = { 0, 0, 16, 16 }, half[4] = { 0, 0, 16, 4 };
    winlayers_zoom(dst, 16, half, src, 16, 16, 0, 0, 8, 8, 255, 0);
    CHECK(dst[0] == 0x808080 && dst[3 * 16 + 7] == 0x808080 && dst[3 * 16 + 8] == 0 && dst[4 * 16] == 0);
    winlayers_zoom(dst, 16, all, src, 16, 16, -4, -4, 32, 32, 255, 0);         /* partly outside */
    CHECK(dst[0] == 0x808080 && dst[255] == 0x808080);
    for (int i = 0; i < 16 * 16; i++) dst[i] = 0;
    winlayers_zoom(dst, 16, all, src, 16, 16, 0, 0, 16, 16, 128, 0);
    CHECK(dst[0] >= 0x3f3f3f && dst[0] <= 0x414141);
    for (int i = 0; i < 16 * 16; i++) dst[i] = 0;
    winlayers_zoom(dst, 16, all, src, 16, 16, 0, 0, 16, 16, 255, 8);
    CHECK(dst[0] == 0 && dst[15 * 16 + 15] == 0 && dst[8 * 16 + 8] == 0x808080);
}

int main(void)
{
    test_layer_places();
    test_layer_blend();
    test_layer_stretch();
    test_layer_zoom();
    test_open_from_point();
    test_curves();
    test_enable();
    test_run_and_idle();
    test_reversal();
    test_input();
    test_table_and_cancel();
    test_poses();
    test_pictures();
    test_places();
    test_secure_gate();
    printf("anim: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
