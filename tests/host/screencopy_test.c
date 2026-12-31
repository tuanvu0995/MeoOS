/* gui/screencopy.c: the damage history against a display with two buffers that compares every picture it shows,
 * flips that are still pending included, and the copy from scattered pages. */
#include <stdint.h>
#include <string.h>
#include "screencopy.h"
#include "test.h"

#define W 1100                  /* a row is longer than a page: it crosses one */
#define H 40
#define PITCH ((W + 4) * 4)

/* Two buffers that take turns. A flip stays pending for a while: then there is no buffer to draw into. */
static uint32_t buf[2][H * PITCH / 4];
static uint32_t stamp[2];       /* the present each holds, 0: nothing known */
static uint32_t presents;
static int back, pending;

static uint32_t age(void) { return stamp[back] ? presents - stamp[back] + 1 : 0; }

static uint32_t *begin(void) { return pending ? (pending--, (uint32_t *)0) : buf[back]; }

static void end(void)
{
    stamp[back] = ++presents;
    back ^= 1;
    pending = (int)(presents % 3);          /* some flips take two more tries */
}

static uint32_t pic[H][W];                  /* what should be on the screen */
static uint32_t seed = 1;
static uint32_t roll(uint32_t n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; }

/* The source as pages in the reverse order */
#define PAGES ((W * H * 4 + 4095) / 4096)
static uint8_t store[PAGES][4096];
static const void *page_of(void *ctx, uint64_t off)
{
    (void)ctx;
    return off / 4096 < PAGES && !(off % 4096) ? store[PAGES - 1 - off / 4096] : 0;
}

static void scatter(void)
{
    const uint8_t *p = (const uint8_t *)pic;
    for (size_t i = 0; i < sizeof(pic); i += 4096)
        memcpy(store[PAGES - 1 - i / 4096], p + i, sizeof(pic) - i < 4096 ? sizeof(pic) - i : 4096);
}

