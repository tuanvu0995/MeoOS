/* gt.h. The numbers are those of Linux i915 v6.12 (NOTICE.md). On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stdbool.h>
#include <stddef.h>
#include "gt.h"

#define BIT_(n)             (1u << (n))
#define MASKED(reg, bits)   { reg, bits, bits, IGD_REG_MASKED }

#define RCS                 0x02000u
#define BCS                 0x22000u
#define RING_NOPID          0x094       /* from an engine's base; what an unused slot names */
#define RING_NONPRIV        0x4d0
#define RING_NONPRIV_B      0x010
#define RING_NONPRIV_C      0x1e0
#define GLOBAL_MOCS         0x4000u
#define LNCF_MOCS           0xb020u

/* Workaround and tuning registers that are not part of a context (rcs_engine_wa_init,
 * general_render_compute_wa_init, engine_fake_wa_init, gen12_gt_workarounds_init) */
static const struct igd_reg workarounds[] = {
    MASKED(RCS + 0x0ec, BIT_(1)),                       /* CS_DEBUG_MODE1: no FF DOP clock gating */
    MASKED(0xe4f4, BIT_(14) | BIT_(8)),                 /* ROW_CHICKEN2: no early read, no push const hold */
    { 0x20a0, BIT_(19), BIT_(19), IGD_REG_CHANGE },     /* FF_THREAD_MODE: no tessellation clock gating */
    MASKED(0xe18c, BIT_(15) | BIT_(0)),                 /* SAMPLER_MODE: small PL; border colours' base */
    MASKED(0xe48c, BIT_(9)),                            /* ROW_CHICKEN4: no TDL push */
    MASKED(RCS + 0x050, BIT_(12) | BIT_(7)),            /* PSMI_CTL: no semaphore idle, no power down on wait */
    { 0xb004, BIT_(7), 0, IGD_REG_CHANGE },             /* GARBCNTL: bus hash */
    /* CMD_CCTL: what commands without a MOCS field use is entry 3, uncached */
    { RCS + 0x0c4, 0x3fff, 0x0306, IGD_REG_MASKED },
    { BCS + 0x0c4, 0x3fff, 0x0306, IGD_REG_MASKED },
    { 0x9550, BIT_(9), BIT_(9), IGD_REG_CHANGE },       /* DFR_RATIO_EN_AND_CHICKEN */
    { 0x9424, BIT_(1), 0, IGD_REG_CHANGE },             /* MISCCPCTL: no render DOP clock gating */
};

/* Registers that a batch without privilege may also reach (tgl_whitelist_build); the low bits are the access:
 * bit 28 read only, bit 0 four registers. The last two are the opposite, ours and not i915's: the manual's own list lets
 * a batch write PTBR_PAGE_POOL_SIZE and OVR_CHICKEN2 of the position engine, and the driver cannot take back what one
 * program leaves there (docs/graphics/intel-render-design.md, "Denied"). */
static const uint32_t render_nonpriv[] = { 0x2348 | BIT_(28) | 1, 0x7010, 0x7018, 0x7304,
                                           0x18590 | IGD_NONPRIV_DENY, 0x185a0 | IGD_NONPRIV_DENY };
static const uint32_t copy_nonpriv[] = { (BCS + 0x3a8) | BIT_(28) };

/* The tables of tgl_mocs_table[]: how each index a program names caches. 'le' goes to the global table, 'l3' to
 * the L3 table. An index that is not listed is entry 1. */
#define LE_UC               1u
#define LE_WB               3u
#define LE_LLC              (1u << 2)
#define LE_LRU(n)           ((uint32_t)(n) << 4)
#define LE_AOM              BIT_(6)
#define LE_RSC              BIT_(7)
#define LE_SCC(n)           ((uint32_t)(n) << 8)
#define LE_SCF              BIT_(14)
#define LE_SSE(n)           ((uint32_t)(n) << 17)
#define L3_UC               (1u << 4)
#define L3_WB               (3u << 4)
#define WB_(extra)          (LE_WB | LE_LLC | LE_LRU(3) | (extra))
#define UC_(extra)          (LE_UC | LE_LLC | (extra))
#define AGE(n, extra)       (LE_WB | LE_LLC | LE_LRU(n) | (extra))

