/* media_gui.h - what plays, inside the kernel (gui/media.c). The interface of apps is include/media.h.
 *
 * Lock order: the display server's lock, then this file's lock. This file never takes the display server's or the
 * session's lock while it holds its own, and holds its own for a few instructions only, so no caller waits long. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"
#include "media.h"

#define MEDIA_ROW_H   32        /* the row in the sound popup */
#define MEDIA_CARD_H  42        /* the card on the lock screen, MEDIA_CARD_GAP under the lock box */
#define MEDIA_CARD_GAP 48

/* ---- for the system calls; the caller is the current task ---- */
int media_publish_current(struct media_info *info);             /* MEDIA_OK, MEDIA_BAD or MEDIA_BUSY */
/* 1 and the button, 0 nothing within timeout_ms, -1 no entry. Sleeps in this task only. */
int media_wait_current(uint32_t *button, uint32_t timeout_ms);

/* ---- for the display server ---- */
/* Drops what is gone; true when what is shown has changed since the last call. */
bool media_tick(void);
/* Is there an entry to show to the signed-in user? */
bool media_shown(void);
/* Sends a button to the shown entry and wakes its app; true when the command is in the app's queue. 0 does
 * nothing, so the result of a hit test can be passed on as it is. */
bool media_send(uint32_t button);
/* The compositor's: gives each window of this task WIN_EV_MEDIA, so that its event loop looks for the command. */
void gui_media_wake(int pid, uint32_t serial);
/* The task whose entry is shown; false when there is none */
bool media_owner(int *pid, uint32_t *serial);
/* The row of the sound popup in (x, y, w, MEDIA_ROW_H); `hot` is the button under the pointer, or 0. */
void media_draw_row(struct gfx_surface *s, int x, int y, int w, bool dark, uint32_t hot);
/* The button of the row at (px, py), or 0. */
uint32_t media_row_button(int x, int y, int w, int px, int py);
/* The card of the lock screen, with its top left corner at (x, y) and `w` wide; and the button at (px, py). */
void media_draw_card(struct gfx_surface *s, int x, int y, int w, bool dark);
/* The card's buttons act as the other buttons of the lock screen do: on a release over the button that was pressed.
 * Call the first for every press and the second for every release on the locked screen. */
void media_card_press(int x, int y, int w, int px, int py);
void media_card_release(int x, int y, int w, int px, int py);
