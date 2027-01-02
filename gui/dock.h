/* dock.h - the dock's geometry and its list of kept apps (docs/ui/dock.md). Pure functions on the caller's
 * memory: no locks, no allocation, also built on the development computer (tools/test-input.sh). The display
 * server (gui/compositor.c) draws the dock and acts on it. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define DOCK_KEPT       32      /* the most apps the setting dock.apps keeps; open apps have no limit */
#define DOCK_ID         32      /* bytes of an app id, with the terminating 0 (INST_APP_MAX) */

/* Sizes, in pixels */
#define DOCK_CELL       40      /* a cell, and in it an icon of DOCK_ICON */
#define DOCK_ICON       32
#define DOCK_SMALL_CELL 24
#define DOCK_SMALL_ICON 16
#define DOCK_LINE       1       /* the border of the box, on the three sides away from the screen's edge */
#define DOCK_END        4       /* between the border and the first and the last cell */
#define DOCK_SEP        9       /* a separator: its line and the space on both sides of it */
#define DOCK_SEP_PAD    4       /* from the start of that space to the line */

enum { DOCK_LEFT, DOCK_BOTTOM, DOCK_RIGHT };            /* the setting dock.edge */
enum { DOCK_HIDE_NEVER, DOCK_HIDE_MAXIMISED, DOCK_HIDE_ALWAYS };        /* the setting dock.hide */
enum { DOCK_APP, DOCK_MORE, DOCK_TRASH };

struct dock_rect { int x, y, w, h; };
struct dock_cell { uint8_t kind; uint16_t app; struct dock_rect r; };  /* app: index of the app (DOCK_APP) */

struct dock_plan {
    struct dock_rect box;
    int edge, cell_px;
    int ncells, nsep, first_hidden;             /* apps[first_hidden ..] are behind "+N" */
    struct dock_cell *cell;                     /* the caller's memory, set before dock_layout */
    int cells_max;                              /* room in it, at least 2: "+N" and the Trash */
    struct dock_rect sep[2];                    /* the lines */
};

/* The Trash grows with what is in it, up to its cell at TRASH_FULL items */
#define TRASH_FULL      50
int dock_trash_size(int items, bool small);
/* The icon of an app that is starting, t_us into its push, like a button's: pressed down, up past its size and
 * back, then a short rest; again every DOCK_PUSH_US */
#define DOCK_PUSH_US    400000u
int dock_push_size(uint32_t t_us, bool small);

/* The thickness of the dock: how much of the screen it takes from its edge */
int dock_thickness(bool small);
/* Lay out napps apps, the first nkept of them kept in the dock. The screen is sw x sh, its top `top` rows are
 * the bar's. An app that has no room, on the edge or in p->cell, is behind "+N". */
void dock_layout(struct dock_plan *p, int napps, int nkept, int edge, bool small, int sw, int sh, int top);
/* The cell at (x, y), or -1 */
int dock_at(const struct dock_plan *p, int x, int y);
/* Where a dragged app lands among the nkept kept ones for the pointer at (x, y): 0 .. nkept */
int dock_drop_at(const struct dock_plan *p, int nkept, int x, int y);

/* The list of kept apps as the setting dock.apps holds it: ids separated by commas. Reading leaves out
 * empty, too long and repeated ids. */
int  dock_ids_read(const char *csv, char ids[][DOCK_ID], int max);
void dock_ids_write(char *out, int size, char ids[][DOCK_ID], int n);      /* what does not fit is left out */
/* Put id before the entry at `at` (an index into the list as it is now; n: at the end), moving it there if it
 * is in the list already. The new length. */
int  dock_ids_put(char ids[][DOCK_ID], int n, int max, const char *id, int at);
int  dock_ids_drop(char ids[][DOCK_ID], int n, const char *id);            /* the new length */
int  dock_ids_find(char ids[][DOCK_ID], int n, const char *id);            /* the index, or -1 */
