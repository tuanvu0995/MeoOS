/* Host test of the Intel display core (drivers/intel/igd.c) against a mock of the GPU's register space.
 *
 * The mock models just what the driver relies on, as Intel's manuals describe it: a register file, the
 * global GTT entries (through both halves of each), PLANE_SURF taking effect at the next vertical blank, the interrupt registers of every
 * source (write 1 to clear, pending bits visible through the levels above, the line asserted while the master
 * control has something pending and is enabled) and a log of every write, so the
 * tests can check both the result and the exact order of register writes.
 * It proves the logic and the sequences, not that the hardware agrees: see docs/graphics/intel-gpu-design.md. */
#include <stdlib.h>
#include <string.h>
#include "igd.h"
#include "igd_regs.h"
#include "engine_regs.h"
#include "test.h"

/* ---- the mock ---- */

#define MMIO_WORDS   (0x200000 / 4)             /* 2 MB of registers */
#define GTT_ENTRIES  (0x800000 / 8)
#define APERTURE     (64u << 20)
#define STOLEN_BASE  0x7b800000ull              /* where the "firmware" put its framebuffer */

static uint32_t reg[MMIO_WORDS];
static uint64_t pte[GTT_ENTRIES];
static uint8_t *aperture;

struct wr { uint32_t reg; uint64_t val; };
static struct wr wlog[1 << 16];
static int nlog;
static uint32_t surf_pending[IGD_NUM_PIPES];
static bool surf_armed[IGD_NUM_PIPES];
static int slept_ms, vblank_every_ms = 16;      /* 0: the vertical blank never comes */
static uint64_t waited_us;                      /* busy waits shorter than a millisecond pass time too */
static bool never_awake;                        /* no forcewake request is acknowledged */

/* A forcewake request register and where its domain answers */
static const uint32_t fw_req[] = { EL_FW_REQ_GT, EL_FW_REQ_RENDER, EL_FW_REQ_VDBOX, EL_FW_REQ_VEBOX };
static const uint32_t fw_ack[] = { EL_FW_ACK_GT, EL_FW_ACK_RENDER, EL_FW_ACK_VDBOX, EL_FW_ACK_VEBOX };

static void mock_vblank(void)
{
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        if (!(reg[IGD_TRANS_CONF(p) / 4] & IGD_TRANS_ENABLE)) continue;
        reg[IGD_PIPE_FRMCNT(p) / 4]++;
        reg[IGD_DE_PIPE_IIR(p) / 4] |= IGD_PIPE_IRQ_VBLANK;
        if (surf_armed[p]) {
            reg[IGD_PLANE_SURFLIVE(p) / 4] = surf_pending[p];
            reg[IGD_DE_PIPE_IIR(p) / 4] |= IGD_PIPE_IRQ_FLIP_DONE;
            surf_armed[p] = false;
        }
    }
}

/* The sources outside the pipes, and where each shows up */
#define DISP(bit)   (1u << (bit))
static const struct { uint32_t base, display, master; } src[] = {
    { IGD_DE_PORT_IRQ, DISP(20), 0 }, { IGD_DE_HPD_IRQ, DISP(21), 0 }, { IGD_DE_MISC_IRQ, DISP(22), 0 },
    { IGD_SDE_IRQ, DISP(23), 0 },     { IGD_GU_MISC_IRQ, 0, 1u << 29 }, { IGD_PCU_IRQ, 0, 1u << 30 },
};
#define N_SRC   ((int)(sizeof(src) / sizeof(src[0])))
static const uint32_t gt_enable[] = IGD_GT_INTR_ENABLES;
static bool gt_event;                                   /* a GT engine has something to report */

static bool pending(uint32_t imr, uint32_t iir, uint32_t ier) { return (reg[iir / 4] & ~reg[imr / 4] & reg[ier / 4]) != 0; }
static bool pipe_irq_pending(int p) { return pending(IGD_DE_PIPE_IMR(p), IGD_DE_PIPE_IIR(p), IGD_DE_PIPE_IER(p)); }

static uint32_t display_status(void)
{
    uint32_t v = 0;
    for (int p = 0; p < IGD_NUM_PIPES; p++) if (pipe_irq_pending(p)) v |= IGD_DISPLAY_INT_PIPE(p);
    for (int i = 0; i < N_SRC; i++)
        if (src[i].display && pending(IGD_IRQ_IMR(src[i].base), IGD_IRQ_IIR(src[i].base), IGD_IRQ_IER(src[i].base))) v |= src[i].display;
    return v;
}

static uint32_t master_status(void)
{
    uint32_t v = display_status() ? IGD_MSTR_DISPLAY : 0;
    for (int i = 0; i < N_SRC; i++)
        if (src[i].master && pending(IGD_IRQ_IMR(src[i].base), IGD_IRQ_IIR(src[i].base), IGD_IRQ_IER(src[i].base))) v |= src[i].master;
    for (unsigned i = 0; i < sizeof(gt_enable) / sizeof(gt_enable[0]); i++) if (gt_event && reg[gt_enable[i] / 4]) v |= 1u;
    return v;
}

static bool line_asserted(void) { return (reg[IGD_GFX_MSTR_IRQ / 4] & IGD_MSTR_ENABLE) && master_status(); }

static int stuck_entry = -1;                            /* a GTT entry that does not take writes */

/* The GTT seen as 32-bit registers */
static uint32_t *pte_half(uint32_t r) { return (uint32_t *)pte + (r - IGD_GGTT_OFFSET) / 4; }

uint32_t igd_mock_rd32(uint32_t r)
{
    if (r >= IGD_GGTT_OFFSET && r < IGD_GGTT_OFFSET + GTT_ENTRIES * 8) return *pte_half(r);
    if (r == IGD_DISPLAY_INT_CTL) return (reg[r / 4] & IGD_DISPLAY_INT_ENABLE) | display_status();
    if (r == IGD_GFX_MSTR_IRQ) return (reg[r / 4] & IGD_MSTR_ENABLE) | master_status();
    return reg[r / 4];
}

