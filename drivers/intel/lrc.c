/* lrc.h. The layout and the command encodings are those of Linux i915 v6.12, restated (NOTICE.md):
 * gt/intel_lrc.c, gt/intel_lrc.h, gt/intel_gpu_commands.h, gt/intel_engine_regs.h, gt/gen8_engine_cs.c and .h.
 * On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stddef.h>
#include "lrc.h"
#include "gt.h"

/* ---- the register state ---- */

#define MI(opcode, flags)       ((uint32_t)(opcode) << 23 | (flags))
#define MI_LOAD_REGISTER_IMM(n) MI(0x22, 2 * (n) - 1)
#define LRI_FORCE_POSTED        (1u << 12)
#define LRI_CS_MMIO             (1u << 19)      /* register offsets are relative to the engine */

/* One MI_LOAD_REGISTER_IMM of the image, after 'skip' words of no-ops. The engine saves into the same places. */
struct block {
    uint8_t skip, posted, count;
    const uint16_t *reg;                        /* offsets from the engine's base */
};

static const uint16_t ring_regs[] = {           /* context control, ring, batch buffer state */
    0x244, 0x034, 0x030, 0x038, 0x03c, 0x168, 0x140, 0x110, 0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4 };
static const uint16_t pdp_regs[] = {            /* timestamp, the four page directory pointers */
    0x3a8, 0x28c, 0x288, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270 };
static const uint16_t render_regs[] = { 0x1b0, 0x5a8, 0x5ac };
static const uint16_t power_regs[] = { 0x0c8 };
static const uint16_t general_regs[] = {
    0x588, 0x588, 0x588, 0x588, 0x588, 0x588, 0x028, 0x09c, 0x0c0, 0x178, 0x17c, 0x358, 0x170, 0x150, 0x154,
    0x158, 0x41c, 0x600, 0x604, 0x608, 0x60c, 0x610, 0x614, 0x618, 0x61c, 0x620, 0x624, 0x628, 0x62c, 0x630,
    0x634, 0x638, 0x63c, 0x640, 0x644, 0x648, 0x64c, 0x650, 0x654, 0x658, 0x65c, 0x660, 0x664, 0x668, 0x66c,
    0x670, 0x674, 0x678, 0x67c, 0x068, 0x084 };

#define BLOCK(skip, posted, regs)   { skip, posted, sizeof(regs) / sizeof((regs)[0]), regs }
static const struct block render_image[] = {
    BLOCK(1, 1, ring_regs), BLOCK(5, 1, pdp_regs), BLOCK(0, 1, render_regs), BLOCK(6, 0, power_regs),
    BLOCK(13, 1, general_regs) };
static const struct block copy_image[] = { BLOCK(1, 1, ring_regs), BLOCK(5, 1, pdp_regs) };

#define RENDER_BASE     0x02000u
#define COPY_BASE       0x22000u

#define MASKED_ON(bit)  ((uint32_t)(bit) << 16 | (bit))
#define MASKED_OFF(bit) ((uint32_t)(bit) << 16)
#define CTRL_RESTORE_INHIBIT    (1u << 0)
#define CTRL_NO_SYNC_SWITCH     (1u << 3)
#define STOP_RING               (1u << 8)
#define RING_VALID              1u
#define MI_BATCH_BUFFER_END     MI(0x0a, 0)

uint32_t lrc_end_place(enum lrc_engine engine)
{
    const struct block *block = engine == LRC_RENDER ? render_image : copy_image;
    uint32_t blocks = engine == LRC_RENDER ? sizeof(render_image) / sizeof(*block)
                                           : sizeof(copy_image) / sizeof(*block);
    uint32_t at = engine == LRC_RENDER;         /* the render image ends one word further on */
    for (uint32_t b = 0; b < blocks; b++) at += block[b].skip + 1 + 2 * block[b].count;
    return at;
}

void lrc_state_end(uint32_t *state, enum lrc_engine engine) { state[lrc_end_place(engine)] = MI_BATCH_BUFFER_END | 1; }

bool lrc_is_end(uint32_t v) { return (v & ~1u) == MI_BATCH_BUFFER_END; }

/* Bits 31:29 name the command's type: i915's INSTR_MI_CLIENT, INSTR_BC_CLIENT and INSTR_RC_CLIENT */
bool lrc_is_command(uint32_t v) { return v >> 29 == 0 || v >> 29 == 2 || v >> 29 == 3; }

