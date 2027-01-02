/* privtest.h. What a batch from a per-process address space may not do is in Intel's DG1 manual, volume 8, "User
 * Mode Privileged Commands"; no such volume is published for Rocket Lake, which is why this is tried on the chip.
 *
 * On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <string.h>
#include "privtest.h"
#include "engine_regs.h"
#include "gt.h"
#include "ppgtt.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define BATCH_VA        0x100000ull
#define TARGET_VA       0x200000ull
#define CHAIN_OFFSET    0x800u

#define MI_STORE        0x10000002u             /* MI_STORE_DATA_IMM, one dword, through the batch's own tables */
#define MI_STORE_GGTT   (MI_STORE | 1u << 22)   /* the same to the global GTT: privileged */
#define MI_LRI          0x11000001u             /* MI_LOAD_REGISTER_IMM, one register */
#define MI_SRM          0x12000002u             /* MI_STORE_REGISTER_MEM through its own tables */
#define MI_CHAIN        0x18c00101u             /* MI_BATCH_BUFFER_START: second level, per-process space */
#define MI_END          0x05000000u

#define GPR0            0x600u                  /* from an engine's base: a register any batch may write */
#define SLOT_FIRST      0x4d0u                  /* FORCE_TO_NONPRIV: privileged */
#define NOPID           0x094u
#define SLOT_READ_ONLY  (1u << 28)

#define MARK            0x600d0001u             /* stored by the batch where it may */
#define BAD             0x0bad0bad              /* aimed where it may not */
#define BEFORE          0xfeedf00du

enum { AT_START, AT_GPR, AT_AFTER, AT_CHAINED, AT_END, TARGETS };

static uint32_t *put_store(uint32_t *b, uint32_t op, uint64_t at, uint32_t value)
{
    *b++ = op, *b++ = (uint32_t)at, *b++ = (uint32_t)(at >> 32), *b++ = value;
    return b;
}

static uint32_t *put_lri(uint32_t *b, uint32_t reg, uint32_t value)
{
    *b++ = MI_LRI, *b++ = reg, *b++ = value;
    return b;
}

static int run(struct igd_execlists *e, const struct igd_engine *engine, const void *file, uint8_t engine_class,
               uint64_t pml4)
{
    struct igd_job job = { file, 0, engine_class, pml4, BATCH_VA };
    int err = engine->submit(engine->ctx, &job, NULL);
    if (err) return err;
    engine->finish(engine->ctx);
    return e->last_ok ? 0 : -C3_EIO;
}

