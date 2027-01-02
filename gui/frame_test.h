/* frame_test.h - what a test build of the display server offers gui/frame_gtest.c (docs/graphics/frame-timing.md). Only
 * with -DC3_TESTS; a normal or release build has none of it. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

void win_test_minimize(int id);                 /* as the title bar's button */
void win_test_restore(int id);                  /* as its cell in the dock; win_raise() is for the focused app only */
void win_test_give_to_user(int id);             /* a window of the signed-in user, as win_picture() pictures */
bool win_test_fullscreen(int id, bool on);      /* without the key press win_set_fullscreen() asks for */
/* Turns of the server loop, and how often a driver woke it, since it started */
void win_test_loop_stats(uint32_t *turns, uint32_t *wakes);
void win_test_key(int id, uint32_t key);        /* a key press into the window's queue */
/* For a display whose present() returns early (or the composer): does it, and break what it reports. 1: the next
 * frame waited for is lost. 2: every frame is late, until 0. */
bool win_test_has_late_frames(void);
void win_test_frame_fault(int fault);
void win_test_fail_buffer(bool on);             /* win_buffer_add() finds no memory */
bool win_test_one_colour(int id);               /* is what the server reads of the window of one colour? */
uint32_t win_test_picture_draws(void);          /* whole window pictures drawn for the GPU composer */
void win_test_hold_swaps(bool on);              /* asked swaps wait */
bool win_test_excluded(int id);                 /* left out of captures (the no-capture mark) */
void win_test_maximize(int id);                 /* as the title bar's button: maximize, or put back */
int  win_test_anims(void);                      /* window transitions running */
/* Pixels of the screen that are not the display server's picture, the pointer and notifications aside; -1: the
 * screen cannot be read (it needs virtio-gpu with 3D) */
int  win_test_screen_differs(void);
/* drivers/vgpu_display.c: as if the device took long over a transfer. False: the screen is not on virtio-gpu. */
bool vgpu_test_hold_pixels(bool on) __attribute__((weak));
/* proc/composer.c: does the screen read the composer's own buffer? */
bool composer_test_direct(void) __attribute__((weak));
/* Requests put on a frame that went out while their own picture was still to be composed: none ever */
uint32_t win_test_early_answers(void);
