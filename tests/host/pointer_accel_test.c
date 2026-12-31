/* How the pointer follows a mouse (gui/pointer.c): the acceleration curve, whatever the report rate; and what is
 * a drag. The other Mouse settings are tested by tools/test_pointer.c. */
#include "test.h"
#include "pointer.h"

static struct ptr_config c;
static struct ptr_state s;
static uint64_t now;

static void start(int speed, bool accel)
{
    ptr_config_default(&c);
    c.speed = speed;
    c.accel = accel;
    s = (struct ptr_state){ 0 };
    now = 5000000;
}

/* `rate` counts per second for `ms` milliseconds from a mouse that reports `hz` times a second. Returns pixels. */
static int run(int rate, int ms, int hz)
{
    int pixels = 0, sent = 0;
    for (int i = 1; i <= ms * hz / 1000; i++) {
        now += 1000000 / (unsigned)hz;
        int due = (int)((int64_t)rate * i / hz), n = due - sent;
        sent = due;
        if (!n) continue;                       /* a mouse that has nothing to say sends nothing */
        ptr_moved(&s, &c, n, 0, now);
        pixels += ptr_motion(&s, &c, 0, n, false);
    }
    return pixels;
}

static bool close_to(int a, int b, int percent) { int d = a > b ? a - b : b - a; return d * 100 <= b * percent; }

int main(void)
{
    /* slow: 0.4 pixels for a count; in the middle one; fast more, up to 2.2 */
    start(100, true);
    CHECK(close_to(run(200, 1000, 1000), 80, 3));
    start(100, true);
    CHECK(close_to(run(3000, 1000, 1000), 3000, 4));
    start(100, true);
    CHECK(close_to(run(20000, 1000, 1000), 44000, 4));

    /* the gain never falls as the mouse gets faster */
    int last = 0;
    for (int rate = 100; rate <= 30000; rate += 100) {
        start(100, true);
        run(rate, 200, 1000);
        CHECK(s.gain >= last && s.gain >= 400 && s.gain <= 2200);
        last = s.gain;
    }
    CHECK(last == 2200);

    /* the same movement of the hand gives about the same path at every report rate */
    static const int rates[] = { 300, 1000, 2500, 6000, 15000 };    /* and 8000 Hz, below: closer together than GROUP_US */
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        start(100, true);
        int fine = run(rates[i], 500, 1000);
        start(100, true);
        CHECK(close_to(run(rates[i], 500, 125), fine, 5));
        start(100, true);
        CHECK(close_to(run(rates[i], 500, 500), fine, 5));
        start(100, true);
        CHECK(close_to(run(rates[i], 500, 8000), fine, 5));
    }

    /* reports read late and together: added up by the ring, or one after another at the same time */
    start(100, true);
    run(2000, 200, 1000);
    ptr_moved(&s, &c, 16, 0, now += 8000);
    int64_t together = s.rate;
    start(100, true);
    run(2000, 200, 1000);
    now += 8000;
    for (int i = 0; i < 8; i++) ptr_moved(&s, &c, 2, 0, now);
    CHECK(close_to((int)s.rate, (int)together, 1));

    /* nothing is lost: single slow counts add up, and the way back is as long as the way there */
    start(100, true);
    int there = 0, back = 0;
    for (int i = 0; i < 500; i++) { ptr_moved(&s, &c, 1, 0, now += 50000); there += ptr_motion(&s, &c, 0, 1, false); }
    for (int i = 0; i < 500; i++) { ptr_moved(&s, &c, -1, 0, now += 50000); back += ptr_motion(&s, &c, 0, -1, false); }
    CHECK(there == 200 && back == -200 && s.rem[0] == 0);
    /* a hand that trembles by one count stays on one pixel, or its neighbour */
    start(100, true);
    int at = 100, low = 100, high = 100;
    for (int i = 0; i < 400; i++) {
        int n = i % 4 < 2 ? 1 : -1;
        ptr_moved(&s, &c, n, 0, now += 8000);
        at = ptr_move(&s, &c, 0, at, n, 800, false);
        if (at < low) low = at;
        if (at > high) high = at;
    }
    CHECK(high - low <= 1);

    /* no delay: the first movement after a rest is applied at once, and rest ends the fast gain */
    start(100, true);
    ptr_moved(&s, &c, 10, 0, now);
    CHECK(ptr_motion(&s, &c, 0, 10, false) >= 4);
    run(20000, 300, 1000);
    CHECK(s.gain == 2200);
    ptr_moved(&s, &c, 1, 0, now += 100000);
    CHECK(s.gain == 400);

    /* both axes together, and the clock standing still or going back */
    start(100, true);
    for (int i = 0; i < 300; i++) ptr_moved(&s, &c, 3, -4, now += 1000);
    CHECK(close_to((int)s.rate, 5000, 8));
    ptr_moved(&s, &c, 1, 1, now - 100000);
    CHECK(s.rate > 0 && s.gain >= 400);

    /* the edge: clamped, and the pointer turns round at once */
    start(100, true);
    ptr_moved(&s, &c, 5000, 0, now += 1000);
    CHECK(ptr_move(&s, &c, 0, 790, 5000, 800, false) == 799 && s.rem[0] == 0);
    ptr_moved(&s, &c, -5000, 0, now += 1000);
    CHECK(ptr_move(&s, &c, 0, 10, -5000, 800, false) == 0 && s.rem[0] == 0);

    /* the speed setting: a mouse of four times the counts at a quarter of the speed feels the same */
    start(100, true);
    int plain = run(2000, 500, 1000);
    start(25, true);
    CHECK(close_to(run(8000, 500, 1000), plain, 3));
    start(PTR_MOVE_MIN, true);
    CHECK(close_to(run(200, 5000, 1000), 40, 5));           /* 1000 counts, a tenth, 0.4 */
    start(PTR_SPEED_MAX, true);
    CHECK(close_to(run(20000, 500, 1000), 88000, 4));

    /* no overflow with absurd values */
    for (int i = 0; i < 100; i++) ptr_moved(&s, &c, INT32_MIN, INT32_MAX, now);
    CHECK(s.gain == 2200 && ptr_motion(&s, &c, 0, INT32_MAX, false) == 880000);

    /* acceleration off: counts times speed at every pace */
    static const int paces[] = { 100, 3000, 20000 };
    for (int i = 0; i < 3; i++) {
        start(100, false);
        CHECK(run(paces[i], 1000, 1000) == paces[i]);
        start(50, false);
        CHECK(run(paces[i], 1000, 125) == paces[i] / 2);
    }
    /* injected movement says exactly what it means */
    start(400, true);
    run(20000, 100, 1000);
    CHECK(ptr_motion(&s, &c, 0, 7, true) == 7);

    /* a click may move the pointer a little; from 4 pixels on it is a drag */
    CHECK(!ptr_dragged(10, 10, 10, 10) && !ptr_dragged(10, 10, 13, 7) && ptr_dragged(10, 10, 14, 10));
    CHECK(ptr_dragged(10, 10, 6, 10) && ptr_dragged(10, 10, 10, 6) && ptr_dragged(10, 10, 10, 14));
    return test_end("pointer_accel");
}
