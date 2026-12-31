/* testbatch.h */
#include <string.h>
#include "testbatch.h"
#include "c3os_syscall.h"

int testprog_open(const struct gputest *t, struct testprog *p, uint32_t owner)
{
    memset(p, 0, sizeof(*p));
    p->owner = owner;
    p->page[0] = t->mem->page(t->mem->ctx);
    p->page[1] = t->mem->page(t->mem->ctx);
    if (p->page[0] && p->page[1] && !ppgtt_init(&p->vm, t->mem)) {
        if (!ppgtt_bind(&p->vm, TEST_BATCH_VA, &p->page[0], 1, PPGTT_WB) &&
            !ppgtt_bind(&p->vm, TEST_TARGET_VA, &p->page[1], 1, PPGTT_WB)) return 0;
        ppgtt_destroy(&p->vm);
    }
    for (int i = 0; i < 2; i++)
        if (p->page[i]) t->mem->page_free(t->mem->ctx, p->page[i]);
    return -C3_ENOMEM;
}

void testprog_close(const struct gputest *t, struct testprog *p)
{
    t->engine->release(t->engine->ctx, p, IGD_ALL_CONTEXTS);
    ppgtt_destroy(&p->vm);
    for (int i = 0; i < 2; i++) t->mem->page_free(t->mem->ctx, p->page[i]);
}

uint32_t *testprog_batch(struct testprog *p)
{
    memset(p->page[0], 0, RENDER_PAGE);
    return p->page[0];
}

int testprog_run(const struct gputest *t, struct testprog *p, uint32_t context, uint8_t engine_class)
{
    t->mem->flush(t->mem->ctx, p->page[0], RENDER_PAGE);
    struct igd_job job = { p, context, engine_class, ppgtt_root_phys(&p->vm), TEST_BATCH_VA, p->owner, false };
    int err = t->engine->submit(t->engine->ctx, &job, NULL);
    if (err) return err;
    t->engine->finish(t->engine->ctx);
    bool ok = t->e->last_ok;
    t->mem->flush(t->mem->ctx, p->page[1], RENDER_PAGE);
    return ok ? 0 : -C3_EIO;
}

uint32_t testprog_word(const struct gputest *t, struct testprog *p, unsigned n)
{
    t->mem->flush(t->mem->ctx, p->page[1], RENDER_PAGE);
    return ((const volatile uint32_t *)p->page[1])[n];
}

uint32_t *test_store(uint32_t *b, uint64_t at, uint32_t value)
{
    *b++ = TEST_MI_STORE, *b++ = (uint32_t)at, *b++ = (uint32_t)(at >> 32), *b++ = value;
    return b;
}
