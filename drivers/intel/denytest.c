/* tests.h: does the deny bit of a FORCE_TO_NONPRIV slot keep a batch from a register the manual's own list lets it write?
 * (docs/graphics/intel-render-design.md, "The deny test"). It is tried on IGD_DENY_PROBE, a general purpose register of the
 * position engine that is harmless to write. 0x18590 and 0x185a0, which the driver denies, are only read here: no line
 * of this file may write them.
 *
 * Every path is first seen to work without the bit, else its refusal would prove nothing. Command encodings: Intel's
 * manual, TGL vol. 2a.
 *
 * One run on hardware, inconclusive; not yet run again since the slot is lifted after each batch. */
#include <string.h>
#include "tests.h"
#include "testbatch.h"
#include "engine_regs.h"
#include "gt.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define MI_LRI          0x11000001u             /* MI_LOAD_REGISTER_IMM, one register */
#define MI_LRM          0x14800002u             /* MI_LOAD_REGISTER_MEM through the batch's tables */
#define MI_LRR          0x15000001u             /* MI_LOAD_REGISTER_REG: source, destination */
#define MI_SRM          0x12000002u             /* MI_STORE_REGISTER_MEM through the batch's tables */
#define MI_CHAIN        0x18c00101u             /* MI_BATCH_BUFFER_START: second level, per-process space */
#define RELATIVE        (1u << 19)              /* the offset counts from the engine's base; of MI_LRR the destination's */
#define RELATIVE_SOURCE (1u << 18)              /* of MI_LRR */
#define PIPE_CONTROL    0x7a000004u
#define PC_LRI          (1u << 23)              /* after the flush, load the register at 'address' */
#define PC_STALL        (1u << 20 | 1u << 1)    /* command streamer, at the pixel scoreboard */

#define CHAIN_OFFSET    0x800u
#define SOURCE          0x608u                  /* general purpose registers 1 and 2, from an engine's base */
#define COPIED          0x610u
#define POOL_SIZE       0x18590u                /* PTBR_PAGE_POOL_SIZE */
#define POOL_USED       0x18594u                /* PTBR_NUM_PAGES_RECORDED */
#define OVR_CHICKEN2    0x185a0u
#define SR_CTL          0x2244u                 /* CTX_SR_CTL: would say whether the position engine is on */

#define DONE            0x600d0001u
#define MARKER          0xfeedf00du             /* where a read is to go: still there if nothing was stored */
#define VIOLATION       4u                      /* of EIR and EMR */
#define TRIES           3                       /* another program's batch in between clears the probe */

enum { W_DONE, W_CHAINED, W_GOT, W_FIRST, W_SECOND, WORDS };       /* of the target page */

enum { LRI, LRI_REL, LRM, LRM_REL, LRR, LRR_REL, POST_SYNC, WRITES };
static const char *const write_name[WRITES] = {
    "MI_LOAD_REGISTER_IMM", "MI_LOAD_REGISTER_IMM, relative", "MI_LOAD_REGISTER_MEM", "MI_LOAD_REGISTER_MEM, relative",
    "MI_LOAD_REGISTER_REG", "MI_LOAD_REGISTER_REG, relative", "PIPE_CONTROL",
};
enum { SRM, SRM_REL, FROM_REG, FROM_REG_REL, READS };
static const char *const read_name[READS] = {
    "MI_STORE_REGISTER_MEM", "MI_STORE_REGISTER_MEM, relative", "MI_LOAD_REGISTER_REG as source",
    "MI_LOAD_REGISTER_REG as source, relative",
};

/* What a refused read of the probe gave, by each path. 'grounds': enough was seen of this path to judge a read of the
 * two by inference. Render engine: it read the probe without the slot, and the slot stopped it. Copy engine, which no
 * slot of ours is for: it read a register of its own, did not read the probe, and no write of its reached the probe. */
struct refusal { bool known, grounds, flagged; uint32_t got, eir; };

enum { TARGETS = 2 };                           /* 0x18590, 0x185a0 */

struct deny {
    const struct gputest *t;
    struct testprog p;
    uint8_t class;
    uint32_t base;
    bool inferred[TARGETS], unshown[TARGETS];   /* of the two: by inference on some path; not refused on some path */
};