void lrc_state_init(uint32_t *state, enum lrc_engine engine, uint32_t ring_gtt, uint32_t ring_size, uint64_t pml4,
                    bool from_default)
{
    const struct block *block = engine == LRC_RENDER ? render_image : copy_image;
    uint32_t blocks = engine == LRC_RENDER ? sizeof(render_image) / sizeof(*block)
                                           : sizeof(copy_image) / sizeof(*block);
    uint32_t base = engine == LRC_RENDER ? RENDER_BASE : COPY_BASE, at = 0;
    for (uint32_t b = 0; b < blocks; b++) {
        at += block[b].skip;
        state[at++] = MI_LOAD_REGISTER_IMM(block[b].count) | LRI_CS_MMIO | (block[b].posted ? LRI_FORCE_POSTED : 0);
        for (uint32_t i = 0; i < block[b].count; i++, at += 2) state[at] = base + block[b].reg[i];
    }
    /* A saved image goes on from here with the rest of the engine's registers: ending the batch here would leave
     * them as the last context had them. i915 ends it only where nothing is restored (set_offsets()). */
    if (!from_default) lrc_state_end(state, engine);

    state[CTX_CONTEXT_CONTROL] = MASKED_ON(CTRL_NO_SYNC_SWITCH) | MASKED_OFF(CTRL_RESTORE_INHIBIT) |
                                 (from_default ? 0 : CTRL_RESTORE_INHIBIT);
    state[CTX_RING_HEAD] = 0;
    state[CTX_RING_TAIL] = 0;
    state[CTX_RING_START] = ring_gtt;
    state[CTX_RING_CTL] = (ring_size - 4096) | RING_VALID;
    state[CTX_PDP0_UDW] = (uint32_t)(pml4 >> 32);   /* 48 bits: PDP0 holds the PML4, the others are unused */
    state[CTX_PDP0_LDW] = (uint32_t)pml4;
    if (engine == LRC_RENDER) {
        state[CTX_MI_MODE + 1] = MASKED_OFF(STOP_RING);
        state[CTX_R_PWR_CLK_STATE] = IGD_RPCS_ONE_SLICE;
    }
}

/* The value of register 'reg' (an absolute offset) in a register state, or NULL: the image does not hold it */
uint32_t *lrc_state_value(uint32_t *state, uint32_t words, uint32_t reg)
{
    for (uint32_t at = 0; at + 1 < words; ) {
        uint32_t h = state[at];
        if (h >> 23 != 0x22) { at++; continue; }
        uint32_t n = ((h & 0xff) + 1) / 2;
        for (uint32_t i = 0; i < n && at + 2 + 2 * i < words; i++)
            if (state[at + 1 + 2 * i] == reg) return &state[at + 2 + 2 * i];
        at += 1 + 2 * n;
    }
    return NULL;
}

void lrc_state_resume(uint32_t *state)
{
    state[CTX_CONTEXT_CONTROL] = MASKED_ON(CTRL_NO_SYNC_SWITCH) | MASKED_OFF(CTRL_RESTORE_INHIBIT);
}

/* ---- the descriptor ---- */

#define DESC_VALID          (1ull << 0)
#define DESC_FORCE_RESTORE  (1ull << 2)
#define DESC_64B_PPGTT      (3ull << 3)
#define DESC_PRIVILEGE      (1ull << 8)
#define DESC_ID_SHIFT       37              /* Gen11 and 12 */
#define DESC_CLASS_SHIFT    61
#define HW_CLASS_COPY       3               /* render is 0 */

uint64_t lrc_descriptor(uint32_t image_gtt, uint32_t id, enum lrc_engine engine)
{
    return image_gtt | DESC_VALID | DESC_PRIVILEGE | DESC_64B_PPGTT | DESC_FORCE_RESTORE |
           (uint64_t)id << DESC_ID_SHIFT | (uint64_t)(engine == LRC_COPY ? HW_CLASS_COPY : 0) << DESC_CLASS_SHIFT;
}

/* ---- one request ---- */

#define MI_NOOP                 0u
#define MI_USER_INTERRUPT       MI(0x02, 0)
#define MI_ARB_CHECK            MI(0x05, 0)
#define MI_ARB_ON_OFF           MI(0x08, 0)
/* The low bits of a header are the command's length in words minus 2. With a 64-bit address this one has four
 * words; with a length of three the engine takes no value, so a store after the batch never happens. */
