/* dockview.c - see dockview.h */
#include "dockview.h"
#include "appicon.h"
#include "icons.h"
#include "uitheme.h"
#include "kernel.h"
#include <string.h>

#define DS(n) (v->dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

#define MARK_W      2           /* the running mark: its thickness, on the side of the screen's edge */
#define SEP_INSET   8           /* a separator's line is shorter than a cell by this at both ends */
#define LABEL_H     20
#define LABEL_PAD   8
#define LABEL_GAP   4           /* between the label and the cell (bottom) or the dock (left, right) */
#define GHOST_ALPHA 0x8C        /* the dragged icon: 55 % */

static const char *name_of(const struct dockview *v, const struct dock_cell *c)
{
    if (c->kind == DOCK_TRASH) return "Trash";
    return c->kind == DOCK_APP ? v->app[c->app].name : NULL;
}

struct dock_rect dockview_label(const struct dockview *v)
{
    struct dock_rect r = { 0, 0, 0, 0 };
    const struct dock_plan *p = &v->plan;
    if (v->hot < 0 || v->hot >= p->ncells || v->open >= 0 || v->ghost >= 0) return r;
    const char *name = name_of(v, &p->cell[v->hot]);
    if (!name) return r;
    const struct dock_rect *c = &p->cell[v->hot].r;
    r.w = gfx_text_width(UI_FONT_BAR, name) + 2 * (LABEL_PAD + UI_DS_BORDER);
    r.h = LABEL_H;
    if (p->edge == DOCK_BOTTOM) {
        r.x = c->x + (c->w - r.w) / 2;
        r.y = c->y - LABEL_GAP - LABEL_H;
        if (r.x < 0) r.x = 0;
    } else {
        r.x = p->edge == DOCK_LEFT ? p->box.x + p->box.w + LABEL_GAP : p->box.x - LABEL_GAP - r.w;
        r.y = c->y + (c->h - r.h) / 2;
    }
    return r;
}

/* A rectangle with a line around it and rounded corners */
static void box(struct gfx_surface *s, const struct dockview *v, int x, int y, int w, int h)
{
    gfx_rrect(s, x, y, w, h, UI_DS_RADIUS, DS(BAR_BG));
    gfx_rrect_border(s, x, y, w, h, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
}

/* One or two short lines on the side of the cell that lies on the screen's edge */
static void marks(struct gfx_surface *s, const struct dockview *v, const struct dock_rect *c, int windows, uint32_t color)
{
    static const struct { uint8_t len, at[2]; } shape[2][2] = {
        { { 8, { 8, 0 } },   { 5, { 6, 13 } } },        /* small: one window, several */
        { { 12, { 14, 0 } }, { 7, { 11, 22 } } },       /* normal */
    };
    if (!windows) return;
    int size = v->plan.cell_px == DOCK_CELL, several = windows > 1;
    for (int i = 0; i <= several; i++) {
        int len = shape[size][several].len, at = shape[size][several].at[i];
        if (v->plan.edge == DOCK_BOTTOM) gfx_fill(s, c->x + at, c->y + c->h - MARK_W, len, MARK_W, color);
        else gfx_fill(s, v->plan.edge == DOCK_LEFT ? c->x : c->x + c->w - MARK_W, c->y + at, MARK_W, len, color);
    }
}

static void icon(struct gfx_surface *s, const struct dockview *v, int x, int y, const struct dockview_app *a)
{
    int size = v->plan.cell_px == DOCK_CELL ? DOCK_ICON : DOCK_SMALL_ICON;
    appicon_draw(s, x, y, size, a->icon, APPICON_BYTES, a->id, a->name);
}

/* The dragged icon under the pointer, see-through. The tile is drawn aside first; what stays untouched there
 * (its rounded corners) is left out. Only the display server's task draws. */
static void ghost(struct gfx_surface *s, const struct dockview *v)
{
    enum { NOTHING = 0x01020304 };
    static uint32_t px[DOCK_ICON * DOCK_ICON];
    int size = v->plan.cell_px == DOCK_CELL ? DOCK_ICON : DOCK_SMALL_ICON;
    struct gfx_surface tile;
    gfx_surface_init(&tile, px, size, size, size);
    for (int i = 0; i < size * size; i++) px[i] = NOTHING;
    icon(&tile, v, 0, 0, &v->app[v->ghost]);
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++)
            if (px[y * size + x] != NOTHING)
                gfx_cells(s, v->gx - size / 2 + x, v->gy - size / 2 + y, 1, 1, (uint32_t)GHOST_ALPHA << 24 | (px[y * size + x] & 0xFFFFFFu));
}