void igd_mock_wr32(uint32_t r, uint32_t v)
{
    wlog[nlog++] = (struct wr){ r, v };
    if (r >= IGD_GGTT_OFFSET && r < IGD_GGTT_OFFSET + GTT_ENTRIES * 8) {
        if ((int)((r - IGD_GGTT_OFFSET) / 8) != stuck_entry) *pte_half(r) = v;
        return;
    }
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        if (r == (uint32_t)IGD_DE_PIPE_IIR(p)) { reg[r / 4] &= ~v; return; }
        if (r == (uint32_t)IGD_PLANE_SURF(p)) { surf_pending[p] = v; surf_armed[p] = true; }
    }
    for (int i = 0; i < N_SRC; i++) if (r == IGD_IRQ_IIR(src[i].base)) { reg[r / 4] &= ~v; return; }
    for (int i = 0; i < 4; i++)
        if (r == fw_req[i] && !never_awake) reg[fw_ack[i] / 4] = (reg[fw_ack[i] / 4] & ~(v >> 16)) | (v & v >> 16);
    reg[r / 4] = v;
}

uint64_t igd_mock_rd64(uint32_t r) { return pte[(r - IGD_GGTT_OFFSET) / 8]; }

void igd_mock_wr64(uint32_t r, uint64_t v)
{
    wlog[nlog++] = (struct wr){ r, v };
    pte[(r - IGD_GGTT_OFFSET) / 8] = v;
}

static uint64_t next_phys = 0x100000000ull;     /* above 4 GB: GTT entries must carry all 64 bits */
static bool no_memory;
static uint64_t mock_alloc(size_t bytes)
{
    if (no_memory) return 0;
    uint64_t p = next_phys;
    next_phys += (bytes + 4095) & ~(uint64_t)4095;
    return p;
}

static void mock_sleep(uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++) if (vblank_every_ms && ++slept_ms % vblank_every_ms == 0) mock_vblank();
    if (!vblank_every_ms) slept_ms += (int)ms;
}

static void mock_delay(uint32_t us)
{
    waited_us += us;
    mock_sleep((uint32_t)(waited_us / 1000));     /* whole milliseconds of short waits are time slept too */
    waited_us %= 1000;
}
static uint64_t mock_time(void) { return (uint64_t)slept_ms * 1000 + waited_us; }
#define RAM_TOP         0x800000000ull                  /* 32 GB */

/* ---- the state a firmware leaves: one screen on 'pipe', linear XRGB8888, framebuffer at GTT offset 'surf' ---- */

static struct igd_host host;

static void firmware(int pipe, int w, int h, uint32_t surf)
{
    memset(reg, 0, sizeof(reg));
    memset(pte, 0, sizeof(pte));
    memset(aperture, 0x11, APERTURE);
    memset(surf_armed, 0, sizeof(surf_armed));
    nlog = 0; slept_ms = 0; vblank_every_ms = 16; no_memory = false; gt_event = false; stuck_entry = -1;
    never_awake = false;
    int pitch = (w * 4 + 63) / 64 * 64;
    reg[IGD_TRANS_CONF(pipe) / 4] = IGD_TRANS_ENABLE | 1u << 30;
    reg[IGD_PIPE_SRC(pipe) / 4] = (uint32_t)(w - 1) << 16 | (uint32_t)(h - 1);
    reg[IGD_PLANE_CTL(pipe) / 4] = IGD_PLANE_ENABLE | IGD_PLANE_FMT_XRGB8888;
    reg[IGD_PLANE_STRIDE(pipe) / 4] = (uint32_t)pitch / 64;
    reg[IGD_PLANE_SIZE(pipe) / 4] = (uint32_t)(h - 1) << 16 | (uint32_t)(w - 1);
    reg[IGD_PLANE_SURF(pipe) / 4] = surf;
    reg[IGD_PLANE_SURFLIVE(pipe) / 4] = surf;
    reg[IGD_PLANE_BUF_CFG_N(pipe, 0) / 4] = 0x009F0000;                /* blocks 0-159, as the manual's pre-OS setup */
    reg[IGD_DBUF_CTL_S1 / 4] = 1u << 31 | IGD_DBUF_POWERED;
    reg[IGD_DE_PIPE_IMR(0) / 4] = reg[IGD_DE_PIPE_IMR(1) / 4] = reg[IGD_DE_PIPE_IMR(2) / 4] = 0xffffffffu;
    size_t pages = ((size_t)pitch * h + 4095) / 4096;
    for (size_t i = 0; i <= pages; i++) pte[surf / 4096 + i] = (STOLEN_BASE + i * 4096) | 1;

    host = (struct igd_host){ .pci_device = 0x4C8B, .pci_ggc = 3 << 6 | 0x02 << 8, .mmio = NULL, .aperture = aperture,
                              .aperture_phys = 0x4000000000ull, .aperture_size = APERTURE,
                              .boot_fb_phys = 0x4000000000ull + surf, .alloc_pages = mock_alloc, .sleep_ms = mock_sleep,
                              .delay_us = mock_delay, .time_us = mock_time, .ram_top = RAM_TOP };
}

static int count_writes(uint32_t r) { int n = 0; for (int i = 0; i < nlog; i++) if (wlog[i].reg == r) n++; return n; }

/* ---- tests ---- */

static void test_match(void)
{
    SECTION("device ids");
    CHECK(igd_match(0x8086, 0x4C8B));                   /* UHD 730 (i5-11400) */
    CHECK(igd_match(0x8086, 0x4C8A));                   /* UHD 750 */
    CHECK(!igd_match(0x8086, 0x9A49));                  /* Tiger Lake: same engine, not claimed until tested */
    CHECK(!igd_match(0x10DE, 0x4C8B));
}

