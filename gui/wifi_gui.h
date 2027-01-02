/* wifi_gui.h - the Wi-Fi control of the bar, inside the kernel (gui/wifi.c): the cell and the popup under it.
 * See docs/drivers/wifi.md, "In the bar". The display server owns the popup's place and input; what is shown comes from
 * the Wi-Fi service's last round (include/wifi_service.h), so nothing here waits for the adapter.
 *
 * Without an adapter there is no Wi-Fi control: wifi_gui_present() is false. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"

#define WIFI_POPUP_W    272

/* What is at a point of the popup */
enum { WIFI_HIT_NONE = -1, WIFI_HIT_SWITCH, WIFI_HIT_CURRENT, WIFI_HIT_STOP, WIFI_HIT_OTHER, WIFI_HIT_SETTINGS,
       WIFI_HIT_FIELD, WIFI_HIT_SHOW, WIFI_HIT_CANCEL, WIFI_HIT_JOIN,
       WIFI_HIT_NET = 100 };            /* + the place of the network in the list */

bool wifi_gui_present(void);
/* The 12 px sign of the cell at (x, y) */
void wifi_cell_draw(struct gfx_surface *s, int x, int y, bool dark);
/* The tile of the quick controls: on unless switched off; its state word ("Off", "Not joined" or the network)
 * in state. A click switches Wi-Fi on or off. */
bool wifi_tile_state(char *state, unsigned size);
void wifi_switch(void);
/* The popup opens: nothing typed, and a fresh look at the networks */
void wifi_popup_open(void);
/* The popup with its top left corner at (x, y): its height now, its picture, and what is at (px, py) */
int  wifi_popup_height(void);
void wifi_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot);
int  wifi_popup_at(int x, int y, int px, int py);
/* A press on what wifi_popup_at() said, except the settings rows, which the display server acts on */
void wifi_popup_press(int hit);
/* A key while the popup is open (key and ch as keymap_translate() gives them): true if it was taken */
bool wifi_popup_key(uint32_t key, uint32_t ch);
/* True when what the cell or the popup shows has changed since the last call. open: the popup is open; a
 * password typed into it is wiped once it is not. */
bool wifi_gui_tick(bool open);
