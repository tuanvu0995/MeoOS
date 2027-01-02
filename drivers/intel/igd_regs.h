/* Intel Gen12 display engine as built into Rocket Lake (UHD Graphics 730/750): the registers this driver
 * touches, and only those.
 *
 * Written from Intel's public Programmer's Reference Manuals:
 *   [RKL]  Rocket Lake, Volume 2: Command Reference: Registers (IHD-OS-RKL-Vol 2-7.22); Volume 3: Configurations
 *   [TGL]  Tiger Lake, Volume 2c: Command Reference: Registers (parts 1 and 2), Volume 6: Memory Views,
 *          Volume 12: Display Engine. Rocket Lake has no display volume of its own and uses this engine.
 * Each definition names the manual it was taken from. Offsets and bit positions were cross-checked against
 * the register headers of Linux i915 v6.12 (MIT licence); where a value is known from i915 only it is marked
 * [i915]. No code was taken from any driver. docs/graphics/intel-gpu-design.md has the full source list.
 *
 * The power well numbers, the interrupt registers outside the pipes marked [i915] and the order in which
 * igd_irq_quiesce() switches the interrupt sources off follow these files of Linux i915 v6.12, which are
 * under the MIT licence (NOTICE.md records the use):
 *   drivers/gpu/drm/i915/i915_reg.h, i915_irq.c, gt/intel_gt_irq.c, gt/intel_gt_regs.h
 *   drivers/gpu/drm/i915/display/intel_display_irq.c, intel_display_power_map.c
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
 * --- intel_gt_irq.c, intel_gt_regs.h, intel_display_irq.c, intel_display_power_map.c ---
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2019, 2022, 2023 Intel Corporation
 *
 * On hardware: "Status" in docs/graphics/intel-gpu-design.md. */
#pragma once

/* ---- PCI ---- */
#define IGD_PCI_VENDOR          0x8086
#define IGD_PCI_COMMAND         0x04
#define   IGD_PCI_CMD_INTX_OFF  (1u << 10)      /* the device cannot assert its INTx line */
#define IGD_PCI_GGC             0x50            /* [TGL] 16 bits: graphics control */
#define   IGD_GGC_GGMS_SHIFT    6               /* bits 7:6, size of the GTT: 0 none, 1 = 2 MB, 2 = 4 MB, 3 = 8 MB */
#define   IGD_GGC_GGMS_MASK     3

/* [TGL] BAR0 (GTTMMADR, 64-bit, 16 MB): registers in the lower half, the global GTT entries in the upper half.
 * BAR2 (GMADR, 64-bit, 128 MB to 4 GB): the aperture, a linear CPU window onto global GTT address space. */
#define IGD_GGTT_OFFSET         0x800000u       /* of the GTT entries inside BAR0 */
#define IGD_PAGE                4096u
#define IGD_PTE_PRESENT         1ull            /* [TGL vol 6] 64-bit entry: bit 0 present, address from bit 12 up */
#define IGD_PTE_ADDR_MASK       0x00003ffffffff000ull   /* [i915] bits 45:12; the manual gives 38:12 for client parts */

#define IGD_GFX_FLSH_CNTL       0x101008        /* [TGL] write 1 after changing GTT entries: flushes the GPU's TLB */

/* ---- per pipe / transcoder (A, B, C: add 0x1000 per pipe) ---- */
#define IGD_NUM_PIPES           3               /* [RKL] pipes A, B and C */
#define IGD_NUM_PLANES          5               /* [RKL] universal planes per pipe */
#define IGD_PIPE_SRC(p)         (0x6001C + (p) * 0x1000)    /* [RKL] (width - 1) << 16 | (height - 1) */
#define IGD_TRANS_TIMING_V(p)   (0x6000C + (p) * 0x1000)    /* vertical: (total - 1) << 16 | (visible - 1) */
#define IGD_PIPE_SCANLINE(p)    (0x70000 + (p) * 0x1000)
#define IGD_TRANS_CONF(p)       (0x70008 + (p) * 0x1000)    /* [TGL] */
#define   IGD_TRANS_ENABLE      (1u << 31)
#define IGD_PIPE_FRMCNT(p)      (0x70040 + (p) * 0x1000)    /* [RKL] counts up at the start of each vertical blank */
#define IGD_PS_CTRL(p, i)       (0x68180 + (p) * 0x800 + (i) * 0x100)   /* [RKL] scaler i (0, 1) of the pipe */
#define   IGD_PS_ENABLE         (1u << 31)
#define   IGD_PS_BINDING_MASK   (7u << 25)      /* 0 = scales the whole pipe (panel fitter), 1-5 = a plane */

