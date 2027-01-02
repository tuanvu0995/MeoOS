/* What differs between the GPU generations the display core (igd.c) drives: one table per generation, in its own
 * file (igd_gen12.c, igd_gen8.c). A driver build links exactly one of them, so a machine loads the code of its own
 * generation and no other: the intel_gpu module is built with igd_gen12.c, the intel_gen8 module with igd_gen8.c,
 * and each lists only its own device ids (docs/graphics/intel-gpu-design.md, "Generations").
 *
 * Also the register accessors, for igd.c and the generation files alike. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "igd.h"

#ifdef IGD_MOCK
uint32_t igd_mock_rd32(uint32_t reg);
void     igd_mock_wr32(uint32_t reg, uint32_t v);
uint64_t igd_mock_rd64(uint32_t reg);
void     igd_mock_wr64(uint32_t reg, uint64_t v);
#define RD(g, reg)        igd_mock_rd32(reg)
#define WR(g, reg, v)     igd_mock_wr32(reg, v)
#define RD64(g, reg)      igd_mock_rd64(reg)
#define WR64(g, reg, v)   igd_mock_wr64(reg, v)
#else
/* Device registers go through the architecture's accessors (docs/development/porting.md), which are 8 to 32 bits wide.
 * A GTT entry is therefore two 32-bit accesses, low half first: that is safe because an entry is only
 * written while nothing uses it (it lies above everything the display engine has been pointed at). */
#include "arch.h"
#define MMIO(g, reg)      ((uintptr_t)(g)->host.mmio + (reg))
#define RD(g, reg)        mmio_read32(MMIO(g, reg))
#define WR(g, reg, v)     mmio_write32(MMIO(g, reg), (v))
#define RD64(g, reg)      ((uint64_t)RD(g, reg) | (uint64_t)RD(g, (reg) + 4) << 32)
#define WR64(g, reg, v)   do { uint64_t v_ = (v); WR(g, reg, (uint32_t)v_); WR(g, (reg) + 4, (uint32_t)(v_ >> 32)); } while (0)
#endif

#define IGD_GEN_PIPES     3       /* pipes A, B and C on both generations */

struct igd_gen {
    const char *name;                       /* "Gen12", "Gen8": in log lines */
    uint8_t planes;                         /* planes per pipe besides the cursor */
    bool flips_at_start;                    /* page flips from the start: the system draws this screen, and they
                                             * have run on a real machine of the generation */

    /* Pipe p's interrupt and plane registers may be read when (well_reg[0] | well_reg[1]) & well_state[p];
     * 0: always powered */
    uint32_t well_reg[2];
    uint32_t well_state[IGD_GEN_PIPES];

    /* Pipe p shows a plane this driver can inherit: sets width, height, pitch, scaled and vtotal_reg. Reads only.
     * IGD_OK, or IGD_E_NO_PIPE, IGD_E_FORMAT, IGD_E_LAYOUT. */
    int (*inspect)(struct igd *g, int p);
    /* Plane n of pipe p: 0 if it is off, else the bytes the display engine reads from *surf on */
    uint64_t (*plane_bytes)(struct igd *g, int p, int n, uint32_t *surf);

    /* The primary plane's stride register: (value & stride_mask) * stride_unit bytes; tiled unless !(ctl & tile_mask) */
    uint32_t stride_mask, stride_unit, tile_mask;

    /* Give the cursor what the firmware did not (buffer blocks, watermarks); false: no hardware cursor.
     * cursor_release() takes it back on the final release; the cursor is off by then. */
    bool (*cursor_setup)(struct igd *g);
    void (*cursor_release)(struct igd *g);

    /* The panel's backlight, NULL: none this driver may change. read() fills *bl from the registers; false when the
     * PWM is off or has no period. write() sets the duty the panel sees (0..bl->period), nothing else. */
    bool (*backlight_read)(struct igd *g, struct igd_backlight *bl);
    void (*backlight_write)(struct igd *g, const struct igd_backlight *bl, uint32_t duty);

    /* Interrupts: irq_outer is the master control above the display control at IGD_DISPLAY_INT_CTL (enable bit 31,
     * pipe p at bit 16 + p on both), 0 where the display control is the master itself (Gen8, which then also
     * carries the GT bits). The GT is switched off through gt_off (written 0) and gt_mask (written all ones), and
     * every block in blocks (ISR, IMR, IIR, IER) is switched off. */
    uint32_t irq_outer, irq_outer_display;
    const uint32_t *gt_off, *gt_mask, *blocks;
    uint8_t gt_offs, gt_masks, nblocks;
    uint32_t pipe_flip_done;                /* the primary plane's flip done bit in the pipe's IIR */

    const struct ggtt_layout *layout;       /* what may point into the global GTT (ggtt.h) */

    /* The render driver of this generation, if it has one: stop it before the display is given back for good
     * (false: it may still use the GTT), hold its engines while flips start */
    bool (*render_stop)(void);
    void (*render_lock)(void);
    void (*render_unlock)(void);
};

/* Defined by the one generation file in the build: its table if it drives the device, else NULL */
const struct igd_gen *igd_gen_for(uint16_t vendor, uint16_t device);
