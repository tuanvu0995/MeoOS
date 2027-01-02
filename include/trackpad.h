/* trackpad.h - multitouch trackpads (docs/ui/pointer.md, "Trackpads").
 *
 * A trackpad driver turns fingers into what they did (struct trackpad_touch) and hands that to
 * hidinput_trackpad(). Its events have the kind VINPUT_TRACKPAD, so the display server can tell them from a
 * mouse's: movement and scrolling are finger travel in hundredths of a millimetre, and what to make of it
 * (speed, acceleration, scroll direction, momentum, taps, swipes) is decided there, once for every trackpad.
 *
 * The second half is that logic: pure, for the display server (gui/trackpad.c) and its test on the host. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define VINPUT_TRACKPAD 3           /* struct vinput_event.kind; 1 is a keyboard, 2 a mouse */

/* EV_KEY codes of a trackpad, beside the buttons 0x110 and 0x111. The first two are states (1 on, 0 off), the
 * others gestures, sent as a press and a release. */
enum {
    TRACKPAD_CODE_TOUCH = 0x2e0,    /* a finger is on the pad */
    TRACKPAD_CODE_SCROLLING,        /* two fingers scroll; off: they left, and the content may coast */
    TRACKPAD_CODE_TAP, TRACKPAD_CODE_TAP2,                  /* one finger, two fingers */
    TRACKPAD_CODE_SWIPE_LEFT, TRACKPAD_CODE_SWIPE_RIGHT,    /* three fingers or more */
    TRACKPAD_CODE_SWIPE_UP, TRACKPAD_CODE_SWIPE_DOWN,
};
#define TRACKPAD_CODE_FIRST TRACKPAD_CODE_TOUCH
#define TRACKPAD_CODE_LAST  TRACKPAD_CODE_SWIPE_DOWN

/* What the fingers did in one report of the pad */
struct trackpad_touch {
    int      dx, dy;                /* pointer movement; y grows toward the user, as on the screen */
    int      scroll;                /* two-finger travel, positive: the fingers moved away from the user */
    uint16_t gesture;               /* TRACKPAD_CODE_TAP .. _SWIPE_DOWN, 0: none */
    uint8_t  buttons;               /* held: bit 0 left, bit 1 right */
    bool     touch, scrolling;
};

/* ---- settings ---- */
#define TRACKPAD_KEY_SPEED    "trackpad.speed"              /* percent */
#define TRACKPAD_KEY_NATURAL  "trackpad.natural_scroll"     /* bool: content follows the fingers */
#define TRACKPAD_KEY_TAP      "trackpad.tap"                /* bool: a tap is a click */
#define TRACKPAD_SPEED_MIN    25
#define TRACKPAD_SPEED_MAX    400
#define TRACKPAD_SPEED_DEF    100

/* ---- scrolling: pixels, wheel steps and momentum (all logical pixels, positive = scroll up) ---- */
#define TRACKPAD_LINE_PX      72    /* one wheel step for what only takes steps: three rows */

struct trackpad_scroller {
    int64_t  rem;                   /* travel not yet a whole pixel, 1/100000 pixel */
    int      line_rem;              /* pixels not yet a whole step */
    int64_t  speed;                 /* of the scrolling now, 1/1000 pixel per second */
    uint64_t moved_us, coast_us;
    bool     coasting;
};

/* The pointer's movement for one report's travel: like ptr_move() (pointer.h), with the trackpad's own
 * acceleration curve. rate: the finger's speed in 1/100 mm per second; rem: one per axis. */
int trackpad_pointer(int64_t *rem, int travel, int64_t rate, int speed_percent, int screen_w);

/* Two fingers moved by `travel`: the pixels to scroll by now */
int trackpad_scroll(struct trackpad_scroller *s, int travel, bool natural, int speed_percent, uint64_t now_us);
/* The fingers left. Starts momentum if they were still moving. */
void trackpad_release(struct trackpad_scroller *s, uint64_t now_us);
/* A new touch, a click, a key: momentum ends */
void trackpad_stop(struct trackpad_scroller *s);
/* While s->coasting: the pixels to scroll by for the time since the last call */
int trackpad_coast(struct trackpad_scroller *s, uint64_t now_us);
/* The wheel steps that `pixels` more complete */
int trackpad_lines(struct trackpad_scroller *s, int pixels);