/* ---- universal planes [RKL]: n = 0..4 (add 0x100 per plane). Plane 1 (n = 0) is the one the firmware uses,
 * and the only one this driver drives: the macros without n are for it. ---- */
#define IGD_PLANE_CTL_N(p, n)   (0x70180 + (p) * 0x1000 + (n) * 0x100)
#define IGD_PLANE_BUF_CFG_N(p, n) (0x7027C + (p) * 0x1000 + (n) * 0x100)   /* data buffer blocks: end << 16 | start */
#define   IGD_BUF_CFG_MASK      0x7ffu
#define IGD_PLANE_CTL(p)        IGD_PLANE_CTL_N(p, 0)
#define   IGD_PLANE_ENABLE      (1u << 31)
#define   IGD_PLANE_FMT_MASK    (0x1fu << 23)   /* source pixel format, Gen11+: bits 27:23 */
#define   IGD_PLANE_FMT_XRGB8888 (0x08u << 23)  /* RGB 8:8:8:8 */
#define   IGD_PLANE_ORDER_RGBX  (1u << 20)      /* 0 = B, G, R, X in memory (XRGB8888), 1 = R, G, B, X */
#define   IGD_PLANE_TILE_MASK   (7u << 10)      /* 0 = linear */
#define   IGD_PLANE_TILE_X      (1u << 10)
#define   IGD_PLANE_ASYNC_FLIP  (1u << 9)
#define   IGD_PLANE_FLIP_H      (1u << 8)
#define   IGD_PLANE_ROT_MASK    3u              /* 0 = no rotation */
#define IGD_PLANE_STRIDE_N(p, n) (0x70188 + (p) * 0x1000 + (n) * 0x100)
#define IGD_PLANE_SIZE_N(p, n)  (0x70190 + (p) * 0x1000 + (n) * 0x100)
#define IGD_PLANE_SURF_N(p, n)  (0x7019C + (p) * 0x1000 + (n) * 0x100)
#define IGD_PLANE_SURFLIVE_N(p, n) (0x701AC + (p) * 0x1000 + (n) * 0x100)
#define IGD_PLANE_STRIDE(p)     (0x70188 + (p) * 0x1000)    /* linear: in units of 64 bytes */
#define   IGD_PLANE_STRIDE_MASK 0x7ffu
#define IGD_PLANE_POS(p)        (0x7018C + (p) * 0x1000)    /* y << 16 | x */
#define IGD_PLANE_SIZE(p)       (0x70190 + (p) * 0x1000)    /* (height - 1) << 16 | (width - 1) */
#define IGD_PLANE_SURF(p)       (0x7019C + (p) * 0x1000)    /* GTT offset, 4 KB aligned. Writing it arms the
                                                               plane registers: they take effect together at
                                                               the next vertical blank */
#define IGD_PLANE_OFFSET(p)     (0x701A4 + (p) * 0x1000)    /* y << 16 | x: start inside the surface */
#define IGD_PLANE_SURFLIVE(p)   (0x701AC + (p) * 0x1000)    /* the surface being scanned out now */

/* ---- cursor plane [RKL] ---- */
#define IGD_CUR_CTL(p)          (0x70080 + (p) * 0x1000)
#define   IGD_CUR_MODE_MASK     0x3fu
#define   IGD_CUR_MODE_OFF      0x00u
#define   IGD_CUR_MODE_64_ARGB  0x27u           /* 64 x 64, 32-bit ARGB with premultiplied alpha */
#define IGD_CUR_BASE(p)         (0x70084 + (p) * 0x1000)    /* GTT offset; writing it arms the cursor registers */
#define IGD_CUR_SURFLIVE(p)     (0x700AC + (p) * 0x1000)    /* [i915] the cursor being scanned out now */
#define IGD_CUR_POS(p)          (0x70088 + (p) * 0x1000)    /* sign and magnitude: x in 15:0, y in 31:16 */
#define   IGD_CUR_POS_SIGN      0x8000u
#define IGD_CUR_SIZE            64
#define IGD_CUR_MAX_BYTES       (256 * 256 * 4)         /* the largest cursor somebody else may have set up */
/* The firmware gives the cursor no room in the display data buffer ([TGL vol 12]: the pre-OS setup has no
 * cursor), so the driver must: a block range no plane uses, and a level-0 watermark. */
