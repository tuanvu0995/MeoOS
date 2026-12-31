/* What the Mouse settings do: see include/pointer.h. Pure logic, tested by tools/test_pointer.c. */
#include "pointer.h"

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void ptr_config_default(struct ptr_config *c)
{
    *c = (struct ptr_config){ .speed = PTR_SPEED_DEF, .scroll_speed = PTR_SPEED_DEF, .double_ms = PTR_DOUBLE_DEF, .accel = PTR_ACCEL_DEF };
}

void ptr_config_clamp(struct ptr_config *c)
{
    c->speed = clamp(c->speed, PTR_MOVE_MIN, PTR_SPEED_MAX);
    c->scroll_speed = clamp(c->scroll_speed, PTR_SPEED_MIN, PTR_SPEED_MAX);
    c->double_ms = clamp(c->double_ms, PTR_DOUBLE_MIN, PTR_DOUBLE_MAX);
}

/* value * percent / 100 with the remainder carried in *rem (in hundredths). Symmetric for both directions. */
static int scale(int *rem, int value, int percent)
{
    int total = *rem + clamp(value, -100000, 100000) * clamp(percent, PTR_SPEED_MIN, PTR_SPEED_MAX);
    int whole = total / 100;                /* C division truncates toward zero */
    *rem = total - whole * 100;
    return whole;
}

/* The gain (1/1000) at a mouse speed in counts per second, straight lines between the points. Slow: several
 * counts for a pixel, so that a hand that is not quite still does not move the pointer off its target. In the
 * middle: as without acceleration. Fast: across the screen without lifting the mouse. */
static const struct { int rate, gain; } curve[] = { { 500, 400 }, { 3000, 1000 }, { 12000, 2200 } };
#define POINTS ((int)(sizeof(curve) / sizeof(curve[0])))

static int gain_at(int64_t rate)
{
    if (rate <= curve[0].rate) return curve[0].gain;
    for (int i = 1; i < POINTS; i++)
        if (rate < curve[i].rate)
            return curve[i - 1].gain + (int)((rate - curve[i - 1].rate) * (curve[i].gain - curve[i - 1].gain)
                                             / (curve[i].rate - curve[i - 1].rate));
    return curve[POINTS - 1].gain;
}

#define RATE_US   12000             /* the time over which the mouse's speed is measured */
#define PAUSE_US  40000             /* a gap this long is a rest: what the mouse did before it says nothing about now */
#define GROUP_US  1000              /* movements this close were read late and together: they are measured as one */

void ptr_moved(struct ptr_state *s, const struct ptr_config *c, int dx, int dy, uint64_t now_us)
{
    int ax = clamp(dx, -100000, 100000), ay = clamp(dy, -100000, 100000);
    if (ax < 0) ax = -ax;
    if (ay < 0) ay = -ay;
    int far = ax > ay ? ax : ay, near = ax > ay ? ay : ax;
    int64_t dist = far + near * 3 / 8;                      /* the length of (dx, dy), within 7 % */
    uint64_t dt = now_us > s->moved_us ? now_us - s->moved_us : 0;
    if (now_us < s->began_us || now_us - s->began_us >= GROUP_US) {
        bool rest = dt >= PAUSE_US;
        s->before = rest ? 0 : s->rate;
        s->dist = 0;
        s->gap_us = rest ? PAUSE_US : (uint32_t)dt;
        s->began_us = now_us;
    }
    s->moved_us = now_us;
    s->dist = s->dist + dist > 1000000 ? 1000000 : s->dist + dist;
    /* a mean weighted by time, so that it is right for any report rate */
    int64_t time = s->gap_us + (now_us - s->began_us);
    s->rate = (s->before * RATE_US + s->dist * 1000000) / (RATE_US + time);
    /* the speed setting comes first: a mouse with twice the counts per inch at half the speed feels the same */
    s->gain = c->accel ? gain_at(s->rate * clamp(c->speed, PTR_MOVE_MIN, PTR_SPEED_MAX) / 100) : 1000;
}

bool ptr_dragged(int x0, int y0, int x, int y)
{
    int dx = x - x0, dy = y - y0;
    return dx >= PTR_DRAG_SLOP || dx <= -PTR_DRAG_SLOP || dy >= PTR_DRAG_SLOP || dy <= -PTR_DRAG_SLOP;
}

int ptr_abs(uint32_t value, int size)
{
    return clamp((int32_t)value, 0, 32767) * size / 32768;
}

int ptr_motion(struct ptr_state *s, const struct ptr_config *c, int axis, int counts, bool injected)
{
    if (injected) return counts;
    int *rem = &s->rem[axis ? 1 : 0];
    int64_t total = *rem + (int64_t)clamp(counts, -100000, 100000) * clamp(c->speed, PTR_MOVE_MIN, PTR_SPEED_MAX)
                           * (c->accel && s->gain ? s->gain : 1000);
    int whole = (int)(total / PTR_UNIT);    /* toward zero, so turning round uses the fraction up first */
    *rem = (int)(total - (int64_t)whole * PTR_UNIT);
    return whole;
}

int ptr_move(struct ptr_state *s, const struct ptr_config *c, int axis, int pos, int counts, int size, bool injected)
{
    int to = pos + ptr_motion(s, c, axis, counts, injected);
    int last = size > 0 ? size - 1 : 0;
    if (to < 0) to = 0;
    if (to > last) to = last;
    /* pushing against an edge: no hidden travel builds up beyond it, not even a fraction */
    if ((to == 0 && counts < 0) || (to == last && counts > 0)) s->rem[axis ? 1 : 0] = 0;
    return to;
}

int ptr_scroll(struct ptr_state *s, const struct ptr_config *c, int steps, bool injected)
{
    if (injected) return steps;
    return scale(&s->scroll_rem, c->natural ? -steps : steps, c->scroll_speed);
}

int ptr_button(struct ptr_state *s, const struct ptr_config *c, int physical, bool down, bool injected)
{
    if (physical < 1 || physical > 2) return 0;
    if (injected) return physical;          /* as given: no swap, and no part in what the devices hold down */
    if (down) {
        if (s->sent_as[physical]) return 0;                         /* already down: a repeated press is nothing */
        int logical = c->swap ? 3 - physical : physical;
        /* Both physical buttons cannot be the same reported button: that happens when the setting changes
         * while one is held. The second one then keeps its own number. */
        if (s->sent_as[3 - physical] == logical) logical = 3 - logical;
        s->sent_as[physical] = (uint8_t)logical;
        return logical;
    }
    int logical = s->sent_as[physical];                             /* 0: no press was reported, so no release either */
    s->sent_as[physical] = 0;
    return logical;
}

int ptr_click_count(struct ptr_state *s, const struct ptr_config *c, int button, int win, int x, int y, uint32_t now_ms, bool injected)
{
    int dx = x - s->last_x, dy = y - s->last_y;
    uint32_t limit = (uint32_t)clamp(c->double_ms, PTR_DOUBLE_MIN, PTR_DOUBLE_MAX);
    bool second = s->have_last && s->last_button == button && s->last_win == win && s->last_injected == injected
               && (uint32_t)(now_ms - s->last_ms) < limit           /* correct across a wrap of the clock */
               && dx > -PTR_DOUBLE_SLOP && dx < PTR_DOUBLE_SLOP && dy > -PTR_DOUBLE_SLOP && dy < PTR_DOUBLE_SLOP;
    if (second) { s->have_last = false; return 2; }
    s->have_last = true;
    s->last_button = (uint8_t)button;
    s->last_injected = injected;
    s->last_win = win; s->last_x = x; s->last_y = y; s->last_ms = now_ms;
    return 1;
}
