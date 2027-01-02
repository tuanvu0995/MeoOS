/* Intel Gen8 (Broadwell) display engine and the few GT registers the display side reads: the registers the Gen8
 * parts of the driver (igd_gen8.c) and the register dump (igd_dump.c) touch, and only those. The display core
 * (igd.c) shares the rest with Gen12 through igd_regs.h: the GTT in BAR0 from 8 MB on with 64-bit entries, GGC,
 * the TLB flush, the plane surface and live surface registers, PIPESRC, the scan line and frame counters, the
 * cursor registers, and the pipe interrupt blocks.
 *
 * Written from Intel's public Programmer's Reference Manuals for Broadwell:
 *   [BDW]  Intel Open Source Graphics PRM for 2014-2015 Broadwell, Volume 2c: Command Reference: Registers,
 *          Volume 5: Memory Views, Volume 12: Display
 * Offsets and bit positions were checked against Linux i915 headers under the MIT licence; where a value is known
 * from i915 only it is marked [i915]. No code was taken from any driver. The files used (NOTICE.md records the use):
 *   v4.4: drivers/gpu/drm/i915/i915_reg.h, i915_drv.h, i915_gem_gtt.h, intel_lrc.h; include/drm/i915_drm.h
 *   v5.4: drivers/gpu/drm/i915/i915_reg.h, gt/intel_lrc.h; include/drm/i915_pciids.h
 *   v6.12: drivers/gpu/drm/i915/display/intel_display_power_map.c (which units are in the display well)
 * Their notices:
 *
 * --- i915_reg.h, i915_irq.c ---
 * Copyright 2003 Tungsten Graphics, Inc., Cedar Park, Texas.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL TUNGSTEN GRAPHICS AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * --- the register headers under gt/ and display/ ---
 * SPDX-License-Identifier: MIT
 * Copyright (c) Intel Corporation
 *
 * What has run on hardware: "Generations" in docs/graphics/intel-gpu-design.md. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* ---- device ids [BDW vol 1, i915] ----
 * The ones the Gen8 driver (module intel_gen8) takes: Iris Graphics 6100 (GT3, MacBook Pro 13" early 2015).
 * Its siblings (HD 5500 0x1616, HD 5300 0x161E, HD 6000 0x1626) are read by the register dump only, until one
 * has been run. */
#define IGD8_DEVICE_IDS(X)      X(0x162B)
static inline bool igd8_match(uint16_t vendor, uint16_t device)
{
#define ID(device) device,
    static const uint16_t ids[] = { IGD8_DEVICE_IDS(ID) };
#undef ID
    if (vendor != 0x8086) return false;
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) if (ids[i] == device) return true;
    return false;
}
#define IGD8_FAMILY(device)     ((device) >> 8 == 0x16)     /* every Broadwell GPU id is 0x16xx */

/* ---- power ----
 * [BDW] Pipe A, its panel fitter, the eDP transcoder and DDI A are always powered; pipes B and C, their panel
 * fitters and transcoders A, B and C are in the one display power well. A request register each for the firmware and the driver, with the same layout. */
#define IGD8_PWR_WELL_BIOS      0x45400
#define IGD8_PWR_WELL_DRIVER    0x45404
#define   IGD8_PWR_WELL_REQUEST (1u << 31)
#define   IGD8_PWR_WELL_STATE   (1u << 30)

/* ---- transcoders [BDW]: A, B, C at 0x60000 + 0x1000 each, eDP at 0x6F000 ---- */
#define IGD8_TRANS(t)           (0x60000 + (t) * 0x1000)
#define IGD8_TRANS_EDP          0x6F000
#define IGD8_HTOTAL             0x00            /* of a transcoder: (total - 1) << 16 | (active - 1) */
#define IGD8_HBLANK             0x04
#define IGD8_HSYNC              0x08
#define IGD8_VTOTAL             0x0C
#define IGD8_VBLANK             0x10
#define IGD8_VSYNC              0x14
#define IGD8_DDI_FUNC_CTL       0x400           /* TRANS_DDI_FUNC_CTL */
#define   IGD8_DDI_FUNC_ENABLE  (1u << 31)
#define   IGD8_DDI_EDP_INPUT_SHIFT 12           /* eDP only: the pipe it takes its picture from */
#define   IGD8_DDI_EDP_INPUT_MASK 7u
#define   IGD8_EDP_INPUT_A_ON   0
#define   IGD8_EDP_INPUT_A_ONOFF 4
#define   IGD8_EDP_INPUT_B_ONOFF 5
#define   IGD8_EDP_INPUT_C_ONOFF 6
/* The transcoder configuration (PIPECONF) lies 0x10008 above the transcoder: 0x70008 + 0x1000 per pipe, 0x7F008
 * for eDP */
