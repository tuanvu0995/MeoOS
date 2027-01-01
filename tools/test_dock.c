/* Host test for the dock's geometry and its list of kept apps (gui/dock.c). */
#include <stdio.h>
#include <string.h>
#include "dock.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void)
{
    struct dock_cell cells[64];
    struct dock_plan p = { .cell = cells, .cells_max = 64 };

    /* ten apps, nine of them kept, at the bottom of 1920 x 1080: the design's example */
    dock_layout(&p, 10, 9, DOCK_BOTTOM, false, 1920, 1080, 24);
    CHECK(p.box.w == 2 * 5 + 11 * 40 + 2 * 9 && p.box.h == 41);
    CHECK(p.box.x == (1920 - p.box.w) / 2 && p.box.y == 1080 - 41);
    CHECK(p.ncells == 11 && p.nsep == 2 && p.first_hidden == 10);
    CHECK(p.cell[0].r.x == p.box.x + 5 && p.cell[0].r.y == p.box.y + 1);
    CHECK(p.cell[10].kind == DOCK_TRASH && p.cell[10].r.x + 40 + 5 == p.box.x + p.box.w);
    CHECK(dock_at(&p, p.cell[3].r.x, p.cell[3].r.y) == 3 && dock_at(&p, p.sep[0].x, p.sep[0].y) == -1);

    /* the Trash grows with its items, up to its cell at 50 */
    CHECK(dock_trash_size(0, false) == 32 && dock_trash_size(1, false) == 34 && dock_trash_size(50, false) == 40);
    CHECK(dock_trash_size(25, false) == 36 && dock_trash_size(500, false) == 40);
    CHECK(dock_trash_size(0, true) == 16 && dock_trash_size(1, true) == 18 && dock_trash_size(50, true) == 24);
    for (int i = 1; i <= TRASH_FULL; i++) CHECK(dock_trash_size(i, false) >= dock_trash_size(i - 1, false));

    /* the push of an app that starts: down, up past its size, back, rest */
    CHECK(dock_push_size(0, false) == 32 && dock_push_size(120000, false) == 26);
    CHECK(dock_push_size(300000, false) == 38 && dock_push_size(420000, false) == 32);
    CHECK(dock_push_size(500000, false) == 32 && dock_push_size(DOCK_PUSH_US + 120000, false) == 26);
    CHECK(dock_push_size(120000, true) == 16 && dock_push_size(300000, true) == 22);

    /* left and right: against the edge, centred below the bar; no app: only the Trash */
    dock_layout(&p, 2, 2, DOCK_LEFT, true, 800, 600, 24);
    CHECK(p.box.x == 0 && p.box.w == 25 && p.box.y == 24 + (576 - p.box.h) / 2);
    CHECK(p.cell[0].r.x == 0 && p.cell[1].r.y == p.cell[0].r.y + 24);
    dock_layout(&p, 0, 0, DOCK_RIGHT, false, 800, 600, 24);
    CHECK(p.ncells == 1 && p.nsep == 0 && p.box.x == 800 - 41 && p.cell[0].r.x == 800 - 40);

    /* more apps than fit: the rest are behind "+N", before the Trash, and the box stays on the screen */
    dock_layout(&p, 30, 4, DOCK_BOTTOM, false, 800, 600, 24);
    CHECK(p.box.x >= 0 && p.box.w <= 800);
    CHECK(p.cell[p.ncells - 1].kind == DOCK_TRASH && p.cell[p.ncells - 2].kind == DOCK_MORE);
    CHECK(p.first_hidden == p.ncells - 2 && p.first_hidden < 30);

    /* no limit of its own: hundreds of apps, and every one is shown or behind "+N" */
    struct dock_cell many[402];
    struct dock_plan big = { .cell = many, .cells_max = 402 };
    dock_layout(&big, 300, 4, DOCK_BOTTOM, false, 800, 600, 24);
    CHECK(big.first_hidden == p.first_hidden && big.cell[big.ncells - 2].kind == DOCK_MORE && big.box.w <= 800);
    dock_layout(&big, 300, 4, DOCK_BOTTOM, true, 16000, 600, 24);
    CHECK(big.first_hidden == 300 && big.ncells == 301 && big.cell[299].app == 299);

    /* cells for fewer apps than the edge has room for: the rest are behind "+N" too */
    struct dock_plan tight = { .cell = cells, .cells_max = 8 };
    dock_layout(&tight, 30, 4, DOCK_BOTTOM, false, 1920, 1080, 24);
    CHECK(tight.ncells == 8 && tight.first_hidden == 6 && tight.cell[6].kind == DOCK_MORE);

    /* dropping a dragged app */
    dock_layout(&p, 3, 3, DOCK_BOTTOM, false, 800, 600, 24);
    CHECK(dock_drop_at(&p, 3, 0, 0) == 0 && dock_drop_at(&p, 3, 799, 0) == 3);
    CHECK(dock_drop_at(&p, 3, p.cell[1].r.x + 1, 0) == 1);

    /* the list */
    char ids[DOCK_KEPT][DOCK_ID], out[64];
    int n = dock_ids_read("explorer,,terminal,explorer,prefs", ids, DOCK_KEPT);
    CHECK(n == 3 && !strcmp(ids[1], "terminal") && !strcmp(ids[2], "prefs"));
    n = dock_ids_put(ids, n, DOCK_KEPT, ids[2], 0);             /* move to the front */
    dock_ids_write(out, sizeof(out), ids, n);
    CHECK(n == 3 && !strcmp(out, "prefs,explorer,terminal"));
    n = dock_ids_put(ids, n, DOCK_KEPT, "prefs", 3);            /* and to the end */
    n = dock_ids_put(ids, n, DOCK_KEPT, "clock", 1);
    dock_ids_write(out, sizeof(out), ids, n);
    CHECK(!strcmp(out, "explorer,clock,terminal,prefs"));
    n = dock_ids_drop(ids, n, "clock");
    n = dock_ids_drop(ids, n, "none");
    CHECK(n == 3);
    dock_ids_write(out, 16, ids, n);
    CHECK(!strcmp(out, "explorer"));                            /* never half an id */

    printf("dock: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
