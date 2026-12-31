/* The registers execlists.c uses, on Gen12.
 *
 * Offsets, bits and values from Linux v6.12 drivers/gpu/drm/i915 (MIT, NOTICE.md): intel_uncore.c (forcewake),
 * gt/intel_engine_regs.h, gt/intel_gt_regs.h, gt/intel_gtt.c (PAT), gt/intel_tlb.c. */
#pragma once

/* Forcewake: the render engine sleeps in one domain, the copy engine and the shared registers in another.
 * Requests are masked writes. */
#define EL_FW_REQ_RENDER        0x00a278
#define EL_FW_ACK_RENDER        0x000d84
#define EL_FW_REQ_GT            0x00a188
#define EL_FW_ACK_GT            0x130044
#define   EL_FW_KERNEL          (1u << 0)
#define   EL_FW_FALLBACK        (1u << 15)

#define EL_RCS_BASE             0x002000
#define EL_BCS_BASE             0x022000

/* of an engine, from its base */
#define EL_HEAD                 0x034
#define EL_TAIL                 0x030
#define EL_CTL                  0x03c
#define EL_START                0x038
#define EL_ACTHD_UDW            0x05c           /* where the engine is executing */
#define EL_IPEIR                0x064           /* the command it stopped at: flags ... */
#define EL_IPEHR                0x068           /* ... and header */
#define EL_ACTHD                0x074
#define EL_TIMESTAMP            0x358           /* two dwords; read only */
#define EL_INSTDONE             0x06c           /* which units are done */
#define EL_INSTPS               0x070
#define EL_DMA_FADD             0x078           /* the address the streamer fetches from */
#define EL_BBADDR               0x140           /* where in the batch it is */
#define EL_BBADDR_UDW           0x168
#define EL_NOPID                0x094
#define EL_BB_OFFSET            0x158
#define EL_CTX_TIMESTAMP        0x3a8
#define EL_EIR                  0x0b0           /* errors */
#define EL_EMR                  0x0b4           /* which errors EIR latches: a 1 keeps one out */
#define EL_EXECLIST_STATUS      0x234           /* two dwords */
#define EL_HWS_PGA              0x080           /* global GTT address of the engine's status page */
#define EL_MI_MODE              0x09c           /* masked */
#define   EL_STOP_RING          (1u << 8)
#define   EL_MODE_IDLE          (1u << 9)
#define EL_RESET_CTL            0x0d0           /* masked */
#define   EL_RESET_REQUEST      (1u << 0)
#define   EL_RESET_READY        (1u << 1)
#define EL_MODE                 0x29c           /* masked */
#define   EL_DISABLE_LEGACY     (1u << 3)       /* execlists, as i915 runs every Gen11+ engine */
#define EL_SQ                   0x510           /* four dwords: the descriptors of two ports */
#define EL_CONTROL              0x550
#define   EL_LOAD               (1u << 0)

#define EL_GDRST                0x00941c        /* a bit reads 1 until its reset is done */
#define   EL_GRDOM_RENDER       (1u << 1)
#define   EL_GRDOM_COPY         (1u << 2)
/* Looked at before entries of the global GTT are replaced: the video engines (Rocket Lake has one of each, i915
 * i915_pci.c), in forcewake domains of their own, the context register of an engine, and the fence registers
 * (intel_ggtt_fencing.c: start and end of a range of the global GTT) */
#define EL_FW_REQ_VDBOX         0x00a540
#define EL_FW_ACK_VDBOX         0x000d50
#define EL_FW_REQ_VEBOX         0x00a560
#define EL_FW_ACK_VEBOX         0x000d70
#define EL_VCS_BASE             0x1c0000
#define EL_VECS_BASE            0x1c8000
#define EL_CCID                 0x180           /* bit 0: the address in bits 31:12 is a context's */
#define EL_FENCE_LO(n)          (0x100000 + (n) * 8)    /* bit 0 valid, bits 31:12 the first page */
#define EL_FENCE_HI(n)          (0x100004 + (n) * 8)    /* bits 31:12 the last page */
#define EL_FENCES               32