static const struct { uint32_t le; uint8_t index, l3; } mocs[] = {
    { 0, 1, L3_UC },
    { WB_(0), 2, L3_WB }, { UC_(0), 3, L3_UC }, { UC_(0), 4, L3_WB }, { WB_(0), 5, L3_UC },
    { AGE(1, 0), 6, L3_UC }, { AGE(1, 0), 7, L3_WB }, { AGE(2, 0), 8, L3_UC }, { AGE(2, 0), 9, L3_WB },
    { AGE(3, LE_AOM), 10, L3_UC }, { AGE(3, LE_AOM), 11, L3_WB },
    { AGE(1, LE_AOM), 12, L3_UC }, { AGE(1, LE_AOM), 13, L3_WB },
    { AGE(2, LE_AOM), 14, L3_UC }, { AGE(2, LE_AOM), 15, L3_WB },
    { UC_(LE_SCF), 16, L3_UC }, { UC_(LE_SCF), 17, L3_WB },
    { WB_(LE_SSE(3)), 18, L3_WB }, { WB_(LE_SCC(7)), 19, L3_WB }, { WB_(LE_SCC(3)), 20, L3_WB },
    { WB_(LE_SCC(1)), 21, L3_WB }, { WB_(LE_RSC | LE_SCC(3)), 22, L3_WB }, { WB_(LE_RSC | LE_SCC(7)), 23, L3_WB },
    { WB_(0), 48, L3_WB }, { UC_(0), 49, L3_WB }, { WB_(0), 50, L3_UC }, { UC_(0), 51, L3_UC },
    { WB_(0), 60, L3_UC }, { UC_(0), 61, L3_WB }, { WB_(0), 62, L3_UC }, { WB_(0), 63, L3_UC },
};

/* gen12_ctx_workarounds_init and gen12_ctx_gt_mocs_init */
static const struct igd_reg render_ctx[] = {
    MASKED(0x7304, BIT_(9)),                            /* COMMON_SLICE_CHICKEN3: no CPS aware colour pipe */
    { 0x2580, 3u << 1, 1u << 1, IGD_REG_MASKED },       /* CS_CHICKEN1: preempt GPGPU between thread groups */
    { 0x6604, 0, 224u << 24 | 4u << 16, IGD_REG_SET },  /* FF_MODE2: GS and TDS timers */
    MASKED(0x7018, BIT_(13)),                           /* HIZ_CHICKEN */
    MASKED(0x7300, BIT_(6)),                            /* COMMON_SLICE_CHICKEN4: no TDC load balancing */
};
static const struct igd_reg copy_ctx[] = {
    { BCS + 0x204, 0, 0x0606, IGD_REG_SET },            /* BLIT_CCTL: blits without a MOCS field use entry 3 */
};

#define COUNT(a)    (sizeof(a) / sizeof((a)[0]))

_Static_assert(COUNT(workarounds) == IGD_WA_REGS, "IGD_WA_REGS");
_Static_assert(COUNT(render_ctx) <= IGD_CTX_REGS && COUNT(copy_ctx) <= IGD_CTX_REGS, "IGD_CTX_REGS");

#define DATA(reg)           { reg, 0, 0, IGD_REG_SET }
#define AS_FOUND(reg, bits) { reg, bits, bits, IGD_REG_MASKED }
/* A control register may hold bits set by default or by a workaround: what was found is loaded, not 0. 'write': the
 * mask bits of a masked register. */
#define FOUND(reg, write)   { reg, write, 0, IGD_REG_FOUND }
#define GPR(reg)            DATA(reg), DATA(reg + 4), DATA(reg + 8), DATA(reg + 12), \
                            DATA(reg + 16), DATA(reg + 20), DATA(reg + 24), DATA(reg + 28)

/* The registers of Intel's manual, TGL vol. 8, "User Mode Non-Privileged Registers" (docs/graphics/intel-render-design.md,
 * "What one program leaves behind") */
