/* virtio-gpu for 3D: contexts, host-visible blob memory and fenced command submission (docs/virtio-gpu.md).
 * The screen part of the same device is the display backend in vgpu_display.c (include/display.h), not here.
 * Kernel only; there is no user-space interface yet.
 *
 * Every call below is made from a task (it may sleep, for as long as the device takes) and returns 0 or a
 * negative value: -1 when there is no usable device, -2 when the device refused the command, -3 for a limit.
 * A task ended between two calls leaves behind what it created: one that must not leak them holds
 * task_nokill_enter() around create and destroy, as the "gpu test" command does. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define VGPU_CAPSET_VENUS   4           /* Vulkan command streams (virglrenderer "venus") */
#define VGPU_WINDOW_MAX     0x40000000u /* bytes of the host-visible window that are used at most */
#define VGPU_SUBMIT_MAX     4064u       /* bytes of commands in one submission */
#define VGPU_FENCES_MAX     12          /* submissions with the device at the same time; further ones wait */

struct vgpu_info {
    bool     irq;                       /* completions arrive by interrupt, else they are polled for */
    uint32_t features;                  /* negotiated feature bits */
    uint32_t num_capsets;
    uint32_t blob_align;                /* bytes: every blob size is rounded up to this */
    uint64_t shm_addr, shm_len;         /* the host-visible window */
};

#define VGPU_BLOB_MAPPABLE  1u          /* the guest sees it in the host-visible window */
#define VGPU_BLOB_SHAREABLE 2u

/* Memory of the host's GPU stack. A mappable one is in the host-visible window, and the kernel sees it at
 * 'ptr', which is also its physical address plus KERNEL_VA_OFFSET; else ptr is NULL. */
struct vgpu_blob {
    uint32_t res_id;
    uint64_t offset, size;              /* in the window (mappable only); size is the rounded one */
    void    *ptr;
};

/* The device is looked for when the display is opened (vgpu_probe(), vgpu_core.h). Without one, nothing
 * happens. */
const struct vgpu_info *vgpu_info(void);        /* NULL: no usable device */

/* The capability set with this id: up to 'max' bytes into 'buf'; *len receives the bytes copied. */
int vgpu_capset(uint32_t id, void *buf, uint32_t max, uint32_t *len);
int vgpu_ctx_create(uint32_t capset_id, const char *name, uint32_t *ctx);
int vgpu_ctx_destroy(uint32_t ctx);
/* Host memory of at least 'size' bytes, attached to the context and, with VGPU_BLOB_MAPPABLE, mapped cacheable.
 * blob_id 0: plain shared memory; else the id a command of the context gave to a Vulkan allocation, and that
 * command must have been submitted before. flags: VGPU_BLOB_*. */
int vgpu_blob_create(uint32_t ctx, uint64_t blob_id, uint32_t flags, uint64_t size, struct vgpu_blob *b);
int vgpu_blob_destroy(uint32_t ctx, struct vgpu_blob *b);
/* Another context may use the blob too (true), or no longer. vgpu_blob_destroy() takes it from all of them. */
int vgpu_blob_share(uint32_t ctx, const struct vgpu_blob *b, bool on);
/* Run a command stream of the context's capset and wait until its fence has signalled */
int vgpu_submit(uint32_t ctx, const void *cmds, uint32_t len);

/* The outcome of a submission: 'ok' is false when the device refused it or was given up. Called once, with
 * interrupts masked, from the interrupt handler or from a task inside this driver: it must not sleep or wait
 * (sem_post() is fine), and what 'arg' points to must stay until then. */
typedef void (*vgpu_done_fn)(void *arg, bool ok);
/* The same without the wait: returns as soon as the commands are with the device, on timeline 'ring' of the
 * context (0: signalled when the renderer has consumed them; others need a queue bound to them). 'cmds' is
 * copied. Waits only while VGPU_FENCES_MAX submissions are pending. Submissions on one timeline finish in
 * order. Wait for a context's submissions before vgpu_ctx_destroy(). Unless it returns 0, 'done' is never
 * called. */
int vgpu_submit_async(uint32_t ctx, uint8_t ring, const void *cmds, uint32_t len, vgpu_done_fn done, void *arg);
/* Take the answers that have arrived. Only needed where vgpu_info()->irq is false: call it while waiting. */
void vgpu_poll(void);

/* vgpu_test.c: exercise every call above and print one line per step; 0 when all passed */
int vgpu_selftest(void);
