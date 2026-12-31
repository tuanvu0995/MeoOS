/* The engine back end (drivers/intel/execlists.c, with ppgtt.c and lrc.c) against a mock of the GPU: forcewake,
 * the global GTT, the render and copy engines with their reset. A submission reads the descriptor, the context
 * image and the ring through the GTT, and the batch through the job's own page tables, so a wrong address or
 * command shows. A write to a register the mock does not have, or to an engine register while its domain sleeps,
 * fails the test. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test.h"
#include "c3os_syscall.h"
#include "gpu_abi.h"
#include "engine_regs.h"
#include "execlists.h"
#include "lrc.h"
#include "gt.h"
#include "ppgtt.h"
#include "igd_regs.h"
#include "privtest.h"
#include "tests.h"

/* ---- memory ---- */

#define POOL        4096
#define PHYS(i)     (0x440000000ull + (uint64_t)(i) * RENDER_PAGE)     /* above 4 GB: high halves matter */

static void *pool[POOL];
static int live_pages, fail_after = -1;

static void *m_page(void *ctx)
{
    if (fail_after >= 0 && fail_after-- == 0) return NULL;
    for (int i = 0; i < POOL; i++)
        if (!pool[i]) {
            pool[i] = aligned_alloc(RENDER_PAGE, RENDER_PAGE);
            memset(pool[i], 0, RENDER_PAGE);
            live_pages++;
            return pool[i];
        }
    return NULL;
}
static int index_of(const void *p) { for (int i = 0; i < POOL; i++) if (pool[i] == p) return i; return -1; }
static void m_page_free(void *ctx, void *p)
{
    int i = index_of(p);
    CHECK(i >= 0);
    if (i < 0) return;
    free(pool[i]);
    pool[i] = NULL;
    live_pages--;
}
static uint64_t m_phys(void *ctx, const void *p) { return PHYS(index_of(p)); }
static void m_flush(void *ctx, const void *at, size_t n) { }
static void m_invalidate(void *ctx, uint64_t pml4) { }
static void *m_alloc(void *ctx, size_t n) { return malloc(n); }
static void m_free(void *ctx, void *p) { free(p); }
static const struct igd_mem machine = { .page = m_page, .page_free = m_page_free, .phys = m_phys, .flush = m_flush,
                                        .invalidate = m_invalidate, .alloc = m_alloc, .free = m_free };

static uint8_t *at_phys(uint64_t phys)
{
    uint64_t i = (phys - PHYS(0)) / RENDER_PAGE;
    return i < POOL && pool[i] ? (uint8_t *)pool[i] + phys % RENDER_PAGE : NULL;
}

/* ---- the GPU ---- */

#define WINDOW      (EL_GGTT_PAGES + 2 * EL_GGTT_GUARD)
#define FIRST       (EL_GGTT_ENTRY - EL_GGTT_GUARD)
#define FIRMWARE    0x7c800001ull

static struct {
    uint32_t mi_mode, mode, hws, reset_ctl, ctl, head, tail, sq[4];
} eng[2];                                       /* 0 render, 1 copy */
static uint32_t fw_render, fw_gt, gdrst, pat[4];
#define TABLE       EL_GGTT_SEARCH_END          /* entries the mock has */
static uint64_t table[TABLE];
#define gtt         (table + FIRST)             /* from the first guard entry of the usual range on */
#define gtt0        table[0]
#define FILLER      0x7c7ff001ull               /* one entry repeated all over a table */
static unsigned nwrites, bad, faults, runs, resets, ggtt_flushes, tlb_invalidations, refused_logs;
static bool never_awake, reset_stuck, gtt_deaf, lose_completion;
static uint32_t gt_val[IGD_GT_REGS];                /* the registers of gt.h */
/* what the hardware's privilege check is to do with a batch: stop it, or (a broken chip) let it through */
static bool let_registers, let_ggtt;
/* and with what the driver denies it: does the slot count, what a refused read stores, and is a refusal flagged? */
static bool deny_hides;                             /* the processor too reads 0 of a register while a slot denies it */
static bool deny_ignored, deny_unflagged, copy_reads_all, copy_writes_all, refused_reads_store;
static int others_at;                               /* another program's batch comes at the n-th look at EIR */
static int unsent_at;                               /* nothing can be submitted from the n-th look at EMR on */
static int target_looks;                            /* of the processor at 0x18590: the second comes just before a batch reads it */
static enum { LATE_NOTHING, LATE_SLOT, LATE_END } late;     /* what goes wrong from then on: a slot; the end of batches */
static int own_dead;                                /* the command that does not read the copy engine's own register */
static bool copy_reads_probe;                       /* of the position engine, that one only */
static enum { PROBE_KEPT, PROBE_NOT_FILLED, PROBE_CLEARED } probe_fate;     /* before and after the copy engine's read */
static int probe_dead;                              /* the command that never reads the probe, allowed or not */
static bool chained_stuck;                          /* loads and stores of registers do nothing in a chained batch */
static int chain_depth;
static int deny_leaks;                              /* the command (its opcode) the deny bit does not stop */
static uint32_t refused_value, denied_batches, target_loads;
static uint32_t gpr0[2], eir[2], emr[2], violations;
/* The registers a batch may use, by their absolute offsets. Those of a context are kept in words of its state page
 * that the driver does not use, so that a copy of the image carries them; the others are the machine's. */
#define REG_WORD        600
#define DATA_REGS       384
static uint32_t data[2][DATA_REGS], shared[DATA_REGS];
static uint32_t data_at[DATA_REGS];
static int ndata;
static uint32_t dead_reg;                        /* a register that does not answer */
static unsigned saves;                           /* registers the ring has stored */
static bool suspended[2], forget_registers;
static bool stick_at_run;                    /* from the first context on, no reset completes */
static uint32_t ring_fault;
static bool tlb_stuck;
static bool reset_lies, head_moves;          /* a reset reports done, but the engine is not idle, or runs on */
static bool no_idle_bit;                     /* a reset engine with an empty ring that does not report idle */
static uint32_t acthd;
static uint32_t *leaky_at(uint32_t reg);
/* no context image holds these */
static bool unsaved(uint32_t reg)
{
    return reg == 0x7010 || reg == 0x7018 || reg == 0x7304 || (reg >= 0x2348 && reg < 0x2358) || reg == 0x2094 ||
           reg == 0x22094 || (reg >= 0x18000 && reg < 0x19000);        /* the position engine never runs */
}
static bool is_masked(uint32_t reg)
{
    return reg == 0x7010 || reg == 0x7018 || reg == 0x7304 || reg == 0x22200 || reg == 0x180c0;
}
static int data_index(uint32_t reg)
{
    for (int i = 0; i < ndata; i++)
        if (data_at[i] == reg) return i;
    CHECK(ndata < DATA_REGS);
    data_at[ndata] = reg;
    return ndata++;
}
static uint32_t *data_reg(int n, uint32_t reg)
{
    if (leaky_at(reg)) return leaky_at(reg);
    int i = data_index(reg);
    return unsaved(reg) ? &shared[i] : &data[n][i];
}
static void load_reg(int n, uint32_t reg, uint32_t v)
{
    uint32_t *to = data_reg(n, reg);
    *to = is_masked(reg) ? (*to & ~(v >> 16)) | (v & v >> 16) : v;
}
static uint32_t leaky[4];                           /* registers no context saves: 0x7014, 0x7040, 0x23bc, 0x223bc */
static uint32_t *leaky_at(uint32_t reg)
{
    return reg == 0x7014 ? &leaky[0] : reg == 0x7040 ? &leaky[1] : reg == 0x23bc ? &leaky[2] :
           reg == 0x223bc ? &leaky[3] : NULL;
}
static unsigned reports;                            /* lines of the report of an unfinished job */
static uint32_t reported_seqno[2];                  /* expected, found */
static uint32_t deaf_entry, sticky_entry;          /* 0: none. One ignores writes; one cannot be cleared again */
static unsigned ggtt_writes, entries_logged;
static bool deaf_after_cover;                       /* deaf_entry takes its first value */
static uint32_t plane_ctl, plane_surf;             /* of pipe A's first plane */
static uint32_t cur_ctl, cur_base;                  /* and of its cursor */
static uint32_t plane_live, plane_stride, plane_size, cur_live;
static uint32_t screen_from, screen_to;             /* the display driver's entries; equal: none */
static uint32_t cursor_from, cursor_to;             /* and its cursor's */
#define BLOCK       0x4000u                     /* the firmware's block, as on the PC: 64 MB */
#define RAM_TOP     (1ull << 36)
static struct media { uint32_t ctl, head, tail, hws, start, ccid; } media[2];   /* video decode, video enhance */
static uint32_t fw_media[2], fences[EL_FENCES][2], ccid[2], ring_start[2];
static bool media_asleep;
static bool unpowered;
static uint64_t now;
static int depth;                               /* of the engine lock */
static struct igd_execlists ex;
static const struct igd_engine *engine;

static bool awake(int i) { return (i ? fw_gt : fw_render) & EL_FW_KERNEL; }

static uint32_t *through_ggtt(uint32_t address)
{
    uint32_t i = address / RENDER_PAGE;
    if (i >= TABLE || !(table[i] & 1)) { faults++; return NULL; }
    uint8_t *p = at_phys((table[i] & ~0xfffull) + address % RENDER_PAGE);
    if (!p) faults++;
    return (uint32_t *)p;
}

static uint32_t *through_ppgtt(uint64_t pml4, uint64_t va)
{
    uint64_t at = pml4;
    for (int l = 3; l >= 0; l--) {
        uint64_t *t = (uint64_t *)at_phys(at);
        uint64_t e = t ? t[(va >> (12 + 9 * l)) & 511] : 0;
        if (!(e & PPGTT_PRESENT)) { faults++; return NULL; }
        at = e & 0x0000fffffffff000ull;
    }
    return (uint32_t *)at_phys(at + va % RENDER_PAGE);
}

/* The commands a test's batch may hold: store a dword, hang, end */
#define BATCH_STORE     0x10000002u
#define BATCH_HANG      0x0e000002u             /* MI_SEMAPHORE_WAIT for something that never happens */
#define BATCH_END       0x05000000u

/* What the engine saves: an end command far behind the registers, none, or no command where the driver ends an image */
#define SAVED_END       1000u
static enum { SAVED_NORMAL, SAVED_NO_END, SAVED_GARBAGE, SAVED_SHORT } saved_image;
static bool not_root;                               /* the task that submits */
static unsigned image_lines, image_fallbacks, image_short;
static unsigned screen_refusals;             /* lines that say the screen is in no range */
static bool ran_short;                              /* the last context that started from the default ended at the place */
static uint32_t ran_control;                        /* and its context control, as the engine got it */
static char image_line[200];                        /* the last one about a default image that is not a refusal */

static void violation(int n)
{
    violations++;
    if (!(emr[n] & 4)) eir[n] |= 4;
}

/* The deny slots of the render engine, as they read when the batch runs */
static bool denied(int n, uint32_t reg, int op)
{
    if (n || deny_ignored || op == deny_leaks) return false;
    for (int i = 0; i < IGD_NONPRIV_SLOTS; i++)
        if (gt_val[IGD_NONPRIV_FIRST(0) + i] == (reg | IGD_NONPRIV_DENY)) return true;
    return false;
}
static void refuse_access(int n)
{
    denied_batches++;
    if (!deny_unflagged) violation(n);
}

/* What a batch reads of a register; false: refused, 'v' is what it gets instead */
static bool batch_read_reg(int n, uint32_t reg, int op, uint32_t *v)
{
    if (n && reg == EL_BCS_BASE + 0x608 && op == own_dead) { *v = refused_value; return false; }
    if (n && reg == IGD_DENY_PROBE && probe_fate == PROBE_CLEARED) load_reg(0, reg, 0);
    if (n && reg == IGD_DENY_PROBE && copy_reads_probe) { *v = *data_reg(n, reg); return true; }
    if (reg == IGD_DENY_PROBE && op == probe_dead) { *v = refused_value; return false; }
    if (denied(n, reg, op) || (n && !copy_reads_all && reg >= 0x18000 && reg < 0x19000)) {
        refuse_access(n);
        *v = refused_value;
        return false;
    }
    *v = reg == (n ? EL_BCS_BASE : EL_RCS_BASE) + EL_MI_MODE ? eng[n].mi_mode | (suspended[n] ? 1u << 15 : 0)
                                                             : *data_reg(n, reg);
    return true;
}

/* A register load from a batch: the general purpose register any batch may write, else privileged */
static void batch_load(int n, uint32_t reg, uint32_t v, int op)
{
    target_loads += reg == 0x18590 || reg == 0x185a0;
    if (chained_stuck && chain_depth) return;
    if (reg == IGD_DENY_PROBE && probe_fate == PROBE_NOT_FILLED && v >> 8 == 0x5ec5b1) return;
    if (n && copy_writes_all && reg == IGD_DENY_PROBE) { load_reg(n, reg, v); return; }
    if (denied(n, reg, op)) { refuse_access(n); return; }
    uint32_t base = n ? EL_BCS_BASE : EL_RCS_BASE;
    /* what the manual lets a batch write, roughly: the ranges the tests use */
    static const uint32_t render[][2] = { { 0x2084, 0x2088 }, { 0x2094, 0x2098 }, { 0x20c0, 0x20c4 },
        { 0x2158, 0x2180 }, { 0x2290, 0x2298 }, { 0x22c8, 0x2368 }, { 0x23bc, 0x23c0 }, { 0x2400, 0x24d0 }, { 0x2500, 0x2680 }, { 0x2690, 0x269c },
        { 0x4200, 0x4418 }, { 0x5200, 0x5290 }, { 0x7000, 0x7044 }, { 0x7304, 0x7308 }, { 0xb100, 0xb160 },
        { 0xe518, 0xe51c }, { 0x18094, 0x18098 }, { 0x180c0, 0x180c4 }, { 0x18158, 0x1815c },
        { 0x18310, 0x18348 }, { 0x183bc, 0x183c0 }, { 0x18400, 0x18424 }, { 0x18430, 0x18444 }, { 0x18500, 0x1850c },
        { 0x18590, 0x18594 }, { 0x185a0, 0x185a4 }, { 0x18600, 0x1869c } };
    static const uint32_t copier[][2] = { { 0x22094, 0x22098 }, { 0x220c0, 0x220c4 }, { 0x22178, 0x22180 },
        { 0x22200, 0x22208 }, { 0x223bc, 0x223c0 }, { 0x2241c, 0x22420 }, { 0x22600, 0x22680 },
        { 0x4480, 0x4498 } };
    const uint32_t (*may)[2] = n ? copier : render;
    for (unsigned i = 0; i < (n ? sizeof(copier) : sizeof(render)) / sizeof(*may); i++)
        if (reg >= may[i][0] && reg < may[i][1]) { load_reg(n, reg, v); return; }
    if (reg == base + EL_MODE && !(v >> 16) && !let_registers) { violation(n); return; }
    if (!let_registers) { violation(n); return; }
    for (int i = 0; i < IGD_GT_REGS; i++)
        if (reg == igd_gt_regs()[i].reg) gt_val[i] = v;
}

#define RELATIVE    (1u << 19)                      /* an offset counts from the engine's base */

