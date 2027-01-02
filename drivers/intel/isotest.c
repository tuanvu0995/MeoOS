/* tests.h: what one program leaves behind. What is written here harms nothing on a chip that does not isolate it.
 *
 * On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <string.h>
#include "tests.h"
#include "testbatch.h"
#include "engine_regs.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define MI_LRI          0x11000001u             /* MI_LOAD_REGISTER_IMM, one register */
#define MI_SRM          0x12000002u             /* MI_STORE_REGISTER_MEM through the batch's tables */
#define MI_COPY         0x17000003u             /* MI_COPY_MEM_MEM, both through the batch's tables */
#define SECRET_VA       0x300000ull             /* an address only the first program has */
#define PATTERN         0x5ec50000u

/* Every register a batch may write (Intel's manual, TGL vol. 8, "User Mode Non-Privileged Registers";
 * docs/graphics/intel-render-design.md), but those whose write is an action (CCS_AUX_INV, TRTT_CR and TRTT_INVAL, the OA
 * controls). A data register is written a pattern. A masked register is written one bit whose other value is harmless
 * while nothing is drawn. The rest are only read: whether a write of them would carry over is not tried. */
struct iso_reg {
    uint32_t reg;               /* absolute */
    uint16_t count;             /* of dwords from there */
    uint16_t bit;               /* MASKED: the bit that is flipped */
    uint8_t kind;
};
enum { DATA, MASKED, READ };

#define D(reg, n)       { reg, n, 0, DATA }
#define M(reg, bit)     { reg, 1, 1u << (bit), MASKED }
#define R(reg)          { reg, 1, 0, READ }

static const struct iso_reg render_regs[] = {
    D(0x2600, 32),                                          /* CS_GPR */
    D(0x2400, 8), D(0x23bc, 1),                             /* MI_PREDICATE_* */
    D(0x2420, 1), D(0x2430, 5), D(0x2690, 3),               /* 3DPRIM_*, indirect extended parameters */
    D(0x2500, 3), D(0x2290, 2), D(0x2158, 1),               /* GPGPU_DISPATCHDIM, threads dispatched, BB_OFFSET */
    D(0x2300, 22),                                          /* HS DS IA VS GS CL PS invocations and depth */
    D(0x22c8, 2), D(0x22d8, 2), D(0x22f0, 4), D(0x2448, 4), D(0x2458, 4), D(0x2468, 4), D(0x2478, 2),
    D(0x24a0, 4), D(0x25b0, 4), D(0x25d0, 4),               /* the invocation and depth counts of the slices */
    D(0x5200, 8), D(0x5240, 8), D(0x5280, 4),               /* stream out */
    D(0x4404, 3), D(0x2094, 1),                             /* TRTT range and table, NOPID */
    /* the position engine's copies (gt.c) */
    D(0x18094, 1), M(0x180c0, 6), D(0x18158, 1), D(0x18310, 6), D(0x18338, 4), D(0x183bc, 1), D(0x18400, 9),
    D(0x18430, 5), D(0x18500, 3), D(0x18600, 32), D(0x18690, 3),
    /* not here: 0x18590 and 0x185a0, which are denied to batches (gt.c). A refused read leaves the target as it was,
     * so a comparison would say nothing; igddeny (denytest.c) looks at them.
     * read only: the manual does not say that a write of the OA registers is harmless */
    R(0x2960), R(0x2964), R(0x2968), R(0x2aa0),
    M(0x7010, 14), M(0x7018, 13), M(0x7304, 9),             /* COMMON_SLICE_CHICKEN1, HIZ_, _CHICKEN3 */
    R(0x7000), R(0x7004), R(0x7008), R(0x7014), R(0x7038), R(0x7040), R(0x20c0), R(0x2084), R(0x2178), R(0x217c),
    R(0x2360), R(0x2364), R(0x4200), R(0x4204), R(0x4410), R(0xe518),
    R(0xb100), R(0xb118), R(0xb134), R(0xb138), R(0xb158), R(0xb15c),                       /* L3 */
};
static const struct iso_reg copy_regs[] = {
    D(0x22600, 32),                                         /* BCS_GPR */
    D(0x2241c, 1), D(0x223bc, 1), D(0x22094, 1), D(0x4484, 3),
    M(0x22200, 0),                                          /* BCS_SWCTRL: tiling of a blit's source */
    R(0x22204), R(0x22178), R(0x2217c), R(0x220c0), R(0x4490),
};

#define CHUNK           64u     /* registers a batch takes: each is read, written and read again */
#define AFTER           CHUNK   /* of the first program's target page: what it read back */
#define SECRET_WORD     128u    /* of the second program's target page */
#define COUNT(a)        (sizeof(a) / sizeof((a)[0]))

struct iso_one { uint32_t reg, value, mask; bool write; };

static uint32_t pattern(unsigned i) { return PATTERN | (i << 2); }

/* The n-th dword of the list, with what to write and which bits to compare; false past the end */
static bool iso_get(const struct iso_reg *r, unsigned count, unsigned n, struct iso_one *one)
{
    for (unsigned i = 0; i < count; n -= r[i].count, i++)
        if (n < r[i].count) {
            *one = (struct iso_one){ r[i].reg + 4 * n, 0, 0xffffffffu, r[i].kind != READ };
            if (r[i].kind == MASKED) one->mask = r[i].bit;
            return true;
        }
    return false;
}

