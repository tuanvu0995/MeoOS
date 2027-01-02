/* Host test of the display core (drivers/intel/igd.c) with the Gen8 (Broadwell) table (igd_gen8.c), against a mock
 * of a Broadwell register space as the Broadwell manuals describe it: the eDP transcoder feeding pipe A at
 * 2560x1600 as a MacBook's firmware leaves it, DSPSURF taking effect at the next vertical blank, the display
 * interrupt control at 0x44200 as the master, write 1 to clear. It proves the logic, not that a MacBook agrees:
 * docs/platforms/mbp2015-plan.md lists what is to be checked there. */
#include <stdlib.h>
#include <string.h>
#include "igd.h"
#include "igd_gen.h"
#include "igd_regs.h"
#include "igd_gen8_regs.h"
#include "test.h"

#define MMIO_WORDS   (0x200000 / 4)
#define GTT_ENTRIES  (0x800000 / 8)
#define APERTURE     (256u << 20)               /* the MacBook's 256 MB aperture */
#define STOLEN_BASE  0x8b800000ull
#define RAM_TOP      0x400000000ull             /* 16 GB */
#define W            2560
#define H            1600
#define PITCH        (W * 4)

static uint32_t reg[MMIO_WORDS];
static uint64_t pte[GTT_ENTRIES];
static uint8_t *aperture;

struct wr { uint32_t reg; uint64_t val; };
static struct wr wlog[1 << 16];
static int nlog;
static uint32_t surf_pending[3];
static bool surf_armed[3];
static int slept_ms;
static uint64_t now_us;                         /* the mock's clock: a vertical blank every 16 ms */

static bool trans_on(int p)
{
    int edp = igd8_edp_pipe(reg[(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL) / 4]);
    uint32_t trans = edp == p ? IGD8_TRANS_EDP : IGD8_TRANS(p);
    return reg[(trans + IGD8_CONF) / 4] & IGD8_CONF_ENABLE;
}

static void mock_vblank(void)
{
    for (int p = 0; p < 3; p++) {
        if (!trans_on(p)) continue;
        reg[IGD_PIPE_FRMCNT(p) / 4]++;
        reg[IGD_DE_PIPE_IIR(p) / 4] |= IGD_PIPE_IRQ_VBLANK;
        if (surf_armed[p]) {
            reg[IGD8_DSPSURFLIVE(p) / 4] = surf_pending[p];
            reg[IGD_DE_PIPE_IIR(p) / 4] |= IGD8_PIPE_FLIP_DONE;
            surf_armed[p] = false;
        }
    }
}

static uint32_t master_status(void)
{
    uint32_t v = 0;
    for (int p = 0; p < 3; p++)
        if (reg[IGD_DE_PIPE_IIR(p) / 4] & ~reg[IGD_DE_PIPE_IMR(p) / 4] & reg[IGD_DE_PIPE_IER(p) / 4]) v |= 1u << (16 + p);
    return v;
}

static uint32_t *pte_half(uint32_t r) { return (uint32_t *)pte + (r - IGD_GGTT_OFFSET) / 4; }

uint32_t igd_mock_rd32(uint32_t r)
{
    if (r >= IGD_GGTT_OFFSET && r < IGD_GGTT_OFFSET + GTT_ENTRIES * 8) return *pte_half(r);
    if (r == IGD8_MASTER_IRQ) return (reg[r / 4] & (1u << 31)) | master_status();
    return reg[r / 4];
}

void igd_mock_wr32(uint32_t r, uint32_t v)
{
    if (nlog < (int)(sizeof wlog / sizeof wlog[0])) wlog[nlog++] = (struct wr){ r, v };     /* the rest is not looked at */
    if (r >= IGD_GGTT_OFFSET && r < IGD_GGTT_OFFSET + GTT_ENTRIES * 8) { *pte_half(r) = v; return; }
    for (int p = 0; p < 3; p++) {
        if (r == (uint32_t)IGD_DE_PIPE_IIR(p)) { reg[r / 4] &= ~v; return; }
        if (r == (uint32_t)IGD8_DSPSURF(p)) { surf_pending[p] = v; surf_armed[p] = true; }
    }
    if (r == IGD8_FORCEWAKE_MT)
        reg[IGD8_FORCEWAKE_ACK / 4] = (reg[IGD8_FORCEWAKE_ACK / 4] & ~(v >> 16)) | (v & v >> 16);
    reg[r / 4] = v;
}

