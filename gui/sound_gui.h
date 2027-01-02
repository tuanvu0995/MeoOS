/* sound_gui.h - the sound control of the bar, inside the kernel (gui/sound.c): the speaker cell and the popup
 * under it. See docs/system/audio-design.md, "The sound control". The display server owns the popup's place and input.
 *
 * In a build without AUDIO=1 there is no sound control: sound_gui_present() is false. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"

#define SOUND_POPUP_W   272

/* What is at a point of the popup */
enum { SOUND_HIT_NONE = -1, SOUND_HIT_MUTE, SOUND_HIT_SLIDER, SOUND_HIT_SETTINGS, SOUND_HIT_SONG,
       SOUND_HIT_PORT = 10,             /* + the output's id */
       SOUND_HIT_MEDIA = 100 };         /* + an enum media_button */

bool sound_gui_present(void);
/* The icon of the speaker cell; *red: there is no output */
const char *sound_cell_icon(bool *red);
/* A wheel step over the cell or the slider: 5 percent up (dir > 0) or down. Also the volume keys. */
void sound_volume_step(int dir);
void sound_mute_toggle(void);
/* The popup with its top left corner at (x, y): its height now, its picture, and what is at (px, py) */
int  sound_popup_height(void);
void sound_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot);
int  sound_popup_at(int x, int y, int px, int py);
/* A press on what sound_popup_at() said, except the song's title and the settings row, which the display server
 * acts on; a press on the slider sets the volume from px, as does each move of a drag. */
void sound_popup_press(int hit, int x, int px);
void sound_popup_drag(int x, int px);
/* True when what the cell or an open popup shows has changed since the last call. */
bool sound_gui_tick(void);