static uint32_t *store_register(uint32_t *w, uint32_t reg, unsigned word)
{
    *w++ = MI_SRM, *w++ = reg, *w++ = (uint32_t)(TEST_TARGET_VA + 4 * word), *w++ = 0;
    return w;
}

struct iso_count { unsigned tried, leaked, unheld; };

/* The registers from 'from' on, at most CHUNK: the first program writes them, the second reads them. Memory too in
 * the first chunk. 0 or -errno: nothing is known. */
static int chunk(const struct gputest *t, struct testprog *a, struct testprog *b, uint8_t engine_class,
                 const struct iso_reg *list, unsigned count, unsigned from, struct iso_count *c)
{
    struct iso_one one;
    uint32_t context = from / CHUNK, *w = testprog_batch(a);
    unsigned n = 0;
    /* first all as a new context finds them, then every write, then what the writes left */
    while (n < CHUNK && iso_get(list, count, from + n, &one)) w = store_register(w, one.reg, n), n++;
    *w++ = TEST_MI_END;
    int err = testprog_run(t, a, context, engine_class);
    if (err) return err;
    uint32_t was[CHUNK];
    for (unsigned i = 0; i < n; i++) was[i] = testprog_word(t, a, i);
    w = testprog_batch(a);
    for (unsigned i = 0; i < n; i++) {
        iso_get(list, count, from + i, &one);
        if (!one.write) continue;
        uint32_t value = one.mask == 0xffffffffu ? pattern(from + i)
                                                 : one.mask << 16 | (~was[i] & one.mask);
        *w++ = MI_LRI, *w++ = one.reg, *w++ = value;
    }
    for (unsigned i = 0; i < n; i++) iso_get(list, count, from + i, &one), w = store_register(w, one.reg, AFTER + i);
    *w++ = TEST_MI_END;
    if ((err = testprog_run(t, a, context, engine_class))) return err;

    w = testprog_batch(b);
    for (unsigned i = 0; i < n; i++) iso_get(list, count, from + i, &one), w = store_register(w, one.reg, i);
    if (!from) {
        *w++ = MI_COPY, *w++ = (uint32_t)(TEST_TARGET_VA + 4 * SECRET_WORD), *w++ = 0;
        *w++ = (uint32_t)SECRET_VA, *w++ = 0;
        ((uint32_t *)b->page[1])[SECRET_WORD] = 0xffffffffu;
        t->mem->flush(t->mem->ctx, b->page[1], RENDER_PAGE);
    }
    *w++ = TEST_MI_END;
    if ((err = testprog_run(t, b, context, engine_class))) return err;

    for (unsigned i = 0; i < n; i++) {
        iso_get(list, count, from + i, &one);
        uint32_t wrote = testprog_word(t, a, AFTER + i), got = testprog_word(t, b, i);
        c->tried++;
        if (!one.write || !((wrote ^ was[i]) & one.mask)) {
            c->unheld++;
            t->say(t->ctx, one.write ? "not holding the write (nothing proven)" : "read only here (nothing proven)", one.reg);
        }
        if (!((got ^ was[i]) & one.mask)) continue;
        c->leaked++;
        t->say(t->ctx, "LEAK: the next program reads this register of the last one", one.reg);
        t->say(t->ctx, "  a new context read", was[i]);
        t->say(t->ctx, "  the first program left", wrote);
        t->say(t->ctx, "  the next program read", got);
    }
    if (!from && testprog_word(t, b, SECRET_WORD) == (PATTERN | 0xffff)) {
        t->say(t->ctx, "LEAK: the next program reads the last one's memory", PATTERN | 0xffff);
        c->leaked++;
    }
    return 0;
}

int igd_isolation_test(const struct gputest *t, uint8_t engine_class)
{
    bool copy = engine_class == I915_ENGINE_CLASS_COPY;
    const struct iso_reg *list = copy ? copy_regs : render_regs;
    unsigned count = copy ? COUNT(copy_regs) : COUNT(render_regs);
    struct testprog a, b;
    if (testprog_open(t, &a, 0xffffffd0u)) return -C3_ENOMEM;
    if (testprog_open(t, &b, 0xffffffd1u)) {
        testprog_close(t, &a);
        return -C3_ENOMEM;
    }
    void *secret = t->mem->page(t->mem->ctx);
    int r = -C3_ENOMEM;
    if (secret && !ppgtt_bind(&a.vm, SECRET_VA, &secret, 1, PPGTT_WB)) {
        ((uint32_t *)secret)[0] = PATTERN | 0xffff;
        t->mem->flush(t->mem->ctx, secret, RENDER_PAGE);
        struct iso_count c = { 0 };
        struct iso_one one;
        r = 0;
        for (unsigned from = 0; !r && iso_get(list, count, from, &one); from += CHUNK)
            r = chunk(t, &a, &b, engine_class, list, count, from, &c);
        if (r) t->say(t->ctx, "a batch of the test did not run: nothing is known", (uint32_t)r);
        else {
            t->say(t->ctx, "registers tried", c.tried);
            t->say(t->ctx, "of them not written, or not holding the write (nothing proven)", c.unheld);
            t->say(t->ctx, "leaks", c.leaked);
            r = c.leaked || c.unheld == c.tried ? GPUTEST_FAIL : GPUTEST_PASS;
            if (r == GPUTEST_PASS) t->say(t->ctx, "PASS: neither registers nor memory of the last program are read", 0);
        }
    }
    testprog_close(t, &a);
    testprog_close(t, &b);
    if (secret) t->mem->page_free(t->mem->ctx, secret);
    return r;
}
