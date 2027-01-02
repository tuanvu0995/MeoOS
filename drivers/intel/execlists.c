/* execlists.h. The sequences follow Linux i915 v6.12 (NOTICE.md): intel_uncore.c (forcewake),
 * gt/intel_reset.c (engine reset), gt/intel_execlists_submission.c (set-up and submission), gt/intel_ggtt.c.
 *
 * Registers are written through wr() only, which refuses anything outside allowed().
 *
 * On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stddef.h>
#include <string.h>
#include "execlists.h"
#include "engine_regs.h"
#include "lrc.h"
#include "gt.h"
#include "igd_regs.h"
#include "gpu.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define IDLE_TIMEOUT_US     100000
#define RESET_TIMEOUT_US    10000
#define HALT_GAP_US         100             /* between the two looks at a reset engine's head */
#define SPIN_US             2000            /* of a job's wait, before the task sleeps between looks */
#define RING_BYTES          4096u
#define REQUEST_BYTES       (4 * LRC_REQUEST_WORDS)     /* each request takes this much: none crosses the end */
/* A ring never overflows: one request is under way at a time (the engine lock is held from submit to finish, and a
 * context whose job did not end is banned), and the next one starts where the last ended, never on top of it. */
_Static_assert(RING_BYTES % REQUEST_BYTES == 0 && RING_BYTES >= 2 * REQUEST_BYTES, "the ring holds two requests");
#define SEQNO_OFFSET        0x800u          /* in an engine's status page, in the part left to the driver */
#define PROBE_OFFSET        0x900u          /* words the permission test aims at */
#define FOUND_OFFSET        0xa00u          /* and where the ring stores what the control registers hold */
#define NOT_STORED          0xdeadbeefu
#define PRIV_BITS           3u              /* GFX_MODE: privilege check off, for commands and for register reads */
#define REPORT_US           5000000u        /* the times of the batches are logged this often */
#define DEFAULT_OWNER       0xffffffffu     /* of the two contexts that record the default state */

/* Registers a batch may write that the manual's context tables do not list (DG1 PRM vol. 9; i915 opens none of them):
 * what a batch leaves there is put back before the next one. The first is a masked register. */
static const uint32_t leaky_regs[EL_LEAKY] = { 0x7014, 0x7040, EL_RCS_BASE + 0x3bc, EL_BCS_BASE + 0x3bc };
#define LEAKY_MASKED(i)     ((i) == 0)

#define MASKED_ON(bit)      ((uint32_t)(bit) << 16 | (bit))
#define MASKED_OFF(bit)     ((uint32_t)(bit) << 16)
#define GTT_REG(entry)      (EL_GGTT_OFFSET + 8u * (entry))

struct el_hw_engine { uint32_t base, grdom; enum lrc_engine lrc; };

static const struct el_hw_engine render_engine = { EL_RCS_BASE, EL_GRDOM_RENDER, LRC_RENDER };
static const struct el_hw_engine copy_engine = { EL_BCS_BASE, EL_GRDOM_COPY, LRC_COPY };

static const struct el_hw_engine *hw_engine(uint8_t engine_class)
{
    return engine_class == I915_ENGINE_CLASS_COPY ? &copy_engine : &render_engine;
}

/* ---- registers ---- */

static bool allowed(const struct igd_execlists *e, uint32_t reg)
{
    switch (reg) {
    case EL_FW_REQ_RENDER: case EL_FW_REQ_GT: case EL_GDRST: case EL_GGTT_FLUSH:
    case EL_FW_REQ_VDBOX: case EL_FW_REQ_VEBOX:
    case EL_TLB_INV_RENDER: case EL_TLB_INV_COPY:
    case EL_PAT(0): case EL_PAT(1): case EL_PAT(2): case EL_PAT(3):
        return true;
    case EL_RPNSWREQ: case EL_RP_CONTROL:
        return e->hw.idle_timer != NULL;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t base = i ? EL_BCS_BASE : EL_RCS_BASE;
        if (e->probing && (reg == base + EL_EIR || reg == base + EL_EMR)) return true;
        switch (reg - base) {
        case EL_MI_MODE: case EL_MODE: case EL_HWS_PGA: case EL_RESET_CTL: case EL_CONTROL:
        case EL_SQ: case EL_SQ + 4: case EL_SQ + 8: case EL_SQ + 12:
            return true;
        }
    }
    const struct igd_reg *gt = igd_gt_regs();
    for (int i = 0; i < IGD_GT_REGS; i++)
        if (reg == gt[i].reg) return true;
    for (int i = 0; i < EL_LEAKY; i++)
        if (reg == leaky_regs[i]) return true;
    if (reg == EL_RCS_BASE + EL_NOPID || reg == EL_BCS_BASE + EL_NOPID) return true;
    return e->ggtt && reg >= GTT_REG(e->ggtt - EL_GGTT_GUARD) && reg < GTT_REG(e->ggtt + EL_GGTT_PAGES + EL_GGTT_GUARD) &&
           !(reg & 3);
}

static uint32_t rd(struct igd_execlists *e, uint32_t reg) { return e->hw.rd(e->hw.ctx, reg); }

static void wr(struct igd_execlists *e, uint32_t reg, uint32_t v)
{
    if (allowed(e, reg)) e->hw.wr(e->hw.ctx, reg, v);
    else e->hw.log(e->hw.ctx, "BUG: refused a write to register", reg);
}

static void say(struct igd_execlists *e, const char *what, uint32_t value)
{
    if (!e->quiet) e->hw.log(e->hw.ctx, what, value);
}

/* The take-over finds the machine not as it has to be. 'why' is a constant, which tells one verdict from another. */
static void refuse(struct igd_execlists *e, const char *why, uint32_t value)
{
    if (e->refusal != why) e->quiet = false;
    say(e, why, value);
    e->refusal = why;
}

static void step(struct igd_execlists *e, const char *what) { if (e->hw.step) e->hw.step(e->hw.ctx, what); }

/* Poll until (register & mask) == want, bounded by the clock. A register that reads all ones never matches. */
static bool wait_reg(struct igd_execlists *e, uint32_t reg, uint32_t mask, uint32_t want, uint32_t us)
{
    uint64_t end = e->hw.time_us(e->hw.ctx) + us;
    for (;;) {
        uint32_t v = rd(e, reg);
        if (v != 0xffffffffu && (v & mask) == want) return true;
        if (e->hw.time_us(e->hw.ctx) >= end) return false;
        e->hw.delay_us(e->hw.ctx, 1);
    }
}

/* The command streamer's timestamp: two halves, read again if the low one wrapped between */
static uint64_t timestamp(struct igd_execlists *e)
{
    uint32_t high = rd(e, EL_RCS_BASE + EL_TIMESTAMP + 4), low = rd(e, EL_RCS_BASE + EL_TIMESTAMP);
    uint32_t again = rd(e, EL_RCS_BASE + EL_TIMESTAMP + 4);
    if (again != high) low = rd(e, EL_RCS_BASE + EL_TIMESTAMP);
    return (uint64_t)again << 32 | low;
}

/* ---- forcewake ---- */

static struct ggtt_io ggtt_of(struct igd_execlists *e);

static bool fw_domain(struct igd_execlists *e, uint32_t req, uint32_t ack, bool on)
{
    struct ggtt_io io = ggtt_of(e);
    return ggtt_forcewake(&io, req, ack, on);
}

static void fw_put(struct igd_execlists *e)
{
    step(e, "release forcewake (0x0a278, 0x0a188)");
    bool render = fw_domain(e, EL_FW_REQ_RENDER, EL_FW_ACK_RENDER, false);
    bool gt = fw_domain(e, EL_FW_REQ_GT, EL_FW_ACK_GT, false);
    if (!render || !gt) say(e, "forcewake release not acknowledged; render, gt released", render << 1 | gt);
}

static bool fw_get(struct igd_execlists *e)
{
    step(e, "request forcewake (0x0a188, 0x0a278)");
    if (fw_domain(e, EL_FW_REQ_GT, EL_FW_ACK_GT, true) && fw_domain(e, EL_FW_REQ_RENDER, EL_FW_ACK_RENDER, true))
        return true;
    say(e, "no forcewake acknowledge", rd(e, EL_FW_ACK_RENDER));
    fw_put(e);
    return false;
}

/* Somebody else is using our forcewake bit (or the registers do not answer): releasing it would put their GPU to
 * sleep. 'found' gets the two acknowledge registers. */
static bool fw_held(struct igd_execlists *e, uint32_t *found)
{
    uint32_t gt = rd(e, EL_FW_ACK_GT), render = rd(e, EL_FW_ACK_RENDER);
    *found = gt | render;
    return gt == 0xffffffffu || render == 0xffffffffu || (gt | render) & (EL_FW_KERNEL | EL_FW_FALLBACK);
}

/* ---- the global GTT ---- */

/* The table through the accessors of this file, so that a write stays within what allowed() lets through */
static uint32_t io_rd(void *ctx, uint32_t reg) { return rd(ctx, reg); }
static void io_wr(void *ctx, uint32_t reg, uint32_t v) { wr(ctx, reg, v); }
static uint64_t io_time(void *ctx) { struct igd_execlists *e = ctx; return e->hw.time_us(e->hw.ctx); }
static void io_delay(void *ctx, uint32_t us) { struct igd_execlists *e = ctx; e->hw.delay_us(e->hw.ctx, us); }

