/* Gen8 (Broadwell) for the display core: the generation table of igd_gen.h. Register facts: igd_gen8_regs.h.
 * Display only: the Gen8 driver has no render side yet (docs/platforms/mbp2015-plan.md, track G).
 *
 * What has run on hardware: "Generations" in docs/graphics/intel-gpu-design.md. */
#include "igd.h"
#include "igd_gen.h"
#include "igd_regs.h"
#include "igd_gen8_regs.h"

#if defined(IGD_DUMP) && IGD_DUMP
#error "igd_gen8.c writes the GPU: a register dump build (IGD_DUMP=1) must not contain it"
#endif

/* The transcoder that feeds pipe p: the eDP one when it takes its picture from p, else the pipe's own */
static uint32_t transcoder(struct igd *g, int p)
{
    return igd8_edp_pipe(RD(g, IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL)) == p ? IGD8_TRANS_EDP : IGD8_TRANS(p);
}

static int inspect(struct igd *g, int p)
{
    uint32_t trans = transcoder(g, p);
    /* Transcoders A, B and C are in the display power well: with it off none of them feeds a pipe */
    if (trans != IGD8_TRANS_EDP && !((RD(g, IGD8_PWR_WELL_BIOS) | RD(g, IGD8_PWR_WELL_DRIVER)) & IGD8_PWR_WELL_STATE))
        return IGD_E_NO_PIPE;
    if (!(RD(g, trans + IGD8_CONF) & IGD8_CONF_ENABLE) || !(RD(g, IGD8_DSPCNTR(p)) & IGD8_PLANE_ENABLE)) return IGD_E_NO_PIPE;

    uint32_t ctl = RD(g, IGD8_DSPCNTR(p));
    if ((ctl & IGD8_PLANE_FMT_MASK) != IGD8_PLANE_FMT_BGRX888 || (ctl & IGD8_PLANE_ROTATE_180))
        return IGD_E_FORMAT;

    g->fw_tiled = ctl & IGD8_PLANE_TILED;         /* Apple's firmware: X tiled, the processor sees it linear through a fence */
    /* The primary plane is as large as the pipe */
    uint32_t src = RD(g, IGD_PIPE_SRC(p));
    g->width = (int)(src >> 16 & 0x1fff) + 1;
    g->height = (int)(src & 0x1fff) + 1;
    g->pitch = (int)(RD(g, IGD8_DSPSTRIDE(p)) & IGD8_STRIDE_MASK);
    if (RD(g, IGD8_DSPOFFSET(p)) || g->pitch < g->width * 4) return IGD_E_LAYOUT;
    g->scaled = RD(g, IGD8_PF_CTL(p)) & IGD8_PF_ENABLE;
    g->vtotal_reg = trans + IGD8_VTOTAL;
    return IGD_OK;
}

static uint64_t plane_bytes(struct igd *g, int p, int n, uint32_t *surf)
{
    uint32_t ctl = RD(g, n ? IGD8_SPRCTL(p) : IGD8_DSPCNTR(p));
    if (!(ctl & IGD8_PLANE_ENABLE)) return 0;
    *surf = RD(g, n ? IGD8_SPRSURF(p) : IGD8_DSPSURF(p));
    uint32_t lines = (n ? RD(g, IGD8_SPRSIZE(p)) >> 16 : RD(g, IGD_PIPE_SRC(p))) & 0x1fff;
    return igd8_plane_bytes(ctl, lines + 1, RD(g, n ? IGD8_SPRSTRIDE(p) : IGD8_DSPSTRIDE(p)));
}

/* Gen8 has no display data buffer to share out: the cursor needs only a level-0 watermark, which the firmware
 * set to 0 when it lit no cursor. It is raised, never lowered; the low power levels are left as they are. */
#define CUR_WM0         8

static bool cursor_setup(struct igd *g)
{
    uint32_t wm = RD(g, IGD8_WM0_PIPE(g->pipe));
    g->cursor_saved = wm;
    if ((wm & IGD8_WM0_CURSOR_MASK) < CUR_WM0) WR(g, IGD8_WM0_PIPE(g->pipe), (wm & ~IGD8_WM0_CURSOR_MASK) | CUR_WM0);
    return true;
}

static void cursor_release(struct igd *g)
{
    WR(g, IGD8_WM0_PIPE(g->pipe), g->cursor_saved);
}

/* The backlight as i915 reads it on this chipset [lpt_setup_backlight(), lpt_get_backlight()]. Where the firmware
 * left the CPU PWM feeding the PCH, i915 moves the duty over to the PCH; here the duty is written where it is. */
static bool backlight_read(struct igd *g, struct igd_backlight *bl)
{
    uint32_t ctl1 = RD(g, IGD8_BLC_PWM_PCH_CTL1);
    bl->period = RD(g, IGD8_BLC_PWM_PCH_CTL2) >> 16;
    if (!(ctl1 & IGD8_BLM_PCH_ENABLE) || !bl->period) return false;
    bl->cpu = !(ctl1 & IGD8_BLM_PCH_OVERRIDE) && (RD(g, IGD8_BLC_PWM_CPU_CTL2) & IGD8_BLM_CPU_ENABLE);
    bl->duty_reg = bl->cpu ? IGD8_BLC_PWM_CPU_CTL : IGD8_BLC_PWM_PCH_CTL2;
    bl->inverted = ctl1 & IGD8_BLM_PCH_POLARITY;
    uint32_t duty = RD(g, bl->duty_reg) & IGD8_BLC_DUTY_MASK;
    if (duty > bl->period) duty = bl->period;
    bl->duty = bl->inverted ? bl->period - duty : duty;
    return true;
}

/* The duty bits only: the period in the same register stays [lpt_set_backlight()] */
static void backlight_write(struct igd *g, const struct igd_backlight *bl, uint32_t duty)
{
    if (bl->inverted) duty = bl->period - duty;
    WR(g, bl->duty_reg, (RD(g, bl->duty_reg) & ~IGD8_BLC_DUTY_MASK) | duty);
}

static const uint32_t blocks[] = { IGD8_GT_IRQ(0), IGD8_GT_IRQ(1), IGD8_GT_IRQ(2), IGD8_GT_IRQ(3),
                                   IGD8_DE_PORT_IRQ, IGD8_DE_MISC_IRQ, IGD8_PCU_IRQ, IGD8_SDE_IRQ };
static const struct ggtt_layout layout = IGD8_GGTT_LAYOUT;

static const struct igd_gen gen8 = {
    .name = "Gen8",
    .planes = IGD8_PLANES,
    .flips_at_start = true,
    .well_reg = { IGD8_PWR_WELL_BIOS, IGD8_PWR_WELL_DRIVER },
    .well_state = { 0, IGD8_PWR_WELL_STATE, IGD8_PWR_WELL_STATE },
    .inspect = inspect,
    .plane_bytes = plane_bytes,
    .stride_mask = IGD8_STRIDE_MASK, .stride_unit = 1, .tile_mask = IGD8_PLANE_TILED,
    .cursor_setup = cursor_setup,
    .cursor_release = cursor_release,
    .backlight_read = backlight_read,
    .backlight_write = backlight_write,
    .irq_outer = 0,
    .blocks = blocks, .nblocks = sizeof(blocks) / sizeof(blocks[0]),
    .pipe_flip_done = IGD8_PIPE_FLIP_DONE,
    .layout = &layout,
};

const struct igd_gen *igd_gen_for(uint16_t vendor, uint16_t device)
{
    return igd8_match(vendor, device) ? &gen8 : NULL;
}