void dockview_draw(struct gfx_surface *s, const struct dockview *v)
{
    const struct dock_plan *p = &v->plan;
    struct dock_rect b = p->box;
    /* the box reaches past the screen's edge by the radius: its corners and line on that side are cut off */
    int left = p->edge == DOCK_LEFT ? UI_DS_RADIUS : 0, right = p->edge == DOCK_RIGHT ? UI_DS_RADIUS : 0;
    int below = p->edge == DOCK_BOTTOM ? UI_DS_RADIUS : 0;
    box(s, v, b.x - left, b.y, b.w + left + right, b.h + below);
    for (int i = 0; i < p->nsep; i++) {
        struct dock_rect r = p->sep[i];
        if (p->edge == DOCK_BOTTOM) gfx_fill(s, r.x, r.y + SEP_INSET, r.w, r.h - 2 * SEP_INSET, DS(LINE));
        else gfx_fill(s, r.x + SEP_INSET, r.y, r.w - 2 * SEP_INSET, r.h, DS(LINE));
    }
    int size = p->cell_px == DOCK_CELL ? DOCK_ICON : DOCK_SMALL_ICON, in = (p->cell_px - size) / 2;
    for (int i = 0; i < p->ncells; i++) {
        const struct dock_cell *c = &p->cell[i];
        bool open = i == v->open;
        bool lit = i == v->hot || (c->kind == DOCK_APP && v->app[c->app].active);
        if (open || lit) gfx_fill(s, c->r.x, c->r.y, c->r.w, c->r.h, open ? UI_DS_PINK : DS(HOVER));
        if (c->kind == DOCK_APP) {
            icon(s, v, c->r.x + in, c->r.y + in, &v->app[c->app]);
            marks(s, v, &c->r, v->app[c->app].windows, open ? DS(ON_ACCENT) : DS(TEXT_PINK));
        } else if (c->kind == DOCK_TRASH) {
            appicon_draw(s, c->r.x + in, c->r.y + in, size, appicon_builtin("trash"), APPICON_BYTES, "trash", "Trash");
        } else {
            char more[8];
            ksnprintf(more, sizeof(more), "+%d", v->napps - p->first_hidden);
            gfx_text(s, UI_FONT_BAR, c->r.x + (c->r.w - gfx_text_width(UI_FONT_BAR, more)) / 2,
                     c->r.y + (c->r.h - gfx_font_height(UI_FONT_BAR)) / 2, more, open ? DS(ON_ACCENT) : DS(TEXT));
        }
    }
    if (v->drop >= 0) {
        /* between the two cells, over them: nothing moves to make room */
        int i = v->drop < p->first_hidden ? v->drop : p->first_hidden;
        const struct dock_rect *c = &p->cell[i > 0 ? i - 1 : 0].r;
        if (p->edge == DOCK_BOTTOM) gfx_fill(s, (i > 0 ? c->x + c->w : c->x) - 1, c->y, 2, c->h, DS(TEXT_PINK));
        else gfx_fill(s, c->x, (i > 0 ? c->y + c->h : c->y) - 1, c->w, 2, DS(TEXT_PINK));
    }
    struct dock_rect l = dockview_label(v);
    if (l.w) {
        box(s, v, l.x, l.y, l.w, l.h);
        gfx_text(s, UI_FONT_BAR, l.x + UI_DS_BORDER + LABEL_PAD, l.y + (l.h - gfx_font_height(UI_FONT_BAR)) / 2,
                 name_of(v, &p->cell[v->hot]), DS(TEXT));
    }
    if (v->ghost >= 0) ghost(s, v);
}
