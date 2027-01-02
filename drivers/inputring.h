/* inputring.h - where input drivers put raw events until the display server reads them
 * (docs/ui/text-input.md, "Queues"). One fixed ring, no allocation, filled from interrupt context.
 *
 *   - Pointer positions are state, not events: EV_ABS values are kept as "the latest position" and are
 *     written into the ring only in front of the next button, wheel or key event of that device, or handed
 *     out when the ring is empty. However many moves arrive, they take no room, and a click still lands
 *     where the pointer was when the button went down. Relative motion (EV_REL x and y, a mouse) is
 *     treated the same way, as "the distance moved since it was last handed out": the counts add up.
 *   - Key and button events keep their order across devices (Shift, then click).
 *   - SYN events and the device's own key repeats are not stored: the reader gets one SYN after each
 *     position and needs none after keys.
 *   - The last INRING_RESERVE slots take releases only, so a release cannot be lost to a burst of presses.
 *     A press that finds only reserved room is dropped and counted; a release that finds the ring full is
 *     lost and counted (`lost_releases`), which takes INRING_SIZE unread key or button events.
 *
 * Pure logic, tested on the host (tools/test_inputring.c). The caller serializes inring_put and
 * inring_get against each other, e.g. with interrupts masked; there is no hidden global state. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vinput.h"

#define INRING_SIZE    256
#define INRING_RESERVE 32

struct inring {
    struct vinput_event ev[INRING_SIZE];
    uint32_t head, tail;            /* free-running; index = value % INRING_SIZE */
    uint32_t abs[2];                /* latest pointer position (EV_ABS code 0 and 1) */
    uint8_t  abs_dirty;             /* bit n: abs[n] has not been handed out yet */
    uint8_t  abs_kind;              /* the `kind` of the device it came from */
    int32_t  rel[2];                /* relative motion not handed out yet, summed (EV_REL code 0 and 1) */
    uint8_t  rel_dirty;             /* bit n: rel[n] holds motion */
    uint8_t  rel_kind;
    uint8_t  emit;                  /* inring_get is in the middle of handing out a position */
    uint64_t move_us;               /* when the newest part of the pending motion came */
    /* counters */
    uint32_t stored, merged_moves, dropped_presses, lost_releases, late_positions, max_depth;
};

void inring_put(struct inring *r, const struct vinput_event *e);
bool inring_get(struct inring *r, struct vinput_event *out);