static struct ggtt_io ggtt_of(struct igd_execlists *e)
{
    return (struct ggtt_io){ .ctx = e, .rd = io_rd, .wr = io_wr, .ram_top = e->hw.ram_top,
                             .time_us = io_time, .delay_us = io_delay };
}

static uint64_t read_pte(struct igd_execlists *e, uint32_t entry)
{
    struct ggtt_io io = ggtt_of(e);
    return ggtt_read(&io, entry);
}

static void write_pte(struct igd_execlists *e, uint32_t entry, uint64_t pte)
{
    struct ggtt_io io = ggtt_of(e);
    ggtt_write(&io, entry, pte);
}

static bool real_pte(struct igd_execlists *e, uint64_t pte)
{
    struct ggtt_io io = ggtt_of(e);
    return ggtt_pte_real(&io, pte);
}

/* Map 'n' pages from 'entry' of our range on, or with 'page' NULL the scratch page. False: an entry does not read
 * back as written. */
static bool map(struct igd_execlists *e, uint32_t entry, void *const *page, uint32_t n)
{
    bool took = true, said = false;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t pte = e->mem->phys(e->mem->ctx, page ? page[i] : e->scratch) | EL_PTE_PRESENT;
        write_pte(e, entry + i, pte);
        uint64_t got = read_pte(e, entry + i);
        if (got != pte && !said) {             /* the values decide what went wrong */
            said = true;
            e->hw.entry(e->hw.ctx, entry + i, got);
        }
        took &= got == pte;
    }
    wr(e, EL_GGTT_FLUSH, 1);
    return took;
}

/* The scratch page over the whole range, guards included, before anything of ours is mapped in it: nothing the
 * engine reads ahead may meet an entry we did not write */
static bool cover(struct igd_execlists *e)
{
    bool took = true;
    for (uint32_t i = e->ggtt - EL_GGTT_GUARD; i < e->ggtt + EL_GGTT_PAGES + EL_GGTT_GUARD; i++)
        took &= map(e, i, NULL, 1);
    return took;
}

/* Every entry of the range not present. What they held before is not put back: it was not present or noise, and
 * noise with the present bit points at random memory. */
static bool clear_range(struct igd_execlists *e)
{
    bool took = true;
    for (uint32_t i = e->ggtt - EL_GGTT_GUARD; i < e->ggtt + EL_GGTT_PAGES + EL_GGTT_GUARD; i++) {
        write_pte(e, i, 0);
        took &= !read_pte(e, i);
    }
    wr(e, EL_GGTT_FLUSH, 1);
    return took;
}

/* Nobody has set this engine up to run anything */
static bool unused(struct igd_execlists *e, const struct el_hw_engine *hw)
{
    struct ggtt_io io = ggtt_of(e);
    return ggtt_engine_unused(&io, hw->base);
}

/* ---- where in the global GTT ---- */

/* Is [at, at + size) below 'end' of the global GTT, or inside what the display driver has mapped for the screen? */
static bool shown_ok(struct igd_execlists *e, uint32_t at, uint64_t size, uint64_t end)
{
    if (at + size <= end) return true;
    uint32_t from, to;
    for (int i = 0; e->hw.screen_range && i < EL_SCREEN_RANGES; i++)
        if (e->hw.screen_range(e->hw.ctx, i, &from, &to) && at >= (uint64_t)from * RENDER_PAGE &&
            at + size <= (uint64_t)to * RENDER_PAGE) return true;
    return false;
}

/* Does every surface and cursor the display engine reads, or is about to, lie below 'end' of the global GTT?
 * Registers of a pipe without power are not read. A plane that is not linear and unrotated, whose size this cannot
 * tell, counts as outside. */
static bool scanout_below(struct igd_execlists *e, uint64_t end)
{
    static const uint8_t well[IGD_NUM_PIPES] = { IGD_PW_INDEX_PIPE_A, IGD_PW_INDEX_PIPE_B, IGD_PW_INDEX_PIPE_C };
    uint32_t on = rd(e, IGD_PWR_WELL_CTL1) | rd(e, IGD_PWR_WELL_CTL2);
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        if (!(on & IGD_PWR_WELL_STATE(well[p]))) continue;
        for (int n = 0; n < IGD_NUM_PLANES; n++) {
            uint32_t ctl = rd(e, IGD_PLANE_CTL_N(p, n));
            if (!(ctl & IGD_PLANE_ENABLE)) continue;
            if (ctl & (IGD_PLANE_TILE_MASK | IGD_PLANE_ROT_MASK)) return false;
            uint64_t size = ggtt_plane_bytes(ctl, rd(e, IGD_PLANE_SIZE_N(p, n)), rd(e, IGD_PLANE_STRIDE_N(p, n)));
            uint32_t surf = rd(e, IGD_PLANE_SURF_N(p, n)) & ~(RENDER_PAGE - 1);
            uint32_t live = rd(e, IGD_PLANE_SURFLIVE_N(p, n)) & ~(RENDER_PAGE - 1);
            say(e, "plane surface", surf);
            say(e, "plane live surface", live);
            say(e, "plane bytes", (uint32_t)size);
            if (!shown_ok(e, surf, size, end) || !shown_ok(e, live, size, end)) return false;
        }
        uint32_t cursor = ggtt_cursor_bytes(rd(e, IGD_CUR_CTL(p)));
        if (cursor) {
            uint32_t base = rd(e, IGD_CUR_BASE(p)) & ~(RENDER_PAGE - 1);
            uint32_t live = rd(e, IGD_CUR_SURFLIVE(p)) & ~(RENDER_PAGE - 1);
            say(e, "cursor surface", base);
            say(e, "cursor live surface", live);
            if (!shown_ok(e, base, cursor, end) || !shown_ok(e, live, cursor, end)) return false;
        }
    }
    return true;
}

/* The entries that decide what the first range holds, for the log */
static void report_entries(struct igd_execlists *e, uint32_t block)
{
    const uint32_t probes[] = { 0, 1, block - 1, block, 0x8000, 0x10000, EL_GGTT_ENTRY - EL_GGTT_GUARD,
                                EL_GGTT_ENTRY - EL_GGTT_GUARD + 1, EL_GGTT_ENTRY, 0x30000, e->hw.ggtt_entries - 1 };
    for (uint32_t i = 0; !e->quiet && i < sizeof(probes) / sizeof(probes[0]); i++)
        e->hw.entry(e->hw.ctx, probes[i], read_pte(e, probes[i]));
}

/* Choose the range. Reads only, but for the forcewake of the video engines. It rests on each entry by itself: every
 * entry of a range, guards included, is either not present or cannot be a mapping. What the rest of the table holds
 * says nothing about it and is not looked at. */
#define EL_SHOWN        8                               /* entries that look like mappings, printed */
static bool choose_range(struct igd_execlists *e)
{
    e->ggtt = 0;
    uint32_t entries = e->hw.ggtt_entries;
    say(e, "global GTT entries", entries);
    say(e, "top of memory, MB", (uint32_t)(e->hw.ram_top >> 20));
    if (entries < EL_GGTT_SEARCH_END) {
        refuse(e, "the global GTT is smaller than any this was written for: nothing will run", entries);
        return false;
    }
    struct ggtt_io io = ggtt_of(e);
    uint32_t block = ggtt_firmware_block(&io, EL_GGTT_ENTRY);
    say(e, "the firmware's block of the global GTT, entries", block);
    if (!block || !scanout_below(e, (uint64_t)block * RENDER_PAGE)) {
        refuse(e, "the screen is not inside the firmware's block or the display driver's ranges: nothing runs", block);
        if (block) report_entries(e, block);
        return false;
    }
    static const struct ggtt_layout layout = EL_GGTT_LAYOUT;
    struct ggtt_pointers p;
    if (!ggtt_pointers_read(&io, &layout, &p)) {
        refuse(e, "a video engine is in use or does not wake: nothing runs", 0);
        return false;
    }
    for (unsigned i = 0; i < sizeof(p.at) / sizeof(p.at[0]); i++)
        if (p.at[i]) say(e, "an engine register holds the address", p.at[i]);
    for (int n = 0; n < EL_FENCES; n++)
        if (p.fence[n][1]) say(e, "a fence starts at", (uint32_t)p.fence[n][0]);

    uint32_t limit = entries - EL_GGTT_TOP_CLEAR < EL_GGTT_SEARCH_END ? entries - EL_GGTT_TOP_CLEAR : EL_GGTT_SEARCH_END;
    say(e, "a range must end below the entry", limit);
    uint32_t tried = 0, shown = 0;
    for (uint32_t at = EL_GGTT_ENTRY; at + EL_GGTT_PAGES + EL_GGTT_GUARD <= limit; at += EL_GGTT_SEARCH_STEP, tried++) {
        uint32_t from = at - EL_GGTT_GUARD, to = at + EL_GGTT_PAGES + EL_GGTT_GUARD, set = 0, real = 0;
        if (block + EL_GGTT_GAP > from) continue;
        for (uint32_t i = from; i < to; i++) {
            uint64_t v = read_pte(e, i);
            set += (v & EL_PTE_PRESENT) != 0;
            if (!real_pte(e, v)) continue;
            real++;
            if (shown < EL_SHOWN) {
                shown++;
                say(e, "an entry that could be a mapping", i);
                e->hw.entry(e->hw.ctx, i, v);
            }
        }
        bool pointed = ggtt_pointed_into(&p, (uint64_t)from * RENDER_PAGE, (uint64_t)to * RENDER_PAGE);
        if (tried < 4 && (set || pointed)) {
            say(e, "range from", at);
            say(e, "  present entries", set);
            say(e, "  entries that could be mappings", real);
            say(e, "  an engine register or a fence points into it", pointed);
            if (!tried) report_entries(e, block);
        }
        if (real || pointed) continue;
        e->ggtt = at;
        say(e, "using global GTT entries from", at);
        return true;
    }
    say(e, "ranges looked at", tried);
    refuse(e, "no range of the global GTT can be taken: nothing runs", 0);
    return false;
}

