/* Asking the apps before the session ends (gui/ending.c): the private interface between it and the display
 * server (gui/compositor.c). Every function is called with the display server's lock held, except where
 * noted. docs/ui/lifecycle.md. */
#pragma once
#include "gfx.h"
#include "win.h"


struct end_app {
    int owner;
    uint32_t serial;
    char app[32];                       /* the app's id (the key of its icon) */
    char name[40];                      /* what the system calls it */
    char hold[WIN_HOLD_MAX];
    const void *icon;                   /* APPICON_BYTES, or NULL: the letter tile */
};

/* ---- provided by compositor.c ---- */
/* The apps that have an ordinary window (trusted prompts and the task `skip` are left out), at most max of
 * them in out (which may be NULL with max 0). Returns how many apps there are. */
int  gui_end_apps(struct end_app *out, int max, int skip);
void gui_end_ask(int reason, int skip);             /* WIN_EV_CLOSE with a WIN_CLOSE_* reason to their windows */
void gui_end_ask_new(int reason);                   /* the same for apps that opened their first window since */
bool gui_end_choosing(void);                        /* is another program's window up for one of them (a file
                                                     * chooser)? */
void gui_end_forget(void);                          /* drop every hold text: nothing has been asked */
bool gui_lock_within(uint32_t ms);                  /* gui_lock() that gives up: false. Without the lock */
void gui_end_raise(const struct end_app *app);      /* bring an app's windows to the front */
void gui_damage(int x, int y, int w, int h);

/* ---- provided by ending.c ---- */
/* The person at the screen chose Log out, Restart or Shut down (WIN_CLOSE_SIGN_OUT, _RESTART, _SHUTDOWN).
 * Without windows it happens at once. A different request while one is waiting takes its place. */
void ending_request(int reason);
void ending_tick(void);                             /* once a turn of the display server */
bool ending_pending(void);                          /* apps are being asked to close: tick again soon */
void ending_draw(struct gfx_surface *s, bool dark, int mx, int my);
bool ending_overlaps(int x, int y, int w, int h);   /* does the panel cover part of that rectangle? */
/* A button of the pointer went down or up at (x, y). True: the panel took it, no window gets it. */
bool ending_button(int button, bool down, int x, int y);
/* The pointer moved to (x, y). True: it is over the panel. */
bool ending_pointer(int x, int y);
