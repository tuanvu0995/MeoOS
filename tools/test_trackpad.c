/* What the display server makes of a trackpad (gui/trackpad.c): pointer acceleration, scrolling, momentum.
 * Run by tools/test-input.sh. */
#include <stdio.h>
#include "trackpad.h"

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)

/* The pixels a swipe of `units` (1/100 mm) covers at a steady `rate` (1/100 mm per second) */
static int swipe(int units, int rate, int percent, int screen)
{
    int64_t rem = 0;
    int px = 0;
    for (int sent = 0; sent < units; sent += 10) px += trackpad_pointer(&rem, 10, rate, percent, screen);
    return px;
}

int main(void)
{
    /* 10 mm: a few pixels per mm when slow, several times that when fast */
    int slow = swipe(1000, 500, 100, 2560), middle = swipe(1000, 6000, 100, 2560), fast = swipe(1000, 50000, 100, 2560);
    CHECK(slow >= 25 && slow <= 35);
    CHECK(middle >= 85 && middle <= 95);
    CHECK(fast >= 300 && fast <= 310);
    CHECK(swipe(1000, 6000, 200, 2560) >= 2 * middle - 2);
    CHECK(swipe(1000, 6000, 100, 1280) <= middle / 2 + 1);          /* the same part of a smaller screen */
    int64_t rem = 0;                                                /* turning round gives the same way back */
    int there = trackpad_pointer(&rem, 777, 6000, 100, 2560), back = trackpad_pointer(&rem, -777, 6000, 100, 2560);
    CHECK(there == -back && rem == 0);

    struct trackpad_scroller s = { 0 };
    uint64_t t = 1000000;
    int up = 0, natural = 0;
    for (int i = 0; i < 20; i++) up += trackpad_scroll(&s, 80, false, 100, t += 8000);     /* 100 mm/s */
    CHECK(up >= 90 && up <= 100);                                   /* 16 mm at 6 pixels each */
    struct trackpad_scroller n = { 0 };
    for (int i = 0; i < 20; i++) natural += trackpad_scroll(&n, 80, true, 100, t += 8000);
    CHECK(natural == -up);

    /* momentum: on after a swift lift, slowing to a stop */
    trackpad_release(&s, t - 20 * 8000 + 4000);                     /* (s last moved 20 reports before n) */
    struct trackpad_scroller m = { 0 };
    for (int i = 0; i < 10; i++) trackpad_scroll(&m, 80, false, 100, t += 8000);
    trackpad_release(&m, t + 8000);
    CHECK(m.coasting);
    uint64_t at = t + 8000;
    int first = 0, all = 0, frames = 0;
    while (m.coasting && frames < 1000) {
        int px = trackpad_coast(&m, at += 16000);
        CHECK(px >= 0);
        if (!frames++) first = px;
        all += px;
    }
    CHECK(first >= 8 && first <= 11 && all > 120 && all < 220 && frames > 20 && frames < 100);
    CHECK(trackpad_coast(&m, at + 16000) == 0);

    struct trackpad_scroller r = { 0 };                             /* fingers that stopped before lifting: none */
    for (int i = 0; i < 10; i++) trackpad_scroll(&r, 80, false, 100, t += 8000);
    trackpad_release(&r, t + 200000);
    CHECK(!r.coasting);
    for (int i = 0; i < 10; i++) trackpad_scroll(&r, 80, false, 100, t += 8000);
    trackpad_release(&r, t);
    trackpad_stop(&r);
    CHECK(!r.coasting && trackpad_coast(&r, t + 16000) == 0);

    struct trackpad_scroller l = { 0 };
    CHECK(trackpad_lines(&l, 50) == 0 && trackpad_lines(&l, 30) == 1 && trackpad_lines(&l, -8) == 0);
    CHECK(trackpad_lines(&l, -72) == -1);

    printf(failed ? "trackpad: FAILED\n" : "trackpad: ok\n");
    return failed;
}
