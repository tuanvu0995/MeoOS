/* tests.h: hung batches.
 *
 * No run on hardware is recorded. */
#include <string.h>
#include "tests.h"
#include "testbatch.h"
#include "c3os_syscall.h"

#define MI_WAIT_MEMORY  (0x1cu << 23 | 3 | 1u << 15 | 4u << 12)     /* MI_SEMAPHORE_WAIT: poll until equal */
#define MI_JUMP         0x18800101u             /* MI_BATCH_BUFFER_START, per-process space, no return */

/* The fake programs' numbers: no program of the machine has them */
#define HANGER(run, class) (0xfff00000u + 4u * (run) + (class))
#define BYSTANDER       0xffffffe0u

#define FLAG_VA         (TEST_TARGET_VA + 0x80u)            /* a word that stays 0 */

static bool draws(const struct gputest *t, struct testprog *p, uint32_t context, uint8_t class, uint32_t mark)
{
    uint32_t *b = testprog_batch(p);
    b = test_store(b, TEST_TARGET_VA, mark);
    *b++ = TEST_MI_END;
    return !testprog_run(t, p, context, class) && testprog_word(t, p, 0) == mark;
}

/* The endless batch on 'context': true if the engine gave it up and the context is banned, and nothing else is */
static bool stopped(const struct gputest *t, struct testprog *a, struct testprog *b, uint32_t context, uint8_t class,
                    bool loop)
{
    uint32_t *w = testprog_batch(a);
    if (loop) {
        *w++ = MI_JUMP, *w++ = (uint32_t)TEST_BATCH_VA, *w++ = 0;
    } else {
        *w++ = MI_WAIT_MEMORY, *w++ = 1, *w++ = (uint32_t)FLAG_VA, *w++ = 0, *w++ = 0;
        *w++ = TEST_MI_END;
    }
    uint32_t before = t->engine->resets(t->engine->ctx, a, context);
    int err = testprog_run(t, a, context, class);
    if (err != -C3_EIO) { t->say(t->ctx, "the endless batch was not given up", (uint32_t)err); return false; }
    if (t->engine->resets(t->engine->ctx, a, context) != before + 1) {
        t->say(t->ctx, "no reset is counted for its context", context);
        return false;
    }
    if (testprog_run(t, a, context, class) != -C3_EIO) { t->say(t->ctx, "its context still runs", context); return false; }
    if (!draws(t, b, 0, class, 0xb0b00000u | context)) { t->say(t->ctx, "the other program cannot draw", context); return false; }
    if (!draws(t, a, context + 1, class, 0xa0a00000u | context)) {
        t->say(t->ctx, "another context of the same program cannot draw", context + 1);
        return false;
    }
    return true;
}

int igd_hang_test(const struct gputest *t, uint8_t engine_class)
{
    static uint32_t run;
    struct testprog a, b;
    if (testprog_open(t, &a, HANGER(run++ % 1024, engine_class))) return -C3_ENOMEM;
    if (testprog_open(t, &b, BYSTANDER)) {
        testprog_close(t, &a);
        return -C3_ENOMEM;
    }
    int r = GPUTEST_PASS;
    if (!draws(t, &b, 0, engine_class, 1)) {
        t->say(t->ctx, "no batch runs: nothing is known", 0);
        r = -C3_EIO;
    } else {
        t->say(t->ctx, "a batch that waits for ever", 0);
        bool ok = stopped(t, &a, &b, 0, engine_class, false);
        if (ok) {
            t->say(t->ctx, "a batch that loops for ever, to see the reset again", 0);
            ok = stopped(t, &a, &b, 2, engine_class, true);
        }
        if (!ok) r = GPUTEST_FAIL;
        else t->say(t->ctx, "PASS: both were stopped, only their contexts banned, the other program drew", 0);
    }
    testprog_close(t, &a);
    testprog_close(t, &b);
    return r;
}
