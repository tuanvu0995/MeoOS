/* winswitch.h - the window switcher inside the display server: when Leader+Tab opens it, what it lists, what the
 * keys and the pointer do, and when it goes away (docs/ui/window-switcher.md). The panel itself is gui/switcher.h.
 *
 * gui/winswitch.c keeps the state of the one switcher; compositor.c calls the winswitch_* functions below from
 * the places where it handles input and draws, and provides the winswitch_host_* functions. Everything here is
 * called with the display server's lock held.
 *
 * A switch has two stages. From the shortcut until WINSWITCH_DELAY_MS nothing is drawn and nothing is allocated:
 * letting go in that time switches at once. After it the panel is built in the next frame
 * (winswitch_wants_panel, winswitch_build). Without memory for the panel the switch goes on without one. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"
#include "switcher.h"

#define WINSWITCH_DELAY_MS 120

/* One window, as the switcher sees it. The pointers are valid until the lock is released, `icon` until the window
 * is gone (winswitch_window_gone). */
struct winswitch_window {
    int id;
    uint64_t used;              /* larger: had the keyboard more recently; 0: never */
    const char *title, *app;
    const void *icon;           /* APPICON_BYTES or NULL */
    bool private_window;        /* no picture of its content may be made */
    const uint32_t *pixels;     /* the content without frame and title bar, or NULL */
    int stride, w, h;
};

/* ---- called by the display server ---- */
/* The shortcut went down: start a switch towards the previous (SWITCHER_NEXT) or the least recently used window
 * (SWITCHER_PREV). `mods` are the WIN_MOD_* held, which decide what letting go means; 0 (a trackpad swipe): nothing
 * is held, the switcher stays until a click, Enter or Esc. */
void winswitch_start(enum switcher_step step, unsigned mods, bool injected);
bool winswitch_active(void);            /* keys, the pointer's buttons and the wheel are the switcher's */
bool winswitch_panel(void);             /* the panel is on the screen instead of the windows */
/* A key while active. Returns false for a key that repeats while held (Tab and the arrows). */
bool winswitch_key(int code, bool down, unsigned mods);
/* The modifiers changed: letting go of what opened the switcher chooses the window */
void winswitch_mods(unsigned mods, bool injected);
void winswitch_click(int x, int y);     /* the left button went down */
void winswitch_wheel(int lines);        /* positive: the wheel turned up */
/* The window is closing; call while it can still be listed */
void winswitch_window_gone(int id);
void winswitch_abort(void);             /* go away, keeping the window that has the keyboard */

/* Once a turn of the display server. True when a frame is wanted; the changed rectangles of the panel are then
 * taken with winswitch_dirty(). */
bool winswitch_tick(uint32_t now_ms);
uint32_t winswitch_wait_ms(uint32_t now_ms);    /* until the next thing winswitch_tick() has to do */
/* Is it time for the panel, which is not there yet? Then the caller brings its scene, the whole screen, up to
 * date, fills every private window flat in it and calls winswitch_build(). The scene is drawn over right after. */
bool winswitch_wants_panel(uint32_t now_ms);
void winswitch_build(const struct gfx_surface *scene);
void winswitch_draw(struct gfx_surface *scene, const struct switcher_rect *clip, bool dark);
int  winswitch_dirty(struct switcher_rect out[SWITCHER_DIRTY_MAX]);
#ifdef C3OS_TEST
void winswitch_test_dump(void);
#endif

/* ---- provided by the display server ---- */
/* The next window after `after` (0: the first) that the switcher may list, or 0 */
int  winswitch_host_walk(int after);
bool winswitch_host_window(int id, struct winswitch_window *out);  /* false: no such window to list */
int  winswitch_host_current(void);      /* the listed window that has the keyboard, or -1 */
bool winswitch_host_barred(void);       /* the lock, a question of the system or the shutdown panel */
bool winswitch_host_busy(void);         /* a drag or a held button */
void winswitch_host_activate(int id);   /* bring the chosen window forward and give it the keyboard */
/* The switcher is gone; `drawn`: its panel was on the screen, which is drawn anew */
void winswitch_host_closed(bool drawn);
