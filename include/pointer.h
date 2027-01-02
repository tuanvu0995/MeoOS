/* pointer.h - what the Mouse settings do (docs/ui/pointer.md). Pure logic for the display server: no drawing, no
 * system calls, built on the host for tools/test_pointer.c.
 *
 *   struct ptr_config  the settings, clamped to their ranges (a bad stored value cannot make the pointer unusable)
 *   struct ptr_state   what has to be remembered between events (remainders, held buttons, the last click)
 *
 * Everything is applied in one place, the display server, before an event reaches a window, so every app
 * gets the same behaviour whatever event loop it has.
 *
 * `injected`: the event does not come from a device but was put in by a program. Such events say exactly
 * what they mean, so speed, scroll settings and the button swap are not applied to them; they still get a
 * click count, which never mixes with clicks from a device. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Settings keys with their ranges and defaults (the defaults are the behaviour without any setting) */
#define PTR_KEY_SPEED        "mouse.speed"              /* percent: relative motion only */
#define PTR_KEY_ACCEL        "mouse.acceleration"       /* bool: slow movement is finer, fast movement goes further */
#define PTR_KEY_SCROLL_SPEED "mouse.scroll_speed"       /* percent: wheel steps */
#define PTR_KEY_DOUBLE_MS    "mouse.double_click_ms"    /* two presses within this time are a double click */
#define PTR_KEY_NATURAL      "mouse.natural_scroll"     /* bool: content follows the fingers */
#define PTR_KEY_SWAP         "mouse.swap_buttons"       /* bool: the right button is the primary one */
#define PTR_MOVE_MIN   10            /* mouse.speed starts lower than mouse.scroll_speed: some mice send thousands of counts per inch */
#define PTR_SPEED_MIN  25
#define PTR_SPEED_MAX  400
#define PTR_SPEED_DEF  100
#define PTR_ACCEL_DEF  1
#define PTR_DOUBLE_MIN 200
#define PTR_DOUBLE_MAX 900
#define PTR_DOUBLE_DEF 450
#define PTR_DOUBLE_SLOP 6           /* a second press this many pixels away, or further, starts a new click */
#define PTR_DRAG_SLOP  4            /* a held button drags a window or its edge only once the pointer is this many pixels away */

struct ptr_config { int speed, scroll_speed, double_ms; bool natural, swap, accel; };

struct ptr_state {
    int rem[2];                     /* motion not yet turned into whole pixels, per axis (1/PTR_UNIT pixel) */
    int gain;                       /* what acceleration makes of the speed now, in 1/1000; 0 before the first movement */
    int64_t rate;                   /* how fast the mouse moves, in counts per second */
    int64_t before, dist;           /* the rate before the movements measured together now, and their counts */
    uint64_t began_us, moved_us;    /* when the first of them came, and the last one */
    uint32_t gap_us;                /* the time from the movement before them to the first of them */
    int scroll_rem;                 /* wheel steps not yet delivered (1/100 step) */
    uint8_t sent_as[3];             /* physical button n (1 left, 2 right) is down and was reported as this button; 0 = up */
    bool have_last;                 /* the last press may still become the first half of a double click */
    bool last_injected;
    uint8_t last_button;
    int last_win, last_x, last_y;
    uint32_t last_ms;
};

/* Put every value inside its range; a value outside becomes the nearest limit. */
void ptr_config_clamp(struct ptr_config *c);
/* Defaults: the behaviour without any setting. */
void ptr_config_default(struct ptr_config *c);

#define PTR_UNIT 100000             /* 1/100 of the speed setting times 1/1000 of the gain */

/* The mouse moved by (dx, dy) counts and it is now_us: call it once for each movement, before ptr_move() for
 * its axes. It measures how fast the mouse moves, in counts over time and not per event, so that a mouse
 * reporting 125 times a second and one reporting 1000 times get the same path. Only the gain comes from it:
 * every movement is still applied at once and whole, nothing is smoothed. */
void ptr_moved(struct ptr_state *s, const struct ptr_config *c, int dx, int dy, uint64_t now_us);

/* The pointer went from (x0, y0) to (x, y) with a button held: is that a drag, or the hand moving in a click? */
bool ptr_dragged(int x0, int y0, int x, int y);

/* Relative motion of one axis (0 = x, 1 = y) in device counts: the pixels to move now. What does not make
 * a whole pixel is kept for the next call, so slow movement is not lost at low speeds. */
int ptr_motion(struct ptr_state *s, const struct ptr_config *c, int axis, int counts, bool injected);

/* The same applied to a pointer position: the new position of the axis, kept inside 0 .. size-1. At an
 * edge the kept fraction is dropped, so the pointer turns round at once when the movement does. */
/* The screen pixel (0 .. size - 1) of one axis of an absolute position. 'value' is the event's value as the
 * driver delivers it: an evdev value is signed, 0 .. 32767 on the tablet. A position outside that range is
 * put on the nearest edge: QEMU's window reports such positions when a button is held and the host's pointer
 * has left the window. */
int ptr_abs(uint32_t value, int size);
int ptr_move(struct ptr_state *s, const struct ptr_config *c, int axis, int pos, int counts, int size, bool injected);

/* Wheel steps as the device reports them (positive = up): the steps to deliver to the window, positive =
 * scroll up. 0 = nothing to deliver yet; the fraction is kept. Natural scrolling reverses the sign. */
int ptr_scroll(struct ptr_state *s, const struct ptr_config *c, int steps, bool injected);

/* A physical button (1 = left, 2 = right) went down or up: the button to report (1 = primary, 2 =
 * secondary), or 0 for nothing. A release is always reported as the button its press was reported as, so
 * changing the swap setting while a button is held cannot leave one stuck. */
int ptr_button(struct ptr_state *s, const struct ptr_config *c, int physical, bool down, bool injected);

/* A press of the reported button `button` at (x, y) in window `win` at time now_ms: 2 if it completes a
 * double click (same button, same window, same source, less than double_ms after the first press, less
 * than PTR_DOUBLE_SLOP pixels away), else 1. A third quick press starts over at 1. */
int ptr_click_count(struct ptr_state *s, const struct ptr_config *c, int button, int win, int x, int y, uint32_t now_ms, bool injected);
