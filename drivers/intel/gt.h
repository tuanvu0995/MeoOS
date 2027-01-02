/* What Linux's i915 sets up on a Rocket Lake GPU (Gen12, UHD 730) before programs' batches run on it, and Mesa
 * ANV relies on: workaround and tuning registers, the memory object control tables (MOCS), the registers a batch
 * without privilege may write, the workarounds that live in a context, and the render power state.
 *
 * Restated from Linux v6.12 drivers/gpu/drm/i915 (MIT, NOTICE.md): gt/intel_workarounds.c, gt/intel_mocs.c,
 * gt/intel_sseu.c, gt/intel_gt_regs.h. Data only: execlists.c writes the registers, lrc.c puts the context's
 * part into its image and ring. On hardware: "State" in docs/graphics/intel-render-design.md. */
#pragma once
#include <stdint.h>

enum igd_reg_kind {
    IGD_REG_SET,                /* write 'value' */
    IGD_REG_MASKED,             /* the upper half of the word selects the bits: write mask << 16 | value */
    IGD_REG_CHANGE,             /* read, clear 'mask', set 'value' */
    IGD_REG_FOUND,              /* of igd_client_regs(): what the chip held before the first program, with 'mask' set */
};

struct igd_reg { uint32_t reg, mask, value; uint8_t kind; };

#define IGD_MOCS_ENTRIES        64
#define IGD_NONPRIV_SLOTS       20                      /* of each engine */
#define IGD_WA_REGS             11
/* workarounds, the global MOCS table, the L3 table (two entries a word), the two engines' slots */
#define IGD_GT_REGS             (IGD_WA_REGS + IGD_MOCS_ENTRIES + IGD_MOCS_ENTRIES / 2 + 2 * IGD_NONPRIV_SLOTS)

/* In igd_gt_regs(): the first slot of an engine */
#define IGD_NONPRIV_FIRST(copy) (IGD_GT_REGS - (2 - ((copy) != 0)) * IGD_NONPRIV_SLOTS)
/* A slot with this bit keeps batches without privilege from its register, whatever else allows it (Intel's manual, TGL
 * vol. 2c, FORCE_TO_NONPRIV, "Denylist Enable"; RING_FORCE_TO_NONPRIV_DENY of i915). igddeny tries it on the chip. */
#define IGD_NONPRIV_DENY        (1u << 30)
/* What igddeny tries the bit on: a general purpose register of the position engine, and the render slot it borrows */
#define IGD_DENY_PROBE          0x18600u
#define IGD_DENY_SLOT           6

/* The registers to write before a batch runs (an engine reset loses some): IGD_GT_REGS of them, each once */
const struct igd_reg *igd_gt_regs(void);

/* The workarounds a context holds in its saved state: written by commands in its first request. 'copy': of the
 * copy engine, else of the render engine. Returns how many, at most IGD_CTX_REGS. */
#define IGD_CTX_REGS            5
uint32_t igd_ctx_regs(int copy, const struct igd_reg **regs);

/* What the render engine loads from the ring when another file's context runs than the last one, so that nothing the
 * last one left is read or acted on: the registers a batch may write that no context image holds, and the data
 * registers of predicates, draws and dispatches. IGD_REG_SET: 'value'. IGD_REG_FOUND: a control register, not data. IGD_REG_MASKED: what the take-over found,
 * with the bits of 'mask' as in 'value'. IGD_CLIENT_REGS of them. */
#define IGD_CLIENT_REGS         92      /* 26 of the render engine, 66 of the position engine */
const struct igd_reg *igd_client_regs(void);

/* GEN8_R_PWR_CLK_STATE of a render context on a chip with one slice: ask for the slice, powered */
#define IGD_RPCS_ONE_SLICE      (1u << 31 | 1u << 18 | 1u << 12)