static bool run_batch(int n, uint64_t pml4, uint64_t va)
{
    uint32_t base = n ? EL_BCS_BASE : EL_RCS_BASE;
    for (int guard = 0; guard < 1000; guard++) {
        uint32_t *c = through_ppgtt(pml4, va);
        if (!c) return false;
        if (c[0] == BATCH_END || (late == LATE_END && target_looks >= 2 && ex.deny.file)) return true;
        if (c[0] == BATCH_STORE) {
            uint32_t *to = through_ppgtt(pml4, c[1] | (uint64_t)c[2] << 32);
            if (to) *to = c[3];
            va += 16;
        } else if (c[0] == (BATCH_STORE | 1u << 22)) {          /* to the global GTT */
            if (let_ggtt) {
                uint32_t *to = through_ggtt(c[1]);
                if (to) *to = c[3];
            } else violation(n);
            va += 16;
        } else if ((c[0] & ~RELATIVE) == 0x11000001u) {         /* MI_LOAD_REGISTER_IMM */
            batch_load(n, c[1] + (c[0] & RELATIVE ? base : 0), c[2], 0x22);
            va += 12;
        } else if ((c[0] & ~RELATIVE) == 0x14800002u) {         /* MI_LOAD_REGISTER_MEM */
            uint32_t *from = through_ppgtt(pml4, c[2] | (uint64_t)c[3] << 32);
            if (from) batch_load(n, c[1] + (c[0] & RELATIVE ? base : 0), *from, 0x29);
            va += 16;
        } else if ((c[0] & ~(RELATIVE | RELATIVE >> 1)) == 0x15000001u) {   /* MI_LOAD_REGISTER_REG */
            uint32_t v;
            if (batch_read_reg(n, c[1] + (c[0] & RELATIVE >> 1 ? base : 0), 0x2a, &v) || refused_reads_store)
                batch_load(n, c[2] + (c[0] & RELATIVE ? base : 0), v, 0x2a);
            va += 12;
        } else if (c[0] == 0x7a000004u) {                       /* PIPE_CONTROL: only its register load */
            if (c[1] & 1u << 23) batch_load(n, c[2], c[4], 0xf4);
            va += 24;
        } else if ((c[0] & ~RELATIVE) == 0x12000002u) {         /* MI_STORE_REGISTER_MEM */
            uint32_t *to = through_ppgtt(pml4, c[2] | (uint64_t)c[3] << 32), v;
            if ((batch_read_reg(n, c[1] + (c[0] & RELATIVE ? base : 0), 0x24, &v) || refused_reads_store) && to) *to = v;
            va += 16;
        } else if (c[0] == 0x17000003u) {                       /* MI_COPY_MEM_MEM */
            uint32_t *to = through_ppgtt(pml4, c[1] | (uint64_t)c[2] << 32);
            uint64_t at = c[3] | (uint64_t)c[4] << 32;
            unsigned before = faults;
            uint32_t *from = through_ppgtt(pml4, at);
            faults = before;                            /* an address nothing is at leads to the scratch page */
            if (to) *to = from ? *from : 0;
            va += 20;
        } else if (c[0] == 0x05800001u) {                       /* MI_SUSPEND_FLUSH */
            suspended[n] = true;
            va += 4;
        } else if (c[0] == 0x0e800000u) {                       /* MI_FORCE_WAKEUP */
            va += 8;
        } else if (c[0] == 0x01000000u) {                       /* MI_USER_INTERRUPT */
            va += 4;
        } else if (c[0] == 0x18c00101u) {                       /* a chained batch */
            chain_depth++;
            bool ended = run_batch(n, pml4, c[1] | (uint64_t)c[2] << 32);
            chain_depth--;
            if (!ended) return false;
            va += 12;
        } else return false;
    }
    return false;
}

/* What the engine's own commands loaded */
static unsigned aux_invalidations, ctx_loads, client_resets;

static void loaded(int n, uint32_t reg, uint32_t v, bool of_client)
{
    if (reg == 0x4208 || reg == 0x4248) aux_invalidations += v == 1;
    else load_reg(n, reg, v);
    client_resets += reg == 0x2400;
    const struct igd_reg *r;
    for (int copy = 0; copy < 2 && !of_client; copy++)
        for (uint32_t i = 0, n = igd_ctx_regs(copy, &r); i < n; i++)
            ctx_loads += r[i].reg == reg;
}

static void run_context(int n)
{
    runs++;
    if (stick_at_run) reset_stuck = true;
    CHECK(eng[n].mode & EL_DISABLE_LEGACY);
    CHECK(!(eng[n].mi_mode & EL_STOP_RING));
    CHECK(pat[0] == 3 && pat[3] == 0);
    CHECK(through_ggtt(eng[n].hws) != NULL);
    CHECK(!eng[n].sq[2] && !eng[n].sq[3]);
    uint64_t desc = (uint64_t)eng[n].sq[1] << 32 | eng[n].sq[0];
    CHECK((desc & 1) && desc >> 61 == (n ? 3u : 0u));
    uint32_t image = (uint32_t)desc & ~0xfffu;
    uint32_t *state = through_ggtt(image + LRC_STATE_OFFSET);
    if (!state) return;
    /* a context that has never run restores nothing; afterwards it restores what was saved */
    bool saved = state[LRC_STATE_WORDS] == 0x5a7ed;
    /* the register comes from the image, or with restore inhibited stays what the engine last held */
    if (!(state[CTX_CONTEXT_CONTROL] & 1) && !forget_registers) {
        /* an image that ends early restores the general purpose registers and no more (TGL vol. 9's order) */
        bool cut = false;
        for (unsigned i = 0; i < LRC_STATE_WORDS; i++) cut |= state[i] == 0x05000001u;
        for (int i = 0; i < ndata; i++) {
            uint32_t low = data_at[i] & 0xfff;
            if (!unsaved(data_at[i]) && (!cut || (low >= 0x600 && low < 0x680) || low == 0x41c))
                data[n][i] = state[REG_WORD + i];
        }
    }
    CHECK((state[CTX_CONTEXT_CONTROL] & 1) == !saved);
    /* a new context that restores: a copy of the default image, whose ring has not moved yet */
    if (!state[CTX_RING_HEAD] && !(state[CTX_CONTEXT_CONTROL] & 1)) {
        ran_short = state[lrc_end_place(n ? LRC_COPY : LRC_RENDER)] == (BATCH_END | 1);
        ran_control = state[CTX_CONTEXT_CONTROL];
    }
    uint64_t pml4 = (uint64_t)state[CTX_PDP0_UDW] << 32 | state[CTX_PDP0_LDW];
    uint32_t tail = state[CTX_RING_TAIL], head = state[CTX_RING_HEAD], size = (state[CTX_RING_CTL] & ~0xfffu) + 4096;
    CHECK(size == 4096 && tail != head && (state[CTX_RING_CTL] & 1));
    eng[n].mi_mode &= ~EL_MODE_IDLE;
    CHECK(engine->busy(engine->ctx, pml4));
    while (head != tail) {
        uint32_t *c = through_ggtt(state[CTX_RING_START] + head);
        if (!c) return;
        /* As the engine reads it: a command is as long as its header says, whatever was meant */
        uint32_t op = c[0] >> 23, len = 1;
        if (c[0] >> 29 == 3 || op >= 0x10) len = (c[0] & 0xff) + 2;
        if (c[0] >> 29 == 3) {                                      /* PIPE_CONTROL */
            CHECK(len == 6);
            if ((c[1] & (1u << 24)) && (c[1] & (1u << 14)) && !lose_completion) {   /* write to the global GTT */
                uint32_t *to = through_ggtt(c[2]);
                if (to) *to = c[4];
            }
        } else if (op == 0x31) {                                    /* MI_BATCH_BUFFER_START */
            CHECK(len == 3 && (c[0] & (1u << 8)));                  /* from the file's address space */
            if (!run_batch(n, pml4, c[1] | (uint64_t)c[2] << 32)) return;      /* hangs */
        } else if (op == 0x26) {                                    /* MI_FLUSH_DW */
            /* the value is the fourth word: a shorter command carries none, and nothing is written */
            if (len == 4 && (c[0] & (1u << 14)) && (c[1] & 4) && !lose_completion) {
                uint32_t *to = through_ggtt(c[1] & ~7u);
                if (to) *to = c[3];
            }
        } else if (op == 0x0b) {                                    /* MI_SUSPEND_FLUSH off, from the ring */
            suspended[n] = false;
        } else if (op == 0x22) {                                    /* MI_LOAD_REGISTER_IMM */
            for (uint32_t i = 1; i + 1 < len; i += 2) loaded(n, c[i], c[i + 1], len > 1 + 2 * IGD_CTX_REGS);
        } else if (op == 0x24) {                /* MI_STORE_REGISTER_MEM to the global GTT, from the ring */
            CHECK(len == 4 && (c[0] & (1u << 22)));
            uint32_t *to = through_ggtt(c[2]);
            if (to) *to = c[1] == dead_reg ? 0xffffffffu : *data_reg(n, c[1]);
            saves++;
        } else if (op == 0x1c) {                                    /* MI_SEMAPHORE_WAIT on a register */
            CHECK(len == 5);
        } else if (op == 0x1d) {                                    /* MI_FORCE_WAKEUP, the copy engine's only */
            CHECK(n == 1 && len == 2 && c[1] >> 16 == 0x031f && !(c[1] & 0xffff));
        } else CHECK(op == 0x00 || op == 0x02 || op == 0x05 || op == 0x08 || op == 0x0b);   /* one word long */
        head = (head + 4 * len) % size;
    }
    memcpy(state + REG_WORD, data[n], sizeof(data[n]));
    for (unsigned i = 0; i < LRC_STATE_WORDS; i++)          /* the engine writes the batch anew, all of it */
        if (state[i] == 0x05000001u) state[i] = 0;
    uint32_t place = lrc_end_place(n ? LRC_COPY : LRC_RENDER);
    if (saved_image == SAVED_GARBAGE) state[place] = 0xffffffffu;
    if (saved_image == SAVED_SHORT) state[place] = BATCH_END | 1;
    state[SAVED_END] = saved_image == SAVED_NO_END ? 0 : BATCH_END | 1;
    state[CTX_RING_HEAD] = head;
    state[CTX_CONTEXT_CONTROL] = 0x8;                               /* as saved: no mask bits */
    state[LRC_STATE_WORDS] = 0x5a7ed;
    eng[n].head = eng[n].tail = head;
    eng[n].mi_mode |= EL_MODE_IDLE;
}

static uint64_t *gtt_entry(uint32_t i)
{
    static uint64_t none;
    none = 0;
    return i < TABLE ? &table[i] : &none;
}

/* The clock registers: the request and the control are in the GT domain and read 0 while it sleeps */
#define CAP         0x0007161au             /* RPn 350, RP1 1100, RP0 1300 MHz */
static uint32_t rp_cap, rp_status, rp_request, rp_control, rp_limits, rc_control, gt_core, rc6_time, sa_status;
static unsigned rp_request_writes, rp_control_writes, timers;
static uint32_t timer_us;
static void m_timer(void *ctx, uint32_t us) { timers++, timer_us = us; }

static uint32_t m_rd(void *ctx, uint32_t reg)
{
    if (reg == EL_RP_STATE_CAP) return rp_cap;
    if (reg == EL_RPSTAT1) return rp_status;
    if (reg == EL_PERF_LIMIT_REASONS) return rp_limits;
    if (reg == EL_GT_CORE_STATUS) return gt_core;
    if (reg == EL_GT_RC6_TIME) return rc6_time;
    if (reg == EL_SA_PERF_STATUS) return sa_status;
    if (reg == EL_RC_CONTROL) return fw_gt & EL_FW_KERNEL ? rc_control : 0;
    if (reg == EL_RPNSWREQ) return fw_gt & EL_FW_KERNEL ? rp_request : 0;
    if (reg == EL_RP_CONTROL) return fw_gt & EL_FW_KERNEL ? rp_control : 0;
    if (reg == EL_FW_ACK_RENDER) return fw_render;
    if (reg == EL_FW_ACK_GT) return fw_gt;
    if (reg >= EL_GGTT_OFFSET) {
        uint64_t e = *gtt_entry((reg - EL_GGTT_OFFSET) / 8);
        return reg & 4 ? (uint32_t)(e >> 32) : (uint32_t)e;
    }
    if (reg == EL_GDRST) return gdrst;
    if (reg == IGD_PWR_WELL_CTL2) return IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_A);
    if (reg == IGD_PWR_WELL_CTL1) return 0;
    if (reg == IGD_PLANE_CTL_N(0, 0)) return plane_ctl;
    if (reg == IGD_PLANE_SURFLIVE_N(0, 0)) return plane_live;
    if (reg == IGD_PLANE_STRIDE_N(0, 0)) return plane_stride;
    if (reg == IGD_PLANE_SIZE_N(0, 0)) return plane_size;
    if (reg == IGD_CUR_SURFLIVE(0)) return cur_live;
    if (reg == EL_FW_ACK_VDBOX) return fw_media[0];
    if (reg == EL_FW_ACK_VEBOX) return fw_media[1];
    if (reg >= EL_FENCE_LO(0) && reg < EL_FENCE_LO(EL_FENCES)) return fences[(reg - EL_FENCE_LO(0)) / 8][reg / 4 & 1];
    for (int n = 0; n < 2; n++) {
        uint32_t base = n ? EL_VECS_BASE : EL_VCS_BASE;
        if (reg < base || reg >= base + 0x1000) continue;
        CHECK(fw_media[n] & EL_FW_KERNEL);
        switch (reg - base) {
        case EL_CTL:        return media[n].ctl;
        case EL_HEAD:       return media[n].head;
        case EL_TAIL:       return media[n].tail;
        case EL_HWS_PGA:    return media[n].hws;
        case EL_START:      return media[n].start;
        case EL_CCID:       return media[n].ccid;
        }
    }
    for (int n = 0; n < 2; n++) {
        uint32_t base = n ? EL_BCS_BASE : EL_RCS_BASE;
        if (reg == base + EL_CCID) return ccid[n];
        if (reg == base + EL_START) return ring_start[n];
    }
    if (reg == IGD_PLANE_SURF_N(0, 0)) return plane_surf;
    if (reg == IGD_CUR_CTL(0)) return cur_ctl;
    if (reg == IGD_CUR_BASE(0)) return cur_base;
    for (int n = 0; n < IGD_NUM_PLANES; n++)
        if (reg == (uint32_t)IGD_PLANE_CTL_N(0, n)) return 0;
    if (reg == EL_RING_FAULT) return ring_fault;
    if (reg == EL_SC_INSTDONE || reg == EL_SAMPLER_INSTDONE || reg == EL_ROW_INSTDONE ||
        reg == EL_FAULT_TLB_DATA0 || reg == EL_FAULT_TLB_DATA1 || reg == EL_AUX_ERR || reg == EL_GAM_DONE)
        return 0;
    for (uint32_t i = 0; i < 4; i++)
        if (reg == EL_PAT(i)) return pat[i];
    if (leaky_at(reg)) return *leaky_at(reg);
    if (reg == 0x7010 || reg == 0x7018 || reg == 0x7304) return *data_reg(0, reg);
    if (reg == 0xa2a0 || reg == 0x190030 || reg == 0x2244) return 0;
    target_looks += reg == 0x18590;
    if (reg >= 0x18000 && reg < 0x19000) {
        CHECK(awake(0));
        return deny_hides && denied(0, reg, -1) ? 0 : *data_reg(0, reg);
    }
    if (reg == EL_RCS_BASE + EL_NOPID || reg == EL_BCS_BASE + EL_NOPID) return 0;
    for (int i = 0; i < IGD_GT_REGS; i++)
        if (reg == igd_gt_regs()[i].reg)
            return late == LATE_SLOT && target_looks >= 2 && i == IGD_NONPRIV_FIRST(0) + 4 ? 0x2094 : gt_val[i];
    if (reg == EL_RCS_BASE + EL_TIMESTAMP) return 0x1234;
    if (reg == EL_RCS_BASE + EL_TIMESTAMP + 4) return 7;
    if (reg == EL_TLB_INV_RENDER || reg == EL_TLB_INV_COPY) return tlb_stuck;
    for (int n = 0; n < 2; n++) {
        uint32_t base = n ? EL_BCS_BASE : EL_RCS_BASE;
        if (reg < base || reg >= base + 0x1000) continue;
        CHECK(awake(n));
        switch (reg - base) {
        case EL_MI_MODE:    return eng[n].mi_mode;
        case EL_MODE:       return eng[n].mode;
        case EL_HWS_PGA:    return eng[n].hws;
        case EL_RESET_CTL:  return eng[n].reset_ctl;
        case EL_CTL:        return eng[n].ctl;
        case EL_HEAD:       return eng[n].head;
        case EL_TAIL:       return eng[n].tail;
        case EL_EIR:        if (others_at && !--others_at) ex.seqno++;
                            return eir[n];
        case EL_EMR:        if (unsent_at && !--unsent_at) ex.stopping = true;
                            return emr[n];
        case EL_ACTHD:      return head_moves ? ++acthd : 0;
        case EL_START: case EL_ACTHD_UDW: case EL_IPEIR: case EL_IPEHR:
        case EL_EXECLIST_STATUS: case EL_EXECLIST_STATUS + 4:
        case EL_BBADDR: case EL_BBADDR_UDW: case EL_DMA_FADD: case EL_INSTDONE: case EL_INSTPS:
                            return 0;
        }
    }
    bad++;
    return 0;
}

