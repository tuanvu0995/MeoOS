/* gpuwin.h - the GPU picture of a window (docs/graphics/gpu-window-buffers.md): the buffers of /dev/gpu0 its app attached,
 * which of them is shown, and the one that waits for the GPU. The composer reads the shown buffer itself; only
 * the CPU path copies out of it (gpuwin_pull()).
 *
 * The display server does the locking: gpuwin_present() runs with interrupts masked, from an app's task,
 * everything else under the display server's lock; whatever changes it, under that lock with interrupts masked. gui/gpuwin.c also builds on the host
 * (tests/host/gpuwin_test.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "display.h"
#include "win.h"

struct gpu_bo;
struct gpu_sync;

struct gpuwin_buf {
    struct gpu_bo *bo;              /* one reference; NULL: a free slot */
    uint32_t id;                    /* never used again for another buffer */
    uint64_t offset;                /* of the first pixel, in bytes */
    int w, h, stride;               /* pixels; stride too */
    bool refused;                   /* the composer cannot read it: the CPU copies */
};

struct gpuwin_frame {
    int slot;                       /* -1: none */
    int x, y;                       /* where in the window's surface, in its pixels */
    int ncover;
    struct display_rect cover[WIN_GPU_COVERS];      /* of the surface: what lies over the picture */
};

struct gpuwin {
    struct gpuwin_buf buf[WIN_GPU_SLOTS];
    struct gpuwin_frame front, next;
    struct gpu_sync *fence;         /* of 'next'; NULL: finished already */
    struct display_rect changed;    /* of 'next', in the surface */
    bool apart;                     /* the display server's: the composer shows the picture by itself */
};

/* Does a w x h picture of 'stride' bytes a row at 'offset' lie in a buffer of 'size' bytes? */
bool gpuwin_fits(uint64_t size, uint64_t offset, int w, int h, int stride);

void gpuwin_init(struct gpuwin *g);
/* A slot for the buffer, which takes the caller's reference, or -1 (none is free, and the reference stays) */
int  gpuwin_attach(struct gpuwin *g, const struct gpuwin_buf *b);
/* Does the window have a buffer? */
bool gpuwin_any(const struct gpuwin *g);
/* Let go of a slot, or of all of them (-1). The buffer may be the one on the screen. */
void gpuwin_detach(struct gpuwin *g, int slot);
/* May 'f' be shown on a surface of sw x sh pixels now? Nothing else waits, the slot holds a buffer and the picture
 * lies inside. */
bool gpuwin_may_present(const struct gpuwin *g, const struct win_gpu_frame *f, int sw, int sh);
/* Show it as soon as 'fence' has signalled (NULL: at once); takes the reference on the fence */
void gpuwin_present(struct gpuwin *g, const struct win_gpu_frame *f, struct gpu_sync *fence);
/* A frame waits: presented, and not shown yet */
bool gpuwin_waits(const struct gpuwin *g);

enum gpuwin_step { GPUWIN_IDLE, GPUWIN_WAITS, GPUWIN_SHOWN, GPUWIN_FAILED };
/* Look at the frame that waits. SHOWN: it is the front now, and 'changed' is what differs on the surface.
 * FAILED: its GPU work failed, and the front stays. */
enum gpuwin_step gpuwin_collect(struct gpuwin *g, struct display_rect *changed);

/* The buffer that is shown, or NULL */
const struct gpuwin_buf *gpuwin_front(const struct gpuwin *g);
/* Its place on the surface */
struct display_rect gpuwin_place(const struct gpuwin *g);
/* Copy the shown picture to the surface 'px' (sw x sh pixels), within 'r' and without the covers: for whatever
 * the CPU draws */
void gpuwin_pull(const struct gpuwin *g, uint32_t *px, int sw, int sh, struct display_rect r);