static void test_inherit(void)
{
    struct igd g;
    SECTION("inherit the firmware plane: geometry, and not one register write");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    CHECK(g.pipe == 0 && g.width == 1920 && g.height == 1080 && g.pitch == 7680 && !g.scaled);
    CHECK(g.buf[0].px == aperture && !g.flip && !g.has_cursor);
    CHECK(igd_brightness(&g, 50) == -1);                                /* Gen12 has no backlight control */
    CHECK(nlog == 0);

    SECTION("a width that needs padding, on pipe B, at a non-zero GTT offset");
    firmware(1, 1366, 768, 0x400000);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    CHECK(g.pipe == 1 && g.width == 1366 && g.height == 768 && g.pitch == 5504 && g.buf[0].px == aperture + 0x400000);
    CHECK(nlog == 0);

    SECTION("the boot framebuffer may be reported as the memory behind the plane");
    firmware(0, 1920, 1080, 0);
    host.boot_fb_phys = STOLEN_BASE;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    host.boot_fb_phys = 0;                              /* unknown: accepted, the glue decides */
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);

    SECTION("panel fitter in use is noticed");
    firmware(0, 1024, 768, 0);
    reg[IGD_PS_CTRL(0, 0) / 4] = IGD_PS_ENABLE;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.scaled);
}

static void test_refuse(void)
{
    struct igd g;
    SECTION("refusals leave the hardware untouched");
    firmware(0, 1920, 1080, 0);
    host.pci_device = 0x9A49;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_DEVICE);

    firmware(0, 1920, 1080, 0);
    reg[IGD_TRANS_CONF(0) / 4] = 0;                     /* a graphics card owns the screen: no pipe is on */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_NO_PIPE);

    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_CTL(0) / 4] |= 1u << 10;              /* X-tiled */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_FORMAT);

    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_CTL(0) / 4] |= IGD_PLANE_ORDER_RGBX;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_FORMAT);

    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_CTL(0) / 4] = IGD_PLANE_ENABLE | 0x04u << 23;        /* 10-bit colour */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_FORMAT);

    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_CTL(0) / 4] |= 2;                     /* rotated 180 degrees */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_FORMAT);

    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_OFFSET(0) / 4] = 8;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_LAYOUT);

    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_SIZE(0) / 4] = 599u << 16 | 799;      /* the plane does not cover the pipe */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_LAYOUT);

    firmware(0, 1920, 1080, APERTURE - 0x100000);       /* the surface runs past what the aperture reaches */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_LAYOUT);

    firmware(0, 1920, 1080, 0);
    host.boot_fb_phys = 0xE0000000ull;                  /* the boot framebuffer is somewhere else */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_E_NOT_BOOT_FB);
    CHECK(nlog == 0);                                   /* (firmware() resets the log: check each above too) */

    SECTION("two screens lit: the one showing the boot framebuffer is taken");
    firmware(0, 1920, 1080, 0);
    int w = 1280, h = 720;
    reg[IGD_TRANS_CONF(2) / 4] = IGD_TRANS_ENABLE;
    reg[IGD_PIPE_SRC(2) / 4] = (uint32_t)(w - 1) << 16 | (uint32_t)(h - 1);
    reg[IGD_PLANE_CTL(2) / 4] = IGD_PLANE_ENABLE | IGD_PLANE_FMT_XRGB8888;
    reg[IGD_PLANE_STRIDE(2) / 4] = 5120 / 64;
    reg[IGD_PLANE_SIZE(2) / 4] = (uint32_t)(h - 1) << 16 | (uint32_t)(w - 1);
    reg[IGD_PLANE_SURF(2) / 4] = 0x1000000;
    host.boot_fb_phys = host.aperture_phys + 0x1000000;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.pipe == 2 && g.width == 1280);
}

#define ENTRY(at)   ((at) / 4096)
/* An entry as the Rocket Lake PC held them above the firmware's block: present, and no mapping anybody made */
#define NOISE_HIGH  0x206eb4cb9d81cf15ull
#define NOISE_NOMEM (0x3000000000ull | 1)               /* an address where there is no memory */