#define IGD8_CONF               0x10008
#define   IGD8_CONF_ENABLE      (1u << 31)
#define IGD8_PF_CTL(p)          (0x68080 + (p) * 0x800)     /* panel fitter of pipe p */
#define   IGD8_PF_ENABLE        (1u << 31)

/* ---- primary plane (DSPCNTR ...) [BDW], one per pipe, at the offsets of Gen12's plane 1 ----
 * Always as large as the pipe: no size or position register. */
#define IGD8_DSPCNTR(p)         (0x70180 + (p) * 0x1000)
#define   IGD8_PLANE_ENABLE     (1u << 31)
#define   IGD8_PLANE_FMT_MASK   (0xfu << 26)
#define   IGD8_PLANE_FMT_BGRX888 (0x6u << 26)   /* B, G, R, X in memory: XRGB8888 */
#define   IGD8_PLANE_ROTATE_180 (1u << 15)
#define   IGD8_PLANE_TILED      (1u << 10)      /* X tiled; Gen8 scans out no Y tiling */
#define IGD8_DSPLINOFF(p)       (0x70184 + (p) * 0x1000)
#define IGD8_DSPSTRIDE(p)       (0x70188 + (p) * 0x1000)    /* in bytes, a multiple of 64 */
#define   IGD8_STRIDE_MASK      0xffc0u
#define IGD8_DSPSURF(p)         (0x7019C + (p) * 0x1000)
#define IGD8_DSPOFFSET(p)       (0x701A4 + (p) * 0x1000)    /* y << 16 | x, linear and tiled alike */
#define IGD8_DSPSURFLIVE(p)     (0x701AC + (p) * 0x1000)
/* The sprite plane, the second plane of each pipe */
#define IGD8_SPRCTL(p)          (0x70280 + (p) * 0x1000)
#define IGD8_SPRSTRIDE(p)       (0x70288 + (p) * 0x1000)
#define IGD8_SPRSIZE(p)         (0x70290 + (p) * 0x1000)    /* (height - 1) << 16 | (width - 1) */
#define IGD8_SPRSURF(p)         (0x7029C + (p) * 0x1000)
#define IGD8_PLANES             2

/* ---- watermarks [BDW] ----
 * Level 0 of each pipe in one register: primary 31:16, sprite 15:8, cursor 7:0, in 64-byte units. Pipes A and B
 * at 0x45100 and 0x45104, pipe C at 0x45200 (0x45108 is WM1_LP). The low power levels 1 to 3 are shared by all
 * pipes. */
#define IGD8_WM0_PIPE(p)        ((p) == 2 ? 0x45200 : 0x45100 + (p) * 4)
#define   IGD8_WM0_CURSOR_MASK  0xffu
#define IGD8_WM_LP(n)           (0x45108 + ((n) - 1) * 4)   /* n = 1..3 */
#define   IGD8_WM_LP_ENABLE     (1u << 31)

/* ---- interrupts [BDW] ----
 * The master control is the Gen12 display control's register and layout (enable 31, pipe p at 16 + p) and also
 * carries the GT (bits 0 to 6), port (20), misc (22), PCH (23) and PCU (30) bits. */
#define IGD8_MASTER_IRQ         0x44200
#define IGD8_GT_IRQ(n)          (0x44300 + (n) * 0x10)      /* n = 0..3: ISR, IMR, IIR, IER */
#define IGD8_GT_IRQS            4
#define IGD8_DE_PORT_IRQ        0x44440
#define IGD8_DE_MISC_IRQ        0x44460
#define IGD8_PCU_IRQ            0x444E0
#define IGD8_SDE_IRQ            0xC4000         /* the chipset's display part (Lynx Point LP) */
#define   IGD8_PIPE_FLIP_DONE   (1u << 4)       /* primary plane flip done; vblank 0 and underrun 31 as on Gen12 */

