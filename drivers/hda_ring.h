/* Where the hardware is in the cyclic buffer of an HDA stream, and which periods may be written: arithmetic
 * only, tested by tests/host/test_hda.c. The driver reads the stream's link position (bytes from the start of
 * the buffer, wrapping at its end); this file turns it into a count that only grows. Periods are numbered from
 * the start of the stream; period i lies in slot i % periods. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

struct hda_ring {
    uint32_t periods, period_bytes;
    uint32_t last;                  /* the position read last, in bytes within the buffer */
    uint64_t played;                /* bytes played since the start */
    uint64_t next;                  /* the next period to write; recording: to read */
    uint64_t cleared;               /* periods before this one have been handed back to be silenced */
    uint32_t lapped;                /* times the position was read too late to be followed */
};

/* A stream about to start: the hardware begins at period 0, which stays silent when playing */
void hda_ring_reset(struct hda_ring *r, uint32_t periods, uint32_t period_bytes);
/* Take a new reading, 'us' microseconds after the one before. Returns how many periods have been played since
 * and must be filled with silence now (so that old sound is never heard again), the first of them in *first.
 * After a gap too long to follow, that is the whole buffer. */
unsigned hda_ring_advance(struct hda_ring *r, uint32_t position, uint64_t us, uint64_t *first);
/* How many periods may be written now, with at most 'depth' queued (the one being played included) */
unsigned hda_ring_space(const struct hda_ring *r, unsigned depth);
/* Recording: the next period the hardware has filled, in the order it filled them, and one period behind it (what
 * it has just passed may still be on its way to memory). False: none yet. After falling too far behind, the old
 * periods are skipped. Call hda_ring_advance() first. */
bool hda_ring_take(struct hda_ring *r, unsigned *slot);
/* The slot to write the next period into. After an underrun that is the one after the period being played. */
unsigned hda_ring_put(struct hda_ring *r);