static void test_ggtt(void)
{
    struct igd g;
    SECTION("two buffers in a clean range above the firmware's block: guards and pads of a scratch page");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && !g.flip && nlog == 0);
    CHECK(igd_flip_start(&g) == IGD_FLIP_OK && g.flip);
    const uint32_t pages = 2025, block = 2026, need = 3 * GGTT_GUARD + 2 * pages;
    CHECK(g.flip_from == ((block + GGTT_DISPLAY_GAP + 0x3ff) & ~0x3ffu) && g.flip_entries == need);
    CHECK(g.buf[1].ggtt == (g.flip_from + GGTT_GUARD) * 4096u);
    CHECK(g.buf[2].ggtt == g.buf[1].ggtt + (pages + GGTT_GUARD) * 4096u);
    CHECK(g.buf[1].px == aperture + g.buf[1].ggtt && g.buf[2].px == aperture + g.buf[2].ggtt);
    uint64_t scratch = g.scratch_phys | 1;
    int ok = 1;
    for (uint32_t i = 0; i < pages; i++) {
        ok &= pte[ENTRY(g.buf[1].ggtt) + i] == ((g.buffer_phys[0] + i * 4096ull) | 1);
        ok &= pte[ENTRY(g.buf[2].ggtt) + i] == ((g.buffer_phys[1] + i * 4096ull) | 1);
    }
    for (uint32_t i = 0; i < GGTT_GUARD; i++)
        ok &= pte[g.flip_from + i] == scratch && pte[g.flip_from + GGTT_GUARD + pages + i] == scratch &&
              pte[g.flip_from + need - 1 - i] == scratch;
    CHECK(ok);
    CHECK(!pte[g.flip_from - 1] && !pte[g.flip_from + need] && pte[0] == (STOLEN_BASE | 1));
    CHECK(count_writes(IGD_GFX_FLSH_CNTL) == 1 && count_writes(IGD_PLANE_SURF(0)) == 0);    /* nothing shown yet */

    SECTION("noise is taken and replaced; an entry that could be a mapping moves the range");
    firmware(0, 1920, 1080, 0);
    for (uint32_t i = block; i < APERTURE / 4096; i++) pte[i] = i & 1 ? NOISE_HIGH : NOISE_NOMEM;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
    uint32_t first = g.flip_from;
    ok = 1;
    for (uint32_t i = 0; i < need; i++) ok &= pte[first + i] != NOISE_HIGH && pte[first + i] != NOISE_NOMEM;
    CHECK(ok);
    firmware(0, 1920, 1080, 0);
    pte[first + 100] = 0x12345000ull | 1;               /* somebody's page */
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
    CHECK(g.flip_from > first + 100 && pte[first + 100] == (0x12345000ull | 1));

    SECTION("refused without a write: no clean range, no firmware block, no memory, a plane somebody moved");
    firmware(0, 1920, 1080, 0);
    for (uint32_t i = block; i < APERTURE / 4096; i += 512) pte[i] = 0x12345000ull | 1;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_GGTT && !g.flip && nlog == 0);
    firmware(0, 1920, 1080, 0);
    pte[0] = 0;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_GGTT && nlog == 0);
    firmware(0, 1920, 1080, 0);
    host.ram_top = ~0ull;                               /* unknown: the noise may be memory */
    for (uint32_t i = block; i < APERTURE / 4096; i++) pte[i] = NOISE_NOMEM;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_GGTT && nlog == 0);
    firmware(0, 1920, 1080, 0);
    host.aperture_size = 12u << 20;                     /* room for the firmware's 8 MB only */
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_GGTT && nlog == 0);
    firmware(0, 1920, 1080, 0);
    no_memory = true;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_MEMORY && nlog == 0);
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    reg[IGD_PLANE_SURF(0) / 4] = 0x100000;
    CHECK(igd_flip_start(&g) == IGD_FLIP_E_STATE && nlog == 0);

    SECTION("a range an engine register or a fence points into is passed over; what cannot be looked at is not taken");
    static const uint32_t pointer[] = { EL_RCS_BASE + EL_HWS_PGA, EL_BCS_BASE + EL_START, EL_VCS_BASE + EL_HWS_PGA,
                                        EL_VECS_BASE + EL_START };
    for (int i = 0; i < 5; i++) {
        firmware(0, 1920, 1080, 0);
        CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
        uint32_t at = g.flip_from;
        firmware(0, 1920, 1080, 0);
        if (i < 4) reg[pointer[i] / 4] = (at + 5) * 4096;
        else reg[EL_FENCE_LO(3) / 4] = (at + 5) * 4096 | 1, reg[EL_FENCE_HI(3) / 4] = (at + 6) * 4096;
        CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK && g.flip_from > at + 6);
        for (int d = 0; d < 4; d++) CHECK(!reg[fw_ack[d] / 4]);         /* every domain given back */
    }
    for (int how = 0; how < 3; how++) {
        firmware(0, 1920, 1080, 0);
        if (how == 0) never_awake = true;
        else if (how == 1) reg[EL_FW_ACK_RENDER / 4] = 1;              /* somebody holds it */
        else reg[EL_VCS_BASE / 4 + EL_CTL / 4] = 1;                     /* a video engine at work */
        int writes;
        CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_E_GGTT && !g.flip);
        writes = 0;
        for (int i = 0; i < nlog; i++) writes += wlog[i].reg >= IGD_GGTT_OFFSET;
        CHECK(!writes && (how != 1 || (nlog == 0 && reg[EL_FW_ACK_RENDER / 4] == 1)));
    }

    SECTION("an entry that does not take its value: the range is cleared, no flips");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    stuck_entry = (int)first + 50;
    CHECK(igd_flip_start(&g) == IGD_FLIP_E_PTE && !g.flip && !g.flip_entries);
    ok = 1;
    for (uint32_t i = 0; i < need; i++) ok &= !pte[first + i];
    CHECK(ok);
}

static uint32_t *frame;                                 /* the display server's back buffer */

static bool shows(struct igd *g, const uint8_t *px)
{
    for (int y = 0; y < g->height; y++)
        if (memcmp(px + (size_t)y * g->pitch, (uint8_t *)frame + (size_t)y * g->width * 4, (size_t)g->width * 4)) return false;
    return true;
}

static const uint8_t *scanned(struct igd *g) { return aperture + reg[IGD_PLANE_SURFLIVE(g->pipe) / 4]; }

static struct display_rect damage(int w, int h)
{
    struct display_rect d = { rand() % w, rand() % h, 0, 0 };
    d.x1 = d.x0 + 1 + rand() % 60; d.y1 = d.y0 + 1 + rand() % 40;
    if (d.x1 > w) d.x1 = w;
    if (d.y1 > h) d.y1 = h;
    for (int y = d.y0; y < d.y1; y++) for (int x = d.x0; x < d.x1; x++) frame[y * w + x] = (uint32_t)rand();
    return d;
}