#define IGD_CUR_WM0(p)          (0x70140 + (p) * 0x1000)
#define   IGD_WM_ENABLE         (1u << 31)      /* [i915] lines in bits 26:14, blocks in 11:0 */
#define   IGD_WM_LINES_SHIFT    14
#define IGD_CUR_BUF_CFG(p)      (0x7017C + (p) * 0x1000)    /* end << 16 | start, as for planes */
#define IGD_DBUF_CTL_S1         0x45008         /* [TGL] data buffer slice 1: bit 30 = powered */
#define IGD_DBUF_CTL_S2         0x44FE8
#define   IGD_DBUF_POWERED      (1u << 30)
#define IGD_DBUF_SLICE_BLOCKS   1024            /* [i915] 2048 blocks in two slices */

/* ---- power [RKL] ----
 * [i915] Well 1 holds pipe A, well 3 pipe B, well 4 pipe C (Rocket Lake has no well 2), each with its pipe
 * interrupt registers. A pipe is powered when either the firmware's or the driver's register says so. */
#define IGD_PWR_WELL_CTL1       0x45400         /* the firmware's requests */
#define IGD_PWR_WELL_CTL2       0x45404         /* the driver's requests */
#define IGD_PWR_WELL_STATE(i)   (1u << ((i) * 2))   /* [i915] the well with index i is powered */
#define IGD_PW_INDEX_PIPE_A     0
#define IGD_PW_INDEX_PIPE_B     2
#define IGD_PW_INDEX_PIPE_C     3

/* ---- interrupts ---- */
#define IGD_GFX_MSTR_IRQ        0x190010        /* [TGL] */
#define   IGD_MSTR_ENABLE       (1u << 31)
#define   IGD_MSTR_DISPLAY      (1u << 16)
#define IGD_DISPLAY_INT_CTL     0x44200         /* [RKL] */
#define   IGD_DISPLAY_INT_ENABLE (1u << 31)
#define   IGD_DISPLAY_INT_PIPE(p) (1u << (16 + (p)))
#define IGD_DE_PIPE_ISR(p)      (0x44400 + (p) * 0x10)      /* [RKL] */
#define IGD_DE_PIPE_IMR(p)      (0x44404 + (p) * 0x10)      /* 1 = masked */
#define IGD_DE_PIPE_IIR(p)      (0x44408 + (p) * 0x10)      /* write 1 to clear; holds up to two events per bit */
#define IGD_DE_PIPE_IER(p)      (0x4440C + (p) * 0x10)
#define   IGD_PIPE_IRQ_VBLANK   (1u << 0)
#define   IGD_PIPE_IRQ_FLIP_DONE (1u << 3)      /* plane 1 flip done */
#define   IGD_PIPE_IRQ_UNDERRUN (1u << 31)

/* Display sources outside the pipes. Each block is ISR, IMR, IIR, IER, four bytes apart, like the pipes'. */
#define IGD_IRQ_IMR(base)       ((base) + 0x4)
#define IGD_IRQ_IIR(base)       ((base) + 0x8)
#define IGD_IRQ_IER(base)       ((base) + 0xC)
#define IGD_DE_PORT_IRQ         0x44440         /* [TGL] */
#define IGD_DE_MISC_IRQ         0x44460         /* [TGL] also carries panel self refresh */
#define IGD_DE_HPD_IRQ          0x44470         /* [i915] Type-C hot plug */
#define IGD_SDE_IRQ             0xC4000         /* [i915] the display part of the chipset (PCH) */
/* The other branches under the master control */
#define IGD_PCU_IRQ             0x444E0         /* [i915] */
#define IGD_GU_MISC_IRQ         0x444F0         /* [i915] */
/* [i915] GT (render, copy, video ...): one enable register per group, and the engines' mask registers */
#define IGD_GT_INTR_ENABLES     { 0x190030, 0x190034, 0x190038, 0x19003C, 0x190040 }
#define IGD_GT_INTR_MASKS       { 0x190090, 0x1900A0, 0x1900A8, 0x1900AC, 0x1900D0, 0x1900E8, 0x1900EC, 0x1900F0 }
