/* cursor.h - the pointer the display server shows: picture, motion, drawing (docs/ui/pointer.md, "Shapes and
 * motion"). Which shape it is stays with the display server (gui/compositor.c), which is the only caller and
 * holds its lock. Nothing is allocated and there is no timer: the server asks cursor_due() as it goes round. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "display.h"
#include "gfx.h"

#define CURSOR_HIDDEN (-1)           /* a shape: no pointer at all (win_hide_pointer) */

/* What happened to the pointer (the motion that follows is in cursor_anim.h) */
void cursor_press(uint32_t now);
void cursor_release(uint32_t now);                  /* over WIN_CURSOR_NOT_ALLOWED: the refusing shake */
void cursor_refuse(uint32_t now);                   /* the refusing shake, whatever is shown */
void cursor_moved(int x, bool held, uint32_t now);

/* Would the pointer of `shape` at `now` be another picture than the one last made? */
bool cursor_due(int shape, uint32_t now);
uint32_t cursor_next_ms(int shape, uint32_t now);    /* until cursor_due() may turn true by time alone */
/* Make that picture the current one; true when it differs from the one before */
bool cursor_render(int shape, uint32_t now);
void cursor_invalidate(void);                       /* the display did not take it: make it again */
void cursor_set_scale(int percent);                 /* the interface size the picture is made for */

/* The pixels the current picture takes on a w x h screen with the hot spot at x, y (empty: all zero) */
struct display_rect cursor_area(int x, int y, int w, int h);
/* Blend it onto `s`, only inside `clip` */
void cursor_paint(struct gfx_surface *s, int x, int y, struct display_rect clip);
/* Give it to a display with a hardware cursor */
bool cursor_upload(const struct display *d);