static void test_present(void)
{
    struct igd g;
    int w = 640, h = 400;
    frame = calloc((size_t)w * h, 4);

    SECTION("one buffer: rectangles are copied to the visible buffer, no register is written, the age is 1");
    firmware(0, w, h, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_buffer_age(&g) == 0);
    for (int i = 0; i < w * h; i++) frame[i] = (uint32_t)i * 2654435761u;
    CHECK(igd_try_present(&g, frame, w * 4, NULL, 0));
    CHECK(shows(&g, g.buf[0].px) && nlog == 0 && igd_buffer_age(&g) == 1 && igd_presented(&g, igd_mark(&g)));
    struct display_rect r = damage(w, h);
    frame[0] = 0x123456;                                /* changed outside the damage: must not appear */
    igd_present(&g, frame, w * 4, &r, 1);
    CHECK(!shows(&g, g.buf[0].px));
    frame[0] = 0;
    CHECK(shows(&g, g.buf[0].px) && nlog == 0 && igd_mark(&g) == 2);

    SECTION("page flips: ages, and a caller that adds the damage it owes puts every frame on the screen whole");
    memset(frame, 0, (size_t)w * h * 4);
    firmware(0, w, h, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
    nlog = 0;
    srand(1);
    struct display_rect last = { 0, 0, 0, 0 };
    int ok = 1, ages = 1;
    for (int f = 0; f < 60; f++) {
        struct display_rect d[2] = { damage(w, h), last };
        uint32_t age = igd_buffer_age(&g);
        ages &= age == (f < 2 ? 0u : 2u);
        int before = nlog;
        if (!igd_try_present(&g, frame, w * 4, age ? d : NULL, age ? 2 : 0)) { ok = 0; break; }
        ages &= nlog == before + 1 && wlog[before].reg == IGD_PLANE_SURF(0);    /* one register write a frame */
        /* until the vertical blank nothing moves and nothing more is taken */
        uint32_t mark = igd_mark(&g);
        ok &= !igd_presented(&g, mark) && igd_presented(&g, mark - 1);
        ok &= !igd_try_present(&g, frame, w * 4, NULL, 0) && !igd_draw_begin(&g, &age) && nlog == before + 1;
        mock_sleep(16);
        ok &= igd_presented(&g, mark) && shows(&g, scanned(&g));
        last = d[0];
    }
    CHECK(ok);
    CHECK(ages);

    SECTION("drawing in place: the back buffer and its age, then the flip");
    uint32_t age = 99;
    uint8_t *px = igd_draw_begin(&g, &age);
    CHECK(px && px != scanned(&g) && age == 2);
    for (int y = 0; px && y < h; y++) memcpy(px + (size_t)y * g.pitch, frame + (size_t)y * w, (size_t)w * 4);
    igd_draw_end(&g);
    mock_sleep(16);
    CHECK(igd_flip_done(&g) && scanned(&g) == px);

    SECTION("present() without a flip writes the newest buffer; the other one's age is then unknown");
    r = damage(w, h);
    int before = count_writes(IGD_PLANE_SURF(0));
    igd_present(&g, frame, w * 4, &r, 1);
    CHECK(shows(&g, scanned(&g)) && count_writes(IGD_PLANE_SURF(0)) == before && igd_buffer_age(&g) == 0);

    SECTION("flips off: the newest picture goes to the firmware's buffer, which is shown; on again");
    CHECK(igd_try_present(&g, frame, w * 4, NULL, 0));
    CHECK(igd_flip_stop(&g) && !g.flip);
    CHECK(reg[IGD_PLANE_SURFLIVE(0) / 4] == 0 && shows(&g, aperture) && igd_buffer_age(&g) == 1);
    uint32_t from = g.flip_from;
    CHECK(igd_flip_start(&g) == IGD_FLIP_OK && g.flip_from == from && igd_buffer_age(&g) == 0);

    SECTION("a flip that never happens: not waited for; after 100 ms flips are given up");
    vblank_every_ms = 0;
    CHECK(igd_try_present(&g, frame, w * 4, NULL, 0));
    int slept = slept_ms;
    CHECK(!igd_try_present(&g, frame, w * 4, NULL, 0) && !igd_flip_done(&g) && slept_ms == slept);
    slept_ms += 100;
    CHECK(igd_flip_done(&g) && !g.flip && g.lost_flips == 1);
    CHECK(reg[IGD_PLANE_SURF(0) / 4] == 0 && shows(&g, aperture));
    CHECK(igd_try_present(&g, frame, w * 4, NULL, 0));

    SECTION("frame counter and scan line");
    firmware(0, w, h, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    uint32_t c = igd_frame_count(&g);
    mock_vblank();
    CHECK(igd_frame_count(&g) == c + 1);
    reg[IGD_TRANS_TIMING_V(0) / 4] = 499u << 16 | 399;
    reg[IGD_PIPE_SCANLINE(0) / 4] = 150;
    CHECK(igd_us_to_vblank(&g, 16000) == 8000);
    reg[IGD_PIPE_SCANLINE(0) / 4] = 450;                /* in the blank: nearly a frame */
    CHECK(igd_us_to_vblank(&g, 16000) == 14400);
    reg[IGD_TRANS_TIMING_V(0) / 4] = 0;
    CHECK(igd_us_to_vblank(&g, 16000) == 0);

    SECTION("the test's use: its own buffers on the screen, presents go on unseen in the firmware's");
    firmware(0, w, h, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_test_begin(&g) == IGD_FLIP_OK && g.testing);
    CHECK(igd_flip_start(&g) == IGD_FLIP_E_STATE);
    igd_test_show(&g, 1);
    CHECK(!igd_test_live(&g, 1));
    mock_sleep(16);
    CHECK(igd_test_live(&g, 1));
    before = count_writes(IGD_PLANE_SURF(0));
    CHECK(igd_try_present(&g, frame, w * 4, NULL, 0));
    CHECK(shows(&g, aperture) && count_writes(IGD_PLANE_SURF(0)) == before);
    CHECK(igd_test_end(&g) && !g.testing && reg[IGD_PLANE_SURFLIVE(0) / 4] == 0);
    CHECK(igd_test_begin(&g) == IGD_FLIP_OK);
    igd_test_show(&g, 0);
    mock_sleep(16);
    CHECK(igd_release(&g, false) && !g.testing && reg[IGD_PLANE_SURFLIVE(0) / 4] == 0);
    free(frame);
}

static void test_cursor(void)
{
    struct igd g;
    SECTION("cursor: data buffer blocks that nobody uses, watermark, no other write");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && g.has_cursor);
    CHECK(count_writes(IGD_CUR_BUF_CFG(0)) == 1 && reg[IGD_CUR_BUF_CFG(0) / 4] == (1023u << 16 | 992));
    CHECK(reg[IGD_CUR_WM0(0) / 4] == (IGD_WM_ENABLE | 2u << 14 | 8));
    CHECK(count_writes(IGD_CUR_CTL(0)) == 0 && count_writes(IGD_CUR_BASE(0)) == 0);    /* still off */
    CHECK(reg[IGD_PLANE_BUF_CFG_N(0, 0) / 4] == 0x009F0000);

    SECTION("cursor: blocks in use at the top of the slice are skipped");
    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_BUF_CFG_N(0, 0) / 4] = 1023u << 16 | 900;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && g.has_cursor);
    CHECK(reg[IGD_CUR_BUF_CFG(0) / 4] == (895u << 16 | 864));

    SECTION("cursor: the plane has the whole buffer: no hardware cursor, nothing written to it");
    firmware(0, 1920, 1080, 0);
    reg[IGD_PLANE_BUF_CFG_N(0, 0) / 4] = 1023u << 16 | 0;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && !g.has_cursor);
    CHECK(count_writes(IGD_CUR_BUF_CFG(0)) == 0 && count_writes(IGD_CUR_WM0(0)) == 0);
    uint32_t img[4] = { 0 };
    CHECK(!igd_cursor_set(&g, img, 2, 2, 0, 0));
    igd_cursor_move(&g, 5, 5);
    CHECK(count_writes(IGD_CUR_CTL(0)) == 0);

    SECTION("cursor: image is premultiplied and padded to 64 x 64");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK);
    uint32_t two[2 * 2] = { 0xFFFF8040, 0x80FF0000, 0x00FFFFFF, 0x40204080 };
    CHECK(igd_cursor_set(&g, two, 2, 2, 1, 1));
    uint32_t *cur = (uint32_t *)(aperture + g.cursor_ggtt);
    CHECK(cur[0] == 0xFFFF8040 && cur[1] == 0x80800000 && cur[64] == 0x00000000 && cur[65] == 0x40081020);
    CHECK(cur[2] == 0 && cur[2 * 64] == 0 && cur[64 * 64 - 1] == 0);
    CHECK(!igd_cursor_set(&g, two, 65, 2, 0, 0) && !igd_cursor_set(&g, NULL, 2, 2, 0, 0));
    CHECK(count_writes(IGD_CUR_BASE(0)) == 0);          /* not shown yet: nothing armed */

    SECTION("cursor: move writes control, position, then base (which arms them)");
    nlog = 0;
    igd_cursor_move(&g, 100, 200);                      /* hot spot (1, 1) */
    CHECK(nlog == 3 && wlog[0].reg == IGD_CUR_CTL(0) && wlog[0].val == IGD_CUR_MODE_64_ARGB);
    CHECK(wlog[1].reg == IGD_CUR_POS(0) && wlog[1].val == (199u << 16 | 99));
    CHECK(wlog[2].reg == IGD_CUR_BASE(0) && wlog[2].val == g.cursor_ggtt);
    nlog = 0;
    igd_cursor_move(&g, 0, 0);                          /* partly off the top-left corner: sign and magnitude */
    CHECK(nlog == 2 && wlog[0].reg == IGD_CUR_POS(0) && wlog[0].val == (0x8001u << 16 | 0x8001u));
    CHECK(wlog[1].reg == IGD_CUR_BASE(0));
    nlog = 0;
    igd_cursor_move(&g, 1919, 1079);                    /* last pixel still on screen */
    CHECK(nlog == 2 && wlog[0].val == (1078u << 16 | 1918));

    SECTION("cursor: completely off screen or hidden switches the plane off, once");
    nlog = 0;
    igd_cursor_move(&g, 1921, 500);
    CHECK(nlog == 2 && wlog[0].reg == IGD_CUR_CTL(0) && wlog[0].val == 0 && wlog[1].reg == IGD_CUR_BASE(0));
    igd_cursor_hide(&g);
    CHECK(nlog == 2);
    igd_cursor_move(&g, 10, 10);
    CHECK(nlog == 5 && wlog[2].reg == IGD_CUR_CTL(0) && wlog[2].val == IGD_CUR_MODE_64_ARGB);
    nlog = 0;
    CHECK(igd_cursor_set(&g, two, 2, 2, 0, 0));         /* new image while visible: re-arm */
    CHECK(nlog == 1 && wlog[0].reg == IGD_CUR_BASE(0));
}

