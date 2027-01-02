/* Address ranges of the global GTT, for the display and the render side (docs/graphics/intel-render-design.md, "Global
 * GTT"). Addresses only: nothing here reads or writes an entry. Not locked. */
#pragma once
#include <stdint.h>

#define GGTT_RANGES     64

struct ggtt_ranges {
    uint32_t floor, top;                        /* what may be handed out: [floor, top), 4 KB aligned */
    unsigned count;
    struct { uint32_t at, size; } used[GGTT_RANGES];    /* sorted by address */
};

void ggtt_ranges_init(struct ggtt_ranges *r, uint32_t floor, uint32_t top);
/* The highest free range of this size (rounded up to pages) at a multiple of align (a power of two, 0: a page).
 * Its address, or 0: no room. Address 0 is never handed out. */
uint32_t ggtt_range_alloc(struct ggtt_ranges *r, uint32_t size, uint32_t align);
/* Take a given range, such as one the firmware mapped. 0, or -C3_EINVAL / -C3_EBUSY / -C3_ENOMEM */
int ggtt_range_reserve(struct ggtt_ranges *r, uint32_t at, uint32_t size);
int ggtt_range_free(struct ggtt_ranges *r, uint32_t at);       /* 0 or -C3_EINVAL */