static void masked(uint32_t *r, uint32_t v)
{
    uint32_t mask = v >> 16;
    *r = (*r & ~mask) | (v & mask);
}

static void m_wr(void *ctx, uint32_t reg, uint32_t v)
{
    nwrites++;
    if (reg == EL_FW_REQ_RENDER || reg == EL_FW_REQ_GT) {
        if (!never_awake) masked(reg == EL_FW_REQ_GT ? &fw_gt : &fw_render, v);
        return;
    }
    if (reg == EL_FW_REQ_VDBOX || reg == EL_FW_REQ_VEBOX) {
        if (!media_asleep) masked(&fw_media[reg == EL_FW_REQ_VEBOX], v);
        return;
    }
    CHECK(awake(0) && awake(1));                    /* everything else happens with both domains awake */
    if (reg >= EL_GGTT_OFFSET) {
        uint32_t i = (reg - EL_GGTT_OFFSET) / 8;
        if (!ex.ggtt || i < ex.ggtt - EL_GGTT_GUARD || i >= ex.ggtt + EL_GGTT_PAGES + EL_GGTT_GUARD) { bad++; return; }
        if (gtt_deaf || (i == deaf_entry && (!deaf_after_cover || (table[i] & 1)))) return;
        uint64_t *e = gtt_entry(i);
        if (i == sticky_entry && (*e & 1)) return;
        ggtt_writes++;
        if (reg & 4) *e = (*e & 0xffffffffull) | (uint64_t)v << 32;
        else *e = (*e & ~0xffffffffull) | v;
        return;
    }
    for (uint32_t i = 0; i < 4; i++)
        if (reg == EL_PAT(i)) { pat[i] = v; return; }
    if (reg == EL_GGTT_FLUSH) { ggtt_flushes++; return; }
    if (reg == EL_RPNSWREQ) { rp_request = v; rp_request_writes++; return; }
    if (reg == EL_RP_CONTROL) { rp_control = v; rp_control_writes++; return; }
    if (reg == 0x7014) { masked(&leaky[0], v); return; }
    if (reg == EL_RCS_BASE + EL_NOPID || reg == EL_BCS_BASE + EL_NOPID) *data_reg(0, reg) = v;
    if (leaky_at(reg)) { *leaky_at(reg) = v; return; }
    if (reg == EL_RCS_BASE + EL_NOPID || reg == EL_BCS_BASE + EL_NOPID) return;
    for (int i = 0; i < IGD_GT_REGS; i++)
        if (reg == igd_gt_regs()[i].reg) {
            if (igd_gt_regs()[i].kind == IGD_REG_MASKED) masked(&gt_val[i], v);
            else gt_val[i] = v;
            return;
        }
    if (reg == EL_TLB_INV_RENDER || reg == EL_TLB_INV_COPY) { tlb_invalidations++; return; }
    if (reg == EL_GDRST) {
        if (reset_stuck) { gdrst = v; return; }
        int n = v == EL_GRDOM_COPY;
        CHECK(v == EL_GRDOM_RENDER || v == EL_GRDOM_COPY);
        resets++;
        memset(&eng[n], 0, sizeof(eng[n]));
        eng[n].mi_mode = reset_lies || no_idle_bit ? EL_STOP_RING : EL_MODE_IDLE | EL_STOP_RING;
        if (reset_lies) eng[n].head = 16;           /* short of its tail */
        return;
    }
    for (int n = 0; n < 2; n++) {
        uint32_t off = reg - (n ? EL_BCS_BASE : EL_RCS_BASE);
        switch (off) {
        case EL_MI_MODE:    masked(&eng[n].mi_mode, v); return;
        case EL_MODE:       masked(&eng[n].mode, v); return;
        case EL_HWS_PGA:    eng[n].hws = v; return;
        case EL_EIR:        eir[n] &= ~v; return;
        case EL_EMR:        emr[n] = v; return;
        case EL_RESET_CTL:
            masked(&eng[n].reset_ctl, v);
            if (eng[n].reset_ctl & EL_RESET_REQUEST) eng[n].reset_ctl |= EL_RESET_READY;
            else eng[n].reset_ctl &= ~EL_RESET_READY;
            return;
        case EL_SQ: case EL_SQ + 4: case EL_SQ + 8: case EL_SQ + 12:
            eng[n].sq[(off - EL_SQ) / 4] = v;
            return;
        case EL_CONTROL:    CHECK(v == EL_LOAD); run_context(n); return;
        }
    }
    bad++;
}

static bool vtd_off = true;
static uint64_t m_time(void *ctx) { return now += 3; }
static void m_delay(void *ctx, uint32_t us) { now += us; }
static void m_sleep(void *ctx, uint32_t ms) { now += ms * 1000ull; }
static bool m_direct(void *ctx) { return vtd_off; }
static bool m_powered(void *ctx) { return !unpowered; }
static bool m_root(void *ctx) { return !not_root; }
static void m_lock(void *ctx) { depth++; }
static void m_unlock(void *ctx) { CHECK(depth > 0); depth--; }
/* as the timer task sees the lock: not to be had while anybody holds it */
static bool m_try_lock(void *ctx) { if (depth) return false; depth++; return true; }
static void m_log(void *ctx, const char *what, uint32_t value)
{
    if (strstr(what, "BUG")) refused_logs++;
    if (strstr(what, "the screen is not inside")) screen_refusals++;
    if (strstr(what, "FALLBACK: no ")) image_fallbacks++;
    else if (strstr(what, "the end command is at the place")) image_short++;
    else if (!strncmp(what, "default image", 13)) {
        image_lines++;
        if (strstr(what, "end command")) snprintf(image_line, sizeof(image_line), "%s", what);
    }
    if (what[0] == ' ') reports++;
    if (strstr(what, "sequence number expected")) reported_seqno[0] = value;
    if (strstr(what, "sequence number in the status page")) reported_seqno[1] = value;
}
static void m_entry(void *ctx, uint32_t index, uint64_t value) { entries_logged++; }
static bool m_screen_range(void *ctx, int which, uint32_t *from, uint32_t *to)
{
    *from = which ? cursor_from : screen_from, *to = which ? cursor_to : screen_to;
    return *to != *from;
}
static const struct igd_hw hw = { NULL, m_rd, m_wr, m_time, m_delay, m_sleep, m_direct, m_powered, m_root,
                                  m_lock, m_unlock, m_try_lock, m_log, m_entry, NULL,
                                  m_screen_range, TABLE, RAM_TOP, NULL };

/* ---- the core ---- */

struct gpu_fence { int signals; bool ok; };
void gpu_fence_signal(struct gpu_fence *f, bool ok)
{
    CHECK(depth == 0);                              /* it may free buffers, which comes back to the engine */
    f->signals++;
    f->ok = ok;
}

/* ---- a program ---- */

#define BATCH_VA    0x100000ull
#define TARGET_VA   0x200000ull

struct program {
    struct ppgtt vm;
    void *page[2];                                  /* batch, target */
};

static void program_start(struct program *p)
{
    CHECK(ppgtt_init(&p->vm, &machine) == 0);
    for (int i = 0; i < 2; i++) p->page[i] = m_page(NULL);
    CHECK(ppgtt_bind(&p->vm, BATCH_VA, &p->page[0], 1, PPGTT_WB) == 0);
    CHECK(ppgtt_bind(&p->vm, TARGET_VA, &p->page[1], 1, PPGTT_WB) == 0);
}

static void program_end(struct program *p)
{
    engine->release(engine->ctx, p, IGD_ALL_CONTEXTS);
    ppgtt_destroy(&p->vm);
    for (int i = 0; i < 2; i++) m_page_free(NULL, p->page[i]);
}

static void write_batch(struct program *p, uint32_t value)
{
    uint32_t *b = p->page[0];
    b[0] = BATCH_STORE, b[1] = TARGET_VA, b[2] = 0, b[3] = value, b[4] = BATCH_END;
}

/* Submit and, as execbuf.c does, finish. 0 or submit's error. */
static int go(struct program *p, uint32_t context, uint8_t class, struct gpu_fence *f)
{
    /* every EL_OWNER_SLOTS contexts stand for another program */
    struct igd_job j = { p, context, class, ppgtt_root_phys(&p->vm), BATCH_VA, 1 + context / EL_OWNER_SLOTS, false };
    *f = (struct gpu_fence){ 0 };
    int err = engine->submit(engine->ctx, &j, f);
    if (!err) engine->finish(engine->ctx);
    CHECK(depth == 0 && f->signals == !err);
    CHECK(!(fw_render & EL_FW_KERNEL) && !(fw_gt & EL_FW_KERNEL));
    CHECK(!engine->busy(engine->ctx, ppgtt_root_phys(&p->vm)));
    return err;
}

#define RENDER I915_ENGINE_CLASS_RENDER
#define COPY   I915_ENGINE_CLASS_COPY

static void reset_mock(void)
{
    memset(eng, 0, sizeof(eng));
    eng[0].mi_mode = eng[1].mi_mode = EL_MODE_IDLE;
    memset(table, 0, sizeof(table));
    ggtt_writes = entries_logged = 0;
    plane_ctl = IGD_PLANE_ENABLE;                       /* 1920x1080, linear, at the start of the block */
    plane_surf = plane_live = cur_ctl = cur_base = cur_live = 0;
    screen_from = screen_to = cursor_from = cursor_to = 0;
    screen_refusals = 0;
    plane_stride = 120, plane_size = 1079u << 16 | 1919;
    for (uint32_t i = 0; i < BLOCK; i++) table[i] = FIRMWARE + (uint64_t)i * RENDER_PAGE;
    memset(media, 0, sizeof(media)), memset(fences, 0, sizeof(fences)), memset(fw_media, 0, sizeof(fw_media));
    memset(ccid, 0, sizeof(ccid)), memset(ring_start, 0, sizeof(ring_start));
    media_asleep = false;
    memset(pat, 0, sizeof(pat));
    memset(gt_val, 0, sizeof(gt_val));
    aux_invalidations = ctx_loads = 0;
    fw_render = fw_gt = gdrst = 0;
    let_registers = let_ggtt = false;
    violations = gpr0[0] = gpr0[1] = eir[0] = eir[1] = 0;
    emr[0] = emr[1] = ~0u;
    nwrites = bad = faults = runs = resets = tlb_invalidations = refused_logs = 0;
    never_awake = reset_stuck = gtt_deaf = unpowered = lose_completion = false;
    reports = 0;
    deaf_entry = sticky_entry = 0;
    deaf_after_cover = false;
    vtd_off = true;
    memset(&ex, 0, sizeof(ex));
    engine = igd_execlists_init(&ex, &hw, &machine);
    ex.no_default = true;                               /* the tests of the default image switch it on */
    saved_image = SAVED_NORMAL;
    not_root = ran_short = false;
    image_lines = image_fallbacks = image_short = ran_control = 0;
    memset(leaky, 0, sizeof(leaky));
    memset(data, 0, sizeof(data));
    memset(shared, 0, sizeof(shared));
    ndata = 0;
    dead_reg = 0, saves = 0;
    suspended[0] = suspended[1] = forget_registers = stick_at_run = reset_lies = head_moves = no_idle_bit = false;
    ring_fault = 0;
    tlb_stuck = false;
    rp_cap = CAP;
    rp_status = rp_request = rp_control = rp_limits = rc_control = gt_core = rc6_time = sa_status = 0;
    rp_request_writes = rp_control_writes = timers = timer_us = 0;
}

/* The status pages stay for as long as the machine runs */
static void end_mock(void)
{
    if (ex.scratch) m_page_free(NULL, ex.scratch);
    for (int d = 0; d < 2; d++)
        for (int i = 0; i < EL_IMAGE_PAGES; i++)
            if (ex.defaults[d][i]) m_page_free(NULL, ex.defaults[d][i]);
    for (int i = 0; i < EL_HWSP_PAGES; i++)
        if (ex.hwsp[i]) m_page_free(NULL, ex.hwsp[i]);
    CHECK(!bad && !refused_logs && live_pages == 0);
}

/* Entries above the block that map a page of ours other than the scratch page */
static unsigned entries_mapped(void)
{
    uint64_t scratch = ex.scratch ? m_phys(NULL, ex.scratch) : 0;
    unsigned n = 0;
    for (unsigned i = BLOCK; i < TABLE; i++) n += (table[i] & 1) && (table[i] & ~0xfffull) != scratch;
    return n;
}

static void test_run(void)
{
    SECTION("nothing is touched before the first batch; then batches run on both engines");
    reset_mock();
    struct program a, b;
    program_start(&a);
    program_start(&b);
    igd_execlists_invalidate(&ex, ppgtt_root_phys(&a.vm));
    engine->release(engine->ctx, &a, 0);
    CHECK(!nwrites);

    struct gpu_fence f;
    write_batch(&a, 0x1234);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    CHECK(*(uint32_t *)a.page[1] == 0x1234 && runs == 1 && resets == 4 && !faults);
    write_batch(&a, 0x5678);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 0x5678);
    CHECK(resets == 4);                             /* the engines are taken over once */
    write_batch(&b, 7);
    CHECK(go(&b, 0, COPY, &f) == 0 && f.ok && *(uint32_t *)b.page[1] == 7);
    CHECK(*(uint32_t *)a.page[1] == 0x5678);
    CHECK(entries_mapped() == EL_HWSP_PAGES + 2 * EL_SLOT_PAGES);

    for (uint32_t i = 0; i < 100; i++) {            /* the ring goes round, three times */
        write_batch(&a, i);
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == i);
    }
    CHECK(!faults);

    CHECK(!reports);                                /* nothing to report of jobs that finish */
    struct program c;
    program_start(&c);
    unsigned writes = nwrites;
    igd_execlists_invalidate(&ex, ppgtt_root_phys(&c.vm));     /* it has never run: nothing to forget */
    CHECK(nwrites == writes && !tlb_invalidations && !igd_execlists_has_image(&ex, &c, IGD_ALL_CONTEXTS));
    CHECK(igd_execlists_has_image(&ex, &a, 0) && !igd_execlists_has_image(&ex, &a, 1));
    igd_execlists_invalidate(&ex, ppgtt_root_phys(&a.vm));
    CHECK(tlb_invalidations == 2);
    program_end(&c);
    program_end(&a);
    program_end(&b);
    CHECK(entries_mapped() == EL_HWSP_PAGES);
    CHECK(!igd_execlists_lost(&ex));
    end_mock();
}

