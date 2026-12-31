/* anim.h - transitions of windows: which pose (rectangle and opacity) to draw at a given time.
 * See docs/animations.md.
 *
 * This is only the arithmetic. It draws nothing, reads no clock and starts no timer: the caller passes the
 * monotonic time in microseconds (platform_time_us) and asks for one step per frame. With no transition
 * running there is nothing to do and no reason to wake up. The state is a fixed table owned by the caller
 * (no allocation); the caller serializes access (the display server calls it with its window lock held).
 *
 *     static struct anim_set anims;                   // all zero: nothing runs
 *     if (anim_enabled(display_can_composite))
 *         anim_start(&anims, win_id, ANIM_OPEN, from, to, now);
 *     struct anim_step s[ANIM_MAX];
 *     int n = anim_step(&anims, now, s);              // once per frame while anim_active()
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define ANIM_MAX      4             /* transitions at the same time; more are shown at once instead */
#define ANIM_ONE      65536u        /* progress 1.0 */

enum anim_kind {
    ANIM_OPEN, ANIM_CLOSE,
    ANIM_MINIMIZE, ANIM_RESTORE,
    ANIM_MAXIMIZE, ANIM_UNMAXIMIZE,
    ANIM_KINDS
};

enum anim_curve { ANIM_EASE_IN, ANIM_EASE_OUT, ANIM_EASE_IN_OUT };

/* What is drawn: the frame of a window scaled into this screen rectangle, with one opacity */
struct anim_pose {
    int x, y, w, h;
    int alpha;                      /* 0 = invisible .. 255 = opaque */
};

/* One running transition. Read it through the functions below. */
struct anim {
    bool used;
    int id;
    enum anim_kind kind;
    struct anim_pose from, to, last;            /* last: the pose of the latest step (from before the first) */
    uint64_t t0;
    uint32_t duration_us;
};

struct anim_set { struct anim a[ANIM_MAX]; };

/* The work of one frame for one transition */
struct anim_step {
    int id;
    enum anim_kind kind;
    struct anim_pose prev;          /* the pose of the step before: damage it, the picture has left it */
    struct anim_pose pose;          /* the pose to draw now: damage it too */
    bool done;                      /* last step: pose is the target and the transition is gone */
};

/* The one check before anim_start: the setting ui.animations is on AND the display path can composite on the
 * GPU. No display path of MeoOS can do that yet (gui/winanim.c is the caller). */
bool anim_enabled(bool gpu_composite);

/* Eased progress for linear progress p; both are 0 .. ANIM_ONE, monotonic, with fixed end points */
uint32_t anim_ease(enum anim_curve curve, uint32_t p);

/* The usual poses of a transition of the given kind. 'frame' is the final rectangle of the window (for a closing
 * or minimizing one: where it is now). 'other' is the second rectangle: the window's icon in the top bar for
 * MINIMIZE and RESTORE, the rectangle before the change for MAXIMIZE and UNMAXIMIZE, NULL otherwise.
 * Alpha fields of the arguments are ignored. */
void anim_poses(enum anim_kind kind, struct anim_pose frame, const struct anim_pose *other,
                struct anim_pose *from, struct anim_pose *to);

/* Start a transition of 'id', or redirect the one that is running: it then goes on from the pose it has now
 * ('from' is ignored), so nothing jumps. Turning back (close while opening, restore while minimizing, ...)
 * takes as long as the part already covered. Asking for the running kind and target again changes nothing.
 * False if the table is full: show the change at once. */
bool anim_start(struct anim_set *s, int id, enum anim_kind kind, struct anim_pose from, struct anim_pose to,
                uint64_t now_us);

/* Advance every running transition to now_us. Fills out[] (room for ANIM_MAX) and returns how many;
 * finished ones are reported once, with done set, and removed. */
int anim_step(struct anim_set *s, uint64_t now_us, struct anim_step *out);

/* Drop the transition of 'id' (the window is gone without one). True if there was one; *last then gets the
 * pose that was drawn last, to damage it. */
bool anim_cancel(struct anim_set *s, int id, struct anim_pose *last);

/* Drop all of them: a lock screen or a trusted prompt must be shown at once (the caller redraws everything) */
void anim_cancel_all(struct anim_set *s);

bool anim_active(const struct anim_set *s);                 /* does the next frame need a step? */
bool anim_running(const struct anim_set *s, int id);        /* true: do not treat it as opaque, it moves or fades */

/* False while 'id' is closing or minimizing: it gets no pointer or keyboard input. An opening or restoring
 * window takes input at once and is hit-tested at its final rectangle, not at the pose being drawn. */
bool anim_takes_input(const struct anim_set *s, int id);
