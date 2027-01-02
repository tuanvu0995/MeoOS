/* dockview.h - how the dock looks (docs/ui/design-system.md, "Dock"). It draws what the display server hands it
 * and keeps nothing: the windows, the menus and the pointer are gui/compositor.c's. */
#pragma once
#include "dock.h"
#include "gfx.h"

struct dockview_app {
    char id[DOCK_ID];
    char name[48];              /* shown under the pointer */
    const void *icon;           /* APPICON_BYTES, or NULL: the letter tile */
    uint8_t windows;            /* 0: kept and not running */
    bool active;                /* one of its windows has the keyboard */
};

struct dockview {
    struct dock_plan plan;
    struct dockview_app *app;   /* room for cap apps; plan.cell has room for cap + 2 */
    int cap, napps, nkept;
    /* what the pointer and the menus do, set before drawing */
    int hot;                    /* the cell under the pointer, or -1 */
    int open;                   /* the cell whose menu is open, or -1 */
    int drop;                   /* a drag: the insertion line before this kept app, or -1 */
    int pushed, pushed_size;    /* the app that is starting (or -1) and the size of its icon now */
    int trash_items;            /* in the Trash, as far as TRASH_FULL counts */
    int ghost, gx, gy;          /* a drag: the dragged app (or -1) and where the pointer is */
    bool dark;
};

void dockview_draw(struct gfx_surface *s, const struct dockview *v);
/* The name of the app under the pointer, shown beside its cell; w == 0: none */
struct dock_rect dockview_label(const struct dockview *v);