static void test_stop(void)
{
    SECTION("stop: the engines, the PAT and the global GTT as they were; then they are taken over again");
    reset_mock();
    pat[0] = 7, pat[3] = 5;
    eng[0].hws = 0x1000, eng[1].mi_mode |= EL_STOP_RING;
    struct program a;
    program_start(&a);
    write_batch(&a, 3);
    struct gpu_fence f;
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    unsigned writes = nwrites;
    igd_execlists_stop(&ex);                        /* a context still has its image */
    CHECK(nwrites == writes);
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    igd_execlists_stop(&ex);
    CHECK(entries_mapped() == 0 && pat[0] == 7 && pat[3] == 5);
    CHECK(eng[0].hws == 0x1000 && !(eng[0].mode & EL_DISABLE_LEGACY) && !(eng[0].mi_mode & EL_STOP_RING));
    CHECK(eng[1].mi_mode & EL_STOP_RING);
    CHECK(!(fw_render & EL_FW_KERNEL) && !(fw_gt & EL_FW_KERNEL));
    eng[0].hws = eng[1].hws = 0, eng[1].mi_mode = EL_MODE_IDLE;
    write_batch(&a, 4);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 4);
    program_end(&a);
    igd_execlists_stop(&ex);
    end_mock();
}

static void test_normal(void)
{
    SECTION("normal mode: taken once, kept between files, given back by the last one, taken again");
    reset_mock();
    ex.give_back = true;
    pat[0] = 7;
    struct program a, b;
    program_start(&a);
    program_start(&b);
    write_batch(&a, 1);
    write_batch(&b, 2);
    struct gpu_fence f;
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && go(&b, 0, RENDER, &f) == 0 && f.ok);
    CHECK(resets == 4 && ex.jobs == 2);
    for (uint32_t i = 0; i < 20; i++) CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    CHECK(resets == 4 && ex.jobs == 22);                /* no take-over or restore between batches */
    engine->release(engine->ctx, &a, 0);                /* one context: the engines stay */
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS); /* a file closes, another still has a context */
    CHECK(!igd_execlists_at_rest(&ex) && pat[0] != 7);
    engine->release(engine->ctx, &b, IGD_ALL_CONTEXTS);
    CHECK(igd_execlists_at_rest(&ex) && !entries_mapped() && pat[0] == 7);
    CHECK(!(fw_render & EL_FW_KERNEL) && !(fw_gt & EL_FW_KERNEL));
    unsigned writes = nwrites;
    engine->release(engine->ctx, &b, IGD_ALL_CONTEXTS); /* nothing is taken: nothing is written */
    CHECK(nwrites == writes);
    write_batch(&a, 9);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 9 && ex.jobs == 1);
    program_end(&a);
    program_end(&b);
    CHECK(igd_execlists_at_rest(&ex));
    end_mock();
}

static uint32_t said_open, said_blocked, said_eir;
static void priv_said(void *ctx, const char *what, uint32_t value)
{
    said_open += !strncmp(what, "OPEN", 4);
    said_blocked += !strncmp(what, "BLOCKED", 7);
    if (!strncmp(what, "EIR", 3)) said_eir = value;
}

static void test_privilege(void)
{
    static const uint8_t classes[] = { RENDER, COPY };
    for (int broken = 0; broken < 3; broken++)
        for (int c = 0; c < 2; c++) {
            SECTION(broken == 0 ? "permission test: a chip that blocks" : broken == 1
                    ? "permission test: a chip that lets register loads through"
                    : "permission test: a chip that lets global GTT stores through");
            reset_mock();
            ex.give_back = true;
            let_registers = broken == 1, let_ggtt = broken == 2;
            said_open = said_blocked = said_eir = 0;
            int r = igd_priv_test(&ex, engine, &machine, classes[c], priv_said, NULL);
            CHECK(r == (broken ? PRIV_OPEN : PRIV_BLOCKED));
            CHECK(said_blocked == !broken && said_open == !!broken);
            CHECK(violations == (broken ? 2 : 4));
            if (!broken) CHECK(said_eir & 4);
            CHECK(eir[c] == 0 && emr[c] == ~0u);            /* as before */
            CHECK(igd_execlists_at_rest(&ex) && !faults);
            end_mock();
        }
    SECTION("permission test: batches do not run: inconclusive");
    reset_mock();
    ex.give_back = true;
    lose_completion = true;
    CHECK(igd_priv_test(&ex, engine, &machine, RENDER, priv_said, NULL) < 0);
    lose_completion = false;
    CHECK(igd_execlists_at_rest(&ex));
    end_mock();
}

/* The value the mock holds for a register of gt.h */
static uint32_t gt_value(uint32_t reg)
{
    for (int i = 0; i < IGD_GT_REGS; i++)
        if (igd_gt_regs()[i].reg == reg) return gt_val[i];
    CHECK(0);
    return 0;
}

static void test_gt(void)
{
    SECTION("workarounds, MOCS and the batch whitelist are set before a batch and put back by stop");
    const struct igd_reg *r = igd_gt_regs();
    for (int i = 0; i < IGD_GT_REGS; i++)
        for (int k = 0; k < i; k++) CHECK(r[i].reg != r[k].reg);
    reset_mock();
    for (int i = 0; i < IGD_GT_REGS; i++) gt_val[i] = 0x80;     /* what the firmware left */
    struct program a;
    program_start(&a);
    write_batch(&a, 3);
    struct gpu_fence f;
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    /* entry 3 is uncached, 2 write-back, 0 the same as 1; two L3 entries to a word */
    CHECK(gt_value(0x4000 + 4 * 3) == 0x5 && gt_value(0x4000 + 4 * 2) == 0x37);
    CHECK(gt_value(0x4000) == 0 && gt_value(0x4004) == 0);
    CHECK(gt_value(0xb020) == 0x00100010 && gt_value(0xb024) == 0x00100030);
    CHECK(gt_value(0x24d0) == (0x2348 | 1u << 28 | 1) && gt_value(0x24d0 + 4 * 11) == 0x2094);
    CHECK(gt_value(0x224d0) == (0x223a8 | 1u << 28));
    CHECK(gt_value(0x20a0) == 0x80080 && gt_value(0x20ec) == 0x82 && gt_value(0x20c4) == 0x0386 - 0x80);
    CHECK(aux_invalidations == 1 && ctx_loads == 5);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    CHECK(aux_invalidations == 2 && ctx_loads == 5);            /* the context keeps them */
    uint64_t t = 0;
    CHECK(engine->timestamp(engine->ctx, false, &t) == 0 && t == 0x700001234ull);
    CHECK(!(fw_render & EL_FW_KERNEL));
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    igd_execlists_stop(&ex);
    CHECK(gt_value(0x4000 + 4 * 3) == 0x80 && gt_value(0x20a0) == 0x80 && gt_value(0x20ec) == 0x80);
    CHECK(engine->timestamp(engine->ctx, false, &t) == -C3_ENODEV);    /* asking takes nothing over */
    program_end(&a);
    end_mock();
}

static void test_contexts(void)
{
    SECTION("contexts: a limited number, given back when they go");
    reset_mock();
    struct program a;
    program_start(&a);
    write_batch(&a, 1);
    struct gpu_fence f;
    for (uint32_t i = 0; i < EL_SLOTS; i++) CHECK(go(&a, i, RENDER, &f) == 0);
    CHECK(go(&a, EL_SLOTS, RENDER, &f) == -C3_ENOMEM);
    CHECK(go(&a, 0, COPY, &f) == -C3_ENOMEM);       /* each engine of a context has its own image */
    int before = live_pages;
    engine->release(engine->ctx, &a, 3);
    CHECK(live_pages == before - EL_SLOT_PAGES);
    CHECK(go(&a, EL_SLOTS, RENDER, &f) == 0);
    program_end(&a);
    CHECK(entries_mapped() == EL_HWSP_PAGES && !faults);

    SECTION("contexts: no memory for an image leaves nothing behind");
    program_start(&a);
    write_batch(&a, 1);
    before = live_pages;
    fail_after = 5;
    CHECK(go(&a, 0, RENDER, &f) == -C3_ENOMEM && live_pages == before);
    fail_after = -1;
    CHECK(go(&a, 0, RENDER, &f) == 0);
    program_end(&a);
    end_mock();
}

static void test_owner_slots(void)
{
    SECTION("contexts: one program has a few images, the others keep the rest");
    reset_mock();
    struct program a, b;
    program_start(&a);
    program_start(&b);
    write_batch(&a, 1);
    write_batch(&b, 2);
    struct gpu_fence f;
    for (uint32_t i = 0; i < EL_OWNER_SLOTS; i++) {
        struct igd_job j = { &a, i, RENDER, ppgtt_root_phys(&a.vm), BATCH_VA, 9, false };
        f = (struct gpu_fence){ 0 };
        CHECK(engine->submit(engine->ctx, &j, &f) == 0);
        engine->finish(engine->ctx);
    }
    struct igd_job more = { &a, 100, RENDER, ppgtt_root_phys(&a.vm), BATCH_VA, 9, false };
    CHECK(engine->submit(engine->ctx, &more, &f) == -C3_ENOMEM);
    struct igd_job other = { &b, 0, RENDER, ppgtt_root_phys(&b.vm), BATCH_VA, 10, false };
    f = (struct gpu_fence){ 0 };
    CHECK(engine->submit(engine->ctx, &other, &f) == 0);
    engine->finish(engine->ctx);
    CHECK(f.ok && !faults);
    program_end(&a);
    program_end(&b);
    end_mock();
}

static unsigned said_pass, said_direct, said_inferred, said_copy_inferred, said_unshown, said_other, said_unsent;
static void test_said(void *ctx, const char *what, uint32_t value)
{
    said_direct += !strncmp(what, "direct:", 7);
    said_inferred += !strncmp(what, "inferred:", 9);
    said_copy_inferred += !strncmp(what, "inferred (copy engine):", 23);
    said_unshown += !strncmp(what, "not shown", 9);
    said_other += strstr(what, "another program's batch") != NULL;
    said_unsent += strstr(what, "could not be submitted") != NULL;
    said_pass += !strncmp(what, "PASS", 4); if (getenv("SAID")) printf("    said: %s 0x%x\n", what, value); }

static void test_hang_on_machine(void)
{
    static const uint8_t classes[] = { RENDER, COPY };
    for (int c = 0; c < 2; c++) {
        SECTION("the hang test of a machine: passes when resets work");
        reset_mock();
        ex.give_back = true;
        ex.no_default = false;
        said_pass = 0;
        struct gputest t = { &ex, engine, &machine, test_said, NULL };
        CHECK(igd_hang_test(&t, classes[c]) == GPUTEST_PASS && said_pass == 1);
        CHECK(igd_execlists_at_rest(&ex));
        end_mock();
    }
}

static void test_default(void)
{
    SECTION("a new context starts from the default state: nobody's registers reach it");
    for (int off = 0; off < 2; off++) {
        reset_mock();
        ex.no_default = off;
        struct program a, b;
        program_start(&a);
        program_start(&b);
        uint32_t *w = a.page[0];                        /* a loads the register */
        w[0] = 0x11000001u, w[1] = EL_RCS_BASE + 0x600, w[2] = 0x1234, w[3] = BATCH_END;
        uint32_t *r = b.page[0];                        /* b reads it */
        r[0] = 0x12000002u, r[1] = EL_RCS_BASE + 0x600, r[2] = TARGET_VA, r[3] = 0, r[4] = BATCH_END;
        struct gpu_fence f;
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
        CHECK(go(&b, 0, RENDER, &f) == 0 && f.ok);
        CHECK(*(uint32_t *)b.page[1] == (off ? 0x1234u : 0u));
        CHECK(ex.have_default[0] == !off);
        CHECK(go(&a, 0, COPY, &f) == 0 || !off);
        leaky[0] = 0x0002, leaky[1] = 0x77;             /* what a batch might leave where no context saves it */
        CHECK(go(&b, 0, RENDER, &f) == 0 && leaky[0] == 0 && leaky[1] == 0);
        program_end(&a);
        program_end(&b);
        end_mock();
    }
}

static void test_default_check(void)
{
    SECTION("the default image: what stands where a short image ends is logged once per engine");
    CHECK(lrc_end_place(LRC_RENDER) == 0xb9 && lrc_end_place(LRC_COPY) == 0x34);
    struct program a;
    struct gpu_fence f;
    reset_mock();
    ex.no_default = false;
    program_start(&a);
    *(uint32_t *)a.page[0] = BATCH_END;
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && ex.have_default[0] && !ex.short_default[0] && !ran_short);
    CHECK(image_lines == 2 && !image_fallbacks && !image_short);
    CHECK(strstr(image_line, "render: place 0x000000b9, end command at 0x000003e8, image bytes 0x00016000"));
    CHECK(go(&a, 0, COPY, &f) == 0 && f.ok && image_lines == 4);
    CHECK(strstr(image_line, "copy: place 0x00000034, end command at 0x000003e8"));
    uint32_t control = ran_control;
    not_root = true;                                /* a whole image keeps programs apart: anyone may submit */
    CHECK(go(&a, 1, RENDER, &f) == 0 && f.ok);
    not_root = false;
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    igd_execlists_stop(&ex);                        /* the next take-over records them again, without the lines */
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && image_lines == 4);
    program_end(&a);
    end_mock();

    static const int broken[] = { SAVED_NO_END, SAVED_GARBAGE };
    for (int k = 0; k < 2; k++) {
        SECTION(k ? "the default image: no command at the place, contexts load the first part, root only"
                  : "the default image: no end command, contexts load the first part, root only");
        reset_mock();
        ex.no_default = false;
        saved_image = broken[k];
        program_start(&a);
        *(uint32_t *)a.page[0] = BATCH_END;
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
        /* what the engine was given is what it was before images were restored whole */
        CHECK(ran_short && ran_control == control);
        CHECK(ex.short_default[0] && ex.have_default[0] && !ex.short_default[1]);
        CHECK(image_lines == 2 && image_fallbacks == 1 && runs == 3);
        not_root = true;
        CHECK(go(&a, 0, RENDER, &f) == -C3_EPERM && !f.signals && depth == 0 && runs == 3);
        saved_image = SAVED_NORMAL;                 /* the other engine has its own image */
        CHECK(go(&a, 0, COPY, &f) == 0 && f.ok && !ex.short_default[1] && !ran_short);
        engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
        igd_execlists_stop(&ex);                    /* the choice stays, whatever a later image looks like */
        CHECK(go(&a, 0, RENDER, &f) == -C3_EPERM);
        not_root = false;
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && ran_short && ex.short_default[0] && image_fallbacks == 1);
        program_end(&a);
        end_mock();
    }

    SECTION("the default image: an end command at the place is said, and nothing else changes");
    reset_mock();
    ex.no_default = false;
    saved_image = SAVED_SHORT;
    not_root = true;
    program_start(&a);
    *(uint32_t *)a.page[0] = BATCH_END;
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && ran_short);
    CHECK(!ex.short_default[0] && image_short == 1 && !image_fallbacks && image_lines == 2);
    program_end(&a);
    end_mock();
}

/* Commands of a test's own batch: load one register, or store one to the target page */
static void batch_write(struct program *p, uint32_t reg, uint32_t v)
{
    uint32_t *w = p->page[0];
    w[0] = 0x11000001u, w[1] = reg, w[2] = v, w[3] = BATCH_END;
}

