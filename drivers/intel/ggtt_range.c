/* ggtt_range.h */
#include <string.h>
#include "ggtt_range.h"
#include "c3os_syscall.h"

#define PAGE    4096u

void ggtt_ranges_init(struct ggtt_ranges *r, uint32_t floor, uint32_t top)
{
    memset(r, 0, sizeof(*r));
    r->floor = floor > PAGE ? (floor + PAGE - 1) & ~(PAGE - 1) : PAGE;
    r->top = top & ~(PAGE - 1);
}

static void insert(struct ggtt_ranges *r, unsigned i, uint32_t at, uint32_t size)
{
    memmove(&r->used[i + 1], &r->used[i], (r->count - i) * sizeof(r->used[0]));
    r->used[i].at = at;
    r->used[i].size = size;
    r->count++;
}

uint32_t ggtt_range_alloc(struct ggtt_ranges *r, uint32_t size, uint32_t align)
{
    if (!align) align = PAGE;
    if (!size || size > UINT32_MAX - PAGE || align < PAGE || (align & (align - 1)) || r->count == GGTT_RANGES) return 0;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    uint32_t end = r->top;                      /* the top of the gap below used[i] */
    for (unsigned i = r->count;; i--) {
        uint32_t start = i ? r->used[i - 1].at + r->used[i - 1].size : r->floor;
        if (start < r->floor) start = r->floor;
        if (end > start && end - start >= size) {
            uint32_t at = (end - size) & ~(align - 1);
            if (at >= start) {
                insert(r, i, at, size);
                return at;
            }
        }
        if (!i) return 0;
        if (r->used[i - 1].at < end) end = r->used[i - 1].at;
    }
}

int ggtt_range_reserve(struct ggtt_ranges *r, uint32_t at, uint32_t size)
{
    if (!size || (at & (PAGE - 1)) || (size & (PAGE - 1)) || size > UINT32_MAX - at) return -C3_EINVAL;
    unsigned i = 0;
    while (i < r->count && r->used[i].at < at) i++;
    if ((i && r->used[i - 1].at + r->used[i - 1].size > at) || (i < r->count && at + size > r->used[i].at)) return -C3_EBUSY;
    if (r->count == GGTT_RANGES) return -C3_ENOMEM;
    insert(r, i, at, size);                     /* may lie outside [floor, top): it then only blocks */
    return 0;
}

int ggtt_range_free(struct ggtt_ranges *r, uint32_t at)
{
    for (unsigned i = 0; i < r->count; i++) {
        if (r->used[i].at != at) continue;
        r->count--;
        memmove(&r->used[i], &r->used[i + 1], (r->count - i) * sizeof(r->used[0]));
        return 0;
    }
    return -C3_EINVAL;
}
