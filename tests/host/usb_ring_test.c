/* The command ring after an aborted command (drivers/usb/ring.h): make -C tests/host */
#include "ring.h"
#include "test.h"

#define PHYS 0x12345c00u        /* aligned to the ring's size, as dma_alloc() gives it */

/* What the controller would execute from index 0 with cycle state 1 */
static unsigned runnable(const struct ring *r)
{
    unsigned n = 0;
    while (n < RING_TRBS - 1 && (r->trb[n].ctrl & TRB_CYCLE) == 1) n++;
    return n;
}

int main(void)
{
    static struct trb mem[RING_TRBS];
    static const unsigned before[] = { 0, 1, 2, 3, 4, RING_TRBS - 2, RING_TRBS - 1, RING_TRBS, 2 * RING_TRBS + 1 };
    for (unsigned i = 0; i < sizeof(before) / sizeof(before[0]); i++) {
        struct ring r = { mem, PHYS, 0, 1 };
        ring_reset(&r);
        for (unsigned k = 0; k <= before[i]; k++) ring_put(&r, 0x100 + k, 0, TRB_TYPE(9), false);   /* last: given up */

        SECTION("start address: aligned, only the cycle bit among the flags");
        uint64_t crcr = ring_reset(&r);
        CHECK(crcr == (PHYS | 1) && (crcr & 0x3f) == 1);

        SECTION("nothing old runs again, the link TRB included");
        CHECK(r.enq == 0 && r.cycle == 1 && runnable(&r) == 0);
        CHECK(r.trb[RING_TRBS - 1].ctrl == 0);

        SECTION("the next command is the only one, at the start");
        struct trb *t = ring_put(&r, 0xabc, 0, TRB_TYPE(10), false);
        CHECK(t == &mem[0] && runnable(&r) == 1);

        SECTION("and the ring wraps again as a new one does");
        for (unsigned k = 1; k < RING_TRBS - 1; k++) ring_put(&r, k, 0, TRB_TYPE(10), false);
        CHECK(r.enq == 0 && r.cycle == 0);
        CHECK(r.trb[RING_TRBS - 1].param == PHYS && (r.trb[RING_TRBS - 1].ctrl & TRB_CYCLE) == 1);
    }
    return test_end("usb_ring_test");
}