uint64_t igd_mock_rd64(uint32_t r) { return pte[(r - IGD_GGTT_OFFSET) / 8]; }

void igd_mock_wr64(uint32_t r, uint64_t v)
{
    if (nlog < (int)(sizeof wlog / sizeof wlog[0])) wlog[nlog++] = (struct wr){ r, v };     /* the rest is not looked at */
    pte[(r - IGD_GGTT_OFFSET) / 8] = v;
}

static uint64_t next_phys = 0x100000000ull;
static uint64_t mock_alloc(size_t bytes)
{
    uint64_t p = next_phys;
    next_phys += (bytes + 4095) & ~(uint64_t)4095;
    return p;
}

static void mock_delay(uint32_t us)
{
    for (uint32_t i = 0; i < us; i++) if (++now_us % 16000 == 0) mock_vblank();
}
static void mock_sleep(uint32_t ms) { slept_ms += (int)ms; mock_delay(ms * 1000); }
static uint64_t mock_time(void) { return now_us; }

static struct igd_host host;

/* A MacBook's firmware: the eDP transcoder takes pipe 'pipe' (pipe A is the usual one), linear XRGB8888 */
static void firmware(int pipe, uint32_t surf)
{
    memset(reg, 0, sizeof(reg));
    memset(pte, 0, sizeof(pte));
    memset(surf_armed, 0, sizeof(surf_armed));
    nlog = 0; slept_ms = 0; now_us = 0;
    static const uint32_t input[] = { IGD8_EDP_INPUT_A_ONOFF, IGD8_EDP_INPUT_B_ONOFF, IGD8_EDP_INPUT_C_ONOFF };
    reg[(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL) / 4] = IGD8_DDI_FUNC_ENABLE | input[pipe] << IGD8_DDI_EDP_INPUT_SHIFT;
    reg[(IGD8_TRANS_EDP + IGD8_CONF) / 4] = IGD8_CONF_ENABLE;
    reg[(IGD8_TRANS_EDP + IGD8_VTOTAL) / 4] = (1646u - 1) << 16 | (H - 1);
    reg[IGD_PIPE_SRC(pipe) / 4] = (uint32_t)(W - 1) << 16 | (H - 1);
    reg[IGD8_DSPCNTR(pipe) / 4] = IGD8_PLANE_ENABLE | IGD8_PLANE_FMT_BGRX888;
    reg[IGD8_DSPSTRIDE(pipe) / 4] = PITCH;
    reg[IGD8_DSPSURF(pipe) / 4] = surf;
    reg[IGD8_DSPSURFLIVE(pipe) / 4] = surf;
    reg[IGD8_WM0_PIPE(pipe) / 4] = 0x00281000;          /* primary 0x28, sprite 0x10, cursor 0: no cursor lit */
    if (pipe) reg[IGD8_PWR_WELL_DRIVER / 4] = IGD8_PWR_WELL_STATE;
    for (int p = 0; p < 3; p++) reg[IGD_DE_PIPE_IMR(p) / 4] = 0xffffffffu;
    size_t pages = ((size_t)PITCH * H + 4095) / 4096;
    for (size_t i = 0; i <= pages; i++) pte[surf / 4096 + i] = (STOLEN_BASE + i * 4096) | 1;
    host = (struct igd_host){ .pci_device = 0x162B, .pci_ggc = 3 << 6 | 0x02 << 8, .aperture = aperture,
                              .aperture_phys = 0xc0000000ull, .aperture_size = APERTURE,
                              .boot_fb_phys = 0xc0000000ull + surf, .alloc_pages = mock_alloc, .sleep_ms = mock_sleep,
                              .delay_us = mock_delay, .time_us = mock_time, .ram_top = RAM_TOP };
}

static int count_writes(uint32_t r) { int n = 0; for (int i = 0; i < nlog; i++) if (wlog[i].reg == r) n++; return n; }