/* What may point into the global GTT on Gen12 (ggtt.h): the render and copy engines in the GT and render domains,
 * the video engines each in its own, idle */
#define EL_GGTT_LAYOUT { \
    .fw_req = { EL_FW_REQ_GT, EL_FW_REQ_RENDER }, .fw_ack = { EL_FW_ACK_GT, EL_FW_ACK_RENDER }, .fw_fallback = true, \
    .engines = 4, .engine = { { EL_RCS_BASE, 0, 0, false }, { EL_BCS_BASE, 0, 0, false }, \
                              { EL_VCS_BASE, EL_FW_REQ_VDBOX, EL_FW_ACK_VDBOX, true }, \
                              { EL_VECS_BASE, EL_FW_REQ_VEBOX, EL_FW_ACK_VEBOX, true } } }
#define EL_PTE_ADDRESS          0x00003ffffffff000ull   /* bits 45:12 of an entry */
#define EL_PTE_HIGH             0xffffc00000000000ull   /* above every address: no entry that was written has one */

#define EL_GGTT_FLUSH           0x101008
#define EL_TLB_INV_RENDER       0x00ced8        /* write bit 0; reads 1 until done */
#define EL_TLB_INV_COPY         0x00cee4
/* Read for the report of a failed batch, never written (i915_gpu_error.c): the render units' "done" bits, and
 * what the address translation says of a fault */
#define EL_SC_INSTDONE          0x007100
#define EL_SAMPLER_INSTDONE     0x00e160
#define EL_ROW_INSTDONE         0x00e164
#define EL_RING_FAULT           0x00cec4        /* bit 0: a fault is recorded */
#define EL_FAULT_TLB_DATA0      0x00ceb8        /* its address */
#define EL_FAULT_TLB_DATA1      0x00cebc
#define EL_AUX_ERR              0x0043f4        /* faults of the aux table's walk */
#define EL_GAM_DONE             0x00cf68
/* The GT clock (clock.h). The status, the capability and the limit reasons answer without forcewake; the request
 * and the control are in the GT domain (gt/intel_rps.c, intel_mchbar_regs.h, i915_reg.h). */
#define EL_RPNSWREQ             0x00a008        /* bits 31:23 the requested clock */
#define EL_RP_CONTROL           0x00a024
#define   EL_RP_SWCTL_MASK      (3u << 9)
#define   EL_RP_SWCTL_ENABLE    (2u << 9)       /* the power unit takes software's requests */
#define EL_RPSTAT1              0x1381b4        /* bits 19:11 the clock now; 0 while the GT sleeps */
#define EL_PERF_LIMIT_REASONS   0x1381a8
#define EL_RP_STATE_CAP         0x145998        /* MCHBAR 0x5998: RPn, RP1, RP0 in units of 50 MHz */
/* Sleep state of the GT, and the ring and memory clocks, which the GT's work also depends on. Read only; none of the
 * first three wakes the GT (gt/intel_gt_regs.h, gt/intel_rc6.c; SA_PERF_STATUS: datasheet 3.3.17). */
#define EL_GT_CORE_STATUS       0x138060        /* bits 2:0: 0 awake (RC0), 3 RC6 */
#define EL_GT_RC6_TIME          0x138108        /* time in RC6, counts of 1.28 us, wraps */
#define EL_RC_CONTROL           0x00a090        /* whether RC6 is on; GT domain */
#define EL_SA_PERF_STATUS       0x145918        /* MCHBAR 0x5918: ring ratio 31:24, memory ratio 9:2, reference 10 */
#define EL_PAT(i)               (0x004800 + 4 * (i))    /* how the indexes of page table entries cache */
#define EL_GGTT_OFFSET          0x800000        /* of the global GTT's entries inside BAR0 */
#define EL_PTE_PRESENT          1ull
