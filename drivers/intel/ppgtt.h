/* The per-process GPU page tables of Gen12: 48 bits, four levels of 512 entries, 4 KB pages
 * (docs/graphics/intel-render-design.md, "Page tables"). An address nothing is bound to reaches a scratch page, never
 * other memory. Not locked: the caller serialises the calls on one struct ppgtt. */
#pragma once
#include <stdbool.h>
#include "render_mem.h"

#define PPGTT_LEVELS    4                       /* 0: page table ... 3: PML4 */
#define PPGTT_ENTRIES   512u
#define PPGTT_LIMIT     (1ull << 48)

/* Entry bits (i915 v6.12, gt/intel_gtt.h) */
#define PPGTT_PRESENT   (1ull << 0)
#define PPGTT_RW        (1ull << 1)
#define PPGTT_PAT0      (1ull << 3)
#define PPGTT_PAT1      (1ull << 4)
#define PPGTT_PAT2      (1ull << 7)

/* How the GPU caches a page: the index into the PAT that the driver will program as i915 does for Gen12 */
enum ppgtt_cache { PPGTT_WB = 0, PPGTT_WC = 1, PPGTT_WT = 2, PPGTT_UC = 3 };

struct ppgtt_table;

struct ppgtt {
    const struct igd_mem *mem;
    struct ppgtt_table *root;                   /* the PML4 */
    void *scratch[PPGTT_LEVELS];                /* [0] the scratch page, [n] the scratch table of level n - 1 */
    uint64_t empty[PPGTT_LEVELS];               /* what an unused entry of a level n table holds */
};

uint64_t ppgtt_pte(uint64_t phys, enum ppgtt_cache cache);
uint64_t ppgtt_pde(uint64_t phys);

/* 0 or -C3_ENOMEM */
int  ppgtt_init(struct ppgtt *vm, const struct igd_mem *mem);
/* Frees every table. The pages that were bound are the caller's. */
void ppgtt_destroy(struct ppgtt *vm);
uint64_t ppgtt_root_phys(const struct ppgtt *vm);       /* what a context image points at */

/* Map n pages at va. All or nothing: -C3_EINVAL (alignment or range), -C3_EBUSY (something is there already),
 * -C3_ENOMEM. */
int  ppgtt_bind(struct ppgtt *vm, uint64_t va, void *const *pages, uint32_t n, enum ppgtt_cache cache);
/* Point n pages at va back at the scratch page. -C3_EINVAL unless all of them are bound; nothing changes then.
 * On return the GPU holds no translation of them, so the pages may be reused. */
int  ppgtt_unbind(struct ppgtt *vm, uint64_t va, uint32_t n);