int main(void)
{
    SECTION("every picture shown by two buffers is the whole, current one");
    static struct damage_history h;
    struct display_rect owed[64], now[64 + DH_FRAMES * DH_RECTS];
    int nowed = 0, shown = 0, waited = 0, bad = 0;
    for (int frame = 0; frame < 3000; frame++) {
        int n = 1 + (int)roll(roll(10) ? 2 : 12);          /* now and then more than a history entry holds */
        for (int i = 0; i < n && nowed < 64; i++) {
            struct display_rect r = { (int)roll(W), (int)roll(H), 0, 0 };
            r.x1 = r.x0 + 1 + (int)roll((uint32_t)(W - r.x0));
            r.y1 = r.y0 + 1 + (int)roll((uint32_t)(H - r.y0));
            for (int y = r.y0; y < r.y1; y++)
                for (int x = r.x0; x < r.x1; x++) pic[y][x] = (uint32_t)frame * 2654435761u + (uint32_t)x;
            owed[nowed++] = r;
        }
        if (nowed == 64) { owed[0] = (struct display_rect){ 0, 0, W, H }; nowed = 1; }
        scatter();
        uint32_t a = age();
        uint32_t *to = begin();
        if (!to) { waited++; continue; }            /* the damage is kept */
        memcpy(now, owed, (size_t)nowed * sizeof(now[0]));
        int m = dh_replay(&h, a, now + nowed);
        if (m < 0) { now[0] = (struct display_rect){ 0, 0, W, H }; m = 1; } else m += nowed;
        CHECK(screen_copy_pages(to, PITCH, page_of, 0, sizeof(store), W, H, now, m));
        dh_record(&h, owed, nowed);
        nowed = 0;
        int showing = back;
        end();
        shown++;
        for (int y = 0; y < H; y++) bad += memcmp(&buf[showing][y * PITCH / 4], pic[y], W * 4) != 0;
    }
    CHECK(!bad);
    CHECK(shown > 1000 && waited > 100);

    SECTION("an age that is unknown or too old is the whole screen");
    struct display_rect out[DH_FRAMES * DH_RECTS];
    static struct damage_history e;
    CHECK(dh_replay(&e, 0, out) == -1);
    CHECK(dh_replay(&e, 1, out) == 0);
    CHECK(dh_replay(&e, 2, out) == -1);             /* nothing remembered */
    dh_record(&e, &(struct display_rect){ 1, 2, 3, 4 }, 1);
    CHECK(dh_replay(&e, 2, out) == 1 && out[0].x0 == 1 && out[0].y1 == 4);
    CHECK(dh_replay(&e, DH_FRAMES + 1, out) == -1);

    /* The server's frames by who draws them: the composer (draw_begin() and its age) and the CPU path (the age
     * asked before painting), which takes over in windows mode when the composer is lost, and draws the whole
     * screen when the lock screen or a prompt comes and goes. Every present must show the whole current picture. */
    SECTION("composer and CPU take turns on one history: composer lost, lock screen, prompt");
    memset(&h, 0, sizeof(h));
    memset(stamp, 0, sizeof(stamp));
    presents = 0, back = 0, pending = 0, bad = 0;
    enum { COMPOSER, LOST, LOCK, PROMPT };
    int left = 0, phase = COMPOSER, seen[4] = { 0 };
    struct display_rect nothing_missed = { 0 };
    int stale_without_age = 0;
    for (int frame = 0; frame < 2000; frame++) {
        bool change = !left;
        if (change) { phase = (int)roll(4); left = 1 + (int)roll(6); }
        left--;
        struct display_rect r = { (int)roll(W - 1), (int)roll(H - 1), 0, 0 };
        r.x1 = r.x0 + 1 + (int)roll((uint32_t)(W - r.x0));
        r.y1 = r.y0 + 1 + (int)roll((uint32_t)(H - r.y0));
        /* coming to or leaving a whole-screen surface changes all of it */
        if (change || phase == LOCK) r = (struct display_rect){ 0, 0, W, H };
        for (int y = r.y0; y < r.y1; y++)
            for (int x = r.x0; x < r.x1; x++) pic[y][x] = (uint32_t)frame * 2246822519u + (uint32_t)(x + phase);
        scatter();
        uint32_t a = age();
        pending = 0;
        uint32_t *to = begin();
        /* what a CPU path that does not ask would copy: compared beside the right one */
        if (a == 2 && phase == LOST && !change) {
            static uint32_t naive[H * PITCH / 4];
            memcpy(naive, to, sizeof(naive));
            CHECK(screen_copy_pages(naive, PITCH, page_of, 0, sizeof(store), W, H, &r, 1));
            for (int y = 0; y < H; y++) stale_without_age += memcmp(&naive[y * PITCH / 4], pic[y], W * 4) != 0;
        }
        struct display_rect out[1 + DH_FRAMES * DH_RECTS];
        int m = dh_with_missed(&h, a, &r, 1, 1, (struct display_rect){ 0, 0, W, H }, out);
        CHECK(screen_copy_pages(to, PITCH, page_of, 0, sizeof(store), W, H, out, m));
        dh_record(&h, &r, 1);
        int showing = back;
        end();
        seen[phase]++;
        for (int y = 0; y < H; y++) bad += memcmp(&buf[showing][y * PITCH / 4], pic[y], W * 4) != 0;
    }
    CHECK(!bad);
    CHECK(seen[COMPOSER] && seen[LOST] && seen[LOCK] && seen[PROMPT]);
    CHECK(stale_without_age);               /* the mock does see what leaving the age out would leave */
    CHECK(dh_with_missed(&h, 2, &nothing_missed, 2, 1, (struct display_rect){ 0, 0, W, H }, now) == 1);

    SECTION("the copy refuses what does not fit");
    struct display_rect all = { -5, -5, W + 5, H + 5 };
    CHECK(screen_copy_pages(buf[0], PITCH, page_of, 0, sizeof(store), W, H, &all, 1));
    CHECK(!screen_copy_pages(buf[0], PITCH, page_of, 0, W * H * 4 - 1, W, H, &all, 1));
    CHECK(!screen_copy_pages(buf[0], W * 4 - 4, page_of, 0, sizeof(store), W, H, &all, 1));
    struct display_rect below = { 0, H, W, H + 1 };
    CHECK(screen_copy_pages(buf[0], PITCH, page_of, 0, sizeof(store), W, H, &below, 1));      /* clipped away */

    return test_end("screencopy_test");
}