/* choose_range() for the tool that runs it on a dump of a real table (tests/host/ggtt_check.c) */
bool igd_execlists_choose(struct igd_execlists *e) { return choose_range(e); }

static uint32_t slot_entry(const struct igd_execlists *e, const struct el_slot *s)
{
    return e->ggtt + EL_HWSP_PAGES + (uint32_t)(s - e->slot) * EL_SLOT_PAGES;
}

static uint32_t address(uint32_t entry) { return entry * RENDER_PAGE; }

/* ---- engines ---- */

/* Stop the command streamer and reset the engine. It is left stopped. */
static bool reset(struct igd_execlists *e, const struct el_hw_engine *hw)
{
    uint32_t base = hw->base;
    wr(e, base + EL_MI_MODE, MASKED_ON(EL_STOP_RING));
    wait_reg(e, base + EL_MI_MODE, EL_MODE_IDLE, EL_MODE_IDLE, IDLE_TIMEOUT_US);   /* a hung one does not */
    wr(e, base + EL_RESET_CTL, MASKED_ON(EL_RESET_REQUEST));
    bool ok = wait_reg(e, base + EL_RESET_CTL, EL_RESET_READY, EL_RESET_READY, RESET_TIMEOUT_US);
    /* twice: an engine's state has been seen to settle only after a second reset (intel_reset.c) */
    for (int i = 0; i < 2 && ok; i++) {
        wr(e, EL_GDRST, hw->grdom);
        ok = wait_reg(e, EL_GDRST, hw->grdom, 0, RESET_TIMEOUT_US);
    }
    e->hw.delay_us(e->hw.ctx, 50);
    wr(e, base + EL_RESET_CTL, MASKED_OFF(EL_RESET_REQUEST));
    return ok;
}

/* Is a reset engine really at rest? Asked before the shutdown gives up anything it could still write to: the reset's
 * own answer is not taken for it. Judged as i915 judges a stopped engine (gt/intel_engine_cs.c,
 * intel_engine_stop_cs): with the ring stopped the streamer reports idle, or its ring is empty, since the idle bit is
 * seen to stay clear on an empty ring; and its head does not move. The rest is logged only: what it reads after a
 * reset has not been seen on a machine. */
static bool halted(struct igd_execlists *e, const struct el_hw_engine *hw)
{
    uint32_t base = hw->base;
    wr(e, base + EL_MI_MODE, MASKED_ON(EL_STOP_RING));
    bool idle = wait_reg(e, base + EL_MI_MODE, EL_MODE_IDLE, EL_MODE_IDLE, IDLE_TIMEOUT_US);
    uint32_t head = rd(e, base + EL_HEAD), acthd = rd(e, base + EL_ACTHD), high = rd(e, base + EL_ACTHD_UDW);
    e->hw.delay_us(e->hw.ctx, HALT_GAP_US);
    bool still = rd(e, base + EL_HEAD) == head && rd(e, base + EL_ACTHD) == acthd && rd(e, base + EL_ACTHD_UDW) == high;
    uint32_t tail = rd(e, base + EL_TAIL);
    bool empty = (head & 0x1ffffc) == (tail & 0x1ffff8);
    say(e, "shutdown: engine after its reset, at", base);
    say(e, "  MI_MODE", rd(e, base + EL_MI_MODE));
    say(e, "  HEAD", head);
    say(e, "  TAIL", tail);
    say(e, "  CTL", rd(e, base + EL_CTL));
    say(e, "  ACTHD", acthd);
    say(e, "  EXECLIST_STATUS low", rd(e, base + EL_EXECLIST_STATUS));
    say(e, "  EXECLIST_STATUS high", rd(e, base + EL_EXECLIST_STATUS + 4));
    if (!idle) say(e, empty ? "shutdown: no idle bit, but the ring is empty" :
                           "shutdown: the engine does not report idle, and its ring is not empty", base);
    if (!still) say(e, "shutdown: the head of the engine still moves", base);
    return (idle || empty) && still;
}

/* Forcewake held. Asks both command streamers to take nothing more from their rings. Nothing else is taken from a
 * lost GPU: it keeps its bus mastering, since the screen is scanned out through the same PCI function. */
static void stop_rings(struct igd_execlists *e)
{
    wr(e, EL_RCS_BASE + EL_MI_MODE, MASKED_ON(EL_STOP_RING));
    wr(e, EL_BCS_BASE + EL_MI_MODE, MASKED_ON(EL_STOP_RING));
}

/* An engine that cannot be reset may run on: nothing more is submitted, and no page it was given is reused */
static void lose(struct igd_execlists *e, uint32_t base)
{
    say(e, "THE ENGINE CANNOT BE RESET: nothing runs until the machine restarts", base);
    e->state = EL_LOST;
    stop_rings(e);
}

/* What an engine needs before a submission. Written each time: it costs little, and nothing then depends on what
 * the engine kept while it slept. */
static void set_up(struct igd_execlists *e, const struct el_hw_engine *hw)
{
    static const uint32_t pat[4] = { 3, 1, 2, 0 };          /* write-back, -combining, -through, uncached */
    for (int i = 0; i < 4; i++) wr(e, EL_PAT(i), pat[i]);
    /* and the two bits that would switch the privilege checks of batches off are written 0 */
    wr(e, hw->base + EL_MODE, MASKED_ON(EL_DISABLE_LEGACY) | MASKED_OFF(PRIV_BITS));
    wr(e, hw->base + EL_HWS_PGA, address(e->ggtt + (hw->lrc == LRC_COPY)));
    (void)rd(e, hw->base + EL_HWS_PGA);
    wr(e, hw->base + EL_MI_MODE, MASKED_OFF(EL_STOP_RING));
}

/* What i915 sets up outside the contexts (gt.h): again before each batch, since a reset loses some of it */
static void set_up_gt(struct igd_execlists *e)
{
    const struct igd_reg *r = igd_gt_regs();
    for (int i = 0; i < IGD_GT_REGS; i++)
        wr(e, r[i].reg, r[i].kind == IGD_REG_MASKED ? r[i].mask << 16 | r[i].value :
                        r[i].kind == IGD_REG_CHANGE ? (rd(e, r[i].reg) & ~r[i].mask) | r[i].value : r[i].value);
    for (int i = 0; i < EL_LEAKY; i++) {
        uint32_t now = rd(e, leaky_regs[i]);
        if ((LEAKY_MASKED(i) ? (now ^ e->leaky[i]) & 0xffff : now != e->leaky[i])) {
            say(e, "a batch left a register changed: put back", leaky_regs[i]);
            wr(e, leaky_regs[i], LEAKY_MASKED(i) ? 0xffff0000u | e->leaky[i] : e->leaky[i]);
        }
    }
    wr(e, EL_RCS_BASE + EL_NOPID, 0);               /* a batch leaves a number there */
    wr(e, EL_BCS_BASE + EL_NOPID, 0);
}

/* igd_execlists_deny(): after set_up_gt(), which has just written the slot as every other batch gets it */
static void deny_probe(struct igd_execlists *e, const void *file)
{
    if (!e->deny.file || e->deny.file != file) return;
    const struct igd_reg *slot = igd_gt_regs() + IGD_NONPRIV_FIRST(0);
    uint32_t denied = IGD_DENY_PROBE | IGD_NONPRIV_DENY;
    if (e->deny.on) wr(e, slot[IGD_DENY_SLOT].reg, denied);
    e->deny.held = 0;
    for (int i = 0; i < IGD_NONPRIV_SLOTS; i++)
        e->deny.held += rd(e, slot[i].reg) == (e->deny.on && i == IGD_DENY_SLOT ? denied : slot[i].value);
}

static void restore_gt(struct igd_execlists *e)
{
    const struct igd_reg *r = igd_gt_regs();
    for (int i = 0; i < IGD_GT_REGS; i++)
        wr(e, r[i].reg, r[i].kind == IGD_REG_MASKED ? r[i].mask << 16 | (e->before_gt[i] & r[i].mask)
                                                    : e->before_gt[i]);
    for (int i = 0; i < EL_LEAKY; i++) wr(e, leaky_regs[i], LEAKY_MASKED(i) ? 0xffff0000u | e->leaky[i] : e->leaky[i]);
}

/* ---- the GT clock ---- */

/* The one write of a change of clock. Forcewake held. A lost GPU gets no new requests. */
static void clock_ask(struct igd_execlists *e, uint32_t units)
{
    if (!e->clock.on || e->state == EL_LOST || e->clock.asked == units) return;
    step(e, "ask for a GT clock (0x0a008)");
    wr(e, EL_RPNSWREQ, igd_clock_request_value(units));
    e->clock.asked = units;
}