static void test_irq(void)
{
    struct igd g;
    SECTION("interrupts: enable order");
    firmware(1, 1280, 720, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && g.pipe == 1);
    reg[IGD_DE_PIPE_IIR(1) / 4] = IGD_PIPE_IRQ_VBLANK;  /* stale */
    igd_irq_enable(&g, true);
    uint32_t want = IGD_PIPE_IRQ_VBLANK | IGD_PIPE_IRQ_FLIP_DONE | IGD_PIPE_IRQ_UNDERRUN;
    CHECK(wlog[0].reg == IGD_GFX_MSTR_IRQ && wlog[0].val == 0);         /* first: master off */
    CHECK(wlog[nlog - 1].reg == IGD_GFX_MSTR_IRQ && wlog[nlog - 1].val == IGD_MSTR_ENABLE);    /* last: master on */
    CHECK(reg[IGD_DE_PIPE_IMR(1) / 4] == ~want && reg[IGD_DE_PIPE_IER(1) / 4] == want);
    CHECK(reg[IGD_DE_PIPE_IIR(1) / 4] == 0 && reg[IGD_DISPLAY_INT_CTL / 4] == IGD_DISPLAY_INT_ENABLE);
    CHECK(reg[IGD_DE_PIPE_IMR(0) / 4] == 0xffffffffu);  /* other pipes stay masked */

    SECTION("interrupts: nothing pending (shared line) is left alone");
    nlog = 0;
    CHECK(igd_irq(&g) == 0 && nlog == 0);

    SECTION("interrupts: vertical blank is acknowledged and both levels are switched back on");
    mock_vblank();
    CHECK(igd_mock_rd32(IGD_GFX_MSTR_IRQ) & IGD_MSTR_DISPLAY);
    CHECK(igd_irq(&g) == IGD_EV_VBLANK && g.vblanks == 1);
    CHECK(reg[IGD_DE_PIPE_IIR(1) / 4] == 0);
    CHECK(wlog[0].reg == IGD_GFX_MSTR_IRQ && wlog[0].val == 0);
    CHECK(wlog[1].reg == IGD_DISPLAY_INT_CTL && wlog[1].val == 0);
    CHECK(wlog[2].reg == IGD_DE_PIPE_IIR(1) && wlog[2].val == IGD_PIPE_IRQ_VBLANK);
    CHECK(wlog[3].reg == IGD_DISPLAY_INT_CTL && wlog[3].val == IGD_DISPLAY_INT_ENABLE);
    CHECK(wlog[4].reg == IGD_GFX_MSTR_IRQ && wlog[4].val == IGD_MSTR_ENABLE && nlog == 5);
    CHECK(igd_irq(&g) == 0);

    SECTION("interrupts: flip done and underrun are reported");
    igd_mock_wr32(IGD_PLANE_SURF(1), 0);
    reg[IGD_DE_PIPE_IIR(1) / 4] |= IGD_PIPE_IRQ_UNDERRUN;
    mock_vblank();
    CHECK(igd_irq(&g) == (IGD_EV_VBLANK | IGD_EV_FLIP_DONE | IGD_EV_UNDERRUN) && g.vblanks == 2);

    SECTION("interrupts: disable masks everything");
    igd_irq_enable(&g, false);
    CHECK(reg[IGD_DE_PIPE_IMR(1) / 4] == 0xffffffffu && reg[IGD_DE_PIPE_IER(1) / 4] == 0);
    CHECK(reg[IGD_GFX_MSTR_IRQ / 4] == 0 && reg[IGD_DISPLAY_INT_CTL / 4] == 0);
    mock_vblank();
    CHECK(igd_irq(&g) == 0);
}