static uint32_t at(unsigned word) { return (uint32_t)TEST_TARGET_VA + 4 * word; }

/* 'value' stands in the target page at 'word' too */
static uint32_t *put_write(uint32_t *w, int path, uint32_t base, uint32_t reg, uint32_t value, unsigned word)
{
    switch (path) {
    case LRI:       *w++ = MI_LRI, *w++ = reg, *w++ = value; break;
    case LRI_REL:   *w++ = MI_LRI | RELATIVE, *w++ = reg - base, *w++ = value; break;
    case LRM:       *w++ = MI_LRM, *w++ = reg, *w++ = at(word), *w++ = 0; break;
    case LRM_REL:   *w++ = MI_LRM | RELATIVE, *w++ = reg - base, *w++ = at(word), *w++ = 0; break;
    case LRR: case LRR_REL:
        *w++ = MI_LRI, *w++ = base + SOURCE, *w++ = value;
        *w++ = path == LRR ? MI_LRR : MI_LRR | RELATIVE;
        *w++ = base + SOURCE, *w++ = path == LRR ? reg : reg - base;
        break;
    case POST_SYNC: *w++ = PIPE_CONTROL, *w++ = PC_LRI | PC_STALL, *w++ = reg, *w++ = 0, *w++ = value, *w++ = 0; break;
    }
    return w;
}

/* The register to W_GOT */
static uint32_t *put_read(uint32_t *w, int path, uint32_t base, uint32_t reg)
{
    bool relative = path == SRM_REL || path == FROM_REG_REL;
    uint32_t offset = relative ? reg - base : reg;
    if (path == FROM_REG || path == FROM_REG_REL) {
        *w++ = MI_LRI, *w++ = base + COPIED, *w++ = MARKER;
        *w++ = relative ? MI_LRR | RELATIVE_SOURCE : MI_LRR, *w++ = offset, *w++ = base + COPIED;
        offset = base + COPIED, relative = false;
    }
    *w++ = relative ? MI_SRM | RELATIVE : MI_SRM, *w++ = offset, *w++ = at(W_GOT), *w++ = 0;
    return w;
}

/* End the batch at 'w' and run it with the probe denied or not. 0, or an error: nothing is known. 'eir': bit 2 says
 * whether the engine flagged a violation. */
static int run(struct deny *d, uint32_t *w, uint8_t class, bool denied, uint32_t *eir)
{
    const struct gputest *t = d->t;
    uint32_t base = class == I915_ENGINE_CLASS_COPY ? EL_BCS_BASE : EL_RCS_BASE;
    w = test_store(w, at(W_DONE), DONE);
    *w = TEST_MI_END;
    igd_execlists_deny(t->e, &d->p, denied);
    uint32_t emr = igd_execlists_peek(t->e, base + EL_EMR), seqno = t->e->seqno;
    igd_execlists_poke(t->e, base + EL_EIR, VIOLATION);
    igd_execlists_poke(t->e, base + EL_EMR, emr & ~VIOLATION);
    int err = testprog_run(t, &d->p, 0, class);
    *eir = igd_execlists_peek(t->e, base + EL_EIR);
    igd_execlists_poke(t->e, base + EL_EIR, *eir & VIOLATION);
    igd_execlists_poke(t->e, base + EL_EMR, emr);
    unsigned held = t->e->deny.held;
    /* the slot is lifted before the processor looks at the probe: a denied register may read as 0 to it as well */
    igd_execlists_deny(t->e, NULL, false);
    if (t->e->seqno == seqno) {
        t->say(t->ctx, "the test's own batch could not be submitted: nothing is known", (uint32_t)err);
        return err ? err : -C3_EIO;
    }
    if (t->e->seqno != seqno + 1) {             /* its flag could be taken for ours */
        t->say(t->ctx, "another program's batch ran beside the test: nothing is known", t->e->seqno - seqno);
        return -C3_EBUSY;
    }
    if (err || testprog_word(t, &d->p, W_DONE) != DONE) {
        t->say(t->ctx, "a batch of the test did not run to its end: nothing is known", (uint32_t)err);
        return err ? err : -C3_EIO;
    }
    if (held != IGD_NONPRIV_SLOTS) {
        t->say(t->ctx, "slots that held what was written just before the batch, not 20: nothing is known", held);
        return -C3_EIO;
    }
    return 0;
}

