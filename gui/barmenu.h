/* barmenu.h - which menus the top bar shows for a window, and in which order (docs/graphics/gui.md, "The top bar").
 * The app declares its own (gui/appmenu.h); the system adds what every window has. Pure, also built on the
 * development computer (tools/test-input.sh). */
#pragma once
#include <stdbool.h>
#include "appmenu.h"

enum { BAR_FILE, BAR_EDIT, BAR_VIEW, BAR_OWN, BAR_WINDOW, BAR_HELP };

#define BARMENU_MAX (APPMENU_MENUS + 3)         /* the app's menus, and File, Window and Help if it has none */

struct barmenu { int type; int src; const char *title; };       /* src: the app's menu in m, or -1 */

/* The bar's menus for the menus m of a window. desktop: nothing has the keyboard, so only what the desktop
 * declares is shown. File, Edit and View come first, then the app's other menus as it declared them, then
 * Window and Help. The app's own "Help" items are not shown: Help holds what the system puts there. */
int barmenu_list(const struct appmenu *m, bool desktop, struct barmenu out[BARMENU_MAX]);
