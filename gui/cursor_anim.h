/* cursor_anim.h - how the pointer moves at a given moment (docs/ui/pointer.md, "Shapes and motion"). Pure logic
 * without drawing or clocks of its own, tested on the host by tools/test_cursor.c. All times are in
 * milliseconds of one clock that may wrap. The display server is the only caller (gui/cursor.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define CURSOR_STEP_MS        16    /* a change of size or place is shown in steps of this: at most one per frame */
#define CURSOR_SPIN_FRAMES    12    /* pictures of the spinner; SPIN_FRAMES in tools/pointers/gen.py */
#define CURSOR_SPIN_STEP_MS   75    /* each shown this long: one turn in 0.9 s */
#define CURSOR_GROW_MS        140   /* a new shape grows from GROW_FROM to 100 percent */
#define CURSOR_GROW_FROM      70
#define CURSOR_PRESS_MS       160   /* a press shrinks to PRESS_TO percent and back */
#define CURSOR_PRESS_TO       82
#define CURSOR_REFUSE_MS      250   /* the shake of a refused drop */
#define CURSOR_REFUSE_PX      3
#define CURSOR_SHAKE_LEG_PX   40    /* shake to find: a stroke at least this long ... */
#define CURSOR_SHAKE_GAP_MS   300   /* ... turned back at most this long after the turn before ... */
#define CURSOR_SHAKE_TURNS    4     /* ... this many times in a row */
#define CURSOR_SHAKE_HOLD_MS  400   /* how long the large arrow stays after the last turn */
#define CURSOR_LARGE_STEPS    8     /* sizes between the normal and the large arrow */
#define CURSOR_LARGE_PERCENT  280   /* the large arrow, percent of the normal one; LARGE_SCALE in gen.py */

struct cursor_anim {
    uint8_t  shape;                 /* enum win_cursor */
    bool     growing, pressed, refused;
    uint32_t grow_at, press_at, refuse_at;
    /* shake to find */
    int      last_x, turn_x, dir;   /* dir: -1, 0 (not moving yet), 1; turn_x: where the stroke began */
    int      turns;
    uint32_t turn_at;
    bool     large;                 /* the large arrow is out, or on its way back */
    uint32_t large_at, large_end;   /* when it started to grow; when it starts to shrink */
};

/* What to show: two equal looks are the same picture at the same place */
struct cursor_look {
    uint8_t shape;
    uint8_t frame;                  /* of a spinner, else 0 */
    uint8_t size;                   /* percent, 100 at rest */
    uint8_t large;                  /* 1..CURSOR_LARGE_STEPS: the large arrow at that step, instead of the shape */
    int8_t  dx;                     /* pixels sideways */
};

void cursor_anim_shape(struct cursor_anim *a, int shape, uint32_t now);
void cursor_anim_press(struct cursor_anim *a, uint32_t now);
void cursor_anim_refuse(struct cursor_anim *a, uint32_t now);
/* The pointer is at x. held: a button is down, which is drawing or dragging, not looking for the pointer. */
void cursor_anim_motion(struct cursor_anim *a, int x, bool held, uint32_t now);
/* In how many ms the look may change without any input: UINT32_MAX, never */
uint32_t cursor_anim_next(const struct cursor_anim *a, int shape_frames, uint32_t now);
/* The look at `now`. Forgets what has run out, so that a wrap of the clock cannot bring it back. */
struct cursor_look cursor_anim_look(struct cursor_anim *a, int shape_frames, uint32_t now);
static inline bool cursor_look_equal(struct cursor_look a, struct cursor_look b)
{
    return a.shape == b.shape && a.frame == b.frame && a.size == b.size && a.large == b.large && a.dx == b.dx;
}

/* `src` (sw x sh pixels, 0xAARRGGBB, not premultiplied) made num / den as large into dst, which has room for
 * max x max pixels and is written row after row, *dw wide. Colours are weighed by their alpha. */
void cursor_scale(const uint32_t *src, int sw, int sh, uint32_t *dst, int max, int num, int den, int *dw, int *dh);
