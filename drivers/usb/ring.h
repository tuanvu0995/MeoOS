/* The command and transfer rings of xHCI, as far as they are plain memory: xhci.c uses this, and it is tested
 * on the development computer (tests/host/usb_ring_test.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define RING_TRBS   64          /* per command/transfer ring, the last one is the link back to the start */

struct trb { uint64_t param; uint32_t status, ctrl; };
struct ring { struct trb *trb; uint64_t phys; uint16_t enq; uint8_t cycle; };

#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_CYCLE       1u
#define TRB_TC          2u              /* link TRB: toggle cycle */
#define TRB_CHAIN       0x10u
#define TRB_LINK_TYPE   6

/* Append a TRB. 'hold' writes it with the wrong cycle bit, so the controller stops in front of it: the
 * first TRB of a TD is released with ring_release() once the whole TD is in place. */
static inline struct trb *ring_put(struct ring *r, uint64_t param, uint32_t status, uint32_t ctrl, bool hold)
{
    struct trb *t = &r->trb[r->enq];
    t->param = param;
    t->status = status;
    t->ctrl = ctrl | (hold ? r->cycle ^ 1u : r->cycle);
    if (++r->enq == RING_TRBS - 1) {
        struct trb *l = &r->trb[RING_TRBS - 1];
        l->param = r->phys;
        l->status = 0;
        l->ctrl = TRB_TYPE(TRB_LINK_TYPE) | TRB_TC | (ctrl & TRB_CHAIN) | r->cycle;
        r->cycle ^= 1;
        r->enq = 0;
    }
    return t;
}

/* Make a ring that the controller has stopped working on as good as new, and give the value for the register
 * that tells it where to start (CRCR). That register takes a 64-byte aligned address only, the low bits are
 * flags: so it cannot be told to go on from the middle, and the ring starts over instead. */
static inline uint64_t ring_reset(struct ring *r)
{
    for (unsigned i = 0; i < RING_TRBS; i++) r->trb[i] = (struct trb){ 0, 0, 0 };
    r->enq = 0;
    r->cycle = 1;
    return r->phys | 1;         /* 1: the cycle state the controller starts with */
}
