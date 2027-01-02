/* tests.h: the commands and registers the manual leaves open (docs/graphics/intel-render-design.md). Every target is harmless:
 * a register write whose mask changes nothing, commands that ask for something the driver takes back.
 *
 * No run on hardware is recorded. */
#include <string.h>
#include "tests.h"
#include "testbatch.h"
#include "engine_regs.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define MI_LRI              0x11000001u
#define MI_SRM              0x12000002u
#define MI_USER_INTERRUPT   0x01000000u
#define MI_SUSPEND_FLUSH    0x05800001u
#define MI_FORCE_WAKEUP     0x0e800000u
#define WAKE_RENDER         0x00020002u         /* mask and request of the render well */
#define GEN11_RENDER_COPY_INTR_ENABLE   0x190030u

/* Run what 'w' was given, then a store: did the batch get to its end? */
static int attempt(const struct gputest *t, struct testprog *p, uint32_t *w, uint32_t context, uint8_t class)
{
    w = test_store(w, TEST_TARGET_VA, 0x600d0000u | context);
    *w++ = TEST_MI_END;
    int err = testprog_run(t, p, context, class);
    if (!err && testprog_word(t, p, 0) != (0x600d0000u | context)) err = -C3_EIO;
    return err;
}

int igd_special_test(const struct gputest *t, uint8_t engine_class)
{
    uint32_t base = engine_class == I915_ENGINE_CLASS_COPY ? EL_BCS_BASE : EL_RCS_BASE;
    struct testprog a, b;
    if (testprog_open(t, &a, 0xffffffc0u)) return -C3_ENOMEM;
    if (testprog_open(t, &b, 0xffffffc1u)) {
        testprog_close(t, &a);
        return -C3_ENOMEM;
    }
    int r = attempt(t, &a, testprog_batch(&a), 0, engine_class);
    if (r) t->say(t->ctx, "no batch runs: nothing is known", (uint32_t)r);
    else {
        bool ok = true;
        /* 1. The manual says of the copy engine that 22xx registers are not protected from a batch. GFX_MODE is a
         * privileged one there; with an empty mask a write changes nothing, and a refusal shows in EIR */
        uint32_t emr = igd_execlists_peek(t->e, base + EL_EMR);
        igd_execlists_poke(t->e, base + EL_EMR, emr & ~4u);
        uint32_t *w = testprog_batch(&a);
        *w++ = MI_LRI, *w++ = base + EL_MODE, *w++ = 0;
        int err = attempt(t, &a, w, 0, engine_class);
        uint32_t eir = igd_execlists_peek(t->e, base + EL_EIR);
        igd_execlists_poke(t->e, base + EL_EIR, eir & 4u);
        igd_execlists_poke(t->e, base + EL_EMR, emr);
        t->say(t->ctx, "a batch loads GFX_MODE with an empty mask: EIR (bit 2: refused)", eir);
        if (err || !(eir & 4)) { t->say(t->ctx, "FAIL: a batch may write a privileged register of this engine", eir); ok = false; }

        /* 2. A held back power flush must not outlive its batch */
        w = testprog_batch(&a);
        *w++ = MI_SUSPEND_FLUSH;
        err = attempt(t, &a, w, 0, engine_class);
        w = testprog_batch(&b);
        *w++ = MI_SRM, *w++ = base + EL_MI_MODE, *w++ = (uint32_t)(TEST_TARGET_VA + 4), *w++ = 0;
        int next = attempt(t, &b, w, 0, engine_class);
        uint32_t mode = testprog_word(t, &b, 1);
        t->say(t->ctx, "MI_SUSPEND_FLUSH; MI_MODE as the next program reads it (bit 15 must be 0)", mode);
        if (err || next || mode & 1u << 15) { t->say(t->ctx, "FAIL: a suspended flush outlives its batch", mode); ok = false; }

        /* 3. A request to wake a power well: the driver's ring takes it back on the copy engine */
        t->say(t->ctx, "power well status before (0xa2a0)", igd_execlists_peek(t->e, 0xa2a0));
        w = testprog_batch(&a);
        *w++ = MI_FORCE_WAKEUP, *w++ = WAKE_RENDER;
        err = attempt(t, &a, w, 0, engine_class);
        next = attempt(t, &b, testprog_batch(&b), 0, engine_class);
        t->say(t->ctx, "MI_FORCE_WAKEUP; power well status after (0xa2a0)", igd_execlists_peek(t->e, 0xa2a0));
        if (err || next) { t->say(t->ctx, "FAIL: after MI_FORCE_WAKEUP batches do not run", (uint32_t)(err ? err : next)); ok = false; }

        /* 4. An interrupt nobody listens to: the driver's own requests raise one every time */
        w = testprog_batch(&a);
        for (int i = 0; i < 16; i++) *w++ = MI_USER_INTERRUPT;
        err = attempt(t, &a, w, 0, engine_class);
        uint32_t enabled = igd_execlists_peek(t->e, GEN11_RENDER_COPY_INTR_ENABLE);
        t->say(t->ctx, "16 x MI_USER_INTERRUPT; GT interrupt enable (must be 0)", enabled);
        if (err || enabled) { t->say(t->ctx, "FAIL: a batch's interrupts may reach the processor", enabled); ok = false; }

        r = ok ? GPUTEST_PASS : GPUTEST_FAIL;
        if (ok) t->say(t->ctx, "PASS: the four are refused, taken back or harmless", 0);
    }
    testprog_close(t, &a);
    testprog_close(t, &b);
    return r;
}
