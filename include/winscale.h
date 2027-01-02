/* winscale.h - what the display server needs to show windows at an interface size (docs/graphics/ui-scale.md,
 * "Windows"): which size is in effect and the real rectangles of logical ones. Pure arithmetic (gui/winscale.c),
 * tested by tests/host/test_winscale.c. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define WINSCALE_MIN_W 800                  /* logical: a size that leaves less of the screen is not applied */
#define WINSCALE_MIN_H 600

/* The setting ui.scale read as a percent: one of 90, 100, 125, 150; anything else is 100 */
int winscale_setting(int value);
/* The size to put into effect on a screen of screen_w x screen_h real pixels: the setting, if it leaves at
 * least 800 x 600 logical, else 'now' */
int winscale_effective(int value, int screen_w, int screen_h, int now);
/* The scale of a window's buffer: only a window made with WIN_F_REAL_PIXELS follows the size in effect */
int winscale_of_window(uint32_t flags, int effective);
/* A logical screen side */
static inline int winscale_logical(int real, int percent) { return real * 100 / percent; }

/* The display server's: the size in effect, and the screen in real pixels. win_screen_size() (win.h) is the
 * logical one. */
int win_ui_scale(void);
void win_screen_pixels(int *w, int *h);

struct winscale_rect { int x0, y0, x1, y1; };
/* The real size of a client area of lw x lh logical pixels: each rounded from the window's own corner, so that
 * it does not change when the window moves */
void winscale_client(int lw, int lh, int percent, int *w, int *h);
/* Damage an app reports (logical, from the client's corner) in pixels of its w x h buffer: rounded outwards and
 * clipped; false: nothing is left */
bool winscale_damage(int x, int y, int ww, int hh, int percent, int w, int h, struct winscale_rect *out);
/* An event position inside a window: the logical pixel that holds the real pixel 'p' counted from the window's
 * corner (negative: left of or above it) */
int winscale_pointer(int p, int percent);