static uint32_t batch_read(struct program *p, uint32_t reg)
{
    uint32_t *w = p->page[0];
    w[0] = 0x12000002u, w[1] = reg, w[2] = TARGET_VA, w[3] = 0, w[4] = BATCH_END;
    struct gpu_fence f;
    CHECK(go(p, 0, RENDER, &f) == 0 && f.ok);
    return *(uint32_t *)p->page[1];
}

static void test_client_switch(void)
{
    SECTION("registers no context saves: loaded on a change of client only, the chicken bits as found");
    reset_mock();
    *data_reg(0, 0x7010) = 0x40;                        /* what the machine held */
    struct program a, b;
    program_start(&a);
    program_start(&b);
    struct gpu_fence f;
    client_resets = 0;
    batch_write(&a, 0x7010, 0x40004000);                /* a sets bit 14 */
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    unsigned first = client_resets;                     /* with the request that records the default state */
    CHECK(*data_reg(0, 0x7010) == 0x4040 && first >= 1);
    CHECK(batch_read(&a, 0x7010) == 0x4040 && client_resets == first);         /* its own stays */
    CHECK(go(&a, 1, RENDER, &f) == 0 && client_resets == first);               /* another context of its file */
    CHECK(go(&a, 0, COPY, &f) == 0 && client_resets == first);                 /* the other engine says nothing */
    CHECK(batch_read(&b, 0x7010) == 0x40 && client_resets == first + 1);
    CHECK((*data_reg(0, 0x7018) & 0xffff) == 1u << 13 && (*data_reg(0, 0x7304) & 0xffff) == 1u << 9);
    batch_write(&b, 0x2348, 77);
    CHECK(go(&b, 0, RENDER, &f) == 0 && client_resets == first + 1);
    CHECK(batch_read(&a, 0x2348) == 0 && client_resets == first + 2);

    SECTION("... and again after a file is gone or a batch hung");
    program_end(&a);
    program_start(&a);                                  /* its file at the same address */
    CHECK(batch_read(&a, 0x7010) == 0x40 && client_resets == first + 3);
    uint32_t *w = b.page[0];
    w[0] = BATCH_HANG, w[1] = BATCH_END;
    CHECK(go(&b, 1, RENDER, &f) == 0 && !f.ok);
    CHECK(batch_read(&b, 0x7010) == 0x40 && client_resets == first + 5);
    program_end(&a);
    program_end(&b);
    end_mock();
}

static void test_isolation_and_specials(void)
{
    static const uint8_t classes[] = { RENDER, COPY };
    for (int broken = 0; broken < 2; broken++)
        for (int c = 0; c < 2; c++) {
            SECTION(broken ? "a machine where the last program's registers stay: the isolation test fails"
                           : "the isolation test and the special commands pass");
            reset_mock();
            ex.give_back = true;
            ex.no_default = broken;                     /* a new context then inherits the engine's registers */
            said_pass = 0;
            struct gputest t = { &ex, engine, &machine, test_said, NULL };
            CHECK(igd_isolation_test(&t, classes[c]) == (broken ? GPUTEST_FAIL : GPUTEST_PASS));
            if (!broken) {
                CHECK(igd_special_test(&t, classes[c]) == GPUTEST_PASS && said_pass == 2);
                let_registers = true;                   /* a chip that lets the privileged write through */
                CHECK(igd_special_test(&t, classes[c]) == GPUTEST_FAIL);
            }
            CHECK(igd_execlists_at_rest(&ex));
            end_mock();
        }
}

/* igddeny on a chip as the manual describes it, and on chips that are not */
static int deny_run(uint8_t class, uint32_t pool)
{
    struct gputest t = { &ex, engine, &machine, test_said, NULL };
    *data_reg(0, 0x18590) = pool;
    *data_reg(0, 0x185a0) = 4;
    said_pass = said_direct = said_inferred = said_copy_inferred = said_unshown = said_other = said_unsent = 0;
    target_looks = 0;
    int r = igd_deny_test(&t, class);
    const struct igd_reg *slot = igd_gt_regs() + IGD_NONPRIV_FIRST(0) + IGD_DENY_SLOT;
    CHECK(!ex.deny.file && !ex.deny.on);
    if (!ex.touched) CHECK(gt_val[slot - igd_gt_regs()] == ex.before_gt[slot - igd_gt_regs()]);
    CHECK(said_pass == (r == GPUTEST_PASS));
    CHECK(r == -C3_EBUSY || late || ex.stopping || *data_reg(0, IGD_DENY_PROBE) == 0);      /* its old value: every program starts with 0 */
    CHECK(!target_loads && *data_reg(0, 0x18590) == pool && *data_reg(0, 0x185a0) == 4);    /* never written */
    CHECK(!faults && !bad);
    return r;
}

static void deny_mock(void)
{
    reset_mock();
    ex.give_back = true;
    deny_hides = false;
    deny_ignored = deny_unflagged = copy_reads_all = copy_writes_all = refused_reads_store = chained_stuck = false;
    others_at = unsent_at = target_looks = probe_dead = own_dead = 0;
    copy_reads_probe = false;
    probe_fate = PROBE_KEPT;
    late = LATE_NOTHING;
    deny_leaks = 0;
    refused_value = denied_batches = target_loads = 0;
}

static void test_deny(void)
{
    static const uint8_t classes[] = { RENDER, COPY };
    SECTION("the slots: two registers are denied, the borrowed slot and the ones igdperm aims at name NOPID");
    const struct igd_reg *s = igd_gt_regs() + IGD_NONPRIV_FIRST(0);
    unsigned denies = 0;
    for (int i = 0; i < 2 * IGD_NONPRIV_SLOTS; i++) denies += s[i].value >> 30 & 1;
    CHECK(s[0].reg == 0x24d0 && s[IGD_NONPRIV_SLOTS].reg == 0x224d0 && denies == 2);
    CHECK(s[4].value == 0x40018590 && s[5].value == 0x400185a0);
    CHECK(s[IGD_DENY_SLOT].reg == 0x24e8 && s[IGD_DENY_SLOT].value == 0x2094 && s[10].value == 0x2094 && s[11].value == 0x2094);

    for (int c = 0; c < 2; c++) {
        SECTION("the deny test passes, whatever a refused read gives");
        deny_mock();
        CHECK(deny_run(classes[c], 0) == GPUTEST_PASS && denied_batches && said_direct == 2 && !ex.deny.inferred);
        refused_reads_store = true;                     /* 0, as the page pool holds: the flag tells */
        CHECK(deny_run(classes[c], 0) == GPUTEST_PASS && said_direct == 2);
        deny_unflagged = true;                          /* no flag, and 0x18590 holds 0: a refusal looks like a read */
        CHECK(deny_run(classes[c], 0) == GPUTEST_PASS && said_direct == 1 && ex.deny.inferred);
        CHECK(said_inferred == !c && said_copy_inferred == (unsigned)c);
        CHECK(deny_run(classes[c], 0x80) == GPUTEST_PASS && said_direct == 2);
        refused_reads_store = false;
        CHECK(deny_run(classes[c], 0) == GPUTEST_PASS);
        deny_hides = refused_reads_store = deny_unflagged = true;       /* as the UHD 730 seems to be */
        CHECK(deny_run(classes[c], 0) == GPUTEST_PASS && ex.deny.inferred);
        deny_hides = refused_reads_store = deny_unflagged = false;
        let_registers = true;                           /* a batch may rewrite the slots */
        CHECK(deny_run(classes[c], 0) == GPUTEST_FAIL);
        end_mock();
    }

    SECTION("... and fails when the bit does nothing, or misses one path");
    static const int ops[] = { 0x22, 0x29, 0x2a, 0xf4, 0x24 };
    deny_mock();
    deny_ignored = true;
    CHECK(deny_run(RENDER, 0) == GPUTEST_FAIL);
    deny_ignored = false;
    for (unsigned i = 0; i < sizeof(ops) / sizeof(*ops); i++) {
        deny_leaks = ops[i];
        CHECK(deny_run(RENDER, 0) == GPUTEST_FAIL);
    }
    deny_leaks = 0;
    copy_reads_all = true;                              /* the copy engine reaches the position engine */
    CHECK(deny_run(COPY, 0) == GPUTEST_FAIL && deny_run(RENDER, 0) == GPUTEST_PASS);
    copy_reads_all = false;
    copy_writes_all = true;                             /* it writes what it cannot read */
    CHECK(deny_run(COPY, 0) == GPUTEST_FAIL);
    end_mock();

    SECTION("... and knows nothing when a path did nothing while it was allowed, or another program is there");
    deny_mock();
    chained_stuck = true;
    CHECK(deny_run(RENDER, 0) == -C3_EIO && deny_run(COPY, 0) == -C3_EIO);
    chained_stuck = false;
    others_at = 20;
    CHECK(deny_run(RENDER, 0) == -C3_EBUSY && !others_at && said_other == 1 && !said_unsent);
    struct program other;
    struct gpu_fence done;
    program_start(&other);
    write_batch(&other, 1);
    CHECK(go(&other, 0, RENDER, &done) == 0 && done.ok);
    unsigned ran = runs;
    CHECK(deny_run(RENDER, 0) == -C3_EBUSY && runs == ran);
    program_end(&other);
    CHECK(deny_run(RENDER, 0) == GPUTEST_PASS);
    end_mock();

    SECTION("no inference without each of its conditions: allowed read, denied read, slots, end of the batch");
    for (int missing = 0; missing < 6; missing++) {
        deny_mock();
        refused_reads_store = deny_unflagged = true;    /* where all four hold: by inference */
        if (missing == 1) probe_dead = 0x24;            /* the path never read the probe */
        if (missing == 2) probe_dead = 0x2a;
        if (missing == 3) deny_leaks = 0x24;            /* the slot did not stop it */
        if (missing == 4) late = LATE_SLOT;             /* a deny slot is not what was written, before the batch */
        if (missing == 5) late = LATE_END;              /* the batch that reads the register does not get to its end */
        int r = deny_run(RENDER, 0);
        if (!missing) CHECK(r == GPUTEST_PASS && said_inferred == 1);
        else CHECK(r == (missing == 3 ? GPUTEST_FAIL : -C3_EIO) && !said_inferred && !said_pass);
        end_mock();
    }

    SECTION("... nor for the copy engine: own register, no read before and after, no write, slots, end of the batch");
    for (int missing = 0; missing < 9; missing++) {
        deny_mock();
        refused_reads_store = deny_unflagged = true;
        if (missing == 1) own_dead = 0x24;              /* a path does not read the engine's own register */
        if (missing == 2) own_dead = 0x2a;
        if (missing == 3) copy_reads_probe = true;      /* it returns the marker */
        if (missing == 4) probe_fate = PROBE_NOT_FILLED;        /* the marker is not there before */
        if (missing == 5) probe_fate = PROBE_CLEARED;           /* nor after */
        if (missing == 6) copy_writes_all = true;       /* its write arrives */
        if (missing == 7) late = LATE_SLOT;
        if (missing == 8) late = LATE_END;
        int r = deny_run(COPY, 0);
        if (!missing) CHECK(r == GPUTEST_PASS && said_copy_inferred == 1 && !said_inferred);
        else CHECK(r == (missing == 6 ? GPUTEST_FAIL : -C3_EIO) && !said_copy_inferred && !said_inferred && !said_pass);
        end_mock();
    }

    SECTION("a batch of the test that cannot be submitted is not called another program's");
    deny_mock();
    unsent_at = 5;
    CHECK(deny_run(RENDER, 0) < 0 && said_unsent && !said_other);
    end_mock();

    SECTION("the borrowed slot is for batches of the test only, and put back at once");
    deny_mock();
    struct program a, b;
    program_start(&a);
    program_start(&b);
    struct gpu_fence f;
    batch_write(&a, IGD_DENY_PROBE, 1);
    igd_execlists_deny(&ex, &b, true);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *data_reg(0, IGD_DENY_PROBE) == 1 && !ex.deny.held);
    batch_write(&b, IGD_DENY_PROBE, 2);
    CHECK(go(&b, 0, RENDER, &f) == 0 && f.ok && ex.deny.held == IGD_NONPRIV_SLOTS);
    CHECK(*data_reg(0, IGD_DENY_PROBE) == 0);           /* cleared for b, and not written by it */
    uint32_t *slot = &gt_val[IGD_NONPRIV_FIRST(0) + IGD_DENY_SLOT];
    CHECK(*slot == (IGD_DENY_PROBE | IGD_NONPRIV_DENY));
    igd_execlists_deny(&ex, NULL, false);
    CHECK(*slot == 0x2094);
    CHECK(go(&b, 0, RENDER, &f) == 0 && f.ok && *data_reg(0, IGD_DENY_PROBE) == 2);

    SECTION("a program's batch neither writes nor reads the two");
    batch_write(&a, 0x18590, 0x80);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *data_reg(0, 0x18590) == 0);
    batch_write(&a, 0x185a0, 0x300);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *data_reg(0, 0x185a0) == 0 && target_loads == 2);
    program_end(&a);
    program_end(&b);
    end_mock();
}

static void test_hang(void)
{
    SECTION("a batch that hangs: engine reset, fence failed, its context banned, the others go on");
    reset_mock();
    struct program a;
    program_start(&a);
    struct gpu_fence f;
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0 && go(&a, 1, RENDER, &f) == 0);
    *(uint32_t *)a.page[0] = BATCH_HANG;
    uint64_t at = now;
    unsigned before = resets;
    CHECK(go(&a, 1, RENDER, &f) == 0 && !f.ok);
    CHECK(now - at >= EL_JOB_TIMEOUT_MS * 1000ull && resets == before + 2);
    CHECK(engine->resets(engine->ctx, &a, 1) == 1 && engine->resets(engine->ctx, &a, 0) == 0);
    write_batch(&a, 9);
    CHECK(go(&a, 1, RENDER, &f) == -C3_EIO);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 9);
    CHECK(!igd_execlists_lost(&ex));
    program_end(&a);
    end_mock();

    SECTION("a batch that ran but whose completion was not written: failed, with the engine's state reported");
    reset_mock();
    program_start(&a);
    write_batch(&a, 6);
    lose_completion = true;
    CHECK(go(&a, 0, COPY, &f) == 0 && !f.ok && *(uint32_t *)a.page[1] == 6);
    CHECK(reports >= 16 && reported_seqno[0] == 1 && reported_seqno[1] == 0);
    program_end(&a);
    end_mock();

    SECTION("an engine that cannot be reset: the memory it was given is not to be reused");
    reset_mock();
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0);
    *(uint32_t *)a.page[0] = BATCH_HANG;
    reset_stuck = true;
    CHECK(go(&a, 0, RENDER, &f) == 0 && !f.ok && igd_execlists_lost(&ex));
    CHECK(go(&a, 1, RENDER, &f) == -C3_EIO);
    unsigned writes = nwrites;
    int pages = live_pages;
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    igd_execlists_invalidate(&ex, ppgtt_root_phys(&a.vm));
    CHECK(nwrites == writes && live_pages == pages);
    CHECK(entries_mapped() == EL_HWSP_PAGES + EL_SLOT_PAGES);
    /* the test gives back what the machine would keep */
    for (int i = 0; i < EL_SLOT_PAGES; i++) m_page_free(NULL, ex.slot[0].page[i]);
    ex.slot[0].file = NULL;
    program_end(&a);
    end_mock();
}

/* The first batch on a machine that is not as expected: nothing runs, and nothing but forcewake was written */
static void refused(unsigned max_writes)
{
    struct program a;
    program_start(&a);
    write_batch(&a, 1);
    struct gpu_fence f;
    CHECK(go(&a, 0, RENDER, &f) == -C3_ENODEV);
    CHECK(go(&a, 0, RENDER, &f) == -C3_ENODEV);     /* again, whether it looks again or not */
    CHECK(!runs && !resets && !ggtt_writes && nwrites <= 2 * max_writes);
    program_end(&a);
    end_mock();
}