/* ---- GT [BDW, i915] ----
 * One forcewake domain for the whole GT. Requests are masked writes. */
#define IGD8_FORCEWAKE_MT       0xA188
#define IGD8_FORCEWAKE_ACK      0x130044
#define IGD8_RCS_BASE           0x002000
#define IGD8_BCS_BASE           0x022000
#define IGD8_VCS_BASE           0x012000
#define IGD8_VCS2_BASE          0x01C000        /* GT3 only */
#define IGD8_VECS_BASE          0x01A000
/* What may point into the global GTT (ggtt.h): the render and copy engines, the video engines (idle), fences */
#define IGD8_GGTT_LAYOUT { \
    .fw_req = { IGD8_FORCEWAKE_MT, 0 }, .fw_ack = { IGD8_FORCEWAKE_ACK, 0 }, .fw_fallback = false, \
    .engines = 5, .engine = { { IGD8_RCS_BASE, 0, 0, false }, { IGD8_BCS_BASE, 0, 0, false }, \
                              { IGD8_VCS_BASE, 0, 0, true }, { IGD8_VCS2_BASE, 0, 0, true }, \
                              { IGD8_VECS_BASE, 0, 0, true } } }

/* The eDP backlight's PWM in the PCH [i915 intel_backlight.c, lpt_*]. The PCH takes the duty from the CPU's
 * register while the CPU PWM is on and the override bit off, else from its own (docs/platforms/mbp2015-plan.md, stage G2b). */
#define IGD8_BLC_PWM_PCH_CTL1   0xC8250
#define   IGD8_BLM_PCH_ENABLE   (1u << 31)
#define   IGD8_BLM_PCH_OVERRIDE (1u << 30)
#define   IGD8_BLM_PCH_POLARITY (1u << 29)      /* active low: the panel sees period - duty */
#define IGD8_BLC_PWM_PCH_CTL2   0xC8254         /* period 31:16, duty 15:0 */
#define IGD8_BLC_PWM_CPU_CTL2   0x48250
#define   IGD8_BLM_CPU_ENABLE   (1u << 31)
#define IGD8_BLC_PWM_CPU_CTL    0x48254         /* duty 15:0 */
#define IGD8_BLC_DUTY_MASK      0xFFFFu

/* Fuses and stepping, read by the register dump only. Behind forcewake: without it they may read 0. */
#define IGD8_FUSE2              0x9120          /* slices enabled 27:25, subslices disabled 23:21 */
/* n = 0..2: one disable bit per EU, 8 per subslice, 24 per slice, packed across the three registers: slice 0 in
 * 0 bits 23:0, slice 1 in 0 bits 31:24 and 1 bits 15:0, slice 2 in 1 bits 31:16 and 2 bits 7:0 */
#define IGD8_EU_DISABLE(n)      (0x9134 + (n) * 4)
#define IGD8_PCI_REVISION       0x08            /* the stepping */

/* The bytes plane registers have the display engine read from the surface on: whole rows of X tiles (8 lines)
 * when tiled. stride: the stride register's value. */
static inline uint64_t igd8_plane_bytes(uint32_t ctl, uint32_t lines, uint32_t stride)
{
    if (ctl & IGD8_PLANE_TILED) lines = (lines + 7) & ~7u;
    return (uint64_t)lines * (stride & IGD8_STRIDE_MASK);
}

/* The pipe the eDP transcoder takes its picture from, from its TRANS_DDI_FUNC_CTL; -1: it is off */
static inline int igd8_edp_pipe(uint32_t ddi_func_ctl)
{
    if (!(ddi_func_ctl & IGD8_DDI_FUNC_ENABLE)) return -1;
    switch (ddi_func_ctl >> IGD8_DDI_EDP_INPUT_SHIFT & IGD8_DDI_EDP_INPUT_MASK) {
    case IGD8_EDP_INPUT_A_ON: case IGD8_EDP_INPUT_A_ONOFF: return 0;
    case IGD8_EDP_INPUT_B_ONOFF: return 1;
    case IGD8_EDP_INPUT_C_ONOFF: return 2;
    default: return -1;
    }
}