/* The firmware (or a boot service before it) left every source enabled and with something pending */
static void firmware_leaves_interrupts_on(void)
{
    reg[IGD_PWR_WELL_CTL2 / 4] = IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_A) | IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_B) |
                                 IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_C);
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        reg[IGD_DE_PIPE_IMR(p) / 4] = 0;
        reg[IGD_DE_PIPE_IER(p) / 4] = reg[IGD_DE_PIPE_IIR(p) / 4] = 0xffffffffu;
    }
    for (int i = 0; i < N_SRC; i++) {
        reg[IGD_IRQ_IMR(src[i].base) / 4] = 0;
        reg[IGD_IRQ_IER(src[i].base) / 4] = reg[IGD_IRQ_IIR(src[i].base) / 4] = 0xffffffffu;
    }
    for (unsigned i = 0; i < sizeof(gt_enable) / sizeof(gt_enable[0]); i++) reg[gt_enable[i] / 4] = 0xffffffffu;
    gt_event = true;
    reg[IGD_DISPLAY_INT_CTL / 4] = IGD_DISPLAY_INT_ENABLE;
    reg[IGD_GFX_MSTR_IRQ / 4] = IGD_MSTR_ENABLE;
}

/* Deliver the interrupt as a level-triggered line does: again and again while it is asserted */
static int serve(struct igd *g, int limit)
{
    int n = 0;
    while (line_asserted() && n < limit) { igd_irq(g); n++; }
    return n;
}

static void test_irq_safety(void)
{
    struct igd g;
    SECTION("quiesce: whatever the firmware left enabled, nothing is left that could assert the line");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    firmware_leaves_interrupts_on();
    CHECK(line_asserted());
    igd_irq_quiesce(&g);
    reg[IGD_GFX_MSTR_IRQ / 4] = IGD_MSTR_ENABLE;        /* even with the master switched on again */
    CHECK(!line_asserted() && master_status() == 0);

    SECTION("enable: only the pipe that shows the screen is left on");
    firmware(1, 1280, 720, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    firmware_leaves_interrupts_on();
    igd_irq_enable(&g, true);
    CHECK(!line_asserted());
    mock_vblank();                                      /* only pipe B has a transcoder on */
    CHECK(line_asserted() && serve(&g, 10) == 1 && !line_asserted() && !g.irq_fault);

    SECTION("quiesce: a pipe without power is not touched");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    igd_irq_quiesce(&g);
    CHECK(count_writes(IGD_DE_PIPE_IER(0)) == 1 && count_writes(IGD_DE_PIPE_IER(1)) == 0 && count_writes(IGD_DE_PIPE_IER(2)) == 0);

    SECTION("a source nobody enabled: the device is switched off, the line drops");
    for (int which = 0; which < N_SRC + 2; which++) {
        firmware(0, 1920, 1080, 0);
        CHECK(igd_attach(&g, &host, 0) == IGD_OK);
        igd_irq_enable(&g, true);
        if (which < N_SRC) {
            reg[IGD_IRQ_IMR(src[which].base) / 4] = 0;
            reg[IGD_IRQ_IER(src[which].base) / 4] = reg[IGD_IRQ_IIR(src[which].base) / 4] = 1;
        } else if (which == N_SRC) {
            gt_event = true;
            reg[gt_enable[0] / 4] = 1;
        } else {                                        /* another pipe */
            reg[IGD_DE_PIPE_IMR(2) / 4] = 0;
            reg[IGD_DE_PIPE_IER(2) / 4] = reg[IGD_DE_PIPE_IIR(2) / 4] = 1;
            reg[IGD_PWR_WELL_CTL1 / 4] = IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_C);
        }
        CHECK(line_asserted());
        CHECK(serve(&g, 100) == 1 && !line_asserted() && g.irq_fault == IGD_IRQ_UNKNOWN);
        CHECK(igd_irq(&g) == 0);
        igd_irq_enable(&g, true);                       /* given up for good */
        CHECK(!(reg[IGD_GFX_MSTR_IRQ / 4] & IGD_MSTR_ENABLE));
    }

    SECTION("an event that cannot be cleared: a storm ends after a bounded number of interrupts");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    igd_irq_enable(&g, true);
    int n = 0;
    do { reg[IGD_DE_PIPE_IIR(0) / 4] |= IGD_PIPE_IRQ_UNDERRUN; } while (line_asserted() && ++n < 1000 && (igd_irq(&g), 1));
    CHECK(n == IGD_IRQ_MAX_PER_FRAME + 1 && g.irq_fault == IGD_IRQ_STORM && !line_asserted());

    SECTION("a long run of ordinary vertical blanks is not a storm");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    igd_irq_enable(&g, true);
    for (int i = 0; i < 1000; i++) { mock_vblank(); serve(&g, 10); }
    CHECK(!g.irq_fault && g.vblanks == 1000);
}

