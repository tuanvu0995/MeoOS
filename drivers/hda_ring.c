/* The position arithmetic of an HDA stream: see hda_ring.h. */
#include "hda_ring.h"
#include <string.h>

#define PERIOD_US       10000       /* one period of 480 frames at 48 kHz */

void hda_ring_reset(struct hda_ring *r, uint32_t periods, uint32_t period_bytes)
{
    memset(r, 0, sizeof(*r));
    r->periods = periods;
    r->period_bytes = period_bytes;
    r->next = 1;
}

unsigned hda_ring_advance(struct hda_ring *r, uint32_t position, uint64_t us, uint64_t *first)
{
    uint32_t size = r->periods * r->period_bytes;
    if (position >= size) position = r->last;           /* nonsense: as if nothing moved */
    uint32_t step = (position + size - r->last) % size;
    r->last = position;
    r->played += step;
    /* two periods short of a whole turn: it may have gone round without this being seen */
    bool lost = us >= (uint64_t)(r->periods - 2) * PERIOD_US;
    if (lost) {
        r->played += size;
        r->lapped++;
    }
    uint64_t now = r->played / r->period_bytes, n = now - r->cleared;
    *first = r->cleared;
    r->cleared = now;
    return lost || n > r->periods ? r->periods : (unsigned)n;
}

unsigned hda_ring_space(const struct hda_ring *r, unsigned depth)
{
    uint64_t now = r->played / r->period_bytes;
    uint64_t queued = r->next > now ? r->next - now : 0;
    return queued < depth ? depth - (unsigned)queued : 0;
}

bool hda_ring_take(struct hda_ring *r, unsigned *slot)
{
    uint64_t now = r->played / r->period_bytes;
    if (now - r->next > r->periods - 2) r->next = now - 2;      /* overwritten by now */
    if (r->next + 1 >= now) return false;
    *slot = (unsigned)(r->next++ % r->periods);
    return true;
}

unsigned hda_ring_put(struct hda_ring *r)
{
    uint64_t now = r->played / r->period_bytes;
    if (r->next <= now) r->next = now + 1;
    return (unsigned)(r->next++ % r->periods);
}
