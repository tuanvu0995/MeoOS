/* Gen12 (Rocket Lake) for the display core: the generation table of igd_gen.h. Register facts: igd_regs.h. */
#include "igd.h"
#include "igd_gen.h"
#include "igd_regs.h"
#include "engine_regs.h"
#include "intel_gpu.h"

#if defined(IGD_DUMP) && IGD_DUMP
#error "igd_gen12.c writes the GPU: a register dump build (IGD_DUMP=1) must not contain it"
#endif

static int inspect(struct igd *g, int p)
{
    if (!(RD(g, IGD_TRANS_CONF(p)) & IGD_TRANS_ENABLE) || !(RD(g, IGD_PLANE_CTL(p)) & IGD_PLANE_ENABLE)) return IGD_E_NO_PIPE;

    uint32_t ctl = RD(g, IGD_PLANE_CTL(p));
    if ((ctl & IGD_PLANE_FMT_MASK) != IGD_PLANE_FMT_XRGB8888 || (ctl & IGD_PLANE_ORDER_RGBX) || (ctl & IGD_PLANE_TILE_MASK) ||
        (ctl & IGD_PLANE_ROT_MASK) || (ctl & IGD_PLANE_FLIP_H)) return IGD_E_FORMAT;

    uint32_t src = RD(g, IGD_PIPE_SRC(p)), size = RD(g, IGD_PLANE_SIZE(p));
    g->width = (int)(src >> 16 & 0x1fff) + 1;
    g->height = (int)(src & 0x1fff) + 1;
    g->pitch = (int)(RD(g, IGD_PLANE_STRIDE(p)) & IGD_PLANE_STRIDE_MASK) * 64;
    if ((int)(size & 0x1fff) + 1 != g->width || (int)(size >> 16 & 0x1fff) + 1 != g->height ||
        RD(g, IGD_PLANE_POS(p)) || RD(g, IGD_PLANE_OFFSET(p)) || g->pitch < g->width * 4) return IGD_E_LAYOUT;
    g->scaled = false;
    for (int i = 0; i < 2; i++) {
        uint32_t ps = RD(g, IGD_PS_CTRL(p, i));
        if ((ps & IGD_PS_ENABLE) && !(ps & IGD_PS_BINDING_MASK)) g->scaled = true;
    }
    g->vtotal_reg = IGD_TRANS_TIMING_V(p);
    return IGD_OK;
}

static uint64_t plane_bytes(struct igd *g, int p, int n, uint32_t *surf)
{
    uint32_t ctl = RD(g, IGD_PLANE_CTL_N(p, n));
    if (!(ctl & IGD_PLANE_ENABLE)) return 0;
    *surf = RD(g, IGD_PLANE_SURF_N(p, n));
    return ggtt_plane_bytes(ctl, RD(g, IGD_PLANE_SIZE_N(p, n)), RD(g, IGD_PLANE_STRIDE_N(p, n)));
}

/* The firmware leaves the cursor without blocks in the display data buffer. Give it a small range that no
 * enabled plane or cursor of any pipe uses, inside a powered slice, and a level-0 watermark. The primary
 * plane's own allocation is never changed: if nothing is free there is no hardware cursor. */
#define CUR_BLOCKS      32
#define CUR_WM_BLOCKS   8
#define CUR_WM_LINES    2

static bool blocks_free(struct igd *g, unsigned start, unsigned end)
{
    for (int p = 0; p < IGD_GEN_PIPES; p++) {
        for (int n = 0; n <= IGD_NUM_PLANES; n++) {             /* n == IGD_NUM_PLANES: the pipe's cursor */
            bool cur = n == IGD_NUM_PLANES;
            if (cur ? !(RD(g, IGD_CUR_CTL(p)) & IGD_CUR_MODE_MASK) : !(RD(g, IGD_PLANE_CTL_N(p, n)) & IGD_PLANE_ENABLE)) continue;
            uint32_t cfg = RD(g, cur ? IGD_CUR_BUF_CFG(p) : IGD_PLANE_BUF_CFG_N(p, n));
            unsigned s = cfg & IGD_BUF_CFG_MASK, e = cfg >> 16 & IGD_BUF_CFG_MASK;
            if (start <= e && s <= end) return false;
        }
    }
    return true;
}

static bool cursor_setup(struct igd *g)
{
    static const uint32_t slice_reg[2] = { IGD_DBUF_CTL_S1, IGD_DBUF_CTL_S2 };
    for (unsigned sl = 0; sl < 2; sl++) {
        if (!(RD(g, slice_reg[sl]) & IGD_DBUF_POWERED)) continue;
        unsigned lo = sl * IGD_DBUF_SLICE_BLOCKS, hi = lo + IGD_DBUF_SLICE_BLOCKS;
        for (unsigned start = hi - CUR_BLOCKS; ; start -= CUR_BLOCKS) {         /* from the top of the slice down */
            if (blocks_free(g, start, start + CUR_BLOCKS - 1)) {
                /* Both are latched together with the cursor's other registers by the next CUR_BASE write */
                WR(g, IGD_CUR_BUF_CFG(g->pipe), (start + CUR_BLOCKS - 1) << 16 | start);
                WR(g, IGD_CUR_WM0(g->pipe), IGD_WM_ENABLE | CUR_WM_LINES << IGD_WM_LINES_SHIFT | CUR_WM_BLOCKS);
                return true;
            }
            if (start == lo) break;
        }
    }
    return false;
}

static void cursor_release(struct igd *g)
{
    WR(g, IGD_CUR_WM0(g->pipe), 0);
    WR(g, IGD_CUR_BUF_CFG(g->pipe), 0);
}

static const uint32_t gt_off[] = IGD_GT_INTR_ENABLES, gt_mask[] = IGD_GT_INTR_MASKS;
static const uint32_t blocks[] = { IGD_DE_PORT_IRQ, IGD_DE_MISC_IRQ, IGD_DE_HPD_IRQ, IGD_SDE_IRQ, IGD_GU_MISC_IRQ, IGD_PCU_IRQ };
static const struct ggtt_layout layout = EL_GGTT_LAYOUT;

static const struct igd_gen gen12 = {
    .name = "Gen12",
    .planes = IGD_NUM_PLANES,
    .well_reg = { IGD_PWR_WELL_CTL1, IGD_PWR_WELL_CTL2 },
    .well_state = { IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_A), IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_B),
                    IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_C) },
    .inspect = inspect,
    .plane_bytes = plane_bytes,
    .stride_mask = IGD_PLANE_STRIDE_MASK, .stride_unit = 64, .tile_mask = IGD_PLANE_TILE_MASK,
    .cursor_setup = cursor_setup,
    .cursor_release = cursor_release,
    .irq_outer = IGD_GFX_MSTR_IRQ, .irq_outer_display = IGD_MSTR_DISPLAY,
    .gt_off = gt_off, .gt_offs = sizeof(gt_off) / sizeof(gt_off[0]),
    .gt_mask = gt_mask, .gt_masks = sizeof(gt_mask) / sizeof(gt_mask[0]),
    .blocks = blocks, .nblocks = sizeof(blocks) / sizeof(blocks[0]),
    .pipe_flip_done = IGD_PIPE_IRQ_FLIP_DONE,
    .layout = &layout,
    .render_stop = intel_render_shutdown,
    .render_lock = intel_render_engines_lock,
    .render_unlock = intel_render_engines_unlock,
};

const struct igd_gen *igd_gen_for(uint16_t vendor, uint16_t device)
{
    return igd_match(vendor, device) ? &gen12 : NULL;
}