static void test_dispatch(void)
{
    SECTION("dispatch: this build holds the Gen8 table only");
    const struct igd_gen *g8 = igd_gen_for(0x8086, 0x162B);
    CHECK(g8 && !strcmp(g8->name, "Gen8") && g8->irq_outer == 0 && g8->stride_unit == 1);
    CHECK(!g8->render_stop && !g8->render_lock && g8->layout->engines == 5 && !g8->layout->fw_fallback);
    CHECK(g8->flips_at_start);
    CHECK(!igd_gen_for(0x8086, 0x4C8B));                /* Rocket Lake: the intel_gpu module's */
    CHECK(!igd_gen_for(0x8086, 0x1616) && !igd_gen_for(0x8086, 0x161E) && !igd_gen_for(0x8086, 0x1626));
    CHECK(!igd_gen_for(0x10DE, 0x162B));
    CHECK(igd8_edp_pipe(0) == -1 && igd8_edp_pipe(IGD8_DDI_FUNC_ENABLE) == 0);
    CHECK(igd8_plane_bytes(IGD8_PLANE_TILED, 1601, 10240) == 1608ull * 10240);
    CHECK(igd8_plane_bytes(0, 1600, 10240 | 0x3f) == 1600ull * 10240);

    struct igd g;
    firmware(0, 0);
    host.pci_device = 0x4C8B;
    CHECK(igd_attach(&g, &host, 0) == IGD_E_DEVICE && nlog == 0);
}

static void test_inherit(void)
{
    struct igd g;
    SECTION("inherit the firmware's 2560x1600 eDP screen on pipe A, writing nothing");
    firmware(0, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    CHECK(g.pipe == 0 && g.width == W && g.height == H && g.pitch == PITCH && !g.scaled);
    CHECK(g.vtotal_reg == IGD8_TRANS_EDP + IGD8_VTOTAL && g.buf[0].px == aperture && nlog == 0);

    SECTION("eDP fed by pipe B, at a non-zero GTT offset");
    firmware(1, 0x400000);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.pipe == 1 && g.buf[0].px == aperture + 0x400000 && nlog == 0);

    SECTION("pipe A on transcoder A: not read while the display power well is off");
    firmware(0, 0);
    reg[(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL) / 4] = 0;
    reg[(IGD8_TRANS(0) + IGD8_CONF) / 4] = IGD8_CONF_ENABLE;
    CHECK(igd_attach(&g, &host, 0) == IGD_E_NO_PIPE && nlog == 0);
    reg[IGD8_PWR_WELL_DRIVER / 4] = IGD8_PWR_WELL_STATE;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.pipe == 0 && g.vtotal_reg == IGD8_TRANS(0) + IGD8_VTOTAL);

    SECTION("panel fitter in use is noticed");
    firmware(0, 0);
    reg[IGD8_PF_CTL(0) / 4] = IGD8_PF_ENABLE;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.scaled);

    SECTION("refusals");
    firmware(0, 0);
    reg[IGD8_DSPCNTR(0) / 4] |= IGD8_PLANE_TILED;                              /* Apple's firmware: X tiled, taken */
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.fw_tiled);
    firmware(0, 0);
    reg[IGD8_DSPCNTR(0) / 4] = IGD8_PLANE_ENABLE | 7u << 26;                     /* BGRA */
    CHECK(igd_attach(&g, &host, 0) == IGD_E_FORMAT);
    firmware(0, 0);
    reg[IGD8_DSPOFFSET(0) / 4] = 8;
    CHECK(igd_attach(&g, &host, 0) == IGD_E_LAYOUT);
    firmware(0, 0);
    reg[IGD8_DSPSTRIDE(0) / 4] = 8192;
    CHECK(igd_attach(&g, &host, 0) == IGD_E_LAYOUT);
    firmware(0, 0);
    reg[(IGD8_TRANS_EDP + IGD8_CONF) / 4] = 0;
    CHECK(igd_attach(&g, &host, 0) == IGD_E_NO_PIPE);
    firmware(0, 0);
    host.boot_fb_phys = 0x12345000;
    CHECK(igd_attach(&g, &host, 0) == IGD_E_NOT_BOOT_FB);
    CHECK(nlog == 0);
}