/* At the take-over, forcewake held. A range that does not make sense: nothing of the clock is written. */
static void clock_take(struct igd_execlists *e)
{
    e->clock.on = false;
    e->clock.asked = 0;
    if (!e->hw.idle_timer) return;
    uint32_t cap = rd(e, EL_RP_STATE_CAP);
    e->clock.found_request = rd(e, EL_RPNSWREQ);
    e->clock.found_control = rd(e, EL_RP_CONTROL);
    if (!igd_clock_range_of(cap, &e->clock.range) || e->clock.found_control == 0xffffffffu) {
        say(e, "the GT clock range is not usable: the clock is left as it is; RP_STATE_CAP", cap);
        return;
    }
    e->clock.on = true;
    if ((e->clock.found_control & EL_RP_SWCTL_MASK) != EL_RP_SWCTL_ENABLE) {
        step(e, "let the power unit take software's clock requests (0x0a024)");
        wr(e, EL_RP_CONTROL, (e->clock.found_control & ~EL_RP_SWCTL_MASK) | EL_RP_SWCTL_ENABLE);
    }
    say(e, "the GT clock is the driver's; RP_STATE_CAP", cap);
}

/* With the engines at rest, forcewake held: the request as found if it lies in the range, else the lowest, then the
 * control as found. */
static void clock_give_back(struct igd_execlists *e)
{
    if (!e->clock.on || e->state == EL_LOST) return;
    uint32_t found = igd_clock_requested(e->clock.found_request);
    bool in_range = found >= e->clock.range.rpn && found <= e->clock.range.rp0;
    step(e, "give the GT clock back (0x0a008, 0x0a024)");
    wr(e, EL_RPNSWREQ, in_range ? e->clock.found_request : igd_clock_request_value(e->clock.range.rpn));
    if ((e->clock.found_control & EL_RP_SWCTL_MASK) != EL_RP_SWCTL_ENABLE)
        wr(e, EL_RP_CONTROL, e->clock.found_control);
    e->clock.on = false;
}

/* After a batch: the lowest clock is due in EL_CLOCK_IDLE_US, unless another one ends before */
static void clock_idle_later(struct igd_execlists *e)
{
    if (!e->clock.on || e->state == EL_LOST) return;
    e->clock.done_us = e->hw.time_us(e->hw.ctx);
    if (e->clock.armed) return;
    e->clock.armed = true;
    e->hw.idle_timer(e->hw.ctx, EL_CLOCK_IDLE_US);
}

void igd_execlists_idle(struct igd_execlists *e)
{
    /* held from submit to finish: a batch is under way, so the clock stays high and is looked at again. 'armed' stays
     * set, so finish() asks for no second call. */
    if (!e->hw.try_lock(e->hw.ctx)) {
        e->hw.idle_timer(e->hw.ctx, EL_CLOCK_IDLE_US);
        return;
    }
    e->clock.armed = false;
    if (e->state == EL_READY && e->clock.on && !e->stopping && e->clock.asked != e->clock.range.rpn) {
        uint64_t quiet = e->hw.time_us(e->hw.ctx) - e->clock.done_us;
        if (quiet < EL_CLOCK_IDLE_US) {
            e->clock.armed = true;
            e->hw.idle_timer(e->hw.ctx, (uint32_t)(EL_CLOCK_IDLE_US - quiet));
        } else if (fw_get(e)) {
            clock_ask(e, e->clock.range.rpn);
            fw_put(e);
        }
    }
    e->hw.unlock(e->hw.ctx);
}

/* ---- start ---- */

static void restore(struct igd_execlists *e, uint32_t base, int i)
{
    wr(e, base + EL_MODE, (EL_DISABLE_LEGACY | PRIV_BITS) << 16 | (e->before[i].mode & (EL_DISABLE_LEGACY | PRIV_BITS)));
    wr(e, base + EL_HWS_PGA, e->before[i].hws);
    wr(e, base + EL_MI_MODE, e->before[i].mi_mode & EL_STOP_RING ? MASKED_ON(EL_STOP_RING)
                                                                 : MASKED_OFF(EL_STOP_RING));
}

/* Forcewake held. Everything is looked at before the first write that is not forcewake. A look that finds the machine
 * not as it has to be: EL_IDLE, to be judged anew at the next submission. What fails after that is undone:
 * EL_REFUSED. EL_LOST when an engine cannot be reset or an entry cannot be taken away again. */
static enum el_state take_over(struct igd_execlists *e)
{
    step(e, "look at the engines, the display and the global GTT; forcewake of the video engines (0xa540, 0xa560)");
    e->quiet = e->refusal != NULL;
    if (!unused(e, &render_engine) || !unused(e, &copy_engine)) {
        refuse(e, "an engine is in use: nothing runs", 0);
        return EL_IDLE;
    }
    if (!choose_range(e)) return EL_IDLE;
    e->quiet = false;
    if (e->refusal) say(e, "the engines can be taken now", 0);
    e->refusal = NULL;
    for (int i = 0; i < 2; i++) {
        uint32_t base = i ? EL_BCS_BASE : EL_RCS_BASE;
        e->before[i].mode = rd(e, base + EL_MODE);
        e->before[i].hws = rd(e, base + EL_HWS_PGA);
        e->before[i].mi_mode = rd(e, base + EL_MI_MODE);
    }
    /* bits 0 and 1 turn the hardware's privilege checks of batches off (docs/graphics/intel-render-design.md) */
    say(e, "GFX_MODE of the render and copy engines, render in the low half",
        (e->before[0].mode & 0xffff) | e->before[1].mode << 16);
    for (uint32_t i = 0; i < 4; i++) e->before_pat[i] = rd(e, EL_PAT(i));
    for (int i = 0; i < IGD_GT_REGS; i++) e->before_gt[i] = rd(e, igd_gt_regs()[i].reg);
    for (int i = 0; i < EL_LEAKY; i++) e->leaky[i] = rd(e, leaky_regs[i]);
    const struct igd_reg *c = igd_client_regs();
    for (int i = 0; i < IGD_CLIENT_REGS; i++)
        if (c[i].kind == IGD_REG_MASKED) e->client_found[i] = rd(e, c[i].reg);
    e->client = NULL;
    e->have_default[0] = e->have_default[1] = false;
    step(e, "reset the render and copy engines (0x2000 and 0x22000 + 0x9c, 0xd0; 0x0941c)");
    e->touched = true;
    enum el_state result = EL_LOST;
    if (reset(e, &render_engine) && reset(e, &copy_engine)) {
        step(e, "cover the range of the global GTT with a scratch page and map the two status pages (flush 0x101008)");
        if (cover(e) && map(e, e->ggtt, e->hwsp, EL_HWSP_PAGES)) {
            clock_take(e);
            return EL_READY;
        }
        say(e, "a global GTT entry does not take its value: nothing will run", e->ggtt);
        result = clear_range(e) ? EL_REFUSED : EL_LOST;
    } else say(e, "an engine cannot be reset: the GPU is broken until the machine restarts", 0);
    step(e, "undo: restore 0x29c, 0x80, 0x9c of both engines");
    restore(e, EL_RCS_BASE, 0);             /* the reset leaves an engine stopped */
    restore(e, EL_BCS_BASE, 1);
    e->touched = result == EL_LOST;
    return result;
}

static void start(struct igd_execlists *e)
{
    if (!e->hw.dma_direct(e->hw.ctx)) {
        say(e, "DMA remapping is on or unknown: nothing will run", 0);
        e->state = EL_REFUSED;
        return;
    }
    if (!e->hw.powered(e->hw.ctx)) {
        say(e, "the GPU is not in power state D0: nothing will run", 0);
        e->state = EL_REFUSED;
        return;
    }
    for (int i = 0; i < EL_HWSP_PAGES; i++)
        if (!e->hwsp[i] && !(e->hwsp[i] = e->mem->page(e->mem->ctx))) return;   /* no memory: try again later */
    if (!e->scratch) {
        if (!(e->scratch = e->mem->page(e->mem->ctx))) return;
        e->mem->flush(e->mem->ctx, e->scratch, RENDER_PAGE);
    }
    uint32_t found;
    if (fw_held(e, &found)) {
        say(e, "forcewake is already held: nothing will run", found);
        e->state = EL_REFUSED;
        return;
    }
    if (!fw_get(e)) {
        e->state = EL_REFUSED;
        return;
    }
    e->jobs = e->longest_us = 0;
    e->submit_us = e->gpu_us = e->release_us = 0;
    uint64_t begin = e->hw.time_us(e->hw.ctx);
    e->reported = begin;
    e->state = take_over(e);
    if (e->state == EL_READY) say(e, "take-over, us", (uint32_t)(e->hw.time_us(e->hw.ctx) - begin));
    fw_put(e);
    e->quiet = false;
    if (e->state == EL_READY) say(e, "the engines are ready", 0);
}

/* ---- contexts ---- */

/* Forcewake held. Gives the image and ring back, unless the engine may still use them. */
static void drop(struct igd_execlists *e, struct el_slot *s)
{
    step(e, "unmap a context's image and ring from the global GTT");
    if (!map(e, slot_entry(e, s), NULL, EL_SLOT_PAGES)) {
        /* An entry may still point at the pages: they are kept for good, and nothing runs any more */
        say(e, "a global GTT entry cannot be put back to the scratch page: nothing runs until the machine restarts", slot_entry(e, s));
        e->state = EL_LOST;
        s->file = NULL;
        return;
    }
    for (int i = 0; i < EL_SLOT_PAGES; i++) e->mem->page_free(e->mem->ctx, s->page[i]);
    memset(s, 0, sizeof(*s));
}

