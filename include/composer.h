/* The kernel's side of composing on the GPU (proc/composer.c; docs/graphics/gpu-compositor.md). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "display.h"

/* What the display server puts over its bottom layer, back to front. */
struct composer_layer {
    const uint32_t *px;             /* a picture of w x h pixels to copy to the transition room, or NULL */
    bool room;                      /* px NULL: the w x h picture at ax, ay of the window room; else this
                                     * place of the scene */
    uint32_t gpu;                   /* not 0: the w x h picture at ax, ay of this buffer of composer_gpu_live(), */
    int stride;                     /* whose rows are this many pixels apart */
    int w, h;                       /* of the picture */
    int ax, ay;                     /* its place in its room (gui/winanim.h, gui/winlayers.h) */
    int x, y, dw, dh;               /* where on the screen, and how large */
    int opacity, radius;            /* 0 to 255; of all four corners, on the screen */
};

/* Is a composer drawing the screen right now? Only then may windows move (gui/winanim.h). */
bool composer_ready(void) __attribute__((weak));

struct composer_frame {
    const uint32_t *scene;          /* what the CPU drew */
    int pitch;                      /* of 'scene', in bytes */
    const struct display_rect *damage, *changed;    /* of the screen; of 'scene' */
    int n_damage, n_changed;
    const struct composer_layer *layers;            /* over the bottom one */
    int n_layers;
    bool partial;                   /* a layer per window: 'scene' holds only the cut-outs' places and must
                                     * never be presented; the bottom layer is 'desktop' */
    uint32_t desktop;               /* 0x00RRGGBB */
    bool secure;                    /* the login or lock screen, a prompt of the system or a trusted window is
                                     * up, which only the CPU path shows */
    struct damage_history *history; /* what the presents changed (gui/screencopy.h), the composer's copies included */
    void (*wake)(void);             /* ends the display server's pause: composer_show() has work */
};

/* What composer_take() did with a frame */
enum composer_taken {
    COMPOSER_NOT = 0,           /* present it */
    COMPOSER_TAKEN,             /* the composer will show it: composer_mark() and composer_presented() */
    COMPOSER_PRESENT_ALL,       /* present the whole screen: it has not seen the composer's frames */
    COMPOSER_DROPPED,           /* nothing of it goes out: the next frame is drawn whole */
};

/* The display server, for every frame, in place of disp->present(). Everything is copied before the call
 * returns; a layer whose picture does not lie within its room is left out. Weak where there are no user
 * processes. */
enum composer_taken composer_take(const struct display *disp, const struct composer_frame *frame) __attribute__((weak));
/* The number of the last frame taken, and whether it is out: 1 yes (*when_us: when it, or a later one, got
 * there), 0 not yet (wake() is called once when one is), -1 it was given up and never will be */
uint32_t composer_mark(void) __attribute__((weak));
/* As "composer reset": a composer that was given up for late frames may be tried again */
void composer_forget_failures(void);
/* The display server's task, once a turn: put a composed frame on a screen that cannot read the composer's buffer
 * by itself (no present_buffer()): the kernel copies what changed. Nothing to do: returns at once. */
void composer_show(void) __attribute__((weak));
int composer_presented(uint32_t mark, uint64_t *when_us, void (*wake)(void)) __attribute__((weak));

/* The window room of buffer 1, where the display server draws the pictures of the windows when every window is
 * a layer ("composer mode windows"). */
struct composer_room {
    void *hold;                     /* keeps the memory until composer_room_put() */
    uint32_t *px;                   /* w x h pixels, stride w */
    int w, h;
};
/* Is a frame handed over and not back yet? The composer may be reading buffer 1: draw nothing into it. */
bool composer_busy(void) __attribute__((weak));
/* False unless a composer that takes window layers is composing the screen. The room may have no rows. */
bool composer_room_get(struct composer_room *room) __attribute__((weak));
void composer_room_put(struct composer_room *room) __attribute__((weak));
/* Give the window room 'rows' rows, at most COMPOSE_WINDOW_SCREENS screens. The room is then another one:
 * composer_room_get() again and draw every picture. False without memory: the old room stays. */
bool composer_room_resize(int rows) __attribute__((weak));
/* The display server has drawn into this rectangle of the room */
void composer_room_changed(int x, int y, int w, int h) __attribute__((weak));
/* What an app presented, for the room: the composer copies w x h pixels at sx, sy of the window buffer 'px'
 * (whole pages of 'bytes', rows of 'stride' pixels) to x, y of the room itself. The display server copies
 * nothing; the composer maps the buffer read-only. A trusted window's buffer must never be passed. */
struct composer_copy {
    const void *px;
    uint64_t bytes;
    int stride, sx, sy, w, h, x, y;
};
/* False: not taken (no composer of window layers, or no place left): copy into the room as before. Display
 * server's lock held: the pages are referenced before it is released. */
bool composer_window_copy(const struct composer_copy *c) __attribute__((weak));
/* The window layers' buffers now, front[i] and back[i] (NULL: none) of each: a copy still waiting from a buffer
 * that has become a back is taken from that window's front instead, which holds a newer frame. Both stay
 * with the composer, every other buffer is let go. n = 0: all of them. Display server's lock held. */
void composer_windows_live(const void *const *front, const void *const *back, int n) __attribute__((weak));
/* ---- buffers the GPU drew ----
 * A window's GPU picture (gui/gpuwin.h) is a layer that the composer reads from the app's own buffer: nobody
 * copies it. The composer has to say that it can (COMPOSE_WAIT_GPU), and may refuse a buffer its driver does not
 * take: the display server then copies that one. */
struct gpu_bo;
struct composer_gpu {
    struct gpu_bo *bo;
    uint32_t id;                    /* WIN_GPU_ID_FIRST and up, never used for another buffer */
    uint64_t offset;                /* of the first pixel, in bytes */
};
bool composer_gpu_takes(void) __attribute__((weak));
/* Every buffer that the layers of this frame and the next ones may name, at most COMPOSE_GPU_MAX; what is not in
 * the list any more is let go. Display server's lock held. */
void composer_gpu_live(const struct composer_gpu *b, int n) __attribute__((weak));
bool composer_gpu_refused(uint32_t id) __attribute__((weak));
/* The pictures of this frame's windows did not fit: counted for "composer status" */
void composer_room_full(void) __attribute__((weak));
/* The lock or a question of the system came up: the frame in flight is dropped with its layers, and the next
 * one given to composer_take() that is not secure has to be of the whole screen. */
void composer_drop(void) __attribute__((weak));
void composer_init(void);       /* make /dev/compose; once, at boot */

/* drivers/vgpu_display.c, for the check of "composer check": does the screen's resource hold 'image'? 1 yes,
 * 0 no, -1 it cannot be read (no 3D, or the screen is elsewhere). */
int vgpu_display_matches(const uint32_t *image) __attribute__((weak));
/* Test builds: copy what the screen holds into 'out' (pitch * height bytes). 0, or -1 if it cannot be read. */
int vgpu_display_read(uint32_t *out) __attribute__((weak));

/* For the GPU core: may `p`, the calling process, submit as the composer (compose_may_submit(), compose_gate.h)?
 * Takes the composer's lock. */
struct proc;
bool composer_may_submit(const struct proc *p);
/* `p` ends or runs another program: it gives the role up */
void composer_proc_end(const struct proc *p);
