/* dnd.h - drag and drop inside the display server (the calls of apps: include/win.h, "Drag and drop";
 * docs/graphics/gui.md, "Drag and drop").
 *
 * gui/dnd.c keeps the state of the one drag, its data, the token of the last drop and the plate beside the
 * pointer, and implements the win_drag_* calls; compositor.c calls the dnd_* functions below from the places
 * where it handles input and draws, and provides the dnd_host_* functions. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "display.h"
#include "gfx.h"
#include "win.h"

#define DND_PLATE_MAX_PIXELS (320 * 22)    /* the plate is never larger than this */
#define DND_OPEN_MAX         256u           /* items of one drop a sandboxed app may open, from the first */

/* ---- provided by dnd.c; call with the display server's lock held ---- */
bool dnd_active(void);
unsigned dnd_button(void);              /* the pointer button that holds the drag, 0 without one */
/* The pointer moved or a modifier changed. `injected`: this input came from win_inject(); once true for a drag
 * it stays true. */
void dnd_pointer(int x, int y, unsigned mods, bool injected);
void dnd_release(int x, int y, unsigned mods, bool injected);     /* the button of the drag went up: drop or end */
void dnd_cancel(void);                  /* Esc, lock screen, a prompt of the system */
void dnd_window_gone(int win);          /* a window was closed or its process ended: source, target or neither */
/* From the once-a-second work the server already does: ends a token that was not taken in time and frees its
 * data. No timer of its own, so an idle system wakes no more often. */
void dnd_tick(uint32_t now_ms);
/* Over a window that answered: the operation it takes (WIN_DRAG_OP_*), -1 if the window under the pointer has
 * not answered or there is none */
int  dnd_answered_op(void);
/* Whether the pointer says "not allowed": over no target, after the answer "none", or when the window entered
 * has not answered for about 100 ms; until then it stays as it was. _wait_ms: how long until that turns true by
 * time alone, UINT32_MAX when it will not, so that only a drag sets a timer. */
bool dnd_pointer_refuses(uint32_t now_ms);
uint32_t dnd_pointer_wait_ms(uint32_t now_ms);
/* The plate (icon, label, word) for the pointer at x, y: the part of the screen it covers, false if there is
 * none; and drawing it. The server draws it in the same last step as the pointer and damages only its old and
 * new rectangles. */
bool dnd_plate_rect(int x, int y, struct display_rect *out);
void dnd_plate_draw(struct gfx_surface *dst, int x, int y, bool dark);

/* ---- provided by compositor.c; called with the lock held ---- */
struct dnd_window {
    int id;
    int x, y;                           /* of the pointer, relative to the client area */
    int owner;                          /* task of the owning process */
    uint32_t owner_serial;
    int uid;
    bool trusted;
    bool sandboxed;                     /* not a system program: base names only, and no injected drop */
    bool restricted;                    /* a restricted or masked process: no drag at all */
};
/* The window whose client area is under screen point x, y; false: none */
bool dnd_host_window_at(int x, int y, struct dnd_window *out);
/* A window by its id; x, y: the pointer now. False: gone */
bool dnd_host_window(int id, struct dnd_window *out);
void dnd_host_pointer(int *x, int *y, unsigned *mods);
/* May `id` start a drag now: a press on it is held and nothing else uses it. *button: the button;
 * *injected: the press came from win_inject(). */
bool dnd_host_press_held(int id, unsigned *button, bool *injected);
/* The drag took over the press: send the source its WIN_EV_MOUSE_UP, forget the grab and close popups */
void dnd_host_press_end(int id);
void dnd_host_post(int id, const struct win_event *ev);
void dnd_host_refused(void);            /* the button went up and nothing takes the drop */
void dnd_host_raise(int id);            /* bring the window to the front and give it the keyboard */
void dnd_host_damage(struct display_rect r);
/* The lock screen or a question of the system is up: a drop gives no file now */
bool dnd_host_blocked(void);
/* `text` as it may be shown: one line of printable characters, nothing that reorders the text, cut to fit */
void gui_clean_text(char *out, int cap, const char *text);

/* ---- hooks of the sandbox (proc/dnd_grant.c; the weak defaults in dnd.c refuse) ----
 * Who started the drag, as it was at win_drag_begin(). */
struct dnd_source {
    int owner;                          /* task of the source process */
    uint32_t owner_serial;              /* task_alive(owner, owner_serial): is it still that process? */
    int uid;
    bool sandboxed;                     /* not a system program: its offer is held to its app's rights */
    int app_ref;                        /* that app (perm_windows_ref()) and its id */
    char app_id[32];
};
/* May the calling process, a sandboxed source, offer these paths (`bytes` of them, each ending in NUL, already
 * checked for their form)? Every one must be a regular file it may read now without a question, and may also
 * write if `ops` allows a move. Fills from->sandboxed, app_ref and app_id. Called without the display server's
 * lock, in the task of the caller. */
bool dnd_offer_ok(const char *paths, uint32_t bytes, uint32_t ops, struct dnd_source *from);
/* Give the calling process (a sandboxed target of a drop) a read-only descriptor of `path`, if it names a
 * regular file in no closed place that the source may still read. `path` is as the source gave it. Returns the
 * descriptor, or -C3_E*. Called without the display server's lock, in the task of the caller. */
int dnd_file_open(const struct dnd_source *source, const char *path);