static struct el_slot *find(struct igd_execlists *e, const struct igd_job *job)
{
    for (int i = 0; i < EL_SLOTS; i++) {
        struct el_slot *s = &e->slot[i];
        if (s->file == job->file && s->context == job->context && s->engine_class == job->engine_class) return s;
    }
    return NULL;
}

/* A context that has never run, mapped; forcewake held. NULL: no free slot or no memory. */
static struct el_slot *make(struct igd_execlists *e, const struct igd_job *job)
{
    struct el_slot *s = NULL, *left = NULL;
    unsigned theirs = 0;
    for (int i = 0; i < EL_SLOTS; i++) theirs += e->slot[i].file && e->slot[i].owner == job->owner;
    if (theirs >= EL_OWNER_SLOTS) return NULL;
    for (int i = 0; i < EL_SLOTS && !s; i++) {
        if (e->slot[i].file) continue;
        if (!e->slot[i].page[0]) s = &e->slot[i];
        else if (!left) left = &e->slot[i];     /* its old image is still mapped */
    }
    if (!s) s = left;
    if (!s) return NULL;
    void *page[EL_SLOT_PAGES], *old[EL_SLOT_PAGES];
    for (int i = 0; i < EL_SLOT_PAGES; i++)
        if (!(page[i] = e->mem->page(e->mem->ctx))) {
            while (i--) e->mem->page_free(e->mem->ctx, page[i]);
            return NULL;
        }
    memcpy(old, s->page, sizeof(old));
    memcpy(s->page, page, sizeof(page));
    step(e, "map a context's image and ring in the global GTT (23 entries from 0x20002; flush 0x101008)");
    s->file = job->file;
    s->context = job->context;
    s->owner = job->owner;
    s->engine_class = job->engine_class;
    uint32_t entry = slot_entry(e, s), *state = (uint32_t *)s->page[LRC_STATE_OFFSET / RENDER_PAGE];
    int d = hw_engine(job->engine_class)->lrc == LRC_COPY;
    bool from_default = e->have_default[d] && !e->no_default && job->owner != DEFAULT_OWNER;
    for (int i = 1; from_default && i < EL_IMAGE_PAGES; i++)     /* page 0 is the context's own status page */
        memcpy(s->page[i], e->defaults[d][i], RENDER_PAGE);
    lrc_state_init(state, hw_engine(job->engine_class)->lrc, address(entry + EL_IMAGE_PAGES), RING_BYTES, job->pml4,
                   from_default);
    if (from_default && e->short_default[d]) lrc_state_end(state, hw_engine(job->engine_class)->lrc);
    if (from_default) {
        uint32_t base = hw_engine(job->engine_class)->base, *v;
        if ((v = lrc_state_value(state, RENDER_PAGE / 4, base + EL_CTX_TIMESTAMP))) *v = 0;
        if ((v = lrc_state_value(state, RENDER_PAGE / 4, base + EL_BB_OFFSET))) *v = 0;
    }
    for (int i = 0; i < EL_SLOT_PAGES; i++) e->mem->flush(e->mem->ctx, s->page[i], RENDER_PAGE);
    if (!map(e, entry, s->page, EL_SLOT_PAGES)) {
        /* An entry does not hold what was written: nothing may run, and the pages are kept, the old ones too */
        say(e, "a global GTT entry of a context does not take its value: nothing runs until the machine restarts", entry);
        map(e, entry, NULL, EL_SLOT_PAGES);
        e->state = EL_LOST;
        s->file = NULL;
        return NULL;
    }
    for (int i = 0; i < EL_SLOT_PAGES && old[0]; i++) e->mem->page_free(e->mem->ctx, old[i]);
    return s;
}

/* ---- one job ---- */

/* What the render engine is to load before this context's batch: nothing while the same file's contexts run */
static uint32_t client_loads(struct igd_execlists *e, const void *file, struct lrc_load *load)
{
    if (e->client == file) return 0;
    e->client = file;
    const struct igd_reg *r = igd_client_regs();
    uint32_t n = 0;
    for (int i = 0; i < IGD_CLIENT_REGS; i++) {
        uint32_t value = r[i].value;
        if (r[i].kind == IGD_REG_MASKED) value = 0xffff0000u | (e->client_found[i] & 0xffff & ~r[i].mask) | value;
        if (r[i].kind == IGD_REG_FOUND) {
            if (!e->found_ok[i]) continue;          /* not read: nothing is made up for it */
            value = r[i].mask ? r[i].mask | (e->client_found[i] & 0xffff) : e->client_found[i];
        }
        load[n++] = (struct lrc_load){ r[i].reg, value };
    }
    return n;
}

/* The control registers the ring is to store, in the order of igd_client_regs(); how many */
static uint32_t found_regs(uint32_t *reg, int *index)
{
    const struct igd_reg *r = igd_client_regs();
    uint32_t n = 0;
    for (int i = 0; i < IGD_CLIENT_REGS; i++)
        if (r[i].kind == IGD_REG_FOUND) {
            if (index) index[n] = i;
            reg[n++] = r[i].reg;
        }
    return n;
}

/* After the request that stored them has ended: what each held. One that did not answer is left out from now on. */
static void found_take(struct igd_execlists *e)
{
    uint32_t reg[IGD_CLIENT_REGS];
    int index[IGD_CLIENT_REGS];
    uint32_t n = found_regs(reg, index);
    const uint32_t *word = (const uint32_t *)((const uint8_t *)e->hwsp[0] + FOUND_OFFSET);
    e->mem->flush(e->mem->ctx, word, 4 * n);
    for (uint32_t i = 0; i < n; i++) {
        e->client_found[index[i]] = word[i];
        e->found_ok[index[i]] = word[i] != NOT_STORED && word[i] != 0xffffffffu;
        say(e, e->found_ok[index[i]] ? "before the first program, a control register of the position engine" :
                                       "a control register of the position engine cannot be read: it is left alone", reg[i]);
        if (e->found_ok[index[i]]) say(e, "  held", word[i]);
    }
    e->found_read = true;
}

/* The request into the ring, the tail into the image, the context to the port */
static void run(struct igd_execlists *e, struct el_slot *s, const struct igd_job *job)
{
    const struct el_hw_engine *hw = hw_engine(s->engine_class);
    uint32_t entry = slot_entry(e, s), *state = (uint32_t *)s->page[LRC_STATE_OFFSET / RENDER_PAGE];
    uint32_t *ring = (uint32_t *)((uint8_t *)s->page[EL_IMAGE_PAGES] + s->tail);
    uint32_t seqno_at = address(e->ggtt + (hw->lrc == LRC_COPY)) + SEQNO_OFFSET;

    memset(ring, 0, REQUEST_BYTES);                 /* no-ops after the request */
    static struct lrc_load load[IGD_CLIENT_REGS];  /* not on the stack; the engine lock is held */
    uint32_t loads = hw->lrc == LRC_RENDER ? client_loads(e, s->file, load) : 0;
    uint32_t save[IGD_CLIENT_REGS], nsave = 0;
    if (e->saving) {
        nsave = found_regs(save, NULL);
        uint32_t *word = (uint32_t *)((uint8_t *)e->hwsp[0] + FOUND_OFFSET);
        for (uint32_t i = 0; i < nsave; i++) word[i] = NOT_STORED;
        e->mem->flush(e->mem->ctx, word, 4 * nsave);
    }
    lrc_request(ring, hw->lrc, job->batch, seqno_at, ++e->seqno, !s->ran, load, loads, save, nsave,
                address(e->ggtt) + FOUND_OFFSET);
    e->mem->flush(e->mem->ctx, ring, REQUEST_BYTES);
    s->tail = (s->tail + REQUEST_BYTES) % RING_BYTES;

    e->mem->flush(e->mem->ctx, state, RENDER_PAGE); /* the engine may have saved into it: read it again */
    state[CTX_RING_TAIL] = s->tail;
    state[CTX_PDP0_UDW] = (uint32_t)(job->pml4 >> 32);     /* the address space of this job, whatever was saved */
    state[CTX_PDP0_LDW] = (uint32_t)job->pml4;
    if (s->ran) lrc_state_resume(state);
    e->mem->flush(e->mem->ctx, state, RENDER_PAGE);
    s->ran = true;
    s->pml4 = job->pml4;

    step(e, "set up the engine (PAT 0x4800..0x480c; engine base + 0x29c, 0x80, 0x9c)");
    set_up(e, hw);
    step(e, "workarounds, the MOCS tables and the registers batches may write (drivers/intel/gt.c)");
    set_up_gt(e);
    deny_probe(e, s->file);
    step(e, "submit the context (engine base + 0x510..0x51c, then 0x550)");
    uint64_t desc = lrc_descriptor(address(entry), (uint32_t)(s - e->slot) + 1, hw->lrc);
    wr(e, hw->base + EL_SQ + 8, 0);                 /* the second port first, empty */
    wr(e, hw->base + EL_SQ + 12, 0);
    wr(e, hw->base + EL_SQ, (uint32_t)desc);
    wr(e, hw->base + EL_SQ + 4, (uint32_t)(desc >> 32));
    e->started = e->hw.time_us(e->hw.ctx);
    wr(e, hw->base + EL_CONTROL, EL_LOAD);
}

static bool wait_job(struct igd_execlists *e, const struct el_hw_engine *hw);

static char *put_text(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}

