/* frametest: "frame shown" requests against the running display server (docs/graphics/frame-timing.md, "Tests"). Only in a
 * test build (make TESTS=1). "frametest" runs everything that leaves the machine usable; "frametest lock" locks
 * the screen, checks the answer and leaves it locked. */
#ifdef C3_TESTS
#include "c3os.h"
#include "win.h"
#include "page.h"
#include "session.h"
#include "frame_test.h"
#include <string.h>

static int failed;

static void check(const char *what, bool ok)
{
    printf("frametest %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

/* The answer to request `serial`, skipping other events; false after `ms` */
static bool answer(int id, int serial, struct win_event *ev, uint32_t ms)
{
    uint32_t t0 = (uint32_t)(platform_time_us() / 1000);
    while ((uint32_t)(platform_time_us() / 1000) - t0 < ms)
        if (win_wait(id, ev, 50) == 1 && ev->type == WIN_EV_FRAME && ev->key == (uint32_t)serial) return true;
    return false;
}

static uint64_t when(const struct win_event *ev) { return (uint64_t)(uint32_t)ev->y << 32 | ev->ch; }

static int window(int x, int y, int w, int h)
{
    return win_create_ex(&(struct win_opts){ .size = sizeof(struct win_opts), .title = "frametest",
                                              .x = x, .y = y, .w = w, .h = h });
}

static void fill(int id, uint32_t colour)
{
    struct gfx_surface s;
    if (!win_surface(id, &s)) gfx_clear(&s, colour);
}

static int ask(int id, uint32_t colour)
{
    fill(id, colour);
    return win_request_frame(id, 0, 0, 4096, 4096);
}

/* One request, and its answer is `want` */
static bool gets(int id, uint32_t colour, int want)
{
    struct win_event ev;
    int serial = ask(id, colour);
    return serial > 0 && answer(id, serial, &ev, 2000) && ev.down == want;
}

static void shown_and_hidden(void)
{
    struct win_event ev;
    int id = window(40, 60, 200, 150);
    if (id < 0) { check("a window", false); return; }

    uint64_t t0 = platform_time_us(), last = 0;
    int serial = ask(id, 0x102030);
    check("a request is taken", serial > 0);
    check("only one at a time", win_request_frame(id, 0, 0, 10, 10) == -1);
    check("an empty rectangle is refused", win_request_frame(id, 500, 500, 10, 10) == -1);
    bool ok = answer(id, serial, &ev, 2000);
    check("shown: answered", ok && ev.down == WIN_FRAME_ESTIMATED && ev.x > 0 && when(&ev) >= t0);

    bool grows = true;
    for (int i = 0; i < 100; i++) {
        serial = ask(id, i & 1 ? 0xFF0000 : 0x00FF00);
        grows = grows && serial > 0 && answer(id, serial, &ev, 2000) && when(&ev) >= last;
        last = when(&ev);
    }
    check("100 in a row: each answered once, times only grow", grows);
    check("unchanged pixels are answered too", gets(id, 0x00FF00, WIN_FRAME_ESTIMATED) &&
                                               gets(id, 0x00FF00, WIN_FRAME_ESTIMATED));

    int cover = window(20, 40, 300, 250);
    task_sleep(300);
    t0 = platform_time_us();
    check("covered: not shown", gets(id, 0x123456, WIN_FRAME_NOT_SHOWN));
    check("... and not before 100 ms", platform_time_us() - t0 >= 90000);
    win_close(cover);
    task_sleep(300);
    check("uncovered: shown", gets(id, 0x654321, WIN_FRAME_ESTIMATED));

    win_test_minimize(id);
    check("minimised: not shown", gets(id, 0x111111, WIN_FRAME_NOT_SHOWN));
    win_test_restore(id);
    task_sleep(300);
    check("restored: shown", gets(id, 0x222222, WIN_FRAME_ESTIMATED));

    /* a queued stream of events does not hold the answer back */
    serial = ask(id, 0x333333);
    task_sleep(300);
    for (int i = 0; i < 20; i++) win_set_min_size(id, 100, 100), win_resize(id, 200 + (i & 1), 150);
    check("answered behind a queue of events", answer(id, serial, &ev, 2000));

    bool storm = true;
    for (int i = 0; i < 100; i++) {
        serial = ask(id, 0x444444);
        win_resize(id, 160 + i % 7 * 20, 120 + i % 5 * 10);
        storm = storm && serial > 0 && answer(id, serial, &ev, 2000);
    }
    check("resize storm: every request answered", storm);
    storm = true;
    for (int i = 0; i < 40; i++) {
        serial = ask(id, 0x555555);
        storm = win_test_fullscreen(id, !(i & 1)) && storm && serial > 0 && answer(id, serial, &ev, 2000);
    }
    check("full screen storm: every request answered", storm);
    win_close(id);
}

/* Keys typed while a request is pending all arrive, in order, and the answer does not wait behind them */
static void typing(void)
{
    struct win_event ev;
    int id = window(40, 60, 200, 150);
    while (win_wait(id, &ev, 100) == 1) { }                 /* the focus event and the like */
    int serial = ask(id, 0x123123);
    for (uint32_t i = 0; i < 200; i++) win_test_key(id, i);
    task_sleep(100);
    uint32_t keys = 0;
    int got = 0, at = -1;
    bool order = true;
    while (win_wait(id, &ev, 100) == 1) {
        if (ev.type == WIN_EV_KEY) order = order && ev.key == keys++;
        if (ev.type == WIN_EV_FRAME && ev.key == (uint32_t)serial) at = got;
        got++;
    }
    check("typing: every key, in order", serial > 0 && order && keys == 200);
    check("... and the answer went ahead of the queue", at >= 0 && at <= 8);
    win_close(id);
}

/* The server's side of a frame that the composer or the display loses, or delivers late. The fault is put where
 * the server asks, not into the composer itself. */
static void faults(void)
{
    struct win_event ev;
    if (!win_test_has_late_frames()) { printf("frametest skip: this display shows a frame at once\n"); return; }
    int id = window(40, 60, 200, 150);
    win_test_frame_fault(1);
    check("a lost frame: drawn again and answered", gets(id, 0x234234, WIN_FRAME_ESTIMATED));
    win_test_frame_fault(2);
    uint64_t t0 = platform_time_us();
    int serial = ask(id, 0x345345);
    bool ok = answer(id, serial, &ev, 3000);
    check("a late frame: not shown after a second, not before",
          ok && ev.down == WIN_FRAME_NOT_SHOWN && platform_time_us() - t0 >= 900000);
    win_test_frame_fault(0);
    check("... and the next one is shown", gets(id, 0x456456, WIN_FRAME_ESTIMATED));
    win_close(id);
}

/* While the device reads the screen's memory the server goes on, and the frame follows when it is free */
static void busy_screen(void)
{
    struct win_event ev;
    uint32_t turns0, turns1, wakes;
    int id = window(40, 60, 200, 150);
    gets(id, 0x565656, WIN_FRAME_ESTIMATED);
    if (!vgpu_test_hold_pixels || !vgpu_test_hold_pixels(true)) {
        printf("frametest skip: the screen is not on virtio-gpu\n");
        win_close(id);
        return;
    }
    if (composer_test_direct && composer_test_direct()) {
        /* the screen reads the composer's buffer: a frame goes out while the screen's own memory is held */
        check("screen memory held: a composed frame does not wait for it", gets(id, 0x676767, WIN_FRAME_ESTIMATED));
        vgpu_test_hold_pixels(false);
        win_close(id);
        return;
    }
    win_test_loop_stats(&turns0, &wakes);
    int serial = ask(id, 0x676767);
    bool early = answer(id, serial, &ev, 200);
    win_test_loop_stats(&turns1, &wakes);
    check("screen busy: the server loop goes on", turns1 - turns0 >= 10);
    check("... and nothing is reported as shown", !early);
    vgpu_test_hold_pixels(false);
    check("... and it follows once the screen is free",
          answer(id, serial, &ev, 2000) && ev.down == WIN_FRAME_ESTIMATED);

    /* what the screen is owed goes out while another window's picture still waits to be composed */
    int other = window(260, 60, 200, 150);
    uint32_t early_count = win_test_early_answers();
    bool all = true;
    for (int i = 0; i < 60; i++) {
        vgpu_test_hold_pixels(true);
        fill(id, i & 1 ? 0x787878 : 0x898989);
        win_present(id);
        task_sleep(20);
        vgpu_test_hold_pixels(false);
        task_sleep((uint32_t)(i % 17));
        serial = ask(other, i & 1 ? 0x9A9A9A : 0xABABAB);
        all = all && serial > 0 && answer(other, serial, &ev, 2000);
    }
    check("... and answers nothing that is not on its way", all && win_test_early_answers() == early_count);
    win_close(other);
    win_close(id);
}

static volatile int victim_window;

static void victim(void *arg)
{
    (void)arg;
    victim_window = window(60, 80, 160, 120);
    win_request_frame(victim_window, 0, 0, 100, 100);
    for (;;) task_sleep(1000);
}

static void killed(void)
{
    for (int i = 0; i < 20; i++) {
        victim_window = 0;
        int t = task_create("victim", victim, NULL, 8192, current_task->prio, NULL);
        while (t > 0 && !victim_window) task_sleep(1);
        if (i & 1) task_sleep(30);
        if (t > 0) task_kill(t);
        task_sleep(50);
    }
    int id = window(40, 60, 200, 150);
    check("killed with a request pending: the server goes on", id >= 0 && gets(id, 0x777777, WIN_FRAME_ESTIMATED));
    win_close(id);
}

/* ---- the second buffer ---- */

static volatile bool drawing;
static volatile int draw_window_id;

/* Full frames of one colour after another, as fast as the swaps allow */
static void draw_frames(void *arg)
{
    (void)arg;
    struct gfx_surface s;
    int gen = win_buffer_add(draw_window_id, &s);
    for (uint32_t colour = 1; drawing && gen > 0; colour += 0x040201) {
        while (drawing && (gen = win_back(draw_window_id, &s)) == WIN_BUF_BUSY) task_sleep(1);
        if (gen <= 0) break;
        gfx_clear(&s, colour);
        struct win_event ev;
        int serial = win_flip(draw_window_id, gen, 0, 0, s.w, s.h);
        if (serial > 0) answer(draw_window_id, serial, &ev, 2000);
    }
    drawing = false;
}

static void tearing(void)
{
    draw_window_id = window(40, 60, 320, 240);
    fill(draw_window_id, 0);
    drawing = true;
    int t = task_create("frames", draw_frames, NULL, 8192, current_task->prio, NULL);
    bool one = t > 0;
    for (uint32_t i = 0; i < 2000 && one && drawing; i++) {
        one = win_test_one_colour(draw_window_id);
        if (!(i & 7)) task_sleep(1);
    }
    check("tearing: what the server reads is never of two colours", one && drawing);
    drawing = false;
    task_sleep(200);
    win_close(draw_window_id);
}

/* One frame of `colour` into the second buffer: its answer */
static int flip(int id, int gen, uint32_t colour)
{
    struct gfx_surface s;
    struct win_event ev;
    if (win_back(id, &s) == gen) gfx_clear(&s, colour);
    int serial = win_flip(id, gen, 0, 0, 4096, 4096);
    return serial > 0 && answer(id, serial, &ev, 2000) ? ev.down : 0;
}

static uint32_t front_pixel(int id)
{
    struct gfx_surface s;
    return win_surface(id, &s) ? 0 : s.px[0] & 0xFFFFFF;
}

static void second_buffer(void)
{
    struct gfx_surface s;
    struct win_event ev;
    int id = window(40, 60, 200, 150);
    fill(id, 0x010101);
    int gen = win_buffer_add(id, &s);
    check("added, a copy of the front", gen > 0 && (s.px[0] & 0xFFFFFF) == 0x010101);
    check("flip: shown, and it is the front", flip(id, gen, 0x0000AA) == WIN_FRAME_ESTIMATED && front_pixel(id) == 0x0000AA);

    /* a present without a request means the back buffer */
    if (win_back(id, &s) == gen) gfx_clear(&s, 0x00BB00);
    win_present(id);
    task_sleep(100);
    check("a plain present swaps", front_pixel(id) == 0x00BB00);
    win_present(id);                                        /* the back buffer was not asked for since */
    task_sleep(100);
    check("... but not to a buffer the app has not taken", front_pixel(id) == 0x00BB00);

    /* a frame drawn before a resize, presented after it */
    win_resize(id, 240, 170);
    check("a resize ends the second buffer", win_back(id, &s) == WIN_BUF_GONE);
    check("late flip: not shown", flip(id, gen, 0xCC0000) == WIN_FRAME_NOT_SHOWN);
    fill(id, 0x020202);                                     /* fetches the surface of the new size */
    int gen2 = win_buffer_add(id, &s);
    check("a new generation", gen2 > 0 && gen2 != gen);
    check("late flip with a new buffer there: not shown",
          flip(id, gen, 0xCC0000) == WIN_FRAME_NOT_SHOWN && front_pixel(id) != 0xCC0000);

    /* the swap is made during the hold after a resize, and when it runs out */
    win_resize(id, 200, 150);
    fill(id, 0x030303);
    gen = win_buffer_add(id, &s);
    check("flip during the resize hold: shown", flip(id, gen, 0x0000DD) == WIN_FRAME_ESTIMATED && front_pixel(id) == 0x0000DD);
    win_resize(id, 220, 160);
    task_sleep(700);                                        /* past STAND_MS without a fetch */
    fill(id, 0x040404);
    gen = win_buffer_add(id, &s);
    check("after the hold ran out: shown", flip(id, gen, 0x00EE00) == WIN_FRAME_ESTIMATED);

    win_test_minimize(id);
    check("minimised: swapped, not shown", flip(id, gen, 0xEE0000) == WIN_FRAME_NOT_SHOWN && front_pixel(id) == 0xEE0000);
    win_test_restore(id);
    task_sleep(300);

    uint32_t draws = win_test_picture_draws();
    for (int i = 0; i < 30; i++) flip(id, gen, 0x101010 + i);
    check("swaps do not draw whole window pictures", win_test_picture_draws() - draws <= 2);

    int serial = ask(id, 0x050505);
    check("no drop while a request waits", serial > 0 && win_buffer_drop(id) == WIN_BUF_BUSY);
    answer(id, serial, &ev, 2000);
    check("dropped", win_buffer_drop(id) == 0 && win_back(id, &s) == WIN_BUF_GONE);

    win_test_fail_buffer(true);
    check("no memory: refused", win_buffer_add(id, &s) == WIN_BUF_NOMEM);
    check("... and the window goes on with one buffer", gets(id, 0x060606, WIN_FRAME_ESTIMATED));
    win_test_fail_buffer(false);
    win_close(id);

    /* closed with a swap and a resize under way: nothing is left behind */
    uint32_t total, free0, free1;
    page_stats(&total, &free0);
    for (int i = 0; i < 50; i++) {
        id = window(40, 60, 300, 200);
        fill(id, 0);
        gen = win_buffer_add(id, &s);
        win_flip(id, gen, 0, 0, 10, 10);
        if (i & 1) win_resize(id, 320, 210), win_buffer_add(id, &s);
        win_close(id);
    }
    task_sleep(500);
    page_stats(&total, &free1);
    check("closed: both buffers are freed", free1 + 64 >= free0);
}

/* The no-capture mark covers the second buffer: taken back, it holds until the frame without the secret is the
 * one shown. */
static void capture_mark(void)
{
    struct gfx_surface s;
    struct win_event ev;
    int id = window(40, 60, 200, 150);
    win_set_no_capture(id, true);
    int gen = win_buffer_add(id, &s);
    flip(id, gen, 0xAA0000);                                /* the secret is shown */
    win_test_hold_swaps(true);
    if (win_back(id, &s) == gen) gfx_clear(&s, 0x00AA00);
    int serial = win_flip(id, gen, 0, 0, 4096, 4096);
    win_set_no_capture(id, false);
    check("mark: holds while the swap waits", serial > 0 && win_test_excluded(id));
    win_test_hold_swaps(false);
    answer(id, serial, &ev, 2000);
    flip(id, gen, 0x00AA00);
    check("... and is gone once a later frame is shown", !win_test_excluded(id));
    win_test_hold_swaps(true);
    if (win_back(id, &s) == gen) gfx_clear(&s, 0x0000AA);
    serial = win_flip(id, gen, 0, 0, 4096, 4096);
    check("... for good: the next swap does not bring it back", serial > 0 && !win_test_excluded(id));
    win_test_hold_swaps(false);
    answer(id, serial, &ev, 2000);

    /* the swap never happens: a resize takes the buffer */
    win_set_no_capture(id, true);
    flip(id, gen, 0xAA0000);
    win_test_hold_swaps(true);
    if (win_back(id, &s) == gen) gfx_clear(&s, 0x00AA00);
    win_flip(id, gen, 0, 0, 4096, 4096);
    win_set_no_capture(id, false);
    win_resize(id, 210, 150);
    win_test_hold_swaps(false);
    check("... and holds when a resize dropped that swap", win_test_excluded(id));
    win_close(id);
}

/* A window that held a secret never brings it back, and a thumbnail made while a swap waits is not kept */
static void stale_pictures(void)
{
    static uint32_t pixels[WIN_THUMB_BYTES / 4];
    struct gfx_surface s;
    struct win_event ev;
    int w = 0, h = 0;
    int id = window(40, 60, 200, 150);
    win_test_give_to_user(id);
    win_set_no_capture(id, true);
    int gen = win_buffer_add(id, &s);
    flip(id, gen, 0xAA0000);                                /* the secret is shown */
    flip(id, gen, 0x00AA00);                                /* and then what may be seen */
    win_set_no_capture(id, false);
    flip(id, gen, 0x00AA00);
    check("secret: the back buffer no longer holds it", win_back(id, &s) == gen && (s.px[0] & 0xFFFFFF) == 0x00AA00);
    win_present(id);                                        /* a swap without drawing */
    task_sleep(100);
    check("... and a swap without drawing does not show it", front_pixel(id) == 0x00AA00);
    flip(id, gen, 0x111111);
    flip(id, gen, 0x222222);
    check("the mark gone and both buffers clean: no more copies",
          win_back(id, &s) == gen && (s.px[0] & 0xFFFFFF) == 0x111111);

    task_sleep(1500);                                       /* a new thumbnail is due */
    win_test_hold_swaps(true);
    if (win_back(id, &s) == gen) gfx_clear(&s, 0x0000AA);
    int serial = win_flip(id, gen, 0, 0, 4096, 4096);
    win_picture(session_uid(), id, pixels, &w, &h);         /* of the old frame */
    win_test_hold_swaps(false);
    answer(id, serial, &ev, 2000);
    task_sleep(1500);
    check("thumbnail between flip and swap is made again",
          !win_picture(session_uid(), id, pixels, &w, &h) && w > 0 && (pixels[w * (h / 2) + w / 2] & 0xFFFFFF) == 0x0000AA);
    win_close(id);
}

/* A program killed at any point of add, draw and flip leaves nothing behind */
static void flipper(void *arg)
{
    (void)arg;
    struct gfx_surface s;
    struct win_event ev;
    victim_window = window(60, 80, 320, 240);
    for (;;) {
        int gen = win_buffer_add(victim_window, &s);
        if (gen > 0) win_flip(victim_window, gen, 0, 0, 4096, 4096);
        win_wait(victim_window, &ev, 5);
    }
}

static void killed_flipping(void)
{
    uint32_t total, free0, free1;
    task_sleep(500);
    page_stats(&total, &free0);
    for (int i = 0; i < 40; i++) {
        victim_window = 0;
        int t = task_create("flipper", flipper, NULL, 8192, current_task->prio, NULL);
        while (t > 0 && !victim_window) task_sleep(1);
        task_sleep((uint32_t)(i % 13));
        if (t > 0) task_kill(t);
        task_sleep(30);
    }
    task_sleep(1000);
    page_stats(&total, &free1);
    check("killed during a flip: both buffers are freed", free1 + 64 >= free0);
    int id = window(40, 60, 200, 150);
    check("... and the server goes on", id >= 0 && gets(id, 0x787878, WIN_FRAME_ESTIMATED));
    win_close(id);
}

/* With nothing pending the server loop turns as often as before, and no driver wakes it */
static void idle(void)
{
    uint32_t turns0, wakes0, turns1, wakes1, total, free0, free1;
    int id = window(40, 60, 200, 150);
    gets(id, 0x888888, WIN_FRAME_ESTIMATED);
    task_sleep(1000);
    page_stats(&total, &free0);
    win_test_loop_stats(&turns0, &wakes0);
    task_sleep(2000);
    win_test_loop_stats(&turns1, &wakes1);
    printf("frametest idle: %u turns, %u wakes in 2 s\n", (unsigned)(turns1 - turns0), (unsigned)(wakes1 - wakes0));
    check("idle: no wakes, at most 125 turns a second", wakes1 == wakes0 && turns1 - turns0 <= 260);
    for (int i = 0; i < 100; i++) gets(id, i & 1 ? 0x999999 : 0xAAAAAA, WIN_FRAME_ESTIMATED);
    task_sleep(1000);
    page_stats(&total, &free1);
    printf("frametest memory: %u KB free before, %u KB after\n", (unsigned)free0, (unsigned)free1);
    check("memory is back to where it was", free1 + 64 >= free0);
    win_close(id);
}

APP(frametest, "[lock]", "test: frame shown requests (docs/graphics/frame-timing.md)")
{
    failed = 0;
    if (argc == 2 && !strcmp(argv[1], "lock")) {
        int id = window(40, 60, 200, 150);
        session_lock();
        task_sleep(500);
        check("locked: not shown", gets(id, 0xBBBBBB, WIN_FRAME_NOT_SHOWN));
        win_close(id);
    } else {
        shown_and_hidden();
        typing();
        faults();
        busy_screen();
        second_buffer();
        tearing();
        capture_mark();
        stale_pictures();
        killed();
        killed_flipping();
        idle();
    }
    printf("frametest done, %d failed\n", failed);
    return failed != 0;
}
#endif