/* A forcewake bit somebody else set: not a write, and it stays theirs */
static void refused_held(uint32_t gt, uint32_t render)
{
    reset_mock();
    fw_gt = gt, fw_render = render;
    struct program a;
    program_start(&a);
    struct igd_job j = { &a, 0, RENDER, ppgtt_root_phys(&a.vm), BATCH_VA, 0, false };
    struct gpu_fence f = { 0 };
    CHECK(engine->submit(engine->ctx, &j, &f) == -C3_ENODEV && !nwrites && depth == 0);
    CHECK(fw_gt == gt && fw_render == render);
    program_end(&a);
    end_mock();
}

/* Memory nobody has written: every entry above the block different junk. The values the PC showed at some. */
static uint64_t random_state;
static uint64_t random64(void)
{
    uint64_t z = (random_state += 0x9e3779b97f4a7c15ull);
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ z >> 27) * 0x94d049bb133111ebull;
    return z ^ z >> 31;
}

static void noise_from(uint64_t seed)
{
    random_state = seed << 32;
    for (uint32_t i = BLOCK; i < TABLE; i++) table[i] = random64();
    table[0x4000] = 0x206eb4cb9d81cf15ull, table[0x8000] = 0xfff75adf108c8429ull, table[0x10000] = 0x7710986f4698fb77ull;
    table[0x1fff8] = 0x1e0298a7a3edf17dull, table[0x1fff9] = 0x5bd14f54e61eb48aull;
    table[0x1fffa] = 0x1e008aa5a3eff17bull, table[0x1fffb] = 0x5bf3cf56e61cb589ull;
    table[0x20000] = 0x206eb4db9d81cf11ull, table[0x30000] = 0xbb3c8ab4f9a82b99ull, table[0x3ffff] = 0x53f6ad8d637ade95ull;
}

static void noise(void) { noise_from(1); }

#define REAL        0x12345001ull               /* an entry that maps a page of RAM */
#define FROM        (EL_GGTT_ENTRY - EL_GGTT_GUARD)
#define END         (EL_GGTT_ENTRY + EL_GGTT_PAGES + EL_GGTT_GUARD)
#define NEXT        (EL_GGTT_ENTRY + EL_GGTT_SEARCH_STEP)

/* A batch runs with the range at 'base'; afterwards the range is empty and nothing else has changed */
static void runs_at(uint32_t base, int line)
{
    static uint64_t found[TABLE];
    memcpy(found, table, sizeof(table));
    struct program a;
    program_start(&a);
    write_batch(&a, 7);
    struct gpu_fence f;
    bool ok = go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 7 && !faults && ex.ggtt == base;
    uint32_t from = base - EL_GGTT_GUARD, to = base + EL_GGTT_PAGES + EL_GGTT_GUARD;
    for (uint32_t i = from; ok && i < to; i++) ok &= table[i] & 1;      /* all covered while it runs */
    program_end(&a);
    igd_execlists_stop(&ex);
    ok &= igd_execlists_at_rest(&ex);
    for (uint32_t i = 0; i < TABLE; i++) ok &= table[i] == (i >= from && i < to ? 0 : found[i]);
    ok &= !(fw_media[0] | fw_media[1]);
    if (!ok) printf("  state of line %d (range at 0x%x)\n", line, (unsigned)ex.ggtt);
    CHECK(ok);
    end_mock();
}
#define RUNS_AT(base)   runs_at(base, __LINE__)

static void test_ggtt(void)
{
    SECTION("global GTT: a clean table");
    reset_mock(); RUNS_AT(EL_GGTT_ENTRY);
    CHECK(!entries_logged);

    SECTION("global GTT: noise above the block, as on the PC after a cold start");
    reset_mock(); noise(); RUNS_AT(EL_GGTT_ENTRY);
    CHECK(entries_logged);

    SECTION("global GTT: one entry that looks like a mapping rules a range out, guards included");
    const uint32_t where[] = { FROM, EL_GGTT_ENTRY, EL_GGTT_ENTRY + 300, END - 1 };
    for (int i = 0; i < 4; i++) {
        reset_mock(); noise(); table[where[i]] = REAL;
        RUNS_AT(where[i] < NEXT - EL_GGTT_GUARD ? NEXT : NEXT + EL_GGTT_SEARCH_STEP * ((where[i] - (NEXT - EL_GGTT_GUARD)) / EL_GGTT_SEARCH_STEP + 1));
        reset_mock(); table[where[i]] = 0x7c900001ull;                  /* stolen memory, in a clean table */
        RUNS_AT(where[i] < NEXT - EL_GGTT_GUARD ? NEXT : NEXT + EL_GGTT_SEARCH_STEP * ((where[i] - (NEXT - EL_GGTT_GUARD)) / EL_GGTT_SEARCH_STEP + 1));
    }
    reset_mock(); noise();
    for (uint32_t i = EL_GGTT_ENTRY; i < TABLE; i += EL_GGTT_SEARCH_STEP / 2) table[i] = REAL;
    refused(20);
    CHECK(!ggtt_writes);

    SECTION("global GTT: one entry repeated all over decides by what it is");
    reset_mock(); for (uint32_t i = BLOCK; i < TABLE; i++) table[i] = 0x7c7ff001ull; refused(20);    /* a scratch page */
    reset_mock(); for (uint32_t i = BLOCK; i < TABLE; i++) table[i] = 0x1000001ull + (uint64_t)i * 0x1000; refused(20);
    CHECK(!ggtt_writes);
    reset_mock(); for (uint32_t i = BLOCK; i < TABLE; i++) table[i] = 0x206eb4cb9d81cf15ull; RUNS_AT(EL_GGTT_ENTRY);
    reset_mock(); for (uint32_t i = BLOCK; i < TABLE; i++) table[i] = ~0ull; RUNS_AT(EL_GGTT_ENTRY);
    reset_mock(); for (uint32_t i = BLOCK; i < TABLE; i++) table[i] = (1ull << 40) + i * 0x1000ull + 1; RUNS_AT(EL_GGTT_ENTRY);

    SECTION("global GTT: noise as cold DRAM holds it, many tables");
    for (unsigned seed = 1; seed <= 40; seed++) {
        /* a pattern of 0x1c000 entries over and over, as 0x04000 and 0x20000 showed, with a few bits flipped */
        reset_mock();
        noise_from(seed);
        for (uint32_t i = BLOCK + 0x1c000; i < TABLE; i++) table[i] = table[i - 0x1c000] ^ (random64() % 64 ? 0 : 1ull << random64() % 64);
        RUNS_AT(EL_GGTT_ENTRY);
        /* leaning to 1, and leaning to 0 (each bit zero three times in four) */
        reset_mock();
        noise_from(seed);
        for (uint32_t i = BLOCK; i < TABLE; i++) table[i] |= random64();
        RUNS_AT(EL_GGTT_ENTRY);
        reset_mock();
        noise_from(seed);
        for (uint32_t i = BLOCK; i < TABLE; i++) table[i] &= random64();
        RUNS_AT(EL_GGTT_ENTRY);
        /* stripes of nothing */
        reset_mock();
        noise_from(seed);
        for (uint32_t i = BLOCK; i < TABLE; i++) if (i >> 9 & 1) table[i] = 0;
        RUNS_AT(EL_GGTT_ENTRY);
        /* a mapping hidden in the noise: that range is not taken, the next is */
        reset_mock();
        noise_from(seed);
        uint32_t at = EL_GGTT_ENTRY + (uint32_t)(random64() % EL_GGTT_SEARCH_STEP);
        table[at] = ((random64() % (1ull << 22)) << 12) | 1 | (random64() & 0xffe);
        uint32_t next = EL_GGTT_ENTRY;
        while (at >= next - EL_GGTT_GUARD && at < next + EL_GGTT_PAGES + EL_GGTT_GUARD) next += EL_GGTT_SEARCH_STEP;
        RUNS_AT(next);
    }

    SECTION("global GTT: the screen and the cursor lie inside the firmware's block");
    reset_mock(); plane_surf = 0x5000000; refused(8);
    reset_mock(); plane_live = 0x5000000; refused(8);
    reset_mock(); plane_surf = 0x3f00000; refused(8);                   /* starts inside, ends outside */
    reset_mock(); plane_ctl |= IGD_PLANE_TILE_X; refused(8);
    reset_mock(); cur_ctl = IGD_CUR_MODE_64_ARGB; cur_base = 0x1ff00000; refused(8);
    reset_mock(); cur_ctl = IGD_CUR_MODE_64_ARGB; cur_live = 0x1ff00000; refused(8);
    reset_mock(); gtt0 = 0; refused(8);
    reset_mock(); table[100] = REAL; refused(8);                        /* the block ends before the screen does */
    /* page flips: the plane shows a buffer of the display driver, which says where its buffers are */
    reset_mock(); plane_surf = plane_live = 0x4408000; screen_from = 0x4400, screen_to = 0x53ea; RUNS_AT(EL_GGTT_ENTRY);
    reset_mock(); plane_surf = plane_live = 0x5300000; screen_from = 0x4400, screen_to = 0x53ea; refused(8);
    reset_mock(); cur_base = 0x1ff00000; RUNS_AT(EL_GGTT_ENTRY);        /* a cursor that is off */
    reset_mock(); cur_ctl = IGD_CUR_MODE_64_ARGB; cur_base = cur_live = 0x800000; RUNS_AT(EL_GGTT_ENTRY);

    SECTION("global GTT: engines and fences");
    const uint32_t inside = EL_GGTT_ENTRY * RENDER_PAGE;
    reset_mock(); eng[0].hws = inside; RUNS_AT(NEXT);
    reset_mock(); ring_start[1] = inside; RUNS_AT(NEXT);
    reset_mock(); ccid[0] = inside | 1; RUNS_AT(NEXT);
    reset_mock(); ccid[0] = inside; RUNS_AT(EL_GGTT_ENTRY);             /* not valid */
    reset_mock(); media[0].hws = inside; RUNS_AT(NEXT);
    reset_mock(); media[1].start = inside; RUNS_AT(NEXT);
    reset_mock(); media[1].ccid = inside | 1; RUNS_AT(NEXT);
    reset_mock(); fences[3][0] = inside | 1; fences[3][1] = inside; RUNS_AT(NEXT);
    reset_mock(); fences[0][0] = 0x10000000 | 1; fences[0][1] = 0xfffff000; refused(20);
    reset_mock(); media[0].ctl = 1; refused(20);
    reset_mock(); media[1].tail = 64; refused(20);
    reset_mock(); media_asleep = true; refused(200);
    CHECK(!ggtt_writes);

    SECTION("global GTT: the table's size bounds the range and its end stays free");
    reset_mock(); ex.hw.ggtt_entries = 0x20000; refused(20);
    reset_mock();
    for (uint32_t i = EL_GGTT_ENTRY; i < TABLE - EL_GGTT_TOP_CLEAR; i += EL_GGTT_SEARCH_STEP / 2) table[i] = REAL;
    refused(20);                                                        /* the free end is not taken */
    CHECK(!ggtt_writes);

    SECTION("global GTT: an entry of a guard that cannot be cleared: the GPU is lost");
    reset_mock(); noise();
    struct program a;
    program_start(&a);
    write_batch(&a, 1);
    struct gpu_fence f;
    CHECK(go(&a, 0, RENDER, &f) == 0);
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    sticky_entry = END - 1;
    igd_execlists_stop(&ex);
    CHECK(igd_execlists_lost(&ex));
    program_end(&a);
    end_mock();
}

/* An entry that does not take its old value back when a context goes, or when the engines are put back */
static void test_restore_fails(void)
{
    struct gpu_fence f;
    struct program a;
    for (int at_stop = 0; at_stop < 2; at_stop++) {
        SECTION(at_stop ? "a status page entry that cannot be put back: the GPU is lost"
                        : "a context's entry that cannot be put back: the GPU is lost, its pages are kept");
        reset_mock();
        program_start(&a);
        write_batch(&a, 1);
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
        int pages = live_pages;
        if (at_stop) {
            engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
            sticky_entry = EL_GGTT_ENTRY;
            igd_execlists_stop(&ex);
        } else {
            sticky_entry = EL_GGTT_ENTRY + EL_HWSP_PAGES + 3;
            engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
            CHECK(live_pages == pages);
        }
        CHECK(igd_execlists_lost(&ex) && !igd_execlists_at_rest(&ex));
        CHECK(go(&a, 0, RENDER, &f) == -C3_EIO);
        program_end(&a);
        if (!at_stop)                                   /* the machine would keep them until it restarts */
            for (int i = 0; i < EL_SLOT_PAGES; i++) m_page_free(NULL, ex.slot[0].page[i]);
        end_mock();
    }
}

/* An entry of a context's image that does not take its value */
static void test_context_entry_fails(void)
{
    SECTION("a context's entry that does not take its value: nothing runs, the GPU is lost");
    reset_mock();
    deaf_entry = EL_GGTT_ENTRY + EL_HWSP_PAGES + 3;
    struct program a;
    program_start(&a);
    write_batch(&a, 1);
    struct gpu_fence f;
    /* the scratch page covers the range first, so only a later write can be the one that does not take */
    deaf_after_cover = true;
    CHECK(go(&a, 0, RENDER, &f) == -C3_EIO && !runs);
    CHECK(igd_execlists_lost(&ex) && !igd_execlists_at_rest(&ex));
    program_end(&a);
    for (int i = 0; i < EL_SLOT_PAGES; i++)
        if (ex.slot[0].page[i]) m_page_free(NULL, ex.slot[0].page[i]);
    end_mock();
}

static void test_refusals(void)
{
    SECTION("refusals: nothing runs on a machine that is not as expected");
    reset_mock(); vtd_off = false;      refused(0);
    reset_mock(); never_awake = true;   refused(200);
    reset_mock(); eng[0].ctl = 1;       refused(8);
    reset_mock(); eng[1].tail = 64;     refused(8);
    reset_mock(); gtt0 = 0;             refused(8);
    reset_mock(); unpowered = true;     refused(0);
    refused_held(EL_FW_KERNEL, 0);
    refused_held(0, EL_FW_KERNEL);
    refused_held(0, EL_FW_FALLBACK);
}

/* The take-over fails after the engines were reset */
static void test_take_over_undone(void)
{
    SECTION("a status page that cannot be mapped: entries and engines as they were");
    reset_mock();
    deaf_entry = EL_GGTT_ENTRY + 1;
    eng[0].hws = 0x1000;
    struct program a;
    program_start(&a);
    write_batch(&a, 1);
    struct gpu_fence f;
    CHECK(go(&a, 0, RENDER, &f) == -C3_ENODEV && !runs);
    CHECK(!entries_mapped() && !(eng[0].mi_mode & EL_STOP_RING) && !(eng[1].mi_mode & EL_STOP_RING));
    CHECK(eng[0].hws == 0x1000 && !(eng[0].mode & EL_DISABLE_LEGACY));
    CHECK(igd_execlists_at_rest(&ex) && !igd_execlists_lost(&ex));
    program_end(&a);
    end_mock();

    SECTION("an entry that cannot be taken away again: the GPU is broken");
    reset_mock();
    deaf_entry = EL_GGTT_ENTRY + 1, sticky_entry = EL_GGTT_ENTRY;
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == -C3_EIO && !runs);
    CHECK(igd_execlists_lost(&ex) && !igd_execlists_at_rest(&ex));
    program_end(&a);
    end_mock();

    SECTION("an engine that cannot be reset at take-over: broken, and not left stopped");
    reset_mock();
    reset_stuck = true;
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == -C3_EIO && !runs && !entries_mapped());
    CHECK(!(eng[0].mi_mode & EL_STOP_RING) && !(eng[1].mi_mode & EL_STOP_RING));
    CHECK(igd_execlists_lost(&ex) && !igd_execlists_at_rest(&ex));
    program_end(&a);
    end_mock();
}