static char *put_hex(char *p, uint32_t v)
{
    for (int shift = 28; shift >= 0; shift -= 4) *p++ = "0123456789abcdef"[v >> shift & 15];
    return p;
}

/* A context from the default image restores all of it, so the engine goes on past the place where an image that
 * restores nothing is ended. What the saved image holds there, and where it has an end command, is logged: once, and
 * again if a later image makes the engine fall back. False: the engine must not restore this image whole (not a
 * command at the place, or no end command behind it). */
static bool check_default(struct igd_execlists *e, int d)
{
    const uint32_t words = RENDER_PAGE / 4, first = LRC_STATE_OFFSET / RENDER_PAGE;
    uint32_t at = lrc_end_place(d ? LRC_COPY : LRC_RENDER), end = 0;
    const uint32_t *state = e->defaults[d][first];
    for (uint32_t i = at; !end && i < (EL_IMAGE_PAGES - first) * words; i++)
        if (lrc_is_end(((const uint32_t *)e->defaults[d][first + i / words])[i % words])) end = i;
    bool command = lrc_is_command(state[at]), ok = command && end;
    if (e->default_logged[d] && (ok || e->short_default[d])) return ok;
    e->default_logged[d] = true;

    const char *name = d ? "copy" : "render";
    char line[200], *p = put_text(put_text(line, "default image "), name);
    p = put_hex(put_text(p, ": place 0x"), at);
    p = end ? put_hex(put_text(p, ", end command at 0x"), end) : put_text(p, ", end command: none");
    p = put_hex(put_text(p, ", image bytes 0x"), EL_IMAGE_PAGES * RENDER_PAGE);
    *put_text(p, ", dword at the place") = 0;
    say(e, line, state[at]);
    p = put_text(put_text(line, "default image "), name);
    p = put_text(p, ": dwords from place - 2:");
    for (uint32_t i = at - 2; i <= at + 4; i++) p = put_hex(put_text(p, " 0x"), state[i]);
    *put_text(p, ", place") = 0;
    say(e, line, at);
    p = put_text(put_text(line, "default image "), name);
    if (!ok) {
        p = put_text(p, command ? " FALLBACK: no end command" : " FALLBACK: no command at the place");
        *put_text(p, ": contexts load only the first part (igdiso may FAIL), only root submits") = 0;
        say(e, line, state[at]);
    } else if (end == at) {
        *put_text(p, ": the end command is at the place: contexts load only the first part (igdiso may FAIL)") = 0;
        say(e, line, state[at]);
    }
    return ok;
}

/* Record what a context of this engine starts from. Forcewake held, the engine idle. Two contexts that run no batch:
 * the switch to the second has the first one's state saved, as i915 makes it (__engines_record_defaults). */
static bool record_default(struct igd_execlists *e, const struct igd_job *like)
{
    int d = hw_engine(like->engine_class)->lrc == LRC_COPY;
    static const char file;
    struct el_slot *first = NULL;
    for (int n = 0; n < 2; n++) {
        struct igd_job job = { &file, (uint32_t)n, like->engine_class, like->pml4, 0, DEFAULT_OWNER, false };
        struct el_slot *s = make(e, &job);
        if (!s) break;
        e->running = s;
        e->running_pml4 = job.pml4;
        e->saving = !n && !d && !e->found_read;    /* the render engine's ring, before any program's batch */
        run(e, s, &job);
        bool saving = e->saving, ran = wait_job(e, hw_engine(job.engine_class));
        e->saving = false;
        if (ran && saving) found_take(e);
        if (!ran) {
            say(e, "the engine did not run its first context", job.engine_class);
            e->client = NULL;
            if (!reset(e, hw_engine(job.engine_class))) lose(e, hw_engine(job.engine_class)->base);
            break;
        }
        if (!n) first = s;
        else {
            bool ok = true;
            for (int i = 0; i < EL_IMAGE_PAGES && ok; i++)
                ok = e->defaults[d][i] || (e->defaults[d][i] = e->mem->page(e->mem->ctx));
            if (!ok) break;
            for (int i = 0; i < EL_IMAGE_PAGES; i++) {
                e->mem->flush(e->mem->ctx, first->page[i], RENDER_PAGE);
                memcpy(e->defaults[d][i], first->page[i], RENDER_PAGE);
            }
            if (!check_default(e, d)) e->short_default[d] = true;
            e->have_default[d] = true;
        }
    }
    e->running = NULL;
    e->running_pml4 = 0;
    for (int i = 0; i < EL_SLOTS && e->state == EL_READY; i++)
        if (e->slot[i].file == &file) drop(e, &e->slot[i]);
    return e->have_default[d];
}

/* Without the engine's lock, which a running job holds: a stale answer only means that the job fails later */
static int el_admit(void *ctx, struct igd_job *job)
{
    struct igd_execlists *e = ctx;
    if (e->stopping || e->state == EL_LOST) return -C3_EIO;
    const struct el_slot *s = e->state == EL_READY ? find(e, job) : NULL;
    return !s ? 1 : s->banned ? -C3_EIO : 0;
}

static int el_submit(void *ctx, const struct igd_job *job, struct gpu_fence *fence)
{
    struct igd_execlists *e = ctx;
    int err = -C3_EIO;
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_IDLE && !e->stopping) start(e);
    e->entered = e->hw.time_us(e->hw.ctx);
    if (e->stopping) err = -C3_EIO;
    else if (e->state == EL_IDLE) err = e->refusal ? -C3_ENODEV : -C3_ENOMEM;
    else if (e->state == EL_REFUSED) err = -C3_ENODEV;
    else if (e->state == EL_READY && fw_get(e)) {
        clock_ask(e, e->clock.range.rp0);       /* before the batch: a short one does not wait for a ramp */
        /* no program's context before the engine's default state is known: it would inherit whatever is there */
        if (!e->have_default[hw_engine(job->engine_class)->lrc == LRC_COPY] && !e->no_default) record_default(e, job);
        struct el_slot *s = find(e, job);
        if (!e->have_default[hw_engine(job->engine_class)->lrc == LRC_COPY] && !e->no_default) s = NULL, err = -C3_EIO;
        else if (e->short_default[hw_engine(job->engine_class)->lrc == LRC_COPY] && job->program)
            s = NULL, err = -C3_EPERM;          /* registers may carry over: between root's programs only */
        else {
        if (!s) s = make(e, job);
        if (!s) err = e->state == EL_LOST ? -C3_EIO : -C3_ENOMEM;
        }
        if (!s) ;
        else if (!s->banned) {                      /* a banned context answers -EIO, as i915 does */
            e->running = s;
            e->running_pml4 = job->pml4;
            e->fence = fence;
            run(e, s, job);
            return 0;                               /* lock and forcewake stay until finish() */
        }
        clock_idle_later(e);                        /* nothing runs: the clock asked for above comes down */
        fw_put(e);
    }
    e->hw.unlock(e->hw.ctx);
    return err;
}

/* The request's last write is in memory and the engine has switched the context out */
static bool job_done(struct igd_execlists *e, const struct el_hw_engine *hw)
{
    const uint8_t *hwsp = e->hwsp[hw->lrc == LRC_COPY];
    const volatile uint32_t *seqno = (const volatile uint32_t *)(hwsp + SEQNO_OFFSET);
    e->mem->flush(e->mem->ctx, hwsp + SEQNO_OFFSET, sizeof(*seqno));
    uint32_t mode = rd(e, hw->base + EL_MI_MODE);
    return *seqno == e->seqno && mode != 0xffffffffu && (mode & EL_MODE_IDLE);
}

static bool wait_job(struct igd_execlists *e, const struct el_hw_engine *hw)
{
    uint64_t begin = e->hw.time_us(e->hw.ctx);
    for (;;) {
        if (job_done(e, hw)) return true;
        uint64_t waited = e->hw.time_us(e->hw.ctx) - begin;
        if (waited >= EL_JOB_TIMEOUT_MS * 1000ull) return false;
        if (waited < SPIN_US) e->hw.delay_us(e->hw.ctx, 5);
        else e->hw.sleep_ms(e->hw.ctx, 1);
    }
}

/* What the engine shows of a job it did not finish. Read before the reset, which clears most of it; forcewake
 * held. The sequence number tells a batch that did not run through from one whose completion was not written. */
