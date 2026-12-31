/* clippopup.h - the clipboard history popup of the display server: the panel that lists the history
 * (include/cliphistory.h) and lets the signed-in user paste, pin and remove entries.
 *
 * It holds its own state and draws itself; the compositor decides when it may be on screen, gives it the
 * input of the real devices only (never injected input) and performs the paste into the window.
 * Call everything with the display server lock held. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "display.h"
#include "gfx.h"

/* What the compositor has to do after an event */
enum clippop_result {
    CLIPPOP_SAME,           /* nothing changed */
    CLIPPOP_REDRAW,         /* the popup, or its place, changed */
    CLIPPOP_CLOSED,         /* it is gone: redraw */
    CLIPPOP_PASTE,          /* gone, the chosen entry is on the clipboard: paste it into clippop_target() */
};

void clippop_open(int screen_w, int screen_h, int target);  /* `target`: the window that had the keyboard, or -1 */
void clippop_close(void);
bool clippop_up(void);
int  clippop_target(void);                                  /* of the last clippop_open() */
bool clippop_bounds(struct display_rect *out);              /* the panel on screen; false while closed */

/* A key that went down: `key` and `ch` as from keymap_translate(). `repeat`: by auto-repeat, which only
 * moves the selection. */
enum clippop_result clippop_key(uint32_t key, uint32_t ch, bool repeat);
enum clippop_result clippop_press(int button, int x, int y);    /* 1: the primary button */
enum clippop_result clippop_move(int x, int y);
enum clippop_result clippop_scroll(int lines);              /* positive: towards the newest */
void clippop_draw(struct gfx_surface *s, bool dark);        /* nothing while it is closed */
