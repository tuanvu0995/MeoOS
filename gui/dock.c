/* dock.c - see dock.h */
#include "dock.h"
#include <string.h>

int dock_trash_size(int items, bool small)
{
    int icon = small ? DOCK_SMALL_ICON : DOCK_ICON, cell = small ? DOCK_SMALL_CELL : DOCK_CELL;
    if (items <= 0) return icon;
    if (items > TRASH_FULL) items = TRASH_FULL;
    /* the first item shows at once (2 px), the rest of the way to the cell is in proportion */
    return icon + 2 + (cell - icon - 2) * (items - 1) / (TRASH_FULL - 1);
}

/* from a to b over len, fast at first and slow at the end */
static int eased(int a, int b, uint32_t t, uint32_t len)
{
    int64_t left = (int64_t)(len - t), all = (int64_t)len;
    return b - (int)((b - a) * left * left / (all * all));
}

int dock_push_size(uint32_t t_us, bool small)
{
    int icon = small ? DOCK_SMALL_ICON : DOCK_ICON, cell = small ? DOCK_SMALL_CELL : DOCK_CELL;
    int low = icon - 6, high = cell - 2;
    if (low < DOCK_SMALL_ICON) low = DOCK_SMALL_ICON;  /* no icon is drawn smaller than that */
    uint32_t t = t_us % DOCK_PUSH_US;
    if (t < 120000) return eased(icon, low, t, 120000);                 /* pressed down */
    if (t < 300000) return eased(low, high, t - 120000, 180000);        /* pops up, past its size */
    if (t < 420000) return eased(high, icon, t - 300000, 120000);       /* and settles */
    return icon;
}

int dock_thickness(bool small) { return (small ? DOCK_SMALL_CELL : DOCK_CELL) + DOCK_LINE; }

/* The length along the edge of a dock of `cells` cells and `seps` separators, its border included */
static int length(int cells, int seps, int cell) { return 2 * (DOCK_LINE + DOCK_END) + cells * cell + seps * DOCK_SEP; }

/* The rectangle of something that starts `at` along the dock and is `len` long, over the dock's thickness */
static struct dock_rect along(const struct dock_plan *p, int at, int len)
{
    if (p->edge == DOCK_BOTTOM) return (struct dock_rect){ p->box.x + at, p->box.y + DOCK_LINE, len, p->cell_px };
    int x = p->box.x + (p->edge == DOCK_RIGHT ? DOCK_LINE : 0);
    return (struct dock_rect){ x, p->box.y + at, p->cell_px, len };
}

static void add(struct dock_plan *p, int *at, int kind, int app)
{
    p->cell[p->ncells++] = (struct dock_cell){ .kind = (uint8_t)kind, .app = (uint16_t)app, .r = along(p, *at, p->cell_px) };
    *at += p->cell_px;
}

static void separator(struct dock_plan *p, int *at)
{
    p->sep[p->nsep++] = along(p, *at + DOCK_SEP_PAD, DOCK_LINE);
    *at += DOCK_SEP;
}

void dock_layout(struct dock_plan *p, int napps, int nkept, int edge, bool small, int sw, int sh, int top)
{
    *p = (struct dock_plan){ .cell = p->cell, .cells_max = p->cells_max };
    if (nkept > napps) nkept = napps;
    p->edge = edge;
    p->cell_px = small ? DOCK_SMALL_CELL : DOCK_CELL;
    int room = edge == DOCK_BOTTOM ? sw : sh - top;

    /* as many apps as fit; when not all do, "+N" takes the last app's place */
    int shown = napps, cells, seps;
    bool more = false;
    for (;;) {
        cells = shown + more + 1;                                   /* the Trash */
        seps = (nkept > 0 && shown > nkept) + (shown + more > 0);
        if ((cells <= p->cells_max && length(cells, seps, p->cell_px) <= room) || shown == 0) break;
        shown--;
        more = true;
    }
    p->first_hidden = shown;

    int len = length(cells, seps, p->cell_px), thick = dock_thickness(small);
    if (edge == DOCK_BOTTOM) p->box = (struct dock_rect){ (sw - len) / 2, sh - thick, len, thick };
    else p->box = (struct dock_rect){ edge == DOCK_LEFT ? 0 : sw - thick, top + (sh - top - len) / 2, thick, len };

    int at = DOCK_LINE + DOCK_END;
    for (int i = 0; i < shown; i++) {
        if (i == nkept && nkept > 0) separator(p, &at);
        add(p, &at, DOCK_APP, i);
    }
    if (more) add(p, &at, DOCK_MORE, 0);
    if (shown + more > 0) separator(p, &at);
    add(p, &at, DOCK_TRASH, 0);
}

int dock_at(const struct dock_plan *p, int x, int y)
{
    for (int i = 0; i < p->ncells; i++) {
        const struct dock_rect *r = &p->cell[i].r;
        if (x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h) return i;
    }
    return -1;
}

int dock_drop_at(const struct dock_plan *p, int nkept, int x, int y)
{
    int pos = p->edge == DOCK_BOTTOM ? x : y, at = 0;
    for (int i = 0; i < p->ncells && i < nkept && p->cell[i].kind == DOCK_APP; i++) {
        const struct dock_rect *r = &p->cell[i].r;
        int middle = p->edge == DOCK_BOTTOM ? r->x + r->w / 2 : r->y + r->h / 2;
        if (pos >= middle) at = i + 1;
    }
    return at;
}

/* ---- the list of kept apps ---- */
int dock_ids_find(char ids[][DOCK_ID], int n, const char *id)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(ids[i], id)) return i;
    return -1;
}

int dock_ids_read(const char *csv, char ids[][DOCK_ID], int max)
{
    int n = 0;
    while (*csv && n < max) {
        size_t len = 0;
        while (csv[len] && csv[len] != ',') len++;
        if (len > 0 && len < DOCK_ID) {
            memcpy(ids[n], csv, len);
            ids[n][len] = 0;
            if (dock_ids_find(ids, n, ids[n]) < 0) n++;
        }
        csv += len;
        if (*csv) csv++;
    }
    return n;
}

void dock_ids_write(char *out, int size, char ids[][DOCK_ID], int n)
{
    int used = 0;
    for (int i = 0; i < n; i++) {
        int len = (int)strlen(ids[i]), need = len + (used > 0);
        if (used + need >= size) break;
        if (used > 0) out[used++] = ',';
        memcpy(out + used, ids[i], (size_t)len);
        used += len;
    }
    out[used] = 0;
}

int dock_ids_drop(char ids[][DOCK_ID], int n, const char *id)
{
    int i = dock_ids_find(ids, n, id);
    if (i < 0) return n;
    memmove(ids[i], ids[i + 1], (size_t)(n - i - 1) * DOCK_ID);
    return n - 1;
}

int dock_ids_put(char ids[][DOCK_ID], int n, int max, const char *id, int at)
{
    char name[DOCK_ID];
    size_t len = strlen(id);
    if (len == 0 || len >= DOCK_ID) return n;
    memcpy(name, id, len + 1);                  /* id may point into the list itself */
    int was = dock_ids_find(ids, n, name);
    if (was >= 0) {
        n = dock_ids_drop(ids, n, name);
        if (was < at) at--;
    }
    if (n >= max) return n;
    if (at < 0) at = 0;
    if (at > n) at = n;
    memmove(ids[at + 1], ids[at], (size_t)(n - at) * DOCK_ID);
    memcpy(ids[at], name, len + 1);
    return n + 1;
}