static void test_flip(void)
{
    struct igd g;
    SECTION("page flips write DSPSURF once a frame and are seen in DSPSURFLIVE");
    firmware(0, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK && g.flip);
    uint32_t *frame = calloc((size_t)W * H, 4);
    int ok = 1;
    for (int f = 0; f < 6; f++) {
        int before = nlog;
        uint32_t age = igd_buffer_age(&g);
        ok &= igd_try_present(&g, frame, PITCH, NULL, 0) && age == (f < 2 ? 0u : 2u);
        ok &= nlog == before + 1 && wlog[before].reg == IGD8_DSPSURF(0);
        mock_sleep(16);
        ok &= igd_flip_done(&g) && reg[IGD8_DSPSURFLIVE(0) / 4] == wlog[before].val;
    }
    CHECK(ok);
    CHECK(igd_flip_stop(&g));
    free(frame);

    SECTION("Apple's firmware: X tiled picture, every unused entry mapped to its first page");
    firmware(0, 0);
    reg[IGD8_DSPCNTR(0) / 4] |= IGD8_PLANE_TILED;
    uint32_t block = (uint32_t)(((size_t)PITCH * H + 4095) / 4096 + 1);
    for (uint32_t i = block; i < APERTURE / 4096; i++) pte[i] = pte[0];
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK && g.ggtt_filler == pte[0]);
    frame = calloc((size_t)W * H, 4);
    CHECK(igd_try_present(&g, frame, PITCH, NULL, 0) && !(reg[IGD8_DSPCNTR(0) / 4] & IGD8_PLANE_TILED));
    mock_sleep(16);
    CHECK(igd_flip_stop(&g) && (reg[IGD8_DSPCNTR(0) / 4] & IGD8_PLANE_TILED));
    uint32_t from = g.flip_from, n = g.flip_entries;
    CHECK(n && igd_release(&g, true));
    ok = 1;
    for (uint32_t i = from; i < from + n; i++) ok &= pte[i] == pte[0];
    CHECK(ok);                                                  /* the firmware's page is given back */
    free(frame);

    SECTION("the same with one entry mapped elsewhere: nothing is taken");
    firmware(0, 0);
    for (uint32_t i = block; i < APERTURE / 4096; i++) pte[i] = pte[0];
    pte[APERTURE / 4096 - 7] = 0x200000000ull | 1;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_GGTT && !g.ggtt_filler && nlog == 0);

    SECTION("a stride the firmware did not leave stops flips from starting");
    firmware(0, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    reg[IGD8_DSPSTRIDE(0) / 4] = PITCH + 64;
    CHECK(igd_flip_start(&g) != IGD_FLIP_OK);

    SECTION("time to the vertical blank from the eDP transcoder's timing");
    firmware(0, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    reg[IGD_PIPE_SCANLINE(0) / 4] = 823;                /* 777 lines to the end of the 1646 */
    CHECK(igd_us_to_vblank(&g, 16467) == 777u * 16467 / 1646);
    CHECK(igd_refresh_mhz(&g) == 62500);
}

static void test_cursor(void)
{
    struct igd g;
    SECTION("cursor: the level-0 watermark is raised to 8, nothing else, and restored on the final release");
    firmware(0, 0);
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && g.has_cursor);
    CHECK(reg[IGD8_WM0_PIPE(0) / 4] == 0x00281008 && count_writes(IGD8_WM0_PIPE(0)) == 1);
    CHECK(count_writes(IGD_CUR_CTL(0)) == 0 && count_writes(IGD_CUR_BASE(0)) == 0);
    nlog = 0;
    igd_cursor_move(&g, 100, 200);
    CHECK(nlog == 3 && wlog[0].reg == IGD_CUR_CTL(0) && wlog[0].val == IGD_CUR_MODE_64_ARGB);
    CHECK(wlog[2].reg == IGD_CUR_BASE(0) && wlog[2].val == g.cursor_ggtt);
    CHECK(igd_release(&g, true));
    CHECK(reg[IGD8_WM0_PIPE(0) / 4] == 0x00281000 && reg[IGD_CUR_CTL(0) / 4] == 0);

    SECTION("cursor on pipe C: its level-0 watermark is at 0x45200; WM1_LP at 0x45108 is not touched");
    firmware(2, 0);
    reg[IGD8_WM_LP(1) / 4] = IGD8_WM_LP_ENABLE;
    CHECK(IGD8_WM0_PIPE(2) == 0x45200 && IGD8_WM_LP(1) == 0x45108);
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && g.pipe == 2 && reg[0x45200 / 4] == 0x00281008);
    CHECK(count_writes(IGD8_WM_LP(1)) == 0 && reg[IGD8_WM_LP(1) / 4] == IGD8_WM_LP_ENABLE);
    CHECK(igd_release(&g, true) && reg[0x45200 / 4] == 0x00281000);

    SECTION("cursor: a watermark already high enough is left alone");
    firmware(0, 0);
    reg[IGD8_WM0_PIPE(0) / 4] = 0x0028100c;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && count_writes(IGD8_WM0_PIPE(0)) == 0);
}