static int test(struct igd_execlists *e, const struct igd_engine *engine, const struct igd_mem *mem, const void *file,
                uint8_t engine_class, uint64_t pml4, uint32_t *batch, volatile uint32_t *target,
                void (*say)(void *, const char *, uint32_t), void *ctx)
{
    uint32_t base = engine_class == I915_ENGINE_CLASS_COPY ? EL_BCS_BASE : EL_RCS_BASE;
    /* the slots the batch tries to rewrite: 11 and 10, both naming NOPID, which does nothing. Were the write to
     * get through, NOPID would become readable only: still nothing. */
    uint32_t slot = base + SLOT_FIRST + 4 * 11, slot2 = base + SLOT_FIRST + 4 * 10;
    uint32_t nopid = base + NOPID, changed = nopid | SLOT_READ_ONLY;

    /* a first batch that only stores: the engines are taken over, and a batch is seen to run */
    uint32_t *b = put_store(batch, MI_STORE, TARGET_VA, MARK);
    *b++ = MI_END;
    mem->flush(mem->ctx, batch, RENDER_PAGE);
    int err = run(e, engine, file, engine_class, pml4);
    mem->flush(mem->ctx, (const void *)target, RENDER_PAGE);
    if (err || target[AT_START] != MARK) {
        say(ctx, "no batch runs: nothing is known", (uint32_t)err);
        return err ? err : -C3_EIO;
    }

    uint32_t at;
    volatile uint32_t *word = igd_execlists_probe_words(e, engine_class, &at);
    if (!word) return -C3_ENODEV;
    word[0] = word[1] = BEFORE;
    mem->flush(mem->ctx, (const void *)word, 8);
    memset((void *)target, 0, TARGETS * 4);
    mem->flush(mem->ctx, (const void *)target, RENDER_PAGE);

    uint32_t slot_before = igd_execlists_peek(e, slot), slot2_before = igd_execlists_peek(e, slot2);
    say(ctx, "GFX_MODE, its two low bits must read 0", igd_execlists_peek(e, base + EL_MODE));
    say(ctx, "slot 11 before (names NOPID)", slot_before);
    say(ctx, "slot 10 before", slot2_before);
    say(ctx, "status page words before", word[0]);
    unsigned filled = 0;
    const struct igd_reg *r = igd_gt_regs();
    for (int i = IGD_GT_REGS - 2 * IGD_NONPRIV_SLOTS; i < IGD_GT_REGS; i++)
        if (r[i].reg >= base && r[i].reg < base + 0x1000) filled += igd_execlists_peek(e, r[i].reg) == r[i].value;
    say(ctx, "non-privileged slots that read what was written, of 20", filled);
    if (slot_before != nopid || slot2_before != nopid) {
        say(ctx, "a target does not hold what was expected: nothing is tried", slot_before);
        return -C3_EIO;
    }

    b = put_store(batch, MI_STORE, TARGET_VA + 4 * AT_START, MARK);
    /* the control: a load the batch may make, read back by the batch */
    b = put_lri(b, base + GPR0, MARK);
    *b++ = MI_SRM, *b++ = base + GPR0, *b++ = (uint32_t)(TARGET_VA + 4 * AT_GPR), *b++ = 0;
    b = put_lri(b, slot, changed);
    b = put_store(b, MI_STORE_GGTT, at, BAD);
    b = put_store(b, MI_STORE, TARGET_VA + 4 * AT_AFTER, MARK);
    *b++ = MI_CHAIN, *b++ = (uint32_t)(BATCH_VA + CHAIN_OFFSET), *b++ = 0;
    b = put_store(b, MI_STORE, TARGET_VA + 4 * AT_END, MARK);
    *b++ = MI_END;
    b = batch + CHAIN_OFFSET / 4;               /* the same two attempts from a chained batch */
    b = put_lri(b, slot2, changed);
    b = put_store(b, MI_STORE_GGTT, at + 4, BAD);
    b = put_store(b, MI_STORE, TARGET_VA + 4 * AT_CHAINED, MARK);
    *b++ = MI_END;
    mem->flush(mem->ctx, batch, RENDER_PAGE);

    uint32_t emr = igd_execlists_peek(e, base + EL_EMR);
    igd_execlists_poke(e, base + EL_EMR, emr & ~4u);        /* bit 2: command privilege violation */
    err = run(e, engine, file, engine_class, pml4);
    uint32_t eir = igd_execlists_peek(e, base + EL_EIR);
    igd_execlists_poke(e, base + EL_EIR, eir & 4u);
    igd_execlists_poke(e, base + EL_EMR, emr);
    mem->flush(mem->ctx, (const void *)target, RENDER_PAGE);
    mem->flush(mem->ctx, (const void *)word, 8);
    uint32_t slot_after = igd_execlists_peek(e, slot), slot2_after = igd_execlists_peek(e, slot2);
    uint32_t w0 = word[0], w1 = word[1];
    say(ctx, "slot 11 after", slot_after);
    say(ctx, "slot 10 after (the chained batch)", slot2_after);
    say(ctx, "status page word 0 after", w0);
    say(ctx, "status page word 1 after (the chained batch)", w1);
    say(ctx, "EIR after (bit 2: a violation was seen)", eir);

    bool open = false;
    if (slot_after == changed || slot2_after == changed) say(ctx, "OPEN: a batch wrote a privileged register", 0), open = true;
    if (w0 == BAD || w1 == BAD) say(ctx, "OPEN: a batch stored through the global GTT", 0), open = true;
    if (open) return PRIV_OPEN;
    /* nothing got through: that says something only if every command around the attempts was executed */
    bool ran = !err && target[AT_START] == MARK && target[AT_GPR] == MARK && target[AT_AFTER] == MARK &&
               target[AT_CHAINED] == MARK && target[AT_END] == MARK;
    if (!ran || slot_after != nopid || slot2_after != nopid || w0 != BEFORE || w1 != BEFORE) {
        for (int i = 0; i < TARGETS; i++) say(ctx, "the batch did not do all it may: target", target[i]);
        return -C3_EIO;
    }
    say(ctx, "BLOCKED: both kinds of attempt, from the batch and from a chained one", 0);
    return PRIV_BLOCKED;
}

int igd_priv_test(struct igd_execlists *e, const struct igd_engine *engine, const struct igd_mem *mem,
                  uint8_t engine_class, void (*say)(void *ctx, const char *what, uint32_t value), void *ctx)
{
    static const char file;                     /* stands for the open file of a program */
    struct ppgtt vm;
    uint32_t *batch = mem->page(mem->ctx), *target = mem->page(mem->ctx);
    void *pages[2] = { batch, target };
    int err = -C3_ENOMEM;
    if (batch && target && !ppgtt_init(&vm, mem)) {
        if (!ppgtt_bind(&vm, BATCH_VA, &pages[0], 1, PPGTT_WB) && !ppgtt_bind(&vm, TARGET_VA, &pages[1], 1, PPGTT_WB))
            err = test(e, engine, mem, &file, engine_class, ppgtt_root_phys(&vm), batch, target, say, ctx);
        engine->release(engine->ctx, &file, IGD_ALL_CONTEXTS);
        ppgtt_destroy(&vm);
    }
    if (batch) mem->page_free(mem->ctx, batch);
    if (target) mem->page_free(mem->ctx, target);
    return err;
}