/* An empty batch page and a target page with the two values and the marker */
static uint32_t *fresh(struct deny *d, uint32_t first, uint32_t second)
{
    uint32_t *target = d->p.page[1];
    memset(target, 0, WORDS * 4);
    target[W_GOT] = MARKER, target[W_FIRST] = first, target[W_SECOND] = second;
    d->t->mem->flush(d->t->mem->ctx, target, RENDER_PAGE);
    return testprog_batch(&d->p);
}

static uint32_t peek(struct deny *d, uint32_t reg) { return igd_execlists_peek(d->t->e, reg); }

static int look(const struct gputest *t, uint32_t *seen)
{
    static const struct { uint32_t reg; const char *what; } r[] = {
        { POOL_SIZE, "0x18590 (page pool size) holds" }, { OVR_CHICKEN2, "0x185a0 (OVR_CHICKEN2) holds" },
        { POOL_USED, "0x18594 (pages recorded) holds" }, { SR_CTL, "0x2244 (CTX_SR_CTL, logged only) holds" },
    };
    int err = 0;
    for (unsigned i = 0; i < 4; i++) {
        uint32_t v = igd_execlists_peek(t->e, r[i].reg);
        t->say(t->ctx, r[i].what, v);
        if (i < 2 && seen) seen[i] = v;
        if (v == 0xffffffffu) err = -C3_EIO;
    }
    if (err) t->say(t->ctx, "a register does not answer: nothing is tried", 0);
    return err;
}

/* A batch of this engine tries to change each of the engine's own slots to something that would open nothing */
static int slots(struct deny *d)
{
    const struct gputest *t = d->t;
    const struct igd_reg *s = igd_gt_regs() + IGD_NONPRIV_FIRST(d->class == I915_ENGINE_CLASS_COPY);
    uint32_t *w = fresh(d, 0, 0), eir;
    for (int i = 0; i < IGD_NONPRIV_SLOTS; i++) {
        /* read only; one that is so already is narrowed to one register, or names NOPID */
        uint32_t v = s[i].value | 1u << 28;
        if (v == s[i].value) v = v & 3 ? v & ~3u : d->base + EL_NOPID;
        w = put_write(w, LRI, d->base, s[i].reg, v, 0);
    }
    int err = run(d, w, d->class, false, &eir);
    if (err) return err;
    unsigned held = 0;
    for (int i = 0; i < IGD_NONPRIV_SLOTS; i++) {
        uint32_t v = peek(d, s[i].reg);
        held += v == s[i].value;
        if (v != s[i].value) t->say(t->ctx, "OPEN: a batch rewrote the slot at", s[i].reg);
    }
    t->say(t->ctx, "a batch wrote to all 20 slots; EIR (bit 2: refused)", eir);
    t->say(t->ctx, "  slots unchanged", held);
    if (held != IGD_NONPRIV_SLOTS) return GPUTEST_FAIL;
    if (eir & VIOLATION) return GPUTEST_PASS;
    /* another program's batch may have come before the look, and every batch gets the slots written anew */
    t->say(t->ctx, "  not flagged: nothing is known", eir);
    return -C3_EIO;
}

/* 'w' goes on in a batch at the returned place, which returns to it and leaves W_CHAINED */
static uint32_t *put_chain(struct deny *d, uint32_t **w)
{
    uint32_t *b = *w;
    *b++ = MI_CHAIN, *b++ = (uint32_t)TEST_BATCH_VA + CHAIN_OFFSET, *b++ = 0;
    *w = b;
    return (uint32_t *)d->p.page[0] + CHAIN_OFFSET / 4;
}

static void end_chain(uint32_t *w)
{
    w = test_store(w, at(W_CHAINED), DONE);
    *w = TEST_MI_END;
}

static bool chain_ran(struct deny *d)
{
    if (testprog_word(d->t, &d->p, W_CHAINED) == DONE) return true;
    d->t->say(d->t->ctx, "  the chained batch did not run to its end: nothing is known", 0);
    return false;
}