/* The firmware's PWM: a period of 4800 clocks in 31:16, the duty in 15:0. Made-up figures: the MacBook's own are
 * read on the machine (docs/platforms/mbp2015-plan.md, stage G2b). */
#define BL_PERIOD 4800u
static void backlight_firmware(uint32_t ctl1, uint32_t duty)
{
    firmware(0, 0);
    reg[IGD8_BLC_PWM_PCH_CTL1 / 4] = ctl1;
    reg[IGD8_BLC_PWM_PCH_CTL2 / 4] = BL_PERIOD << 16 | duty;
}

static void test_backlight(void)
{
    struct igd g;
    SECTION("backlight: the firmware's duty is read as a percentage, without a write");
    backlight_firmware(IGD8_BLM_PCH_ENABLE | IGD8_BLM_PCH_OVERRIDE, 2400);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    nlog = 0;
    CHECK(igd_brightness(&g, -1) == 50 && nlog == 0);

    SECTION("backlight: a new level changes the duty only; the period and the control stay");
    CHECK(igd_brightness(&g, 75) == 75);
    CHECK(reg[IGD8_BLC_PWM_PCH_CTL2 / 4] == (BL_PERIOD << 16 | 3600));
    CHECK(nlog == 1 && wlog[0].reg == IGD8_BLC_PWM_PCH_CTL2);
    CHECK(reg[IGD8_BLC_PWM_PCH_CTL1 / 4] == (IGD8_BLM_PCH_ENABLE | IGD8_BLM_PCH_OVERRIDE));
    CHECK(igd_brightness(&g, -1) == 75);

    SECTION("backlight: 0 is raised to the minimum, above 100 is 100");
    CHECK(igd_brightness(&g, 0) == IGD_BRIGHTNESS_MIN);
    CHECK((reg[IGD8_BLC_PWM_PCH_CTL2 / 4] & 0xffff) == BL_PERIOD * IGD_BRIGHTNESS_MIN / 100);
    CHECK(igd_brightness(&g, 250) == 100 && reg[IGD8_BLC_PWM_PCH_CTL2 / 4] == (BL_PERIOD << 16 | BL_PERIOD));

    SECTION("backlight: a duty above the period reads as 100");
    reg[IGD8_BLC_PWM_PCH_CTL2 / 4] = BL_PERIOD << 16 | 0xffff;
    CHECK(igd_brightness(&g, -1) == 100);

    SECTION("backlight: with the CPU PWM on and no override, the duty is written to the CPU's register");
    backlight_firmware(IGD8_BLM_PCH_ENABLE, 0);
    reg[IGD8_BLC_PWM_CPU_CTL2 / 4] = IGD8_BLM_CPU_ENABLE;
    reg[IGD8_BLC_PWM_CPU_CTL / 4] = 1200;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    nlog = 0;
    CHECK(igd_brightness(&g, -1) == 25);
    CHECK(igd_brightness(&g, 60) == 60 && reg[IGD8_BLC_PWM_CPU_CTL / 4] == 2880);
    CHECK(nlog == 1 && reg[IGD8_BLC_PWM_PCH_CTL2 / 4] == BL_PERIOD << 16);
    CHECK(reg[IGD8_BLC_PWM_CPU_CTL2 / 4] == IGD8_BLM_CPU_ENABLE && reg[IGD8_BLC_PWM_PCH_CTL1 / 4] == IGD8_BLM_PCH_ENABLE);

    SECTION("backlight: active low, the panel sees period - duty");
    backlight_firmware(IGD8_BLM_PCH_ENABLE | IGD8_BLM_PCH_OVERRIDE | IGD8_BLM_PCH_POLARITY, 1200);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    CHECK(igd_brightness(&g, -1) == 75);
    CHECK(igd_brightness(&g, 25) == 25 && (reg[IGD8_BLC_PWM_PCH_CTL2 / 4] & 0xffff) == 3600);

    SECTION("backlight: refused, and nothing written, when the PWM is off or has no period");
    backlight_firmware(IGD8_BLM_PCH_OVERRIDE, 2400);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    nlog = 0;
    CHECK(igd_brightness(&g, -1) == -1 && igd_brightness(&g, 50) == -1 && nlog == 0);
    backlight_firmware(IGD8_BLM_PCH_ENABLE | IGD8_BLM_PCH_OVERRIDE, 0);
    reg[IGD8_BLC_PWM_PCH_CTL2 / 4] = 2400;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    nlog = 0;
    CHECK(igd_brightness(&g, 50) == -1 && nlog == 0 && reg[IGD8_BLC_PWM_PCH_CTL2 / 4] == 2400);

    SECTION("backlight: nothing written after the final release");
    backlight_firmware(IGD8_BLM_PCH_ENABLE | IGD8_BLM_PCH_OVERRIDE, 2400);
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && g.has_cursor);
    CHECK(igd_release(&g, true) && g.released);
    nlog = 0;
    CHECK(igd_brightness(&g, 80) == -1 && nlog == 0);
}

