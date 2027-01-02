/* bt_gui.h - the Bluetooth control of the bar, inside the kernel (gui/bt_gui.c): the cell and the popup under it,
 * with the switch and the paired devices. See docs/drivers/bluetooth.md. The display server owns the popup's place and
 * input. The cell is there while an adapter is. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"

#define BT_POPUP_W  272

/* What is at a point of the popup */
enum { BT_HIT_NONE = -1, BT_HIT_SWITCH, BT_HIT_SETTINGS, BT_HIT_DEVICE = 10 };     /* + the device's index */

bool bt_gui_present(void);
/* The icon of the cell; *off: Bluetooth is off, and the cell shows the icon struck through (BT_STRIKE_ICON over it) */
const char *bt_cell_icon(bool *off);
#define BT_STRIKE_ICON "btstrike"
/* The popup with its top left corner at (x, y): its height now, its picture, and what is at (px, py) */
int  bt_popup_height(void);
void bt_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot);
int  bt_popup_at(int x, int y, int px, int py);
/* A press on what bt_popup_at() said, except the settings row, which the display server acts on: the switch,
 * or a device (connects it, or disconnects it or stops waiting for it) */
void bt_popup_press(int hit);
/* True when what the cell or an open popup shows has changed since the last call */
bool bt_gui_tick(void);