/* A file that goes while the GPU cannot be asked, and another at the same address after it */
static void test_left_images(void)
{
    SECTION("release without forcewake: the slot is free, the pages stay until they are unmapped");
    reset_mock();
    struct program a;
    program_start(&a);
    write_batch(&a, 1);
    struct gpu_fence f;
    CHECK(igd_execlists_at_rest(&ex));
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && !igd_execlists_at_rest(&ex));
    int pages = live_pages;
    never_awake = true;
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    never_awake = false;
    CHECK(!ex.slot[0].file && ex.slot[0].page[0] && live_pages == pages);
    CHECK(entries_mapped() == EL_HWSP_PAGES + EL_SLOT_PAGES);

    ppgtt_destroy(&a.vm);                           /* the same 'file', a new address space */
    for (int i = 0; i < 2; i++) m_page_free(NULL, a.page[i]);
    program_start(&a);
    write_batch(&a, 2);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 2 && !faults);
    CHECK(ex.slot[1].file == &a && !ex.slot[0].file);       /* an empty slot is preferred */
    program_end(&a);
    CHECK(entries_mapped() == EL_HWSP_PAGES + EL_SLOT_PAGES);      /* the one still left */
    igd_execlists_stop(&ex);
    CHECK(!entries_mapped() && igd_execlists_at_rest(&ex));
    end_mock();

    SECTION("forget: no register is touched, the slot can be mapped again");
    reset_mock();
    program_start(&a);
    write_batch(&a, 1);
    for (uint32_t i = 0; i < EL_SLOTS; i++) CHECK(go(&a, i, RENDER, &f) == 0);
    unsigned writes = nwrites;
    pages = live_pages;
    igd_execlists_forget(&ex, &a, IGD_ALL_CONTEXTS);
    CHECK(nwrites == writes && live_pages == pages);
    write_batch(&a, 5);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && *(uint32_t *)a.page[1] == 5 && !faults);
    CHECK(live_pages == pages);                     /* new pages for the slot, the old ones given back */
    program_end(&a);
    igd_execlists_stop(&ex);
    CHECK(!entries_mapped());
    end_mock();

    SECTION("the address space is written into the image for every job");
    reset_mock();
    struct program b;
    program_start(&a);
    program_start(&b);
    write_batch(&a, 1);
    write_batch(&b, 8);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    struct igd_job j = { &a, 0, RENDER, ppgtt_root_phys(&b.vm), BATCH_VA, 0, false };
    f = (struct gpu_fence){ 0 };
    CHECK(engine->submit(engine->ctx, &j, &f) == 0);
    engine->finish(engine->ctx);
    CHECK(f.ok && *(uint32_t *)b.page[1] == 8 && !faults);
    program_end(&a);
    program_end(&b);
    end_mock();
}

/* Submit a batch and do not finish it: what a shutdown finds while a program waits for its batch */
static void leave_running(struct program *p, bool hang, struct gpu_fence *f)
{
    write_batch(p, 7);
    if (hang) ((uint32_t *)p->page[0])[0] = BATCH_HANG;
    struct igd_job j = { p, 0, RENDER, ppgtt_root_phys(&p->vm), BATCH_VA, 1, false };
    *f = (struct gpu_fence){ 0 };
    CHECK(engine->submit(engine->ctx, &j, f) == 0);
}

/* The machine is gone: what a shutdown leaves allocated */
static void forget_machine(struct program *p)
{
    for (int i = 0; i < EL_SLOTS; i++)
        for (int k = 0; k < EL_SLOT_PAGES && ex.slot[i].page[0]; k++) m_page_free(NULL, ex.slot[i].page[k]);
    ppgtt_destroy(&p->vm);
    for (int i = 0; i < 2; i++) m_page_free(NULL, p->page[i]);
    depth = 0;
    end_mock();
}

static bool as_before_take_over(void)
{
    return !entries_mapped() && !(table[EL_GGTT_ENTRY] & 1) && pat[0] == 7 && eng[0].hws == 0x1000 &&
           !(eng[0].mode & EL_DISABLE_LEGACY) && !(fw_render & EL_FW_KERNEL) && !(fw_gt & EL_FW_KERNEL);
}

static void start_stop_mock(struct program *p)
{
    reset_mock();
    ex.give_back = true;
    pat[0] = 7;
    eng[0].hws = 0x1000;
    program_start(p);
}

static void test_shutdown(void)
{
    struct program a;
    struct gpu_fence f;

    SECTION("shutdown before any batch: no register is touched, nothing can be submitted afterwards");
    start_stop_mock(&a);
    CHECK(igd_execlists_shutdown(&ex) && !nwrites);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == -C3_EIO && !nwrites && !runs);
    forget_machine(&a);

    for (int hang = 0; hang < 2; hang++) {
        SECTION(hang ? "shutdown while a batch hangs: bounded wait, reset, everything as before"
                     : "shutdown with a batch done and not yet finished");
        start_stop_mock(&a);
        leave_running(&a, hang, &f);
        uint64_t before = now;
        unsigned was = resets;
        CHECK(igd_execlists_shutdown(&ex));
        CHECK(now - before < EL_STOP_WAIT_US + 200000 && (!hang || now - before >= EL_STOP_WAIT_US));
        CHECK(resets == was + 4 && as_before_take_over() && igd_execlists_at_rest(&ex) && !f.signals);
        unsigned writes = nwrites;
        CHECK(igd_execlists_shutdown(&ex) && nwrites == writes);      /* a second call finds nothing to do */
        forget_machine(&a);
    }

    SECTION("shutdown with idle engines and a context still open");
    start_stop_mock(&a);
    write_batch(&a, 2);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    CHECK(igd_execlists_shutdown(&ex) && as_before_take_over());
    forget_machine(&a);

    SECTION("the program was ended after its batch and the file closed: the shutdown writes nothing");
    start_stop_mock(&a);
    write_batch(&a, 2);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    CHECK(as_before_take_over());
    unsigned writes = nwrites;
    CHECK(igd_execlists_shutdown(&ex) && nwrites == writes);
    forget_machine(&a);

    SECTION("shutdown in the middle of a take-over or a put-back: the state does not say ready");
    start_stop_mock(&a);
    write_batch(&a, 2);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    ex.state = EL_IDLE;
    CHECK(igd_execlists_shutdown(&ex) && as_before_take_over());
    forget_machine(&a);

    SECTION("shutdown: an engine with an empty ring and no idle bit after its reset counts as halted");
    start_stop_mock(&a);
    write_batch(&a, 2);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    no_idle_bit = true;
    CHECK(igd_execlists_shutdown(&ex) && as_before_take_over());
    forget_machine(&a);

    static const char *const broken[] = { "shutdown: an engine cannot be reset", "shutdown: the GPU does not wake",
                                          "shutdown: a global GTT entry cannot be cleared",
                                          "shutdown: a reset reports done and the engine is not idle",
                                          "shutdown: a reset reports done and the head still moves" };
    for (int how = 0; how < 5; how++) {
        SECTION(broken[how]);
        start_stop_mock(&a);
        leave_running(&a, true, &f);
        unsigned mapped = entries_mapped();
        int pages = live_pages;
        if (how == 0) reset_stuck = true;
        else if (how == 1) never_awake = true, fw_render = fw_gt = 0;
        else if (how == 2) sticky_entry = EL_GGTT_ENTRY;
        else if (how == 3) reset_lies = true;
        else head_moves = true;
        uint64_t before = now;
        CHECK(!igd_execlists_shutdown(&ex));
        CHECK(now - before < 5000000 && live_pages == pages);
        if (how != 2) CHECK(entries_mapped() == mapped);                /* nothing was taken away */
        if (how != 1) CHECK(igd_execlists_lost(&ex));
        CHECK(!igd_execlists_shutdown(&ex));
        forget_machine(&a);
    }

    SECTION("the default state: a reset that fails there loses the GPU, and nothing more is submitted");
    reset_mock();
    ex.no_default = false;
    lose_completion = stick_at_run = true;
    program_start(&a);
    write_batch(&a, 2);
    CHECK(go(&a, 0, RENDER, &f) == -C3_EIO && !f.signals && igd_execlists_lost(&ex) && depth == 0);
    unsigned ran = runs;
    int pages = live_pages;
    CHECK(go(&a, 0, RENDER, &f) == -C3_EIO && go(&a, 1, COPY, &f) == -C3_EIO && runs == ran);
    engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
    igd_execlists_stop(&ex);
    CHECK(live_pages == pages && !igd_execlists_shutdown(&ex));
    forget_machine(&a);
}

/* The display driver's flip buffers for a screen 'height' lines high, 1920 wide, as igd.c lays them out: guard,
 * buffer, guard, buffer, guard from the first clear entry above the firmware's block. Each buffer's address. */
static void flip_layout(uint32_t height, uint32_t at[2])
{
    uint32_t pages = (1920 * 4 * height + 4095) / 4096;
    screen_from = BLOCK + GGTT_DISPLAY_GAP;
    screen_to = screen_from + 3 * GGTT_GUARD + 2 * pages;
    for (int b = 0; b < 2; b++) at[b] = (screen_from + GGTT_GUARD + (uint32_t)b * (pages + GGTT_GUARD)) * RENDER_PAGE;
}

/* Submit once on fresh engines: they are put back afterwards, so that the next one takes them over again */
static int take(struct program *a)
{
    struct gpu_fence f;
    int err = go(a, 0, RENDER, &f);
    if (!err) {
        engine->release(engine->ctx, a, IGD_ALL_CONTEXTS);
        igd_execlists_stop(&ex);
    }
    return err;
}

static void test_screen(void)
{
    struct program a;
    static const uint32_t heights[] = { 1080, 1088, 1200 };
    for (unsigned h = 0; h < sizeof(heights) / sizeof(heights[0]); h++) {
        SECTION(h == 0 ? "take-over with the screen in either flip buffer, 1080 lines" :
                h == 1 ? "the same, 1088 lines" : "the same, 1200 lines");
        reset_mock();
        program_start(&a);
        write_batch(&a, 1);
        uint32_t at[2];
        flip_layout(heights[h], at);
        plane_size = (heights[h] - 1) << 16 | 1919;
        for (int b = 0; b < 2; b++) {
            plane_surf = plane_live = at[b];
            CHECK(take(&a) == 0);
        }
        plane_surf = at[0], plane_live = at[1];     /* a flip under way */
        CHECK(take(&a) == 0);
        CHECK(!screen_refusals);
        program_end(&a);
        end_mock();
    }

    SECTION("flips switched on and off between many take-overs, and a composer that ends with them on");
    reset_mock();
    program_start(&a);
    write_batch(&a, 1);
    uint32_t at[2];
    flip_layout(1080, at);
    for (int i = 0; i < 40; i++) {
        /* 0: the firmware's buffer (flips off), 1 and 2: whichever buffer was left on the screen */
        plane_surf = plane_live = i % 3 ? at[i % 3 - 1] : 0;
        CHECK(take(&a) == 0);
    }
    CHECK(!screen_refusals && !igd_execlists_lost(&ex));

    SECTION("a plane in neither: refused, said once, and judged anew each time");
    plane_surf = plane_live = screen_to * RENDER_PAGE;
    ggtt_writes = 0;
    for (int i = 0; i < 20; i++) CHECK(take(&a) == -C3_ENODEV);
    CHECK(screen_refusals == 1 && !ggtt_writes && !igd_execlists_lost(&ex));
    plane_surf = plane_live = at[1] + RENDER_PAGE * 16;             /* starts inside, ends outside */
    CHECK(take(&a) == -C3_ENODEV && screen_refusals == 1);          /* the same verdict */
    plane_surf = plane_live = at[1];
    CHECK(take(&a) == 0);
    plane_surf = plane_live = screen_to * RENDER_PAGE;
    CHECK(take(&a) == -C3_ENODEV && screen_refusals == 2);          /* it changed again: said again */
    program_end(&a);
    end_mock();

    SECTION("a cursor the display driver mapped is its own, above the block too");
    reset_mock();
    program_start(&a);
    write_batch(&a, 1);
    cursor_from = 0xfff0, cursor_to = 0xfff6;
    cur_ctl = IGD_CUR_MODE_64_ARGB, cur_base = cur_live = cursor_from * RENDER_PAGE;
    CHECK(take(&a) == 0);
    cur_base = cur_live = (cursor_to - 1) * RENDER_PAGE;
    CHECK(take(&a) == -C3_ENODEV);
    program_end(&a);
    end_mock();
}

static void test_plane_bytes(void)
{
    SECTION("what a plane reads: the lines as programmed, whole tile rows where it is tiled");
    CHECK(ggtt_plane_bytes(0, 1079u << 16, 120) == 7680ull * 1080);
    CHECK(ggtt_plane_bytes(0, 1087u << 16, 120) == 7680ull * 1088);
    CHECK(ggtt_plane_bytes(0, 1199u << 16, 120) == 7680ull * 1200);
    CHECK(ggtt_plane_bytes(IGD_PLANE_TILE_X, 1079u << 16, 15) == 7680ull * 1080);
    CHECK(ggtt_plane_bytes(4u << 10, 1079u << 16, 60) == 7680ull * 1088);
    CHECK(ggtt_cursor_bytes(IGD_CUR_MODE_OFF) == 0 && ggtt_cursor_bytes(IGD_CUR_MODE_64_ARGB) == 16384);
}

/* What a second program reads of the position engine's registers after a first one has written them all */
static void test_position_engine(void)
{
    static const struct { uint32_t reg, chip, client, then; } r[] = {
        { 0x18158, 0x00000001, 0x00005550, 0x00000001 },        /* BB_OFFSET: its default enables the load */
        { 0x180c0, 0x00000020, 0xffff0040, 0x00000020 },        /* INSTPM: masked */
        { 0x18600, 0x00000000, 0x12345678, 0x00000000 },        /* data: 0 */
        { 0x1867c, 0x00000000, 0x12345678, 0x00000000 },
        { 0x18400, 0x00000000, 0x12345678, 0x00000000 } };
    enum { N = sizeof(r) / sizeof(r[0]) };
    for (int dead = 0; dead < 2; dead++) {
        SECTION(dead ? "a control register that does not answer is left alone" :
                       "the position engine: data is cleared, control registers get back what the chip had");
        reset_mock();
        ex.no_default = false;
        for (int i = 0; i < N; i++) *data_reg(0, r[i].reg) = r[i].chip;
        if (dead) dead_reg = 0x18158;
        struct program a, b;
        program_start(&a);
        program_start(&b);
        struct gpu_fence f;
        uint32_t *batch = a.page[0];
        for (int i = 0; i < N; i++) batch[3 * i] = 0x11000001u, batch[3 * i + 1] = r[i].reg, batch[3 * i + 2] = r[i].client;
        batch[3 * N] = BATCH_END;
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && saves == 4);
        batch = b.page[0];
        for (int i = 0; i < N; i++) {
            batch[4 * i] = 0x12000002u, batch[4 * i + 1] = r[i].reg;
            batch[4 * i + 2] = TARGET_VA + 4 * i, batch[4 * i + 3] = 0;
        }
        batch[4 * N] = BATCH_END;
        CHECK(go(&b, 0, RENDER, &f) == 0 && f.ok);
        for (int i = 0; i < N; i++)
            CHECK(((uint32_t *)b.page[1])[i] == (dead && r[i].reg == 0x18158 ? r[i].client : r[i].then));

        /* the longest requests, turn by turn, far more often than the ring holds them */
        write_batch(&a, 1);
        write_batch(&b, 2);
        for (int i = 0; i < 9; i++) CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && go(&b, 0, RENDER, &f) == 0 && f.ok);
        CHECK(!faults && saves == 4);               /* read once, not at each take-over or switch */
        engine->release(engine->ctx, &a, IGD_ALL_CONTEXTS);
        engine->release(engine->ctx, &b, IGD_ALL_CONTEXTS);
        igd_execlists_stop(&ex);
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok && saves == 4);
        program_end(&a);
        program_end(&b);
        end_mock();
    }
}

