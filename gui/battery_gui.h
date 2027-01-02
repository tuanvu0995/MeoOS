/* The battery of the top bar: the block with the charge and the popup under it (docs/platforms/pc-boot.md, "Battery, charger
 * and lid"). Without a battery there is none: battery_gui_width() is 0. */
#pragma once
#include <stdbool.h>
#include "gfx.h"

#define BATTERY_POPUP_W 232

int  battery_gui_width(void);
/* The block, height h, with its left edge at x. lit: the pointer is on it or its popup is open. */
void battery_gui_draw(struct gfx_surface *s, int x, int h, bool dark, bool lit);
int  battery_popup_height(void);
void battery_popup_draw(struct gfx_surface *s, int x, int y, bool dark);
/* True when what the block or the popup shows has changed since the last call */
bool battery_gui_tick(void);