static void report(struct igd_execlists *e, const struct el_hw_engine *hw, const struct el_slot *s)
{
    static const struct { const char *name; uint32_t reg; } regs[] = {
        { "  HEAD", EL_HEAD }, { "  TAIL", EL_TAIL }, { "  CTL", EL_CTL }, { "  START", EL_START },
        { "  ACTHD", EL_ACTHD }, { "  ACTHD high", EL_ACTHD_UDW }, { "  IPEIR", EL_IPEIR },
        { "  IPEHR", EL_IPEHR }, { "  EIR", EL_EIR }, { "  MI_MODE", EL_MI_MODE },
        { "  EXECLIST_STATUS low", EL_EXECLIST_STATUS }, { "  EXECLIST_STATUS high", EL_EXECLIST_STATUS + 4 },
        { "  BBADDR", EL_BBADDR }, { "  BBADDR high", EL_BBADDR_UDW }, { "  DMA_FADD", EL_DMA_FADD },
        { "  INSTDONE", EL_INSTDONE }, { "  INSTPS", EL_INSTPS } };
    static const struct { const char *name; uint32_t reg; } shared[] = {       /* not of one engine */
        { "  SC_INSTDONE", EL_SC_INSTDONE }, { "  SAMPLER_INSTDONE", EL_SAMPLER_INSTDONE },
        { "  ROW_INSTDONE", EL_ROW_INSTDONE }, { "  RING_FAULT", EL_RING_FAULT },
        { "  FAULT_TLB_DATA0", EL_FAULT_TLB_DATA0 }, { "  FAULT_TLB_DATA1", EL_FAULT_TLB_DATA1 },
        { "  AUX_ERR", EL_AUX_ERR }, { "  GAM_DONE", EL_GAM_DONE } };
    for (unsigned i = 0; i < sizeof(regs) / sizeof(*regs); i++) say(e, regs[i].name, rd(e, hw->base + regs[i].reg));
    for (unsigned i = 0; i < sizeof(shared) / sizeof(*shared); i++) say(e, shared[i].name, rd(e, shared[i].reg));
    const uint32_t *state = (const uint32_t *)s->page[LRC_STATE_OFFSET / RENDER_PAGE];
    e->mem->flush(e->mem->ctx, state, RENDER_PAGE);
    say(e, "  ring head saved in the context image", state[CTX_RING_HEAD]);
    say(e, "  ring tail submitted", s->tail);
    say(e, "  sequence number expected", e->seqno);
    say(e, "  sequence number in the status page",
        *(const volatile uint32_t *)((const uint8_t *)e->hwsp[hw->lrc == LRC_COPY] + SEQNO_OFFSET));
}

/* Means since the take-over */
static void report_times(struct igd_execlists *e)
{
    say(e, "batches since the engines were taken", e->jobs);
    say(e, "mean submit, us", (uint32_t)(e->submit_us / e->jobs));
    say(e, "mean GPU, us", (uint32_t)(e->gpu_us / e->jobs));
    say(e, "longest GPU, us", e->longest_us);
    say(e, "mean release, us", (uint32_t)(e->release_us / e->jobs));
}

static bool el_finish(void *ctx)
{
    struct igd_execlists *e = ctx;
    struct el_slot *s = e->running;
    struct gpu_fence *fence = e->fence;
    const struct el_hw_engine *hw = hw_engine(s->engine_class);
    bool ok = wait_job(e, hw);
    if (ok) {
        uint32_t us = (uint32_t)(e->hw.time_us(e->hw.ctx) - e->started);
        e->gpu_us += us;
        e->submit_us += e->started - e->entered;
        if (us > e->longest_us) e->longest_us = us;
        if (!e->hw.step && e->jobs < 4) {       /* the first ones one by one */
            say(e, "batch: submit, us", (uint32_t)(e->started - e->entered));
            say(e, "batch: GPU, us", us);
        }
        /* every batch of a guarded run; otherwise the first only: a program draws many times a second */
        if (!e->jobs++ || e->hw.step) say(e, "the batch finished; sequence number", e->seqno);
        /* a batch can end and still have been refused something: say so, or a wrong picture has no trace */
        uint32_t eir = rd(e, hw->base + EL_EIR), fault = rd(e, EL_RING_FAULT);
        if (eir) say(e, "  but EIR reads", eir);
        if (fault & 1) {
            say(e, "  but a fault is recorded: RING_FAULT", fault);
            say(e, "  FAULT_TLB_DATA0", rd(e, EL_FAULT_TLB_DATA0));
            say(e, "  FAULT_TLB_DATA1", rd(e, EL_FAULT_TLB_DATA1));
        }
    } else {
        say(e, "a batch did not finish: resetting the engine; context", s->context);
        report(e, hw, s);
        s->banned = true;
        s->resets++;
        e->client = NULL;                       /* the request may not have got to its register loads */
        if (!reset(e, hw)) lose(e, hw->base);
        e->clock.asked = 0;                     /* asked again, whatever the reset left of it */
        clock_ask(e, e->clock.range.rp0);
    }
    clock_idle_later(e);
    uint64_t done = e->hw.time_us(e->hw.ctx);
    fw_put(e);
    uint64_t now = e->hw.time_us(e->hw.ctx);
    e->release_us += now - done;
    if (!e->hw.step && e->jobs && now - e->reported >= REPORT_US) {
        e->reported = now;
        report_times(e);
    }
    e->last_ok = ok;
    e->running = NULL;
    e->running_pml4 = 0;
    e->hw.unlock(e->hw.ctx);
    if (fence) gpu_fence_signal(fence, ok);    /* without the lock: this may free buffers, which asks to invalidate */
    return ok;
}

static bool el_busy(void *ctx, uint64_t pml4) { return ((struct igd_execlists *)ctx)->running_pml4 == pml4; }

/* Engine lock held. The slots keep their pages: make() or igd_execlists_stop() unmaps them. */
static void forget(struct igd_execlists *e, const void *file, uint32_t context)
{
    if (e->client == file && context == IGD_ALL_CONTEXTS) e->client = NULL;    /* the address will be reused */
    for (int i = 0; i < EL_SLOTS; i++) {
        struct el_slot *s = &e->slot[i];
        if (s->file != file || (context != IGD_ALL_CONTEXTS && s->context != context)) continue;
        s->file = NULL;
        s->context = 0;
        s->engine_class = 0;
        s->banned = s->ran = false;
        s->tail = s->resets = 0;
        s->pml4 = 0;
    }
}

static void el_release(void *ctx, const void *file, uint32_t context)
{
    struct igd_execlists *e = ctx;
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_READY && fw_get(e)) {
        for (int i = 0; i < EL_SLOTS; i++) {
            struct el_slot *s = &e->slot[i];
            if (e->state == EL_READY && s->file == file && (context == IGD_ALL_CONTEXTS || s->context == context))
                drop(e, s);
        }
        fw_put(e);
    }
    forget(e, file, context);               /* what could not be unmapped: the address of 'file' will be reused */
    if (e->give_back && context == IGD_ALL_CONTEXTS) igd_execlists_stop(e);
    e->hw.unlock(e->hw.ctx);
}

void igd_execlists_forget(struct igd_execlists *e, const void *file, uint32_t context)
{
    e->hw.lock(e->hw.ctx);
    forget(e, file, context);
    e->hw.unlock(e->hw.ctx);
}

bool igd_execlists_at_rest(const struct igd_execlists *e) { return e->state == EL_IDLE || e->state == EL_REFUSED; }

static uint32_t el_resets(void *ctx, const void *file, uint32_t context)
{
    struct igd_execlists *e = ctx;
    uint32_t n = 0;
    e->hw.lock(e->hw.ctx);
    for (int i = 0; i < EL_SLOTS; i++)
        if (e->slot[i].file == file && e->slot[i].context == context) n += e->slot[i].resets;
    e->hw.unlock(e->hw.ctx);
    return n;
}

bool igd_execlists_has_image(struct igd_execlists *e, const void *file, uint32_t context)
{
    bool found = false;
    e->hw.lock(e->hw.ctx);
    for (int i = 0; i < EL_SLOTS; i++) {
        const struct el_slot *s = &e->slot[i];
        if (!s->file || (file && s->file != file) || (context != IGD_ALL_CONTEXTS && s->context != context))
            continue;
        found = true;
    }
    e->hw.unlock(e->hw.ctx);
    return found;
}

bool igd_execlists_cached(struct igd_execlists *e, uint64_t pml4)
{
    bool found = false;
    e->hw.lock(e->hw.ctx);
    for (int i = 0; i < EL_SLOTS; i++)
        found |= e->slot[i].file && e->slot[i].ran && e->slot[i].pml4 == pml4;
    e->hw.unlock(e->hw.ctx);
    return found;
}

void igd_execlists_invalidate(struct igd_execlists *e, uint64_t pml4)
{
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_READY && igd_execlists_cached(e, pml4) && fw_get(e)) {
        step(e, "invalidate the engines' TLBs (0x0ced8, 0x0cee4)");
        wr(e, EL_TLB_INV_RENDER, 1);
        wr(e, EL_TLB_INV_COPY, 1);
        if (!wait_reg(e, EL_TLB_INV_RENDER, 1, 0, RESET_TIMEOUT_US) ||
            !wait_reg(e, EL_TLB_INV_COPY, 1, 0, RESET_TIMEOUT_US)) {
            /* the GPU may still translate to pages that are about to be freed: they must not be reused */
            say(e, "TLB invalidation did not finish: nothing runs until the machine restarts", 0);
            e->state = EL_LOST;
            stop_rings(e);
        }
        fw_put(e);
    }
    e->hw.unlock(e->hw.ctx);
}

/* Both engines reset, forcewake held: their registers, the PAT and gt.c's as they were, then the range of the global
 * GTT cleared, which nothing points into any more. False: the range stays mapped, and the GPU counts as lost. */
static bool put_back(struct igd_execlists *e)
{
    restore(e, EL_RCS_BASE, 0);
    restore(e, EL_BCS_BASE, 1);
    for (uint32_t i = 0; i < 4; i++) wr(e, EL_PAT(i), e->before_pat[i]);
    restore_gt(e);
    clock_give_back(e);
    bool lost = e->state == EL_LOST;            /* an entry of a context could not be taken away: all stays mapped */
    bool cleared = !lost && clear_range(e);
    wr(e, EL_TLB_INV_RENDER, 1);
    wr(e, EL_TLB_INV_COPY, 1);
    wait_reg(e, EL_TLB_INV_RENDER, 1, 0, RESET_TIMEOUT_US);
    wait_reg(e, EL_TLB_INV_COPY, 1, 0, RESET_TIMEOUT_US);
    if (cleared) e->touched = false;
    else if (!lost) {
        say(e, "a global GTT entry cannot be cleared: nothing runs until the machine restarts", e->ggtt);
        e->state = EL_LOST;
    }
    return cleared;
}