#define MI_FLUSH_DW             MI(0x26, 2)
#define MI_SUSPEND_FLUSH_OFF    MI(0x0b, 0)
#define MI_FORCE_WAKEUP         MI(0x1d, 0)
#define FORCE_WAKEUP_NONE       (0x031fu << 16)     /* every well a batch can ask for: not asked for */
#define MI_BATCH_BUFFER_START   MI(0x31, 1)
#define MI_STORE_REGISTER_MEM_GGTT  MI(0x24, 2 | 1u << 22)    /* four words, to the global GTT */
#define BATCH_PPGTT             (1u << 8)
#define PREPARSER_DISABLE(on)   (MI_ARB_CHECK | 1u << 8 | (on))
#define FLUSH_DW_INVALIDATE_TLB (1u << 18)
#define FLUSH_DW_CCS            (1u << 16)
#define MI_LOAD_REGISTER_MMIO   (1u << 17)      /* the offset may be remapped to the engine's */
/* wait until the register holds the data: five words with the semaphore's token */
#define MI_SEMAPHORE_REGISTER_WAIT  (MI(0x1c, 3) | 1u << 16 | 1u << 15 | 4u << 12)
/* The tables that say where compressed data keeps its flags: each engine caches them */
#define RENDER_AUX_INV          0x4208u
#define COPY_AUX_INV            0x4248u
#define CS_DEBUG_MODE2          0x20d8u
#define STATE_CACHE_INVALIDATE  (1u << 6)
#define FLUSH_DW_STORE_INDEX    (1u << 21)
#define FLUSH_DW_STOREDW        (1u << 14)
#define FLUSH_DW_USE_GTT        (1u << 2)
#define PIPE_CONTROL            (3u << 29 | 3u << 27 | 2u << 24 | 4)    /* six words */
#define PC0_HDC_FLUSH           (1u << 9)
#define PC_DEPTH_FLUSH          (1u << 0)
#define PC_STATE_INVALIDATE     (1u << 2)
#define PC_CONST_INVALIDATE     (1u << 3)
#define PC_VF_INVALIDATE        (1u << 4)
#define PC_DC_FLUSH             (1u << 5)
#define PC_FLUSH_ENABLE         (1u << 7)
#define PC_TEXTURE_INVALIDATE   (1u << 10)
#define PC_ICACHE_INVALIDATE    (1u << 11)
#define PC_RT_FLUSH             (1u << 12)
#define PC_DEPTH_STALL          (1u << 13)
#define PC_QW_WRITE             (1u << 14)
#define PC_TLB_INVALIDATE       (1u << 18)
#define PC_CS_STALL             (1u << 20)
#define PC_STORE_INDEX          (1u << 21)
#define PC_GLOBAL_GTT           (1u << 24)
#define PC_FLUSH_L3             (1u << 27)
#define PC_TILE_FLUSH           (1u << 28)
#define PC_COMMAND_INVALIDATE   (1u << 29)
#define SCRATCH_ADDR            0xd0u           /* in the status page, by index */

static uint32_t *pipe_control(uint32_t *cs, uint32_t bits0, uint32_t bits1, uint32_t address, uint32_t value)
{
    *cs++ = PIPE_CONTROL | bits0;
    *cs++ = bits1;
    *cs++ = address;
    *cs++ = 0;
    *cs++ = value;
    *cs++ = 0;
    return cs;
}

static uint32_t *flush_dw(uint32_t *cs, uint32_t flags, uint32_t address, uint32_t value)
{
    *cs++ = MI_FLUSH_DW | flags;
    *cs++ = address;
    *cs++ = 0;
    *cs++ = value;
    return cs;
}

static uint32_t *load_register(uint32_t *cs, uint32_t flags, uint32_t reg, uint32_t value)
{
    *cs++ = MI_LOAD_REGISTER_IMM(1) | flags;
    *cs++ = reg;
    *cs++ = value;
    return cs;
}

static uint32_t *aux_invalidate(uint32_t *cs, uint32_t reg)
{
    cs = load_register(cs, MI_LOAD_REGISTER_MMIO, reg, 1);
    *cs++ = MI_SEMAPHORE_REGISTER_WAIT;
    *cs++ = 0;
    *cs++ = reg;
    *cs++ = 0;
    *cs++ = 0;
    return cs;
}

/* The workarounds a context keeps (gt.h): one load of them all, then a stall until they are in */
static uint32_t *context_workarounds(uint32_t *cs, enum lrc_engine engine)
{
    const struct igd_reg *r;
    uint32_t n = igd_ctx_regs(engine == LRC_COPY, &r);
    *cs++ = MI_LOAD_REGISTER_IMM(n);
    for (uint32_t i = 0; i < n; i++) {
        *cs++ = r[i].reg;
        *cs++ = r[i].kind == IGD_REG_MASKED ? r[i].mask << 16 | r[i].value : r[i].value;
    }
    *cs++ = MI_NOOP;
    if (engine == LRC_RENDER) return pipe_control(cs, 0, PC_CS_STALL | PC_STORE_INDEX | PC_QW_WRITE, SCRATCH_ADDR, 0);
    return flush_dw(cs, FLUSH_DW_STORE_INDEX | FLUSH_DW_STOREDW, SCRATCH_ADDR, 0);
}

