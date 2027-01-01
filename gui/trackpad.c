/* What the display server makes of a trackpad's finger travel: see include/trackpad.h. Pure logic, tested by
 * tools/test_trackpad.c. */
#include "trackpad.h"

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

struct point { int rate, gain; };       /* rate in mm per second; straight lines between the points */

static int64_t gain_at(const struct point *c, int n, int64_t rate)
{
    if (rate <= c[0].rate) return c[0].gain;
    for (int i = 1; i < n; i++)
        if (rate < c[i].rate)
            return c[i - 1].gain + (rate - c[i - 1].rate) * (c[i].gain - c[i - 1].gain) / (c[i].rate - c[i - 1].rate);
    return c[n - 1].gain;
}

/* Pointer gain: thousandths of a pixel per mm of finger travel for each 1000 pixels of screen width, so that a
 * swipe covers the same part of any screen. Slow: fine aiming. Fast: a flick of 3 cm crosses a third of the
 * screen, one across the pad all of it. */
static const struct point aim[] = { { 10, 1200 }, { 60, 3500 }, { 150, 6500 }, { 400, 12000 } };
/* Scroll gain: thousandths of a logical pixel per mm */
static const struct point roll[] = { { 20, 3500 }, { 100, 6000 }, { 300, 12000 } };
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

#define AIM_UNIT 10000000000LL          /* travel (1/100 mm) * gain * screen width * percent, per pixel */

int trackpad_pointer(int64_t *rem, int travel, int64_t rate, int speed_percent, int screen_w)
{
    int64_t total = *rem + (int64_t)clamp(travel, -100000, 100000) * gain_at(aim, COUNT(aim), rate / 100)
                           * clamp(screen_w, 1, 16384) * clamp(speed_percent, TRACKPAD_SPEED_MIN, TRACKPAD_SPEED_MAX);
    int whole = (int)(total / AIM_UNIT);            /* toward zero, as ptr_motion() */
    *rem = total - whole * AIM_UNIT;
    return whole;
}

#define SCROLL_UNIT  10000000LL         /* travel * gain * percent, per pixel */
#define REST_US      50000              /* fingers that paused this long are not moving */
#define FRAME_US     8000

int trackpad_scroll(struct trackpad_scroller *s, int travel, bool natural, int speed_percent, uint64_t now_us)
{
    uint64_t dt = now_us > s->moved_us ? now_us - s->moved_us : 0;
    bool rested = !s->moved_us || dt > REST_US;
    if (rested) dt = FRAME_US;
    if (dt < 1000) dt = 1000;
    travel = clamp(travel, -10000, 10000);
    int64_t rate = (int64_t)(travel < 0 ? -travel : travel) * 10000 / (int64_t)dt;       /* mm per second */
    int64_t add = (int64_t)travel * gain_at(roll, COUNT(roll), rate) * clamp(speed_percent, TRACKPAD_SPEED_MIN, TRACKPAD_SPEED_MAX);
    if (natural) add = -add;                                        /* content follows: the view goes the other way */
    int64_t now_speed = add * 100 / (int64_t)dt;                    /* 1/1000 pixel per second */
    s->speed = rested ? now_speed : (s->speed + now_speed) / 2;
    s->moved_us = now_us;
    s->coasting = false;
    int64_t total = s->rem + add;
    int whole = (int)(total / SCROLL_UNIT);
    s->rem = total - whole * SCROLL_UNIT;
    return whole;
}

#define COAST_START 150000          /* slower than this, in 1/1000 pixel per second, there is no momentum */
#define COAST_END    40000
#define COAST_TAU_US 325000         /* the speed falls to 1/e in this time */
#define STEP_US       4000
#define COAST_UNIT 1000000000LL     /* speed (1/1000 pixel per second) * microseconds, per pixel */

void trackpad_release(struct trackpad_scroller *s, uint64_t now_us)
{
    int64_t v = s->speed < 0 ? -s->speed : s->speed;
    s->coasting = s->moved_us && now_us - s->moved_us <= REST_US && v >= COAST_START;
    s->coast_us = now_us;
    s->rem = 0;
    s->moved_us = 0;
}

void trackpad_stop(struct trackpad_scroller *s)
{
    s->coasting = false;
    s->speed = 0;
}

int trackpad_coast(struct trackpad_scroller *s, uint64_t now_us)
{
    if (!s->coasting || now_us <= s->coast_us) return 0;
    uint64_t dt = now_us - s->coast_us;
    if (dt > 100000) dt = 100000;               /* a stalled server does not jump the whole way */
    s->coast_us = now_us;
    int64_t total = s->rem;
    while (dt && s->coasting) {
        int64_t step = dt < STEP_US ? (int64_t)dt : STEP_US;
        total += s->speed * step;
        s->speed -= s->speed * step / COAST_TAU_US;
        dt -= (uint64_t)step;
        if (s->speed < COAST_END && s->speed > -COAST_END) trackpad_stop(s);
    }
    int whole = (int)(total / COAST_UNIT);
    s->rem = total - whole * COAST_UNIT;
    return whole;
}

int trackpad_lines(struct trackpad_scroller *s, int pixels)
{
    int total = s->line_rem + clamp(pixels, -100000, 100000);
    int lines = total / TRACKPAD_LINE_PX;
    s->line_rem = total - lines * TRACKPAD_LINE_PX;
    return lines;
}