bool igd_execlists_shutdown(struct igd_execlists *e)
{
    e->stopping = true;
    if (e->state == EL_LOST) {
        say(e, "shutdown: the GPU is lost; its mappings and memory stay as they are", 0);
        return false;
    }
    if (!e->touched) return true;
    e->hw.step = NULL;                          /* a step of guarded mode sleeps */
    if (!fw_get(e)) {
        say(e, "shutdown: the GPU does not wake; its mappings and memory stay as they are", 0);
        return false;
    }
    if (e->running) {
        const struct el_hw_engine *hw = hw_engine(e->running->engine_class);
        uint64_t end = e->hw.time_us(e->hw.ctx) + EL_STOP_WAIT_US;
        bool done;
        while (!(done = job_done(e, hw)) && e->hw.time_us(e->hw.ctx) < end) e->hw.delay_us(e->hw.ctx, 10);
        if (!done) say(e, "shutdown: a batch still runs, it is reset; context", e->running->context);
    }
    /* both, whatever the first answers: each one stopped is one less that writes */
    bool render = reset(e, &render_engine), copy = reset(e, &copy_engine);
    render = render && halted(e, &render_engine);
    copy = copy && halted(e, &copy_engine);
    bool stopped = render && copy;
    if (!stopped) {
        say(e, "shutdown: an engine cannot be reset or did not halt; halted, render and copy", render << 1 | copy);
        e->state = EL_LOST;
    } else if ((stopped = put_back(e))) {
        e->state = EL_IDLE;
        say(e, "shutdown: the engines are stopped and as they were, the global GTT range is clear", 0);
    }
    fw_put(e);
    return stopped;
}

void igd_execlists_stop(struct igd_execlists *e)
{
    e->hw.lock(e->hw.ctx);
    bool used = false;
    for (int i = 0; i < EL_SLOTS; i++) used |= e->slot[i].file != NULL;
    if (e->state == EL_READY && !used && fw_get(e)) {
        if (e->jobs) report_times(e);
        step(e, "put the engines back: reset both, restore their registers, the PAT and gt.c's; unmap the status pages");
        if (reset(e, &render_engine) && reset(e, &copy_engine)) {
            for (int i = 0; i < EL_SLOTS; i++)
                if (e->state == EL_READY && e->slot[i].page[0]) drop(e, &e->slot[i]);   /* left by forget() */
            if (put_back(e)) {
                e->state = EL_IDLE;
                say(e, "the engines are as they were", 0);
            }
        } else lose(e, 0);
        fw_put(e);
    }
    e->hw.unlock(e->hw.ctx);
}

bool igd_execlists_lost(const struct igd_execlists *e) { return e->state == EL_LOST; }

static bool el_lost(void *ctx) { return igd_execlists_lost(ctx); }

#define WATCH_LOOKS     4           /* at an engine's head, HALT_GAP_US apart */

/* Forcewake held. Where the engine is: true when that differs between the looks, or from the last call's. */
static bool moved(struct igd_execlists *e, int n)
{
    uint32_t base = n ? EL_BCS_BASE : EL_RCS_BASE, now[3];
    static const uint32_t at[3] = { EL_HEAD, EL_ACTHD, EL_ACTHD_UDW };
    bool changed = false;
    for (int look = 0; look < WATCH_LOOKS; look++) {
        if (look) e->hw.delay_us(e->hw.ctx, HALT_GAP_US);
        for (int i = 0; i < 3; i++) {
            now[i] = rd(e, base + at[i]);
            if ((look || e->watched) && now[i] != e->seen_at[n][i]) changed = true;
            e->seen_at[n][i] = now[i];
        }
    }
    return changed;
}

uint32_t igd_execlists_watch(struct igd_execlists *e)
{
    uint32_t found = 0;
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_LOST) {
        /* the table lies in BAR0 and needs no forcewake: it is checked even when the GPU does not wake */
        uint32_t count = e->ggtt ? EL_GGTT_PAGES + 2 * EL_GGTT_GUARD : 0;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t v = read_pte(e, e->ggtt - EL_GGTT_GUARD + i);
            if (!e->watched) e->seen_gtt[i] = v;
            else if (v != e->seen_gtt[i] && !(found & EL_WATCH_GGTT)) {
                found |= EL_WATCH_GGTT;
                e->hw.entry(e->hw.ctx, e->ggtt - EL_GGTT_GUARD + i, v);
            }
        }
        if (fw_get(e)) {
            stop_rings(e);
            uint32_t fault[3] = { rd(e, EL_RING_FAULT), rd(e, EL_FAULT_TLB_DATA0), rd(e, EL_FAULT_TLB_DATA1) };
            if (!e->fault_known) memcpy(e->seen_fault, fault, sizeof(fault)), e->fault_known = true;
            else if ((fault[0] & 1) && memcmp(e->seen_fault, fault, sizeof(fault))) found |= EL_WATCH_FAULT;
            for (int n = 0; n < 2; n++) {
                e->moving[n] = moved(e, n) ? (uint8_t)(e->moving[n] < 2 ? e->moving[n] + 1 : 2) : 0;
                if (e->moving[n] >= 2) found |= EL_WATCH_RUNNING;
            }
            e->watched = true;
            fw_put(e);
        }
    }
    e->hw.unlock(e->hw.ctx);
    return found;
}

uint32_t igd_execlists_peek(struct igd_execlists *e, uint32_t reg)
{
    uint32_t v = 0xffffffffu;
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_READY && fw_get(e)) {
        v = rd(e, reg);
        fw_put(e);
    }
    e->hw.unlock(e->hw.ctx);
    return v;
}

void igd_execlists_poke(struct igd_execlists *e, uint32_t reg, uint32_t v)
{
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_READY && fw_get(e)) {
        e->probing = true;
        wr(e, reg, v);
        e->probing = false;
        fw_put(e);
    }
    e->hw.unlock(e->hw.ctx);
}

void igd_execlists_deny(struct igd_execlists *e, const void *file, bool on)
{
    e->hw.lock(e->hw.ctx);
    e->deny.file = file;
    e->deny.on = file && on;
    e->deny.held = 0;
    if (!file && e->state == EL_READY && fw_get(e)) {
        const struct igd_reg *slot = igd_gt_regs() + IGD_NONPRIV_FIRST(0) + IGD_DENY_SLOT;
        wr(e, slot->reg, slot->value);
        fw_put(e);
    }
    e->hw.unlock(e->hw.ctx);
}

volatile uint32_t *igd_execlists_probe_words(struct igd_execlists *e, uint8_t engine_class, uint32_t *ggtt_address)
{
    if (e->state != EL_READY) return NULL;
    int copy = hw_engine(engine_class)->lrc == LRC_COPY;
    *ggtt_address = address(e->ggtt + copy) + PROBE_OFFSET;
    return (volatile uint32_t *)((uint8_t *)e->hwsp[copy] + PROBE_OFFSET);
}

void igd_execlists_clock(struct igd_execlists *e, struct igd_clock_reading *r, bool wake)
{
    r->cap = rd(e, EL_RP_STATE_CAP);
    r->status = rd(e, EL_RPSTAT1);
    r->limits = rd(e, EL_PERF_LIMIT_REASONS);
    r->core = rd(e, EL_GT_CORE_STATUS);         /* before the GT is woken */
    r->rc6_time = rd(e, EL_GT_RC6_TIME);
    r->sa = rd(e, EL_SA_PERF_STATUS);
    bool awake = false;
    if (wake) {
        e->hw.lock(e->hw.ctx);
        uint32_t found;
        awake = (e->state == EL_IDLE || e->state == EL_READY) && !e->stopping && e->hw.powered(e->hw.ctx) &&
                !fw_held(e, &found) && fw_get(e);
    }
    r->lost = e->state == EL_LOST;
    r->request = r->control = r->rc_control = 0;
    if (!r->lost) {
        r->request = rd(e, EL_RPNSWREQ);
        r->control = rd(e, EL_RP_CONTROL);
        r->rc_control = rd(e, EL_RC_CONTROL);
    }
    if (awake) {
        r->status = rd(e, EL_RPSTAT1);          /* and what it runs at when awake */
        fw_put(e);
    }
    if (wake) e->hw.unlock(e->hw.ctx);
}

/* Only once the engines are taken over: asking the time takes nothing over */
static int el_timestamp(void *ctx, bool composer, uint64_t *value)
{
    struct igd_execlists *e = ctx;
    int err = -C3_ENODEV;
    e->hw.lock(e->hw.ctx);
    if (e->state == EL_READY && fw_get(e)) {
        *value = timestamp(e);
        fw_put(e);
        err = 0;
    }
    e->hw.unlock(e->hw.ctx);
    return err;
}

const struct igd_engine *igd_execlists_init(struct igd_execlists *e, const struct igd_hw *hw,
                                            const struct igd_mem *mem)
{
    e->hw = *hw;
    e->mem = mem;
    e->engine = (struct igd_engine){ .ctx = e, .admit = el_admit, .submit = el_submit, .finish = el_finish, .busy = el_busy,
                                     .release = el_release, .resets = el_resets,
                                     .timestamp = el_timestamp, .lost = el_lost };
    return &e->engine;
}
