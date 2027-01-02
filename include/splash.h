/* splash.h - what the screen shows while the desktop is not there: the boot screen (logo and progress bar),
 * the restart and shutdown screen (logo) and the kernel panic screen. Code: gui/splash.c. Described in
 * docs/ui/boot-screen.md.
 *
 * The screen has one owner at a time: the splash from the moment a framebuffer is there, then the display
 * server (splash_finish), then the splash again for good (splash_shutdown, splash_panic). The kernel calls
 * these functions at the steps of its boot and on its way down; they are safe on a machine without a display. */
#pragma once
#include <stdbool.h>
#include "display.h"

/* The steps of a boot, in the order they end. The bar shows how many of them have ended; it never goes back.
 * A new step goes where it happens and needs a call to splash_step() there. */
enum splash_step {
    SPLASH_STARTED,             /* nothing yet: the empty bar */
    SPLASH_PROCESSES,           /* the process layer is up */
    SPLASH_MULTITASKING,        /* init runs */
    SPLASH_STORAGE,             /* the disk's file system is mounted */
    SPLASH_USERS,               /* the accounts are loaded */
    SPLASH_NETWORK,             /* the network stack is started */
    SPLASH_PACKAGES,            /* installed apps are checked */
    SPLASH_SERVICES,            /* the service definitions are loaded */
    SPLASH_DISPLAY_SERVER,      /* the display server has the screen and the input devices */
    SPLASH_SESSION,             /* the login screen can be drawn */
    SPLASH_STEPS = SPLASH_SESSION
};

/* Boot, before multitasking: take the framebuffer if one is usable without the scheduler, and draw. */
void splash_start(void);
/* Boot, first thing in a task: open the screen if splash_start() could not, and watch for a boot that hangs. */
void splash_start_task(void);
/* A boot step has ended. */
void splash_step(enum splash_step done);
/* The screen, opened on the first call (task context); NULL if the machine has none. The display server takes
 * it from here, so that the boot picture stays on it until the first frame replaces it. */
const struct display *splash_display(void);
/* The display server is about to present its first frame: fill the bar, the screen is its from now on. */
void splash_finish(void);
/* The interface size in effect, for the screens drawn after the boot (shutdown, question, panic). Its atlases are
 * unpacked already (atlas_use). */
void splash_set_scale(int percent);
/* Around every access of the display server to the screen: false (and nothing is locked) once the screen has
 * been taken back for shutdown or panic. */
bool splash_screen_lock(void);
void splash_screen_unlock(void);
/* A question over the screen (kernel/confirm.c): the title, the lines and the time left, drawn again on each
 * call. Without 'ready' the last line asks to let go of the keys instead. The display server is kept off until splash_prompt_end(), and has to draw its whole picture again
 * afterwards. False: no screen, or it is the shutdown's. */
bool splash_prompt_show(const char *title, const char *const *lines, int nlines, uint32_t seconds_left, bool ready);
void splash_prompt_end(void);
/* The display server's (gui/compositor.c): compose and present the whole screen again */
void gui_redraw(void);
/* Restart or shut down: show the logo and keep the screen. */
void splash_shutdown(void);
/* Kernel panic, interrupts off, other cores stopped: draw the panic screen. 'reason' and 'task' say what
 * failed; 'restarts' adds the promise that the machine restarts by itself. False if nothing could be shown
 * (no display, or one the CPU cannot draw on directly). */
bool splash_panic(const char *reason, const char *task, bool restarts);