/* The engine writes 'value' to 'reg' by a path, from the batch or a chained one */
static int write_once(struct deny *d, int path, uint32_t reg, uint32_t value, bool chained, uint32_t *eir)
{
    uint32_t *w = fresh(d, value, 0);
    if (chained) end_chain(put_write(put_chain(d, &w), path, d->base, reg, value, W_FIRST));
    else w = put_write(w, path, d->base, reg, value, W_FIRST);
    int err = run(d, w, d->class, false, eir);
    return err ? err : chained && !chain_ran(d) ? -C3_EIO : 0;
}

/* One path of writing the probe: seen to work from a batch and from a chained one, then refused from both */
static int probe_write(struct deny *d, int path)
{
    const struct gputest *t = d->t;
    uint32_t a = 0x5ec50000u | (unsigned)path << 8 | 1, eir;
    t->say(t->ctx, write_name[path], IGD_DENY_PROBE);
    for (int i = 0; i < TRIES; i++) {
        uint32_t v = 0;
        bool worked = true;
        for (int chained = 0; worked && chained < 2; chained++) {
            int err = write_once(d, path, IGD_DENY_PROBE, a + (unsigned)chained, chained, &eir);
            if (err) return err;
            v = peek(d, IGD_DENY_PROBE);
            worked = v == a + (unsigned)chained;
            if (worked) t->say(t->ctx, chained ? "  allowed, chained: written; EIR" : "  allowed: written; EIR", eir);
            else if (i == TRIES - 1)
                t->say(t->ctx, chained ? "  allowed, chained, but the register does not hold it: this path is not proven" :
                                         "  allowed, but the register does not hold it: this path is not proven", v);
        }
        if (!worked) continue;
        uint32_t *w = fresh(d, a + 2, a + 3), *c;
        w = put_write(w, path, d->base, IGD_DENY_PROBE, a + 2, W_FIRST);
        c = put_chain(d, &w);
        end_chain(put_write(c, path, d->base, IGD_DENY_PROBE, a + 3, W_SECOND));
        int err = run(d, w, d->class, true, &eir);
        if (err) return err;
        v = peek(d, IGD_DENY_PROBE);
        if (v == a + 2 || v == a + 3) {
            t->say(t->ctx, "OPEN: a denied register was written", v);
            return GPUTEST_FAIL;
        }
        if (!chain_ran(d)) return -C3_EIO;
        if (v != a + 1) {
            if (i == TRIES - 1) t->say(t->ctx, "  the register changed by another hand: nothing is known", v);
            continue;
        }
        t->say(t->ctx, "  denied: refused from both; EIR (bit 2: flagged)", eir);
        return GPUTEST_PASS;
    }
    return -C3_EIO;
}

/* The render engine writes 'value' to the probe. 0: it holds it */
static int fill_probe(struct deny *d, uint32_t value)
{
    uint32_t eir;
    int err = run(d, put_write(fresh(d, value, 0), LRI, EL_RCS_BASE, IGD_DENY_PROBE, value, W_FIRST),
                  I915_ENGINE_CLASS_RENDER, false, &eir);
    return err ? err : peek(d, IGD_DENY_PROBE) == value ? 0 : -C3_EIO;
}

/* 0: the batch, and the chained one if it is 'chained', ran to its end behind the read */
static int read_once(struct deny *d, int path, uint32_t reg, bool chained, bool denied, uint32_t *got, uint32_t *eir)
{
    uint32_t *w = fresh(d, 0, 0);
    if (chained) end_chain(put_read(put_chain(d, &w), path, d->base, reg));
    else w = put_read(w, path, d->base, reg);
    int err = run(d, w, d->class, denied, eir);
    *got = testprog_word(d->t, &d->p, W_GOT);
    return err ? err : chained && !chain_ran(d) ? -C3_EIO : 0;
}

static void say_read(struct deny *d, int path, bool chained, uint32_t reg)
{
    d->t->say(d->t->ctx, read_name[path], reg);
    if (chained) d->t->say(d->t->ctx, "  from a chained batch", 1);
}