static const struct igd_reg client_regs[] = {
    DATA(0x2400), DATA(0x2404), DATA(0x2408), DATA(0x240c), DATA(0x2410), DATA(0x2414), DATA(0x2418),  /* predicate */
    DATA(0x2420), DATA(0x2430), DATA(0x2434), DATA(0x2438), DATA(0x243c), DATA(0x2440),                 /* 3DPRIM */
    DATA(0x2690), DATA(0x2694), DATA(0x2698),                                   /* indirect extended parameters */
    DATA(0x2500), DATA(0x2504), DATA(0x2508),                                               /* GPGPU_DISPATCHDIM */
    DATA(0x2348), DATA(0x234c), DATA(0x2350), DATA(0x2354),             /* invocation and depth counts, no image */
    /* slice chicken registers no context image holds; the bits are the contexts' workarounds above */
    AS_FOUND(0x7010, 0), AS_FOUND(0x7018, BIT_(13)), AS_FOUND(0x7304, BIT_(9)),
    /* The position engine (from 0x18000): copies of the registers above that a batch of the render engine may write
     * (TGL vol. 8, the same table). That engine is never submitted to, so no context image holds them and nothing
     * else ever clears them.
     * NOT in the list: 0x18590 (PTBR_PAGE_POOL_SIZE: the hardware acts on a write) and 0x185a0 (OVR_CHICKEN2: not
     * described by the manual). Neither is ever written by the driver; render_nonpriv[] denies them to batches. */
    FOUND(0x18094, 0),                                                                              /* NOPID */
    FOUND(0x180c0, 0xffff0000u), FOUND(0x18158, 0),                       /* INSTPM (masked), BB_OFFSET */
    DATA(0x18310), DATA(0x18314), DATA(0x18318), DATA(0x1831c), DATA(0x18320), DATA(0x18324),  /* IA, VS counts */
    DATA(0x18338), DATA(0x1833c), DATA(0x18340), DATA(0x18344),                                     /* CL counts */
    FOUND(0x183bc, 0),                                                              /* MI_PREDICATE_RESULT_2 */
    DATA(0x18400), DATA(0x18404), DATA(0x18408), DATA(0x1840c), DATA(0x18410), DATA(0x18414), DATA(0x18418),
    DATA(0x1841c),
    DATA(0x18420), DATA(0x18430), DATA(0x18434), DATA(0x18438), DATA(0x1843c), DATA(0x18440),           /* 3DPRIM */
    DATA(0x18500), DATA(0x18504), DATA(0x18508),            /* GPGPU_DISPATCHDIM: listed for compute only */
    GPR(0x18600), GPR(0x18620), GPR(0x18640), GPR(0x18660),                                 /* CS_GPR, 16 of 64 bits */
    DATA(0x18690), DATA(0x18694), DATA(0x18698),                                /* indirect extended parameters */
};

_Static_assert(sizeof(client_regs) / sizeof(client_regs[0]) == IGD_CLIENT_REGS, "IGD_CLIENT_REGS");

static uint32_t find(uint32_t index)
{
    for (uint32_t i = 0; i < COUNT(mocs); i++)
        if (mocs[i].index == index) return i;
    return 0;                                           /* entry 1 */
}

/* FORCE_TO_NONPRIV: slots 0-11 are the ones i915 uses on this generation; Intel's DG1 manual (vol. 2c) has eight
 * more. They are filled too, so that nothing the firmware left there opens a register to a batch. */
static uint32_t nonpriv_offset(uint32_t slot)
{
    if (slot < 12) return RING_NONPRIV + 4 * slot;
    return slot < 16 ? RING_NONPRIV_B + 4 * (slot - 12) : RING_NONPRIV_C + 4 * (slot - 16);
}

static struct igd_reg table[IGD_GT_REGS];

const struct igd_reg *igd_gt_regs(void)
{
    static bool made;
    if (made) return table;
    uint32_t n = 0;
    for (uint32_t i = 0; i < COUNT(workarounds); i++) table[n++] = workarounds[i];
    for (uint32_t i = 0; i < IGD_MOCS_ENTRIES; i++)
        table[n++] = (struct igd_reg){ GLOBAL_MOCS + 4 * i, 0, mocs[find(i)].le, IGD_REG_SET };
    for (uint32_t i = 0; i < IGD_MOCS_ENTRIES; i += 2)
        table[n++] = (struct igd_reg){ LNCF_MOCS + 2 * i, 0,
                                       mocs[find(i)].l3 | (uint32_t)mocs[find(i + 1)].l3 << 16, IGD_REG_SET };
    for (int e = 0; e < 2; e++) {
        const uint32_t *list = e ? copy_nonpriv : render_nonpriv;
        uint32_t base = e ? BCS : RCS, count = e ? COUNT(copy_nonpriv) : COUNT(render_nonpriv);
        for (uint32_t i = 0; i < IGD_NONPRIV_SLOTS; i++)
            table[n++] = (struct igd_reg){ base + nonpriv_offset(i), 0,
                                           i < count ? list[i] : base + RING_NOPID, IGD_REG_SET };
    }
    made = true;
    return table;
}

const struct igd_reg *igd_client_regs(void) { return client_regs; }

uint32_t igd_ctx_regs(int copy, const struct igd_reg **regs)
{
    *regs = copy ? copy_ctx : render_ctx;
    return copy ? COUNT(copy_ctx) : COUNT(render_ctx);
}