uint32_t lrc_request(uint32_t *ring, enum lrc_engine engine, uint64_t batch, uint32_t seqno_gtt, uint32_t seqno,
                     bool first, const struct lrc_load *load, uint32_t n, const uint32_t *save, uint32_t nsave,
                     uint32_t save_gtt)
{
    uint32_t *cs = ring;
    /* the address space may have changed since the context last ran; the pre-parser must not read past this */
    *cs++ = PREPARSER_DISABLE(1);
    if (engine == LRC_RENDER)
        cs = pipe_control(cs, 0, PC_COMMAND_INVALIDATE | PC_TLB_INVALIDATE | PC_ICACHE_INVALIDATE |
                          PC_TEXTURE_INVALIDATE | PC_VF_INVALIDATE | PC_CONST_INVALIDATE | PC_STATE_INVALIDATE |
                          PC_STORE_INDEX | PC_QW_WRITE | PC_CS_STALL, SCRATCH_ADDR, 0);
    else
        cs = flush_dw(cs, FLUSH_DW_STORE_INDEX | FLUSH_DW_STOREDW | FLUSH_DW_INVALIDATE_TLB | FLUSH_DW_CCS,
                      SCRATCH_ADDR, 0);
    cs = aux_invalidate(cs, engine == LRC_RENDER ? RENDER_AUX_INV : COPY_AUX_INV);
    if (engine == LRC_RENDER)          /* and the state cache, which the engine does not drop on its own */
        cs = load_register(cs, 0, CS_DEBUG_MODE2, MASKED_ON(STATE_CACHE_INVALIDATE));
    *cs++ = PREPARSER_DISABLE(0);
    if (first) cs = context_workarounds(cs, engine);
    for (uint32_t i = 0; i < nsave; i++) {
        *cs++ = MI_STORE_REGISTER_MEM_GGTT;
        *cs++ = save[i];
        *cs++ = save_gtt + 4 * i;
        *cs++ = 0;
    }
    if (n) {                                    /* what the last client of this engine may have left (gt.h) */
        *cs++ = MI_LOAD_REGISTER_IMM(n);
        for (uint32_t i = 0; i < n; i++) *cs++ = load[i].reg, *cs++ = load[i].value;
        *cs++ = MI_NOOP;
        /* some are read by units of the pipeline: they are in before the batch starts, as for the workarounds */
        if (engine == LRC_RENDER) cs = pipe_control(cs, 0, PC_CS_STALL | PC_STORE_INDEX | PC_QW_WRITE, SCRATCH_ADDR, 0);
    }

    if (batch) {                                /* none: the request that records an engine's default state */
        *cs++ = MI_ARB_ON_OFF | 1;
        *cs++ = MI_BATCH_BUFFER_START | BATCH_PPGTT;
        *cs++ = (uint32_t)batch;
        *cs++ = (uint32_t)(batch >> 32);
        *cs++ = MI_ARB_ON_OFF;
        *cs++ = MI_NOOP;
    }
    /* what a batch may have left switched on that outlives it (docs/graphics/intel-render-design.md): a held back power
     * flush, and on the copy engine a request to keep power wells awake */
    *cs++ = MI_SUSPEND_FLUSH_OFF;
    if (engine == LRC_COPY) *cs++ = MI_FORCE_WAKEUP, *cs++ = FORCE_WAKEUP_NONE;

    if (engine == LRC_RENDER) {
        cs = pipe_control(cs, PC0_HDC_FLUSH, PC_CS_STALL | PC_TLB_INVALIDATE | PC_TILE_FLUSH | PC_RT_FLUSH |
                          PC_DEPTH_FLUSH | PC_DC_FLUSH | PC_FLUSH_ENABLE | PC_FLUSH_L3 | PC_DEPTH_STALL, 0, 0);
        cs = pipe_control(cs, 0, PC_FLUSH_ENABLE | PC_CS_STALL | PC_QW_WRITE | PC_GLOBAL_GTT, seqno_gtt, seqno);
    } else {
        cs = flush_dw(cs, 0, 0, 0);
        cs = flush_dw(cs, FLUSH_DW_STOREDW, seqno_gtt | FLUSH_DW_USE_GTT, seqno);
    }
    *cs++ = MI_USER_INTERRUPT;
    *cs++ = MI_ARB_ON_OFF | 1;
    *cs++ = MI_ARB_CHECK;                       /* a preemption point, also when the ring is empty after this */
    *cs++ = MI_NOOP;
    if ((cs - ring) & 1) *cs++ = MI_NOOP;       /* the tail moves in quad words */
    return (uint32_t)(cs - ring);
}