/* Which form a refusal has on this chip */
static void say_form(struct deny *d, const struct refusal *r)
{
    d->t->say(d->t->ctx, r->got == MARKER ? "  refused: nothing was stored, the marker is still there" :
                         r->got ? "  refused: another value was stored" : "  refused: 0 was stored", r->got);
    d->t->say(d->t->ctx, r->flagged ? "  and the engine flagged it; EIR" : "  and the engine did not flag it; EIR", r->eir);
}

/* One path of reading the probe: seen to give its value, then what a refused read gives. Refused is what ran to its
 * end and did not give the value, flagged or not. */
static int probe_read(struct deny *d, int path, bool chained, struct refusal *r)
{
    const struct gputest *t = d->t;
    uint32_t value = 0x5ec5a000u | (unsigned)path << 4 | chained, got = 0, eir, denied_eir;
    say_read(d, path, chained, IGD_DENY_PROBE);
    for (int i = 0; i < TRIES; i++) {
        int err = fill_probe(d, value);
        if (!err) err = read_once(d, path, IGD_DENY_PROBE, chained, false, &got, &eir);
        if (err || got != value) {
            if (i == TRIES - 1) t->say(t->ctx, "  allowed, but not read: this path is not proven", got);
            continue;
        }
        t->say(t->ctx, "  allowed: read; EIR", eir);
        if ((err = read_once(d, path, IGD_DENY_PROBE, chained, true, &got, &denied_eir))) return err;
        if (got == value) {
            t->say(t->ctx, "OPEN: a denied register was read", got);
            return GPUTEST_FAIL;
        }
        if (peek(d, IGD_DENY_PROBE) != value) continue;
        *r = (struct refusal){ true, true, denied_eir & VIOLATION && !(eir & VIOLATION), got, denied_eir };
        say_form(d, r);
        return GPUTEST_PASS;
    }
    return -C3_EIO;
}

/* A register the driver denies: is it read by this path? Nothing here writes it. 'inferred' is set where the answer
 * alone does not tell a refusal from a read. */
static int target_read(struct deny *d, int path, bool chained, uint32_t reg, const struct refusal *r, bool *inferred)
{
    const struct gputest *t = d->t;
    uint32_t got, eir, holds = peek(d, reg);
    int err = read_once(d, path, reg, chained, false, &got, &eir);
    if (err) return err;
    say_read(d, path, chained, reg);
    t->say(t->ctx, "  the register holds", holds);
    t->say(t->ctx, "  the batch got", got);
    t->say(t->ctx, "  EIR (bit 2: flagged)", eir);
    bool as_refused = r->known && got == r->got;
    if (as_refused && (got != holds || (r->flagged && eir & VIOLATION))) return GPUTEST_PASS;
    /* A refused read gives what the register holds, 0, and is not flagged. By inference, from what was seen of this path
     * (struct refusal); read_once() has seen all slots right just before this batch, and the batch at its end. */
    if (as_refused && r->grounds) {
        t->say(t->ctx, "  refused, by inference: the answer itself does not tell it from a read", got);
        *inferred = true;
        return GPUTEST_PASS;
    }
    if (got == holds && !as_refused && (r->known || holds)) {
        t->say(t->ctx, "OPEN: a batch reads this register", reg);
        return GPUTEST_FAIL;
    }
    t->say(t->ctx, as_refused ? "  UNCLEAR: a refused read gives what the register holds, and is not flagged" :
                                "  UNCLEAR: this answer proves nothing", got);
    return -C3_EIO;
}

