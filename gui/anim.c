/* anim.c - transitions of windows (include/anim.h, docs/ui/animations.md). Integer arithmetic only;
 * no clock, no timer, no allocation, no drawing. Compiled for the host by tools/anim-test.sh. */
#include "kernel.h"
#include "anim.h"
#include "settings.h"

#define FRAME_US        16000       /* one frame: the shortest way back of a reversed transition */
#define TRANSITION_US   160000      /* length of a transition */
#define OPEN_US         200000      /* opening grows from further away */
#define OPEN_PERCENT    85          /* size of an opening or closing window at its invisible end */

static const struct { enum anim_curve curve; int reverse; bool input; } kinds[ANIM_KINDS] = {
    [ANIM_OPEN]       = { ANIM_EASE_OUT,    ANIM_CLOSE,      true  },
    [ANIM_CLOSE]      = { ANIM_EASE_IN,     ANIM_OPEN,       false },
    [ANIM_MINIMIZE]   = { ANIM_EASE_IN_OUT, ANIM_RESTORE,    false },
    [ANIM_RESTORE]    = { ANIM_EASE_IN_OUT, ANIM_MINIMIZE,   true  },
    [ANIM_MAXIMIZE]   = { ANIM_EASE_IN_OUT, ANIM_UNMAXIMIZE, true  },
    [ANIM_UNMAXIMIZE] = { ANIM_EASE_IN_OUT, ANIM_MAXIMIZE,   true  },
};

bool anim_enabled(void)
{
    return setting_get_int("ui.animations", 1) != 0;
}

static uint32_t cube(uint32_t p) { return (uint32_t)(((uint64_t)p * p * p) >> 32); }

uint32_t anim_ease(enum anim_curve curve, uint32_t p)
{
    if (p >= ANIM_ONE) return ANIM_ONE;
    switch (curve) {
    case ANIM_EASE_IN:     return cube(p);
    case ANIM_EASE_OUT:    return ANIM_ONE - cube(ANIM_ONE - p);
    default:               return p < ANIM_ONE / 2 ? 4 * cube(p) : ANIM_ONE - 4 * cube(ANIM_ONE - p);   /* in-out */
    }
}

static struct anim_pose shrunk(struct anim_pose r, int percent)
{
    struct anim_pose s = r;
    s.w = r.w * percent / 100;
    s.h = r.h * percent / 100;
    s.x = r.x + (r.w - s.w) / 2;
    s.y = r.y + (r.h - s.h) / 2;
    return s;
}

void anim_poses(enum anim_kind kind, struct anim_pose frame, const struct anim_pose *other,
                struct anim_pose *from, struct anim_pose *to)
{
    struct anim_pose shown = frame, away = frame;
    shown.alpha = 255;
    switch (kind) {
    case ANIM_OPEN:
        away = other ? *other : shrunk(frame, OPEN_PERCENT);
        break;
    case ANIM_CLOSE:
        away = shrunk(frame, OPEN_PERCENT);
        break;
    case ANIM_MINIMIZE: case ANIM_RESTORE:
        if (other) away = *other;
        break;
    default:                                        /* maximize, unmaximize: from one rectangle to the other */
        *from = other ? *other : frame;
        from->alpha = 255;
        *to = shown;
        return;
    }
    away.alpha = 0;
    bool appearing = kind == ANIM_OPEN || kind == ANIM_RESTORE;
    *from = appearing ? away : shown;
    *to = appearing ? shown : away;
}

static struct anim *find(const struct anim_set *s, int id)
{
    for (int i = 0; i < ANIM_MAX; i++)
        if (s->a[i].used && s->a[i].id == id) return (struct anim *)&s->a[i];
    return NULL;
}

/* Time since the transition started, at most its duration */
static uint32_t elapsed(const struct anim *a, uint64_t now_us)
{
    if (now_us <= a->t0) return 0;
    uint64_t t = now_us - a->t0;
    return t < a->duration_us ? (uint32_t)t : a->duration_us;
}

static int mix(int from, int to, uint32_t p)
{
    return from + (int)(((int64_t)(to - from) * p) / (int64_t)ANIM_ONE);
}

static struct anim_pose sample(const struct anim *a, uint64_t now_us)
{
    uint32_t p = (uint32_t)(((uint64_t)elapsed(a, now_us) * ANIM_ONE) / a->duration_us);
    p = anim_ease(kinds[a->kind].curve, p);
    return (struct anim_pose){ mix(a->from.x, a->to.x, p), mix(a->from.y, a->to.y, p),
                               mix(a->from.w, a->to.w, p), mix(a->from.h, a->to.h, p),
                               mix(a->from.alpha, a->to.alpha, p) };
}

static bool same_pose(struct anim_pose a, struct anim_pose b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.alpha == b.alpha;
}

bool anim_start(struct anim_set *s, int id, enum anim_kind kind, struct anim_pose from, struct anim_pose to,
                uint64_t now_us)
{
    struct anim *a = find(s, id);
    uint32_t us = kind == ANIM_OPEN ? OPEN_US : TRANSITION_US;
    if (a) {
        if (a->kind == kind && same_pose(a->to, to)) return true;
        if (kinds[a->kind].reverse == (int)kind) {
            uint32_t back = elapsed(a, now_us);
            if (back < FRAME_US) back = FRAME_US;
            if (back < us) us = back;
        }
        from = sample(a, now_us);                   /* a->last stays: that is what is on the screen */
    } else {
        for (int i = 0; i < ANIM_MAX && !a; i++)
            if (!s->a[i].used) a = &s->a[i];
        if (!a) return false;
        a->last = from;
    }
    a->used = true;
    a->id = id;
    a->kind = kind;
    a->from = from;
    a->to = to;
    a->t0 = now_us;
    a->duration_us = us;
    return true;
}

int anim_step(struct anim_set *s, uint64_t now_us, struct anim_step *out)
{
    int n = 0;
    for (int i = 0; i < ANIM_MAX; i++) {
        struct anim *a = &s->a[i];
        if (!a->used) continue;
        struct anim_step *o = &out[n++];
        o->id = a->id;
        o->kind = a->kind;
        o->prev = a->last;
        o->done = elapsed(a, now_us) >= a->duration_us;
        o->pose = a->last = o->done ? a->to : sample(a, now_us);
        if (o->done) a->used = false;
    }
    return n;
}

bool anim_cancel(struct anim_set *s, int id, struct anim_pose *last)
{
    struct anim *a = find(s, id);
    if (!a) return false;
    *last = a->last;
    a->used = false;
    return true;
}

void anim_cancel_all(struct anim_set *s)
{
    for (int i = 0; i < ANIM_MAX; i++) s->a[i].used = false;
}

bool anim_active(const struct anim_set *s)
{
    for (int i = 0; i < ANIM_MAX; i++)
        if (s->a[i].used) return true;
    return false;
}

bool anim_running(const struct anim_set *s, int id)
{
    return find(s, id) != NULL;
}

bool anim_takes_input(const struct anim_set *s, int id)
{
    const struct anim *a = find(s, id);
    return !a || kinds[a->kind].input;
}
