/* What the tests of tests.h are made of: a fake program (an address space with a batch page and a target page) and a
 * few commands. */
#pragma once
#include <stdint.h>
#include "tests.h"
#include "ppgtt.h"

#define TEST_BATCH_VA   0x100000ull
#define TEST_TARGET_VA  0x200000ull
#define TEST_MI_STORE   0x10000002u     /* MI_STORE_DATA_IMM, one dword, through the batch's own tables */
#define TEST_MI_END     0x05000000u

struct testprog {
    struct ppgtt vm;
    void *page[2];                      /* batch, target */
    uint32_t owner;
};

int  testprog_open(const struct gputest *t, struct testprog *p, uint32_t owner);
void testprog_close(const struct gputest *t, struct testprog *p);     /* releases its contexts too */
uint32_t *testprog_batch(struct testprog *p);                          /* to write the commands into */
/* Submit the batch on 'context' and wait. 0: it ran to its end. -C3_EIO: the engine gave it up or refused it. */
int  testprog_run(const struct gputest *t, struct testprog *p, uint32_t context, uint8_t engine_class);
uint32_t testprog_word(const struct gputest *t, struct testprog *p, unsigned n);   /* of the target page */
uint32_t *test_store(uint32_t *b, uint64_t at, uint32_t value);