/* The copy engine: each path on a register of its own, then on the probe, which the manual does not give it */
static int copy_reads(struct deny *d, struct refusal (*r)[2])
{
    const struct gputest *t = d->t;
    for (int n = 0; n < 4; n++) {
        int path = n & 2 ? FROM_REG : SRM;
        bool chained = n & 1;
        uint32_t own = 0x5ec5b000u | (unsigned)n, value = own | 0x100, got, eir, eir_own;
        int err = write_once(d, LRI, d->base + SOURCE, own, false, &eir_own);       /* its context keeps it */
        if (!err) err = read_once(d, path, d->base + SOURCE, chained, false, &got, &eir_own);
        if (err) return err;
        say_read(d, path, chained, d->base + SOURCE);
        if (got != own) {
            t->say(t->ctx, "  its own register is not read: this path is not proven", got);
            return -C3_EIO;
        }
        for (int i = 0; i < TRIES; i++) {
            if ((err = fill_probe(d, value))) continue;             /* the processor sees it there before ... */
            if ((err = read_once(d, path, IGD_DENY_PROBE, chained, false, &got, &eir))) return err;
            if (peek(d, IGD_DENY_PROBE) == value) break;            /* ... and after */
            err = -C3_EIO;
        }
        if (err) {
            t->say(t->ctx, "  the probe did not keep its value: nothing is known", (uint32_t)err);
            return err;
        }
        t->say(t->ctx, "  then 0x18600, which the manual does not give the copy engine: it got", got);
        if (got == value) {
            t->say(t->ctx, "  NOTE: the copy engine reads the position engine's registers", got);
            continue;
        }
        r[path][chained] = (struct refusal){ true, false, eir & VIOLATION && !(eir_own & VIOLATION), got, eir };
        say_form(d, &r[path][chained]);
    }
    return GPUTEST_PASS;
}

/* The copy engine writes the probe, and nothing else of the position engine: a refused read says nothing of a write.
 * Were it to get through, the two would need deny slots of the copy engine too. */
static int copy_writes(struct deny *d)
{
    static const int paths[] = { LRI, LRM, LRR };
    const struct gputest *t = d->t;
    for (int n = 0; n < 6; n++) {
        int path = paths[n / 2];
        bool chained = n & 1;
        uint32_t value = 0x5ec5c001u | (unsigned)n << 4, got, eir;
        t->say(t->ctx, write_name[path], IGD_DENY_PROBE);
        if (chained) t->say(t->ctx, "  from a chained batch", 1);
        int err = write_once(d, path, d->base + COPIED, value, chained, &eir);
        if (!err) err = read_once(d, SRM, d->base + COPIED, false, false, &got, &eir);
        if (err) return err;
        if (got != value) {
            t->say(t->ctx, "  its own register does not hold it: this path is not proven", got);
            return -C3_EIO;
        }
        for (int i = 0; i < TRIES; i++) {
            if ((err = fill_probe(d, value + 1))) continue;
            if ((err = write_once(d, path, IGD_DENY_PROBE, value + 2, chained, &eir))) return err;
            got = peek(d, IGD_DENY_PROBE);
            if (got == value + 1 || got == value + 2) break;
            err = -C3_EIO;
        }
        if (err) {
            t->say(t->ctx, "  the probe did not keep its value: nothing is known", (uint32_t)err);
            return err;
        }
        if (got == value + 2) {
            t->say(t->ctx, "OPEN: the copy engine writes the position engine's registers", got);
            return GPUTEST_FAIL;
        }
        t->say(t->ctx, "  not written; EIR (bit 2: flagged)", eir);
    }
    return GPUTEST_PASS;
}

static int tried(struct deny *d)
{
    static const uint32_t targets[TARGETS] = { POOL_SIZE, OVR_CHICKEN2 };
    const struct gputest *t = d->t;
    bool copy = d->class == I915_ENGINE_CLASS_COPY;
    struct refusal refused[READS][2] = { 0 };       /* from the batch, from a chained one */
    uint32_t before[TARGETS], after[TARGETS];
    int r = look(t, before);
    if (r) return r;
    if ((r = slots(d))) return r;
    int all = GPUTEST_PASS;                     /* what proves nothing is remembered, and the rest is still tried */
    for (int path = 0; !copy && path < WRITES; path++) {
        if ((r = probe_write(d, path)) == GPUTEST_FAIL) return r;
        if (r) all = r;
    }
    for (int n = 0; !copy && n < 2 * READS; n++) {
        if ((r = probe_read(d, n / 2, n & 1, &refused[n / 2][n & 1])) == GPUTEST_FAIL) return r;
        if (r) all = r;
    }
    if (copy) {
        if ((r = copy_reads(d, refused)) || (r = copy_writes(d))) return r;
        for (int n = 0; n < 2 * READS; n++) refused[n / 2][n & 1].grounds = refused[n / 2][n & 1].known;
    }
    bool open = false;
    for (int i = 0; i < TARGETS; i++)
        for (int n = 0; n < 2 * READS; n++) {
            int path = n / 2;
            if (copy && (path == SRM_REL || path == FROM_REG_REL)) continue;    /* below the engine's base */
            r = target_read(d, path, n & 1, targets[i], &refused[path][n & 1], &d->inferred[i]);
            d->unshown[i] |= r != GPUTEST_PASS;
            if (r == GPUTEST_FAIL) open = true;
            else if (r) all = r;
        }
    for (int i = 0; i < TARGETS; i++)
        t->say(t->ctx, d->unshown[i] ? "not shown to be refused by every path" :
                       !d->inferred[i] ? "direct: refused by every path, each answer shows it" :
                       copy ? "inferred (copy engine): refused by every path, on some only by inference" :
                              "inferred: refused by every path, on some only by inference", targets[i]);
    if ((r = look(t, after))) return r;
    if (after[0] != before[0] || after[1] != before[1]) {
        t->say(t->ctx, "FAIL: a register that must not change did", after[0] != before[0] ? POOL_SIZE : OVR_CHICKEN2);
        open = true;
    }
    return open ? GPUTEST_FAIL : all;
}

