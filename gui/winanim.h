/* winanim.h - the display server's window transitions: which are running and the pictures they draw.
 * See docs/animations.md.
 *
 * anim.h does the arithmetic; this adds what the display server needs around it: the one gate, a picture for a
 * transition whose window can no longer supply its own pixels (closed, or resized by maximize), and the area
 * each step changes. It draws nothing and knows nothing about struct win. All calls are made with the window
 * lock held. With the gate closed nothing is ever started, so every other call finds an empty table. */
#pragma once
#include "anim.h"
#include "display.h"

/* The frame of a window, XRGB8888, px == NULL: none. Once given to winanim_start it is freed here.
 * x, y: its place in the composer's room for pictures, which winanim_start chooses. */
struct winanim_pic { uint32_t *px; int w, h, x, y; };

/* May a transition start at all: the setting is on and the display path can composite on the GPU. No display
 * path can, so this is false outside a test build (SOC_CFLAGS=-DWIN_ANIM_TEST). */
bool winanim_on(void);

/* The display path says whether it composites on the GPU right now, and how large a room it has for the
 * pictures of all running transitions (0 x 0: no limit, for tests). When it stops, the caller cancels all. */
void winanim_set_gpu(bool composites, int room_w, int room_h);

/* Before every frame: winanim_set_gpu(), and the end of all transitions where none may be drawn: the display
 * path stopped compositing, or 'secure' (the lock screen, a prompt, a trusted window or the shutdown panel is
 * up). True: some were ended and the screen has to be drawn whole, by the CPU. */
bool winanim_gate(bool composites, bool secure, int room_w, int room_h);

/* The running transitions, where they are now. */
struct winanim_now { int id; struct anim_pose pose; struct winanim_pic pic; };
int winanim_list(struct winanim_now *out);      /* room for ANIM_MAX; returns how many */

/* Start or redirect the transition of window 'id'. 'frame' and 'other' are the rectangles of anim_poses().
 * 'pic' replaces the picture the id had; a redirected transition with no new picture drops the old one, the
 * window draws itself again. False if the table is full or 'pic' finds no place among the others: the change
 * is shown at once, 'pic' is freed. */
bool winanim_start(int id, enum anim_kind kind, struct anim_pose frame, const struct anim_pose *other,
                   struct winanim_pic pic, uint64_t now_us);

/* One frame: advance every transition and free the pictures of the finished ones. out[] (room for
 * WINANIM_RECTS) gets the areas to redraw, not clipped to the screen; returns how many. */
#define WINANIM_RECTS (2 * ANIM_MAX)
int winanim_frame(uint64_t now_us, struct display_rect *out);

bool winanim_active(void);                  /* does the next frame need winanim_frame()? */
bool winanim_running(int id);               /* true: the window moves or fades, it is opaque nowhere */

/* End a transition at once (the window is dragged, or gone without one). The caller redraws *last. */
bool winanim_cancel(int id, struct display_rect *last);
/* End all of them: a lock screen or a trusted prompt is shown at once. The caller redraws everything. */
void winanim_cancel_all(void);

/* The pixels of a picture, from the display server's page allocator. NULL without memory. */
uint32_t *winanim_pic_alloc(int w, int h);