static void test_floor(void)
{
    struct igd g;
    SECTION("the cursor image is not mapped below what the firmware mapped beyond its framebuffer");
    firmware(0, 1920, 1080, 0);
    for (uint32_t i = 0; i < 8192; i++) pte[i] = (STOLEN_BASE + i * 4096ull) | 1;       /* 32 MB */
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK);
    CHECK(g.has_cursor && g.ggtt_floor == 8192u * 4096 && g.cursor_ggtt >= g.ggtt_floor);
    CHECK(igd_flip_start(&g) == IGD_FLIP_OK && g.flip_from >= 8192 + GGTT_DISPLAY_GAP);
    CHECK(g.flip_from + g.flip_entries <= ENTRY(g.cursor_ggtt));
    for (uint32_t i = 0; i < 8192; i++)
        if (pte[i] != ((STOLEN_BASE + i * 4096ull) | 1)) { CHECK(!"a firmware entry was changed"); break; }

    SECTION("everything mapped: software cursor, no flips, no write");
    firmware(0, 1920, 1080, 0);
    for (uint32_t i = 0; i < APERTURE / 4096; i++) pte[i] = (STOLEN_BASE + i * 4096ull) | 1;
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK);
    CHECK(!g.has_cursor && igd_flip_start(&g) == IGD_FLIP_E_GGTT && nlog == 0);
}

static bool none_left(struct igd *g, uint32_t from, uint32_t n)
{
    for (uint32_t i = from; i < from + n; i++)
        if (pte[i]) return false;
    return true;
}

static void test_release(void)
{
    struct igd g;
    static uint32_t frame[1080][1920];
    uint32_t img = 0xffffffffu;

    SECTION("release without flips or cursor: nothing is written");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_release(&g, true) && nlog == 0);

    SECTION("before a kexec: the firmware's surface, cursor off, no GTT entry of ours, then silence");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, IGD_F_CURSOR) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
    CHECK(igd_cursor_set(&g, &img, 1, 1, 0, 0));
    igd_cursor_move(&g, 5, 5);
    CHECK(igd_try_present(&g, frame, 7680, NULL, 0));
    mock_sleep(32);
    CHECK(reg[IGD_PLANE_SURFLIVE(0) / 4] != 0);
    uint32_t top = g.ggtt_top, from = g.flip_from, n = g.flip_entries;
    CHECK(igd_release(&g, true));
    CHECK(reg[IGD_PLANE_SURFLIVE(0) / 4] == 0 && reg[IGD_CUR_CTL(0) / 4] == 0 && reg[IGD_CUR_BASE(0) / 4] == 0);
    CHECK(reg[IGD_CUR_BUF_CFG(0) / 4] == 0 && reg[IGD_CUR_WM0(0) / 4] == 0);
    CHECK(none_left(&g, from, n) && none_left(&g, ENTRY(top), ENTRY(APERTURE - top)));
    nlog = 0;
    igd_present(&g, frame, 7680, NULL, 0);
    CHECK(igd_try_present(&g, frame, 7680, NULL, 0) && !igd_draw_begin(&g, NULL));
    igd_draw_end(&g);
    igd_cursor_move(&g, 9, 9);
    CHECK(!igd_cursor_set(&g, &img, 1, 1, 0, 0) && igd_release(&g, true) && nlog == 0);
    CHECK(igd_flip_start(&g) == IGD_FLIP_E_STATE);

    SECTION("for a fault: the firmware's surface, mappings kept, flips off, drawing may go on");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
    CHECK(igd_try_present(&g, frame, 7680, NULL, 0));
    mock_sleep(32);
    from = g.flip_from;
    CHECK(igd_release(&g, false) && !g.flip && reg[IGD_PLANE_SURFLIVE(0) / 4] == 0 && pte[from]);
    CHECK(igd_buffer_age(&g) == 0);                     /* the desktop is to be drawn whole */
    nlog = 0;
    CHECK(igd_try_present(&g, frame, 7680, NULL, 0) && nlog == 0);

    SECTION("a final release after the flips were switched off clears the mappings too");
    CHECK(igd_release(&g, true) && none_left(&g, from, n));

    SECTION("no vertical blank: bounded, reported, and the entries stay");
    firmware(0, 1920, 1080, 0);
    CHECK(igd_attach(&g, &host, 0) == IGD_OK && igd_flip_start(&g) == IGD_FLIP_OK);
    from = g.flip_from;
    vblank_every_ms = 0;
    slept_ms = 0;
    CHECK(!igd_release(&g, true) && slept_ms == 100 && pte[from]);
}

static void test_refresh(void)
{
    struct igd g;
    SECTION("the refresh rate is timed by the frame counter");
    firmware(0, 1920, 1080, 0);
    vblank_every_ms = 16;
    CHECK(igd_attach(&g, &host, 0) == IGD_OK);
    slept_ms = 0;
    CHECK(igd_refresh_mhz(&g) == 62500 && slept_ms < (int)IGD_REFRESH_MS + 3 * 16);
    vblank_every_ms = 7;
    CHECK(igd_refresh_mhz(&g) == 142857);

    SECTION("no frame counter, or a rate no screen has: unknown");
    vblank_every_ms = 0;
    slept_ms = 0;
    CHECK(igd_refresh_mhz(&g) == 0 && slept_ms <= 50);
    vblank_every_ms = 50;
    CHECK(igd_refresh_mhz(&g) == 0);
    vblank_every_ms = 16;
}

int main(void)
{
    aperture = malloc(APERTURE);
    test_match();
    test_inherit();
    test_refuse();
    test_ggtt();
    test_present();
    test_cursor();
    test_irq();
    test_irq_safety();
    test_floor();
    test_release();
    test_refresh();
    free(aperture);
    return test_end("igd_test");
}
