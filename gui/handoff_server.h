/* Hand-off in the display server (include/handoff.h, docs/apps/handoff.md): the pending items, the sheet that shows
 * who receives, and the delivery. The system calls are in proc/sys_handoff.c. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"
#include "handoff.h"
#include "proc.h"

#define HANDOFF_CHOICES 5           /* apps the sheet offers */

/* One thing on its way. The display server owns data and file once it has taken the item. */
struct handoff_item {
    uint32_t verb, bytes;
    int      uid;
    char     type[C3_HANDOFF_TYPE_MAX], source[C3_HANDOFF_APP_MAX];
    uint8_t *data;                  /* whole pages (win_px_alloc), or NULL */
    struct pfd file;                /* one reference of a read-only open file, or ops == NULL */
};
struct handoff_name { char id[C3_HANDOFF_APP_MAX], name[32]; };

void handoff_item_release(struct handoff_item *it);        /* frees what it holds */

/* The moment to send: the caller's window has the focus and got a real click or key press that nothing has used
 * yet, the screen is unlocked and no question of the system is up. True once for each press. */
bool win_handoff_gesture(void);
/* Takes the item over (on 0): delivers it, or first shows the sheet (sheet: the source is sandboxed, or there
 * are several apps). 0 or -errno (EBUSY, EPERM); then the item is still the caller's. */
int  win_handoff_post(struct handoff_item *it, const struct handoff_name *source, const struct handoff_name *to,
                      int n, bool sheet);
/* The item waiting for the app, removed from the server. 0; -ENOENT; -EPERM locked; -ERANGE: it has more than max
 * bytes of data, out says how many and it stays. */
int  win_handoff_take(const char *app, int uid, uint32_t max, struct handoff_item *out);
void win_handoff_put_back(const char *app, struct handoff_item *it);  /* it could not be given out after all */

/* For the compositor; every call with the display server's lock held */
bool handoff_sheet_up(void);
void handoff_sheet_key(uint32_t key);
void handoff_sheet_click(int x, int y);
void handoff_sheet_draw(struct gfx_surface *s);
void handoff_tick(void);            /* once a second: expiry */
void handoff_session_changed(void); /* a lock, a log out, a sign-in: everything waiting is dropped */
/* Given by the compositor: raise the app, starting it if needed, and tell a running one (WIN_EV_HANDOFF) */
void handoff_host_deliver(const char *app, int uid);
