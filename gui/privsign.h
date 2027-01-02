/* The privacy signs: what the top bar and the lock screen show of the kernel's privacy state (include/privacy.h,
 * docs/ui/privacy-indicator.md). Call everything with the display server's lock held. */
#pragma once
#include "c3os.h"
#include "gfx.h"
#include "privacy.h"

/* One sign. x and w are its place in the bar; a sign may become wider than a cell (a recording block) */
struct privsign { int x, w, kind; };

/* One app that uses something now: its name as reported, and a bit per kind (1u << PRIV_...) */
struct privsign_app { char name[PRIV_ID_MAX]; unsigned kinds; };
#define PRIVSIGN_APPS_MAX (PRIV_ENTRIES + 1)        /* and the row of the apps without a name */

/* Reads the state; true when the signs or their apps may have changed and the screen has to be redrawn */
bool privsign_update(void);
/* Places the signs that are on, the first ending at `right`, the next ones to its left: a new sign goes to the
 * far left and the others keep their place. Returns how many. */
int  privsign_layout(int right, struct privsign out[PRIV_KINDS]);
/* As privsign_layout(), in one order whatever came first: screen, camera, microphone from left to right. Over a
 * full screen window, where the signs stand alone. */
int  privsign_layout_fixed(int right, struct privsign out[PRIV_KINDS]);
void privsign_draw(struct gfx_surface *s, const struct privsign *sign, int y);
const char *privsign_icon(int kind);                /* a 12 px icon of include/icons.h */
const char *privsign_label(int kind);               /* what the sign means, in words */
int  privsign_apps(struct privsign_app out[PRIVSIGN_APPS_MAX]);
