/* switcher.h - the window switcher (Leader+Tab): a centred panel of window pictures over a blurred copy of the
 * screen (docs/ui/window-switcher.md). It knows windows only by the id, title and icon it is given; which windows
 * there are, in which order, what their content is and when to open and close it are the caller's.
 *
 * No globals, no locks, no timers, no calls into the display server. One caller at a time (the display server
 * holds its lock). Memory comes from the caller's allocator: one block at open, one per picture; close() wipes
 * and frees all of it, because pictures, titles and the backdrop show what is on the user's screen.
 *
 *     sw = switcher_open(&env, n);                     NULL: not enough memory, do nothing
 *     switcher_set_item(sw, i, &item);                 for i = 0 .. n-1, most recently used first
 *     switcher_step(sw, SWITCHER_NEXT);                the window before the current one
 *     switcher_blur(sw, &screen);                      once, private windows filled flat beforehand
 *     switcher_put_thumb(sw, id, ...);                 for every switcher_next_wanted(sw, true), before the first frame
 *     each frame: at most SWITCHER_THUMBS_PER_FRAME more, then switcher_draw() the switcher_take_dirty() rects
 *     activate switcher_selected_id(sw); switcher_close(sw);
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gfx.h"

/* The panel, in pixels */
#define SWITCHER_CELL_W         192
#define SWITCHER_CELL_H         146
#define SWITCHER_PIC_W          176     /* the box a picture fits in, */
#define SWITCHER_PIC_H          110     /* SWITCHER_PAD from the left and top of its cell */
#define SWITCHER_PAD              8     /* from the panel's outer edge (its 1 px border lies within), and inside a cell around the picture box */
#define SWITCHER_GAP              6     /* between cells */
#define SWITCHER_LABEL_GAP        6     /* between the picture box and the line with icon and title */
#define SWITCHER_MAX_COLS         6     /* fewer on a narrow screen */
#define SWITCHER_MAX_ROWS         3     /* visible at once; further rows are reached by scrolling */
#define SWITCHER_MARGIN           8     /* the least space between the panel and the screen's edge */
#define SWITCHER_THUMB_MIN       16     /* shortest scroll thumb */

/* Pictures are kept for the visible rows and one row above and one below: at most this many */
#define SWITCHER_THUMBS_MAX     (SWITCHER_MAX_COLS * (SWITCHER_MAX_ROWS + 2))
#define SWITCHER_THUMBS_PER_FRAME 3     /* pictures to make per frame once the first view is on screen */

#define SWITCHER_TITLE_MAX       48     /* bytes of a title that are kept, with its end (the window's own limit) */
#define SWITCHER_DIRTY_MAX        8     /* rectangles switcher_take_dirty() returns at most */

struct switcher;

struct switcher_rect { int x, y, w, h; };

struct switcher_env {
    int screen_w, screen_h;     /* real pixels */
    /* page memory; alloc returns NULL when there is none; free gets the size that was asked for */
    void *(*alloc)(size_t bytes, void *arg);
    void (*free)(void *p, size_t bytes, void *arg);
    void *arg;
    /* The interface size in percent (0: 100). The panel is laid out, and every rectangle and point of this file
     * is given, in logical pixels; the backdrop and the pictures are made of real ones. */
    int percent;
};

struct switcher_item {
    int id;                     /* the caller's window id, 0 or more */
    const char *title;          /* copied */
    const char *app;            /* app id, for the tile of an app without an icon; copied; may be NULL */
    const void *icon;           /* APPICON_BYTES or NULL; not copied: valid until remove(id) or close() */
    bool private_window;        /* never gets a picture */
};

enum switcher_step {
    SWITCHER_NEXT, SWITCHER_PREV,       /* Tab, Shift+Tab, Right, Left: wrap at the ends */
    SWITCHER_UP, SWITCHER_DOWN,         /* one row; stay at the first and last row */
};

/* A switcher for `count` windows on this screen; NULL when count < 1 or memory is short. `env` is copied. */
struct switcher *switcher_open(const struct switcher_env *env, int count);
void switcher_close(struct switcher *sw);                       /* NULL: nothing to do */

/* Place `index` (0 .. count-1) holds this window. May be called again to change a title or make a window private. */
void switcher_set_item(struct switcher *sw, int index, const struct switcher_item *item);
/* The window is gone. When none is left, the panel is empty and selected_id() is -1: close the switcher. */
void switcher_remove(struct switcher *sw, int id);
int  switcher_count(const struct switcher *sw);

void switcher_step(struct switcher *sw, enum switcher_step step);
void switcher_select(struct switcher *sw, int id);              /* the mouse; an unknown id changes nothing */
/* Scroll by `rows`, positive towards the last row. The selection keeps its column and stays in view. */
void switcher_wheel(struct switcher *sw, int rows);
int  switcher_selected_id(const struct switcher *sw);           /* -1: none */
int  switcher_hit(const struct switcher *sw, int x, int y);     /* the id of the cell at a screen point, or -1 */

/* The id of the next window that needs a picture, or -1. Visible cells first, from the top; then, unless
 * `visible_only`, the row below and the row above. Every id returned must get a put_thumb() call. */
int  switcher_next_wanted(const struct switcher *sw, bool visible_only);
/* The window's content, without frame and title bar: w x h pixels, `stride` pixels per row. It is scaled down
 * into the switcher's own memory before the call returns. pixels == NULL: there is nothing to show, the icon
 * stays. -1: no memory for the picture (the icon stays). Ignored for a private or unwanted window. */
int  switcher_put_thumb(struct switcher *sw, int id, const uint32_t *pixels, int stride, int w, int h);

/* Make the backdrop from the screen as it is now (screen_w x screen_h). Fill private windows flat first. Call
 * once; without it, draw() leaves what is around the panel alone. */
void switcher_blur(struct switcher *sw, const struct gfx_surface *screen);
/* Draw backdrop and panel into dst (the screen's size), inside `clip` (NULL: everything). */
void switcher_draw(struct switcher *sw, struct gfx_surface *dst, const struct switcher_rect *clip, bool dark);

/* The screen rectangles that changed since the last call; returns how many. The whole screen after open and
 * blur, two cells after a selection move, the panel after a scroll. */
int  switcher_take_dirty(struct switcher *sw, struct switcher_rect out[SWITCHER_DIRTY_MAX]);
struct switcher_rect switcher_panel(const struct switcher *sw);
/* The cell of a window on screen; false when it is scrolled out of view or unknown. */
bool switcher_cell(const struct switcher *sw, int id, struct switcher_rect *out);
/* The size of the picture held for a window; false when it has none. */
bool switcher_thumb_size(const struct switcher *sw, int id, int *w, int *h);