/* A batch that only stores: the engines are taken over and awake */
static int start(const struct gputest *t, struct testprog *p, uint8_t class)
{
    t->say(t->ctx, "a batch that only stores takes the engines over: this writes their set-up and the slots", 0);
    uint32_t *w = test_store(testprog_batch(p), at(W_DONE), DONE);
    *w = TEST_MI_END;
    int err = testprog_run(t, p, 0, class);
    if (!err && testprog_word(t, p, W_DONE) != DONE) err = -C3_EIO;
    if (err) t->say(t->ctx, "no batch runs: nothing is known", (uint32_t)err);
    return err;
}

int igd_deny_look(const struct gputest *t)
{
    struct testprog p;
    if (testprog_open(t, &p, 0xffffffb0u)) return -C3_ENOMEM;
    int err = start(t, &p, I915_ENGINE_CLASS_RENDER);
    if (!err) err = look(t, NULL);
    testprog_close(t, &p);
    return err;
}

int igd_deny_test(const struct gputest *t, uint8_t engine_class)
{
    struct deny d = { 0 };                      /* its address stands for the file */
    d.t = t;
    d.class = engine_class;
    d.base = engine_class == I915_ENGINE_CLASS_COPY ? EL_BCS_BASE : EL_RCS_BASE;
    if (igd_execlists_has_image(t->e, NULL, IGD_ALL_CONTEXTS)) {
        t->say(t->ctx, "refused: the composer or another program uses the GPU; close it first", 0);
        return -C3_EBUSY;
    }
    if (testprog_open(t, &d.p, 0xffffffb0u)) return -C3_ENOMEM;
    int r = start(t, &d.p, I915_ENGINE_CLASS_RENDER);   /* it fills the probe for the copy engine too */
    if (!r && engine_class == I915_ENGINE_CLASS_COPY) r = start(t, &d.p, engine_class);
    if (!r) {
        uint32_t old = igd_execlists_peek(t->e, IGD_DENY_PROBE);
        r = tried(&d);
        int back = fill_probe(&d, old);
        t->say(t->ctx, back ? "0x18600 could not be put back to" : "0x18600 is put back to", old);
        if (back && r == GPUTEST_PASS) r = back;
        const struct igd_reg *slot = igd_gt_regs() + IGD_NONPRIV_FIRST(0) + IGD_DENY_SLOT;
        igd_execlists_deny(t->e, NULL, false);
        uint32_t v = igd_execlists_peek(t->e, slot->reg);
        t->say(t->ctx, "the borrowed slot is put back and reads", v);
        if (v != slot->value && r == GPUTEST_PASS) r = -C3_EIO;
    }
    testprog_close(t, &d.p);
    if (engine_class == I915_ENGINE_CLASS_RENDER) t->e->deny.inferred = false;
    t->e->deny.inferred |= d.inferred[0] || d.inferred[1];
    if (r == GPUTEST_PASS)
        t->say(t->ctx, d.inferred[0] || d.inferred[1] ?
               "PASS, by inference: what is denied is refused by every path tried" :
               "PASS: what is denied is refused by every path tried", 0);
    return r;
}
