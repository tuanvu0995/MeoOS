/* Registers of HDMI sound on Rocket Lake: the display audio unit, what says how the port is clocked, and the
 * DDC bus (GMBUS) that reads the monitor's EDID. Offsets and bits follow Linux v6.12 (MIT, NOTICE.md):
 * display/intel_audio_regs.h, display/intel_gmbus_regs.h, i915_reg.h. Their notices:
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2022 Intel Corporation (intel_audio_regs.h, intel_gmbus_regs.h)
 * Copyright 2003 Tungsten Graphics, Inc., Cedar Park, Texas. All Rights Reserved. (i915_reg.h; the full
 * permission notice is in igd_regs.h) */
#pragma once

/* ---- power and clocks: read only ---- */
#define IA_PWR_WELL_CTL1        0x45400
#define IA_PWR_WELL_CTL2        0x45404
#define IA_PW1_STATE            (1u << 0)       /* pipe A, transcoder A, DDI A and B */
#define IA_PW3_STATE            (1u << 4)       /* pipe B and the audio registers */
#define IA_PW4_STATE            (1u << 6)       /* pipe C */
#define IA_DC_STATE_EN          0x45504
#define IA_DSSM                 0x51004         /* bits 31:29: the reference clock */
#define IA_CDCLK_CTL            0x46000         /* bits 23:22: divider of the CD clock */
#define IA_CDCLK_PLL_ENABLE     0x46070         /* bit 31 enable, bit 30 locked, bits 7:0 ratio */
#define IA_DPCLKA_CFGCR0        0x164280        /* which PLL clocks which port, and whether it does */
#define   IA_DPCLKA_B_OFF       (1u << 11)
#define   IA_DPCLKA_B_SEL_SHIFT 2
#define IA_PLL_ENABLE(n)        (0x46010 + (n) * 4)     /* n = 0, 1 and 2 (DPLL4) */
#define IA_PLL_CFGCR0(n)        (0x164284 + (n) * 8)    /* DCO: integer 9:0, fraction 24:10 */
#define IA_PLL_CFGCR1(n)        (0x164288 + (n) * 8)    /* dividers: qdiv 17:10, qmode 9, kdiv 8:6, pdiv 5:2 */
#define   IA_PLL_ON             (3u << 30)              /* enabled and locked */

/* ---- transcoders (add 0x1000 for B and C): read only ---- */
#define IA_TRANS_HTOTAL(t)      (0x60000 + (t) * 0x1000)
#define IA_TRANS_VTOTAL(t)      (0x6000C + (t) * 0x1000)
#define IA_VIDEO_DIP_CTL(t)     (0x60200 + (t) * 0x1000)
#define IA_TRANS_DDI_CTL(t)     (0x60400 + (t) * 0x1000)
#define   IA_DDI_ENABLE         (1u << 31)
#define   IA_DDI_PORT(v)        ((int)((v) >> 27 & 0xf) - 1)    /* 0 = DDI A, 1 = DDI B */
#define   IA_DDI_MODE(v)        ((v) >> 24 & 7)                 /* 0 = HDMI, 1 = DVI, 2 and 3 = DisplayPort */
#define   IA_DDI_BPC(v)         ((v) >> 20 & 7)                 /* 0 = 8 bits per colour */
#define IA_TRANS_CONF(t)        (0x70008 + (t) * 0x1000)
#define   IA_TRANS_ENABLE       (1u << 31)
#define IA_PIPE_FRMCNT(t)       (0x70040 + (t) * 0x1000)

/* ---- display audio (power well 3). Per transcoder: add 0x100 ---- */
#define IA_AUD_PIN_BUF_CTL      0x48414
#define   IA_PIN_BUF_ENABLE     (1u << 31)
#define IA_AUD_CONFIG(t)        (0x65000u + (t) * 0x100)
#define   IA_CFG_N_VALUE_INDEX  (1u << 29)
#define   IA_CFG_N_PROG_ENABLE  (1u << 28)
#define   IA_CFG_N_MASK         (0xffu << 20 | 0xfffu << 4)
#define   IA_CFG_CLOCK_MASK     (0xfu << 16)
#define   IA_CFG_CLOCK(code)    ((uint32_t)(code) << 16)
#define IA_AUD_MISC_CTRL(t)     (0x65010 + (t) * 0x100)
#define IA_AUD_M_CTS_ENABLE(t)  (0x65028u + (t) * 0x100)
#define   IA_M_CTS_M_VALUE_INDEX (1u << 21)
#define   IA_M_CTS_M_PROG_ENABLE (1u << 20)
#define IA_AUD_PIPE_CONV_CFG    0x6507C
#define IA_AUD_DIG_CNVT(t)      (0x65080 + (t) * 0x100)
#define IA_AUD_DIP_ELD_CTRL(t)  (0x650B4 + (t) * 0x100)
#define IA_AUD_PIN_ELD_CP_VLD   0x650C0         /* one register for all transcoders, 4 bits each */
#define   IA_ELD_VALID(t)       (1u << ((t) * 4))
#define   IA_OUTPUT_ENABLE(t)   (4u << ((t) * 4))       /* presence detect */
#define IA_AUD_FREQ_CNTRL       0x65900
#define   IA_AUD_FREQ_TGL_BROKEN 0x9010u        /* 8T, 2 pull clocks, 96 MHz: firmware value i915 replaces */
#define   IA_AUD_FREQ_GEN12      0x8010u
#define IA_AUD_CHICKENBIT       0x65F10         /* bit 15: codec wake. Read only here */

/* ---- hot-plug, in the chipset's part of the display: read only ---- */
#define IA_SDEISR               0xC4000         /* live state of the pins */
#define   IA_SDE_HPD_DDI_B      (1u << 17)      /* i915: SDE_DDI_HOTPLUG_ICP(HPD_PORT_B), the pin of DDI B on RKL */
#define IA_SHOTPLUG_CTL_DDI     0xC4030
#define   IA_HPD_ENABLE_B       (8u << 4)       /* detection on for DDI B: without it a clear bit means nothing */

/* ---- GMBUS, in the chipset's part of the display ---- */
#define IA_GMBUS0               0xC5100         /* pin pair and rate */
#define   IA_GMBUS_PIN_DDI_B    2
#define IA_GMBUS1               0xC5104         /* command */
#define   IA_GMBUS_SW_CLR_INT   (1u << 31)
#define   IA_GMBUS_SW_RDY       (1u << 30)
#define   IA_GMBUS_CYCLE_WAIT   (1u << 25)
#define   IA_GMBUS_CYCLE_INDEX  (2u << 25)
#define   IA_GMBUS_CYCLE_STOP   (4u << 25)
#define   IA_GMBUS_COUNT(n)     ((uint32_t)(n) << 16)
#define   IA_GMBUS_INDEX(n)     ((uint32_t)(n) << 8)
#define   IA_GMBUS_READ_FROM(a) ((uint32_t)(a) << 1 | 1u)
#define IA_GMBUS2               0xC5108         /* status */
#define   IA_GMBUS_WAIT_PHASE   (1u << 14)
#define   IA_GMBUS_HW_RDY       (1u << 11)
#define   IA_GMBUS_NAK          (1u << 10)
#define   IA_GMBUS_ACTIVE       (1u << 9)
#define IA_GMBUS3               0xC510C         /* data, four bytes */
#define IA_GMBUS4               0xC5110         /* interrupt mask */
#define IA_GMBUS5               0xC5120         /* two-byte index */
#define   IA_GMBUS_2BYTE_INDEX  (1u << 31)