static void test_irq(void)
{
    struct igd g;
    SECTION("interrupts: 0x44200 is the master; the Gen12 master at 0x190010 is never touched");
    firmware(0, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    reg[IGD8_GT_IRQ(0) / 4 + 3] = 0xffffffffu;          /* the firmware left a GT source enabled */
    igd_irq_quiesce(&g);
    CHECK(reg[IGD8_GT_IRQ(0) / 4 + 3] == 0 && reg[IGD8_GT_IRQ(0) / 4 + 1] == 0xffffffffu);
    CHECK(reg[IGD8_MASTER_IRQ / 4] == 0 && count_writes(IGD_GFX_MSTR_IRQ) == 0);
    CHECK(count_writes(IGD_DE_PIPE_IER(1)) == 0);       /* pipe B's well is off: not touched */
    nlog = 0;
    igd_irq_enable(&g, true);
    uint32_t want = IGD_PIPE_IRQ_VBLANK | IGD8_PIPE_FLIP_DONE | IGD_PIPE_IRQ_UNDERRUN;
    CHECK(wlog[0].reg == IGD8_MASTER_IRQ && wlog[0].val == 0);
    CHECK(wlog[nlog - 1].reg == IGD8_MASTER_IRQ && wlog[nlog - 1].val == 1u << 31);
    CHECK(reg[IGD_DE_PIPE_IMR(0) / 4] == ~want && reg[IGD_DE_PIPE_IER(0) / 4] == want);

    SECTION("interrupts: a vertical blank and a flip are acknowledged");
    nlog = 0;
    CHECK(igd_irq(&g) == 0 && nlog == 0);
    igd_mock_wr32(IGD8_DSPSURF(0), 0);
    mock_vblank();
    nlog = 0;
    CHECK(igd_irq(&g) == (IGD_EV_VBLANK | IGD_EV_FLIP_DONE) && g.vblanks == 1);
    CHECK(wlog[0].reg == IGD8_MASTER_IRQ && wlog[0].val == 0);
    CHECK(wlog[1].reg == IGD_DE_PIPE_IIR(0) && wlog[nlog - 1].reg == IGD8_MASTER_IRQ && wlog[nlog - 1].val == 1u << 31);
    CHECK(count_writes(IGD_GFX_MSTR_IRQ) == 0 && reg[IGD_DE_PIPE_IIR(0) / 4] == 0);

    SECTION("interrupts: off");
    igd_irq_enable(&g, false);
    CHECK(reg[IGD8_MASTER_IRQ / 4] == 0 && reg[IGD_DE_PIPE_IER(0) / 4] == 0);
}

int main(void)
{
    aperture = malloc(APERTURE);
    test_dispatch();
    test_inherit();
    test_flip();
    test_cursor();
    test_irq();
    test_backlight();
    free(aperture);
    return test_end("igd8_test");
}
