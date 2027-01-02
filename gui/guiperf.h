/* guiperf.h - counters of the display server (see guiperf.c and docs/graphics/compositor-perf.md). */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* One composed frame: when it started (us since boot), how long composing took, the area that was
 * redrawn (damage), the pixels the drawing primitives wrote into the scene, and the pixels copied to
 * the framebuffer. */
void guiperf_frame(uint64_t start_us, uint32_t dur_us, uint32_t damage_px, uint32_t drawn_px, uint32_t fb_px);
/* Where the time of a frame goes: wallpaper, windows, bar and popups, copying to the framebuffer */
enum { GP_WALLPAPER, GP_WINDOWS, GP_BAR, GP_SHOW, GP_PARTS };
void guiperf_part(int part, uint32_t us);
void guiperf_wakeup(void);                  /* one pass of the display server's loop */
/* Key to screen: guiperf_key() when the display server reads a key press, guiperf_shown() at the end of a
 * frame that shows pixels an app presented. For every key two times are kept: to the first such frame (the
 * character is on the screen) and to the last one within 250 ms (everything the app drew for the key is on
 * the screen; this one also catches an unrelated frame, such as the blinking text cursor, that falls into
 * the window). The number of such frames per key is counted too. */
void guiperf_key(uint64_t now_us);
void guiperf_shown(uint64_t now_us);

/* Filled in by the compositor: bytes held by window buffers and by its own full-screen buffers */
struct gui_mem { int windows; uint32_t window_bytes, scene_bytes, wallpaper_bytes, fb_bytes, cache_bytes; };
void gui_mem_stats(struct gui_mem *m);
/* Outer x, y; client w x h below `top`. btn: centers of the title bar buttons (close, minimize, maximize are
 * btn_x, btn_x + btn_step, btn_x + 2 * btn_step); chip: center of the window's button in the top bar. */
struct gui_win { int id, x, y, w, h, top, btn_x, btn_y, btn_step, chip_x, chip_y; bool minimized, maxed; char title[48]; };
bool gui_win_info(int i, struct gui_win *out);

/* In gfx.c: pixels the drawing primitives visit on gfx_count_surf (NULL = do not count) */
struct gfx_surface;
extern const struct gfx_surface *gfx_count_surf;
extern uint64_t gfx_count_px;
