/* The shared folders for the rest of the kernel: the top bar's cell and menu (net/share.c, include/share.h). */
#pragma once
#include <stdbool.h>
#include "share.h"

/* Is the server listening for folders of this account? Takes no lock: cheap enough for every look at the bar. */
bool share_listening(uint16_t uid);
/* The list as that account sees it (include/share.h). */
void share_snapshot(uint16_t uid, struct c3_share_view *v);
/* Switch sharing off, in a task of its own: the caller may hold the display server's lock. */
void share_stop_all(void);
