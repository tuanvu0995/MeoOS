/* The Intel part of /dev/gpu0 (include/gpu.h; docs/graphics/intel-render-design.md): the i915 ioctls Mesa ANV makes,
 * as far as they exist. Buffers are lists of pages, each open file has its own GPU address space. Nothing is
 * submitted to the GPU and no register is touched yet; no platform links it. */
#pragma once
#include "engine.h"
#include "gpu.h"
#include "render_mem.h"

/* What Mesa is told about the chip. The platform fills it in from the machine; a 0 means "not read", and the
 * question it answers is then refused rather than guessed (docs/graphics/intel-render-design.md, "What the chip is"). */
struct igd_gpu_info {
    const struct pci_dev *pci;          /* NULL in a test without one */
    uint16_t device_id;                 /* PCI configuration space */
    uint8_t revision;                   /* PCI configuration space */
    uint8_t subslices;                  /* bit n: dual subslice n (of 6) is there; fuse registers */
    uint16_t eus;                       /* bit n: execution unit n (of 16) of each of them; fuse registers */
    uint32_t cs_timestamp_hz;           /* of the command streamer's timestamp; a clock register */
};

/* The driver for gpu_register(). 'mem', 'info' and 'engine' stay in use; engine NULL: nothing can be run. */
const struct gpu_driver *igd_render_driver(const struct igd_mem *mem, const struct igd_gpu_info *info,
                                           const struct igd_engine *engine);

/* For submission: have the buffer at this GPU address (softpin: user space chooses it) in the file's address
 * space, moving it if it is elsewhere. The caller holds a reference on the buffer. 0 or -errno: -C3_EBUSY when another buffer is there (a buffer that had to
 * move is then bound nowhere). */
int igd_render_bind(void *priv, struct gpu_bo *bo, uint64_t va);
/* The same for the distinct buffers of one submission, all or some of them on failure. With 'idle' (nothing of
 * the file is running) bindings that are in their way are dropped. -C3_EINVAL when two of them overlap, -C3_EBUSY
 * when something else is in the way, or one has to move, while the file is not idle. */
int igd_render_place(void *priv, struct gpu_bo *const *bo, const uint64_t *va, uint32_t n, bool idle);
uint64_t igd_render_root(void *priv);           /* the file's PML4, for its context image */
/* Pages the driver has from struct igd_mem.page: buffers and page tables. After the GPU is lost none is given back,
 * so this is what stays taken until the machine restarts. */
uint32_t igd_render_pages(void);

/* For the first runs on a real PC: from now on every file opened gets these n (at most 1024) words in a page of
 * the kernel's at 'va', and every submission runs them in place of the program's batch. n = 0: the program's own
 * batches again. */
void igd_render_fixed_batch(const uint32_t *words, uint32_t n, uint64_t va);
uint64_t igd_render_batch(void *priv, uint64_t program_batch);      /* what a submission of this file runs */
