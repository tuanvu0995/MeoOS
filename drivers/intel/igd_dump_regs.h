/* Registers only the register dump reads (igd_dump.c); the rest are in igd_regs.h.
 *
 * Offsets come from the manuals named there ([RKL], [TGL]). */
#pragma once

/* ---- PCI configuration ---- */
#define   IGD_PCI_CMD_MEMORY    (1u << 1)
#define   IGD_PCI_CMD_MASTER    (1u << 2)
#define IGD_PCI_BAR0            0x10
#define IGD_PCI_BAR2            0x18
#define IGD_PCI_IRQ_LINE        0x3C
#define IGD_PCI_BDSM            0xC0            /* [TGL] base of stolen memory, 64 bits */
#define IGD_PCI_CAP_PM          0x01
#define IGD_MMIO_SIZE           (16u << 20)     /* [TGL] BAR0 is 16 MB; it is mapped without sizing the BAR */
#define IGD_MMIO_SIZE_OLDER     (2u << 20)      /* before the 5th generation BAR0 is 4 MB, its lower half registers */

/* ---- power (the power wells themselves are in igd_regs.h) ---- */
#define IGD_FUSE_STATUS         0x42000         /* [TGL] */
#define IGD_DC_STATE_EN         0x45504         /* [TGL] bits 1:0: dynamic DC states allowed */

/* ---- transcoder (add 0x1000 per transcoder) [TGL] ---- */
#define IGD_TRANS_HTOTAL        0x60000
#define IGD_TRANS_HBLANK        0x60004
#define IGD_TRANS_HSYNC         0x60008
#define IGD_TRANS_VTOTAL        0x6000C
#define IGD_TRANS_VBLANK        0x60010
#define IGD_TRANS_VSYNC         0x60014
#define IGD_TRANS_DDI_FUNC_CTL  0x60400

/* ---- planes and cursor of a pipe (add 0x1000 per pipe) [RKL] ---- */
#define IGD_PLANE_WM0           0x70240         /* plane 1; add 0x100 per plane */

/* ---- display interrupts outside the pipes [TGL] ---- */
#define IGD_DE_PORT_ISR         0x44440         /* IMR, IIR, IER follow, 4 bytes apart */
#define IGD_DE_MISC_ISR         0x44460
