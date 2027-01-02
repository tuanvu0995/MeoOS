/* fullscreen.h - the rules of a full screen window that need no display server state (docs/graphics/gui.md, "Full
 * screen"): who may enter, the key press or click that entering takes, and the line shown after entry. Pure
 * logic and drawing into a surface: gui/fullscreen.c also builds on the host (tests/host/fullscreen_test.c).
 * The caller does the locking. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"

#define FS_PRESS_MS  1000           /* a key press or click opens the way for this long */
#define FS_HINT_MS   3000           /* how long the line stays */
#define FS_IDLE_MS   60000          /* without input this long, and the line is shown again (not to built-in apps) */
#define FS_GRACE_MS  1000           /* after the mouse moved the pointer stays at least this long */

/* The last real key press or click a window received. One press allows one entry. */
struct fs_press { uint32_t ms; bool fresh; };

/* What the display server knows about the window that asks */
struct fs_asker {
    bool locked;                    /* the session is not active */
    bool prompt;                    /* a prompt of the system or the shutdown panel is up */
    bool focused;
    bool dialog;                    /* a question over another window, or a window that has a guest over it */
    bool frameless;
    bool trusted;
};

/* A real (not injected, not auto-repeated) key press or click reached the window */
void fs_pressed(struct fs_press *p, uint32_t now_ms);
/* May the window enter full screen now? 0, -C3_EPERM or -C3_EAGAIN. Nothing is used up: the caller calls
 * fs_used() once the window is full screen. */
int  fs_may_enter(const struct fs_asker *a, const struct fs_press *p, uint32_t now_ms);
void fs_used(struct fs_press *p);

/* A real key press or pointer move after `idle_ms` without any: is the line shown once more? Only for an app that
 * is not built in (`foreign`): it might draw what looks like the desktop. */
bool fs_hint_again(bool foreign, uint32_t idle_ms);

/* The line "Press [paw] to leave full screen": its rectangle on a screen of this width, and itself */
void fs_hint_rect(int screen_w, int *x, int *y, int *w, int *h);
void fs_hint_draw(struct gfx_surface *s, int screen_w);