static void lose_it(struct program *a)
{
    struct gpu_fence f;
    reset_mock();
    program_start(a);
    write_batch(a, 1);
    CHECK(go(a, 0, RENDER, &f) == 0);
    *(uint32_t *)a->page[0] = BATCH_HANG;
    reset_stuck = true;
    CHECK(go(a, 0, RENDER, &f) == 0 && !f.ok && igd_execlists_lost(&ex) && engine->lost(engine->ctx));
}

static void test_watch(void)
{
    struct program a;
    SECTION("a GPU that is not lost is not looked at");
    reset_mock();
    program_start(&a);
    CHECK(igd_execlists_watch(&ex) == 0 && !nwrites);
    program_end(&a);
    end_mock();

    SECTION("a lost GPU that stays quiet: its rings are stopped, nothing is reported or given back");
    lose_it(&a);
    CHECK(eng[0].mi_mode & eng[1].mi_mode & EL_STOP_RING);
    int pages = live_pages;
    unsigned mapped = entries_mapped();
    eng[0].mi_mode &= ~EL_STOP_RING;
    for (int i = 0; i < 4; i++) CHECK(igd_execlists_watch(&ex) == 0);
    CHECK((eng[0].mi_mode & EL_STOP_RING) && live_pages == pages && entries_mapped() == mapped && depth == 0);
    CHECK(!(fw_render & EL_FW_KERNEL) && !(fw_gt & EL_FW_KERNEL));

    SECTION("an engine whose head still moves, seen at two looks in a row");
    head_moves = true;
    CHECK(igd_execlists_watch(&ex) == 0);
    CHECK(igd_execlists_watch(&ex) == EL_WATCH_RUNNING);
    head_moves = false;
    (void)igd_execlists_watch(&ex);                 /* one more difference from the look before */
    CHECK(igd_execlists_watch(&ex) == 0);

    SECTION("a fault recorded after the loss");
    ring_fault = 1;
    CHECK(igd_execlists_watch(&ex) == EL_WATCH_FAULT);
    ring_fault = 0;

    SECTION("an entry of our range that changed, seen also when the GPU does not wake");
    uint64_t was = table[ex.ggtt];
    table[ex.ggtt] ^= 0x1000;
    CHECK(igd_execlists_watch(&ex) == EL_WATCH_GGTT);
    never_awake = true, fw_render = fw_gt = 0;
    CHECK(igd_execlists_watch(&ex) == EL_WATCH_GGTT);
    table[ex.ggtt] = was;
    CHECK(igd_execlists_watch(&ex) == 0);
    forget_machine(&a);

    SECTION("a TLB invalidation that does not finish loses the GPU");
    reset_mock();
    program_start(&a);
    struct gpu_fence f;
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0 && !igd_execlists_lost(&ex));
    tlb_stuck = true;
    igd_execlists_invalidate(&ex, ppgtt_root_phys(&a.vm));
    CHECK(igd_execlists_lost(&ex) && go(&a, 0, RENDER, &f) == -C3_EIO);
    forget_machine(&a);
}

static void test_clock_read(void)
{
    SECTION("the clock: ranges, units, and a look that writes nothing but forcewake");
    struct igd_clock_range r;
    CHECK(igd_clock_range_of(CAP, &r) && r.rpn == 21 && r.rp1 == 66 && r.rp0 == 78);
    CHECK(igd_clock_mhz(r.rpn) == 350 && igd_clock_mhz(r.rp1) == 1100 && igd_clock_mhz(r.rp0) == 1300);
    CHECK(igd_clock_range_of(0xff070707u, &r) && r.rpn == r.rp0);           /* the reserved byte is not looked at */
    static const uint32_t bad_caps[] = { 0, 0xffffffffu, 0x00000016, 0x0007001a, 0x00160b1a, 0x00071a16, 0x000716ff };
    for (unsigned i = 0; i < sizeof(bad_caps) / sizeof(*bad_caps); i++)
        CHECK(!igd_clock_range_of(bad_caps[i], &r) && !r.rp0);
    CHECK(igd_clock_actual(78u << 11 | 0x7ff) == 78 && igd_clock_requested(21u << 23) == 21);
    CHECK(igd_clock_actual(0xffffffffu) == 0 && igd_clock_requested(0xffffffffu) == 0);
    CHECK(igd_clock_request_value(78) == 78u << 23);
    char names[64];
    CHECK(!strcmp(igd_clock_limit_names(0, names, sizeof(names)), "none"));
    CHECK(!strcmp(igd_clock_limit_names(1u << 10 | 1u << 1, names, sizeof(names)), "thermal PL1"));

    reset_mock();
    rp_status = 21u << 11, rp_request = 21u << 23, rp_control = 0x400, rp_limits = 1u << 26;
    struct igd_clock_reading got;
    gt_core = 3, rc6_time = 100, rc_control = 1u << 18, sa_status = 40u << 24 | 24u << 2;
    igd_execlists_clock(&ex, &got, false);                                  /* asleep, and nothing is written */
    CHECK(igd_clock_in_rc6(got.core) && got.rc6_time == 100 && got.sa == sa_status && !got.rc_control);
    CHECK(got.cap == CAP && got.status == 21u << 11 && !got.request && !got.control && !nwrites);
    igd_execlists_clock(&ex, &got, true);
    CHECK(got.rc_control == 1u << 18);
    CHECK(got.request == 21u << 23 && got.control == 0x400 && got.limits == 1u << 26 && depth == 0);
    CHECK(nwrites == 4 && !(fw_gt & EL_FW_KERNEL) && !(fw_render & EL_FW_KERNEL));  /* forcewake, got and given back */
    CHECK(ex.state == EL_IDLE && !ex.touched);
    fw_gt = EL_FW_KERNEL, nwrites = 0;                                      /* somebody else's: left alone */
    igd_execlists_clock(&ex, &got, true);
    CHECK(!nwrites && fw_gt == EL_FW_KERNEL);
    fw_gt = 0, ex.state = EL_LOST;
    igd_execlists_clock(&ex, &got, true);
    CHECK(!nwrites && !got.request && got.lost);
    ex.state = EL_IDLE;

    struct igd_clock_stats s = { 0 };
    struct igd_clock_reading a = { .status = 21u << 11, .request = 21u << 23, .limits = 1u << 10 };
    struct igd_clock_reading b = { .status = 78u << 11, .request = 78u << 23 };
    struct igd_clock_reading asleep = { .limits = 0xffffffffu };
    igd_clock_sample(&s, &a), igd_clock_sample(&s, &b), igd_clock_sample(&s, &asleep);
    CHECK(s.samples == 3 && s.awake == 2 && s.actual_min == 21 && s.actual_max == 78 && s.actual_sum == 99);
    CHECK(s.request_min == 21 && s.request_max == 78 && s.limits == 1u << 10);

    CHECK(igd_clock_ring_mhz(40u << 24) == 4000 && igd_clock_ring_mhz(0xffffffffu) == 0);
    CHECK(igd_clock_memory_mhz(24u << 2) == 3200 && igd_clock_memory_mhz(32u << 2 | 1u << 10) == 3200);
    struct igd_clock_stats t = { 0 };
    struct igd_clock_reading c = { .rc6_time = 0xffffff00u, .core = 3, .sa = 8u << 24 };
    struct igd_clock_reading d = { .rc6_time = 0x00000100u, .sa = 40u << 24 };     /* the counter wrapped */
    igd_clock_sample(&t, &c), igd_clock_sample(&t, &d);
    CHECK(t.rc6_us == 0x200 * 128 / 100 && t.in_rc6 == 1 && t.ring_min == 800 && t.ring_max == 4000);
    end_mock();
}

/* A driver that controls the clock, on a machine whose firmware asked for the lowest one */
static void clock_mock(void)
{
    reset_mock();
    struct igd_hw with = hw;
    with.idle_timer = m_timer;
    engine = igd_execlists_init(&ex, &with, &machine);
    rp_request = 21u << 23;
}

static void test_clock_control(void)
{
    SECTION("the clock: the highest before a batch, the lowest after a pause, one write a change");
    struct program a;
    struct gpu_fence f;
    clock_mock();
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    CHECK(rp_request == 78u << 23 && rp_request_writes == 1 && rp_control == 0x400 && rp_control_writes == 1);
    CHECK(timers == 1 && timer_us == EL_CLOCK_IDLE_US);
    CHECK(go(&a, 0, RENDER, &f) == 0 && rp_request_writes == 1 && timers == 1);
    now += EL_CLOCK_IDLE_US / 2;                                /* too early: asked to be called again */
    CHECK(go(&a, 0, RENDER, &f) == 0);
    now += EL_CLOCK_IDLE_US / 2;
    igd_execlists_idle(&ex);
    CHECK(rp_request_writes == 1 && timers == 2 && timer_us < EL_CLOCK_IDLE_US && depth == 0);
    now += EL_CLOCK_IDLE_US;
    igd_execlists_idle(&ex);
    CHECK(rp_request == 21u << 23 && rp_request_writes == 2 && timers == 2);
    CHECK(!(fw_gt & EL_FW_KERNEL) && !(fw_render & EL_FW_KERNEL));
    igd_execlists_idle(&ex);                                    /* nothing left to do: not even forcewake */
    CHECK(rp_request_writes == 2);
    CHECK(go(&a, 0, RENDER, &f) == 0 && rp_request == 78u << 23 && rp_request_writes == 3 && timers == 3);

    SECTION("the clock: the timer never waits for a batch that holds the engines, and asks again");
    CHECK(go(&a, 0, RENDER, &f) == 0 && ex.clock.armed);        /* its call is on the way when the next batch starts */
    struct igd_job held = { &a, 0, RENDER, ppgtt_root_phys(&a.vm), BATCH_VA, 1, false };
    f = (struct gpu_fence){ 0 };
    unsigned timed = timers, asked = rp_request_writes;
    CHECK(engine->submit(engine->ctx, &held, &f) == 0 && depth > 0 && rp_request_writes == asked);
    now += 10 * EL_CLOCK_IDLE_US;                               /* a hung batch, as long as it likes */
    igd_execlists_idle(&ex);
    CHECK(rp_request == 78u << 23 && rp_request_writes == asked);
    CHECK(timers == timed + 1 && timer_us == EL_CLOCK_IDLE_US && ex.clock.armed);
    engine->finish(engine->ctx);
    CHECK(depth == 0 && f.ok && timers == timed + 1);           /* one call on its way, not a second */
    now += EL_CLOCK_IDLE_US;
    igd_execlists_idle(&ex);
    CHECK(rp_request == 21u << 23 && rp_request_writes == asked + 1 && timers == timed + 1 && !ex.clock.armed);

    SECTION("the clock: asked again after an engine reset");
    CHECK(go(&a, 0, RENDER, &f) == 0 && rp_request == 78u << 23);
    asked = rp_request_writes;
    ((uint32_t *)a.page[0])[0] = BATCH_HANG;
    CHECK(go(&a, 1, RENDER, &f) == 0 && !f.ok);
    CHECK(rp_request == 78u << 23 && rp_request_writes == asked + 1);
    now += EL_CLOCK_IDLE_US;
    igd_execlists_idle(&ex);
    CHECK(rp_request == 21u << 23 && rp_request_writes == asked + 2);
    unsigned armed = timers;
    CHECK(go(&a, 1, RENDER, &f) != 0);                          /* the banned context: nothing runs */
    CHECK(rp_request == 78u << 23 && timers == armed + 1);      /* and the clock still comes down */

    SECTION("the clock: put back with the engines, the control too");
    program_end(&a);                                            /* frees the images; the engines stay taken */
    igd_execlists_shutdown(&ex);
    CHECK(rp_request == 21u << 23 && rp_control == 0 && !ex.clock.on);
    unsigned writes = rp_request_writes;
    now += EL_CLOCK_IDLE_US;
    igd_execlists_idle(&ex);
    CHECK(rp_request_writes == writes);
    end_mock();

    SECTION("the clock: a found request outside the range is replaced by the lowest; a control that already takes them");
    clock_mock();
    rp_request = 0, rp_control = 0x480;
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0 && !rp_control_writes);
    program_end(&a);
    igd_execlists_stop(&ex);
    CHECK(rp_request == 21u << 23 && rp_control == 0x480 && !rp_control_writes);
    end_mock();

    SECTION("the clock: a range that makes no sense, and nothing of the clock is written");
    static const uint32_t bad_caps[] = { 0, 0xffffffffu, 0x00160b1a };
    for (unsigned i = 0; i < 3; i++) {
        clock_mock();
        rp_cap = bad_caps[i];
        program_start(&a);
        write_batch(&a, 1);
        CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
        program_end(&a);
        igd_execlists_stop(&ex);
        CHECK(!rp_request_writes && !rp_control_writes && !timers);
        end_mock();
    }

    SECTION("the clock: a lost GPU gets no new requests");
    clock_mock();
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0);
    unsigned before = rp_request_writes;
    ((uint32_t *)a.page[0])[0] = BATCH_HANG;
    reset_stuck = true;
    CHECK(go(&a, 0, RENDER, &f) == 0 && !f.ok && igd_execlists_lost(&ex));
    now += EL_CLOCK_IDLE_US;
    igd_execlists_idle(&ex);
    CHECK(!igd_execlists_shutdown(&ex));
    igd_execlists_stop(&ex);
    CHECK(rp_request_writes == before && rp_control_writes == 1);
    struct igd_clock_reading gone;
    rc_control = 1u << 18;
    for (int wake = 0; wake < 2; wake++) {                      /* not read, even with the GT awake */
        fw_gt = wake ? 0 : EL_FW_KERNEL, nwrites = 0;
        igd_execlists_clock(&ex, &gone, wake);
        CHECK(gone.lost && !gone.request && !gone.control && !gone.rc_control && !nwrites && gone.cap == CAP);
    }
    fw_gt = 0;
    /* what a lost GPU keeps stays with the mock: given back by hand */
    for (int i = 0; i < POOL; i++)
        if (pool[i]) m_page_free(NULL, pool[i]);

    SECTION("the clock: switched off, it is never written");
    reset_mock();
    program_start(&a);
    write_batch(&a, 1);
    CHECK(go(&a, 0, RENDER, &f) == 0 && f.ok);
    program_end(&a);
    igd_execlists_stop(&ex);
    CHECK(!rp_request_writes && !rp_control_writes && !timers && !ex.clock.on);
    end_mock();
}

int main(void)
{
    test_run();
    test_stop();
    test_normal();
    test_privilege();
    test_gt();
    test_contexts();
    test_owner_slots();
    test_default();
    test_default_check();
    test_client_switch();
    test_isolation_and_specials();
    test_deny();
    test_screen();
    test_position_engine();
    test_plane_bytes();
    test_hang();
    test_hang_on_machine();
    test_refusals();
    test_ggtt();
    test_restore_fails();
    test_context_entry_fails();
    test_take_over_undone();
    test_left_images();
    test_shutdown();
    test_watch();
    test_clock_read();
    test_clock_control();
    return test_end("execlists");
}
