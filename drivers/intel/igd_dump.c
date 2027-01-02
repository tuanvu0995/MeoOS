/* A read-only look at the Intel GPU as the firmware left it, for the first runs on a real machine
 * (docs/graphics/intel-gpu-design.md, "Register dump"). A build with IGD_DUMP=1 contains this file in place of the
 * driver (igd.c, igd_c3os.c): its intel_igd_open() starts the dump and takes over nothing.
 *
 * It looks at any Intel GPU at 00:02.0. Of one the driver does not list it reads less, by family (kind_of()), and
 * registers only when the firmware's screen is on it.
 *
 * The rules of this file:
 *   - Nothing is written: no register, no GTT entry, no PCI configuration register. So no pci_enable(), no
 *     pci_bar() (sizing a BAR writes it) and no forcewake, which rules out the render engine's registers.
 *     The functions that write are poisoned below, tests/host/check-dump.sh checks the object file and
 *     tests/host/dump_test.c runs it against read-only memory.
 *   - A register is read only when the power well that holds it says it is on. The wells of a chip that is not
 *     listed are not known: of it only pipe A is read, which the firmware's screen keeps powered.
 *   - Every read is announced in the kernel log first, followed by a pause long enough for the log to be
 *     saved: if the machine hangs, the last "read" line names the registers.
 *
 * An earlier form has run on a UHD 730; the reading of chips that are not listed has not run on hardware. */
#include "intel_gpu.h"
#include "kernel.h"
#include "arch.h"
#include "hal.h"
#include "pci.h"
#include "iommu.h"
#include "bootfb.h"
#include "igd.h"
#include "igd_regs.h"
#include "igd_dump_regs.h"
#include "igd_gen8_regs.h"

/* Nothing below may write to the machine: using one of these names is a compile error */
#pragma GCC poison mmio_write8 mmio_write16 mmio_write32 outb outw outl
#pragma GCC poison pci_cfg_w8 pci_cfg_w16 pci_cfg_w32 pci_enable pci_bar pci_map_bar pci_irq_request dma_alloc

/* Before the first read, so that the boot can finish and the log file be found */
#ifndef IGD_DUMP_START_MS
#define IGD_DUMP_START_MS 5000
#endif
/* After each announcement. The log is saved about once a second. */
#ifndef IGD_DUMP_STEP_MS
#define IGD_DUMP_STEP_MS 1500
#endif

#define say(...)        kprintf("[igd-dump] " __VA_ARGS__)
#define COUNT(a)        (sizeof(a) / sizeof((a)[0]))
#define GTT_MAX_PAGES   16384u          /* 64 MB of framebuffer: more than any firmware mode */

struct reg { const char *name; uint32_t off; };

static uintptr_t mmio;
static unsigned steps, skipped;

static uint32_t rd(uint32_t off) { return mmio_read32(mmio + off); }

/* Say what is about to be read, then wait */
#define announce(fmt, ...)  do { say("step %u: read " fmt "\n", ++steps, ##__VA_ARGS__); task_sleep(IGD_DUMP_STEP_MS); } while (0)

static void skip(const char *what, const char *why)
{
    skipped++;
    say("skipped %s: %s\n", what, why);
}

/* One step: announce, then read each register, shifted by 'at' (pipe, transcoder or plane) */
static void group(const char *what, const struct reg *r, unsigned n, uint32_t at)
{
    announce("%s (0x%x..0x%x)", what, r[0].off + at, r[n - 1].off + at);
    for (unsigned i = 0; i < n; i++) say("  %s [0x%05x] = 0x%08x\n", r[i].name, r[i].off + at, rd(r[i].off + at));
}

/* ---- PCI ---- */

struct bars { uint64_t bar0, bar2; };

/* Configuration reads only. False: the registers must not be touched. */
static bool dump_pci(const struct pci_dev *d, struct bars *b)
{
    announce("PCI configuration of 00:02.0");
    uint32_t cmd = pci_cfg_r32(d, IGD_PCI_COMMAND);
    uint32_t lo0 = pci_cfg_r32(d, IGD_PCI_BAR0), hi0 = pci_cfg_r32(d, IGD_PCI_BAR0 + 4);
    uint32_t lo2 = pci_cfg_r32(d, IGD_PCI_BAR2), hi2 = pci_cfg_r32(d, IGD_PCI_BAR2 + 4);
    say("  id %04x:%04x revision %02x class %02x%02x\n", d->vendor, d->device, d->revision, d->class, d->subclass);
    say("  command/status 0x%08x: memory space %s, bus master %s\n", cmd,
        cmd & IGD_PCI_CMD_MEMORY ? "on" : "OFF", cmd & IGD_PCI_CMD_MASTER ? "on" : "off");
    b->bar0 = ((uint64_t)hi0 << 32) | (lo0 & ~15u);
    b->bar2 = ((uint64_t)hi2 << 32) | (lo2 & ~15u);
    say("  BAR0 0x%08x%08x (registers and GTT at 0x%llx)\n", hi0, lo0, (unsigned long long)b->bar0);
    say("  BAR2 0x%08x%08x (aperture at 0x%llx)\n", hi2, lo2, (unsigned long long)b->bar2);
    say("  GGC 0x%04x, stolen memory base 0x%08x%08x, interrupt line %u\n", pci_cfg_r16(d, IGD_PCI_GGC),
        pci_cfg_r32(d, IGD_PCI_BDSM + 4), pci_cfg_r32(d, IGD_PCI_BDSM), pci_cfg_r8(d, IGD_PCI_IRQ_LINE));

    unsigned pm = pci_find_cap(d, IGD_PCI_CAP_PM, 0);
    unsigned power = pm ? pci_cfg_r16(d, pm + 4) & 3 : 0;
    say("  PCI power state D%u%s\n", power, pm ? "" : " (no power management capability)");
    if (power) { skip("all registers", "the device is not in D0"); return false; }
    if (!(cmd & IGD_PCI_CMD_MEMORY)) { skip("all registers", "memory space is off"); return false; }
    if ((lo0 & 1) || !b->bar0) { skip("all registers", "BAR0 is not an assigned memory BAR"); return false; }
    return true;
}

/* ---- per pipe ---- */

static const struct reg trans_regs[] = {
    { "TRANS_CONF", 0x70008 }, { "PIPE_SRC", 0x6001C },
};
static const struct reg timing_regs[] = {
    { "TRANS_HTOTAL", IGD_TRANS_HTOTAL }, { "TRANS_HBLANK", IGD_TRANS_HBLANK }, { "TRANS_HSYNC", IGD_TRANS_HSYNC },
    { "TRANS_VTOTAL", IGD_TRANS_VTOTAL }, { "TRANS_VBLANK", IGD_TRANS_VBLANK }, { "TRANS_VSYNC", IGD_TRANS_VSYNC },
    { "TRANS_DDI_FUNC_CTL", IGD_TRANS_DDI_FUNC_CTL },
};
static const struct reg pipe_regs[] = {
    { "PIPE_SCANLINE", 0x70000 }, { "PIPE_FRMCNT", 0x70040 },
};
static const struct reg scaler_regs[] = {
    { "PS_CTRL_1", 0x68180 }, { "PS_CTRL_2", 0x68280 },
};
static const struct reg plane_regs[] = {             /* of plane 1 */
    { "PLANE_CTL", 0x70180 }, { "PLANE_STRIDE", 0x70188 }, { "PLANE_POS", 0x7018C }, { "PLANE_SIZE", 0x70190 },
    { "PLANE_SURF", 0x7019C }, { "PLANE_OFFSET", 0x701A4 }, { "PLANE_SURFLIVE", 0x701AC },
    { "PLANE_WM0", IGD_PLANE_WM0 }, { "PLANE_BUF_CFG", 0x7027C },
};
static const struct reg cursor_regs[] = {
    { "CUR_CTL", 0x70080 }, { "CUR_BASE", 0x70084 }, { "CUR_POS", 0x70088 }, { "CUR_WM0", 0x70140 },
    { "CUR_BUF_CFG", 0x7017C },
};

static void dump_pipe(int p)
{
    uint32_t at = (uint32_t)p * 0x1000;
    say("pipe %c\n", 'A' + p);
    group("transcoder", trans_regs, COUNT(trans_regs), at);
    group("transcoder timings and port", timing_regs, COUNT(timing_regs), at);
    group("pipe counters", pipe_regs, COUNT(pipe_regs), at);
    group("pipe scalers", scaler_regs, COUNT(scaler_regs), (uint32_t)p * 0x800);

    announce("plane controls (0x%x + n * 0x100)", IGD_PLANE_CTL(p));
    uint32_t ctl[IGD_NUM_PLANES];
    for (int n = 0; n < IGD_NUM_PLANES; n++) {
        ctl[n] = rd(IGD_PLANE_CTL_N(p, n));
        say("  plane %d PLANE_CTL [0x%05x] = 0x%08x %s\n", n + 1, IGD_PLANE_CTL_N(p, n), ctl[n],
            ctl[n] & IGD_PLANE_ENABLE ? "enabled" : "off");
    }
    for (int n = 0; n < IGD_NUM_PLANES; n++)
        if (ctl[n] & IGD_PLANE_ENABLE) group("enabled plane", plane_regs, COUNT(plane_regs), at + (uint32_t)n * 0x100);
    group("cursor", cursor_regs, COUNT(cursor_regs), at);

    const struct reg irq[] = {
        { "DE_PIPE_ISR", IGD_DE_PIPE_ISR(0) }, { "DE_PIPE_IMR", IGD_DE_PIPE_IMR(0) },
        { "DE_PIPE_IIR", IGD_DE_PIPE_IIR(0) }, { "DE_PIPE_IER", IGD_DE_PIPE_IER(0) },
    };
    group("pipe interrupts", irq, COUNT(irq), (uint32_t)p * 0x10);
}

/* ---- the firmware's surface in the global GTT ---- */

static uint64_t gtt_entry(uint32_t page)
{
    uint32_t at = IGD_GGTT_OFFSET + page * 8;
    uint32_t lo = rd(at);
    return lo | (uint64_t)rd(at + 4) << 32;
}

static void dump_entries(uint32_t surf, uint64_t bytes, const struct bars *b, uint32_t table_pages,
                         const struct boot_fb *fb);

static void dump_surface(int p, const struct bars *b, uint32_t table_pages, const struct boot_fb *fb)
{
    announce("pipe %c plane 1 surface geometry (0x%x)", 'A' + p, IGD_PLANE_SURF(p));
    uint32_t ctl = rd(IGD_PLANE_CTL(p));
    if (!(ctl & IGD_PLANE_ENABLE)) return;
    uint32_t surf = rd(IGD_PLANE_SURF(p)) & ~(IGD_PAGE - 1), src = rd(IGD_PIPE_SRC(p));
    uint32_t stride = (rd(IGD_PLANE_STRIDE(p)) & IGD_PLANE_STRIDE_MASK) * 64;   /* linear planes only */
    int width = (int)(src >> 16 & 0x1fff) + 1, height = (int)(src & 0x1fff) + 1;
    bool linear = !(ctl & IGD_PLANE_TILE_MASK);
    uint64_t bytes = linear ? (uint64_t)stride * height : fb ? (uint64_t)fb->pitch * fb->height : 0;
    say("  surface at GTT 0x%08x, %dx%d, stride %u%s\n", surf, width, height, stride, linear ? "" : " (tiled: unit unknown)");
    if (fb) say("  boot framebuffer: %ux%u, pitch %u: %s\n", fb->width, fb->height, fb->pitch,
                (int)fb->width == width && (int)fb->height == height && fb->pitch == stride ? "same geometry" : "DIFFERENT geometry");
    dump_entries(surf, bytes, b, table_pages, fb);
}

/* The global GTT entries under a surface of 'bytes' at 'surf', and what follows it */
static void dump_entries(uint32_t surf, uint64_t bytes, const struct bars *b, uint32_t table_pages,
                         const struct boot_fb *fb)
{
    uint32_t first = surf / IGD_PAGE, pages = (uint32_t)((bytes + IGD_PAGE - 1) / IGD_PAGE);
    if (!pages) { skip("GTT entries", "the size of the surface is unknown"); return; }
    if (pages > GTT_MAX_PAGES) pages = GTT_MAX_PAGES;
    if (first >= table_pages || pages > table_pages - first) { skip("GTT entries", "the surface lies outside the GTT"); return; }

    announce("GTT entries %u..%u (BAR0 + 0x%x)", first, first + pages - 1, IGD_GGTT_OFFSET + first * 8);
    uint64_t head = gtt_entry(first);
    uint32_t present = 0, run = 0;
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t e = gtt_entry(first + i);
        if (e & IGD_PTE_PRESENT) present++;
        if (run == i && (e & IGD_PTE_PRESENT) && (e & IGD_PTE_ADDR_MASK) == (head & IGD_PTE_ADDR_MASK) + (uint64_t)i * IGD_PAGE) run++;
        if (i < 4 || i >= pages - 2) say("  entry %u = 0x%016llx\n", first + i, (unsigned long long)e);
    }
    say("  %u of %u entries present; physically contiguous for the first %u\n", present, pages, run);

    uint64_t behind = head & IGD_PTE_ADDR_MASK;
    if (!fb) say("  no boot framebuffer to compare with\n");
    else if (fb->addr == b->bar2 + surf) say("  boot framebuffer 0x%llx = BAR2 + PLANE_SURF (aperture address)\n", (unsigned long long)fb->addr);
    else if (fb->addr == behind) say("  boot framebuffer 0x%llx = the memory behind PLANE_SURF\n", (unsigned long long)fb->addr);
    else say("  boot framebuffer 0x%llx MATCHES NEITHER BAR2 + PLANE_SURF (0x%llx) NOR the memory behind it (0x%llx)\n",
             (unsigned long long)fb->addr, (unsigned long long)(b->bar2 + surf), (unsigned long long)behind);

    /* The driver puts its own buffers above the firmware's: what is mapped there now? */
    uint32_t after = first + pages;
    if (table_pages - after >= 4) {
        announce("the 4 GTT entries after the surface");
        for (uint32_t i = 0; i < 4; i++) say("  entry %u = 0x%016llx\n", after + i, (unsigned long long)gtt_entry(after + i));
    }
}

/* ---- the whole dump ---- */

static uint32_t table_entries(uint16_t ggc)         /* of the global GTT, from the 5th generation on */
{
    unsigned ggms = (ggc >> IGD_GGC_GGMS_SHIFT) & IGD_GGC_GGMS_MASK;
    return ggms ? ((1u << 20) << ggms) / 8 : 0;     /* 8-byte entries */
}

/* What a chip allows to be read. LISTED: the Gen12 chips of IGD_DEVICE_IDS. GEN8: Broadwell, every 0x16xx id,
 * read as dump_gen8() knows it. NEWER: from the 5th generation on, with registers and a global GTT of 8-byte
 * entries in 16 MB, and the display where it is here. OLDER: 2nd to 4th generation and Ironlake, 4 MB, another
 * table. NO_DISPLAY: Atoms whose display registers lie elsewhere, and chips from before them: nothing but PCI
 * configuration. A device id of no family named here is taken for NEWER. */
enum kind { LISTED, NEWER, OLDER, NO_DISPLAY, GEN8 };

static enum kind kind_of(const struct pci_dev *d)
{
    static const uint8_t older[] = { 0x00, 0x01, 0x04, 0x0A, 0x0C, 0x0D };
    static const uint8_t none[] = { 0x08, 0x0B, 0x0F, 0x11, 0x22, 0x25, 0x27, 0x29, 0x2A, 0x2E, 0x35, 0x41, 0x71,
                                    0x81, 0xA0 };
    if (igd_match(d->vendor, d->device)) return LISTED;
    if (IGD8_FAMILY(d->device)) return GEN8;
    for (unsigned i = 0; i < COUNT(older); i++) if (d->device >> 8 == older[i]) return OLDER;
    for (unsigned i = 0; i < COUNT(none); i++) if (d->device >> 8 == none[i]) return NO_DISPLAY;
    return NEWER;
}

static const struct reg older_plane_regs[] = {
    { "PLANE_CTL", 0x70180 }, { "PLANE_STRIDE", 0x70188 }, { "PLANE_SURF", 0x7019C }, { "PLANE_OFFSET", 0x701A4 },
    { "PLANE_SURFLIVE", 0x701AC },
};

/* A chip the driver does not list: pipe A, its first plane and cursor, as raw values */
static void dump_unlisted(const struct pci_dev *d, enum kind kind, const struct bars *b, const struct boot_fb *fb)
{
    if (kind == NEWER) {
        announce("power wells (0x%x, 0x%x)", IGD_PWR_WELL_CTL1, IGD_PWR_WELL_CTL2);
        uint32_t bios = rd(IGD_PWR_WELL_CTL1), drv = rd(IGD_PWR_WELL_CTL2);
        say("  PWR_WELL_CTL1 = 0x%08x, PWR_WELL_CTL2 = 0x%08x\n", bios, drv);
        if (bios == 0xffffffffu || drv == 0xffffffffu) { skip("all other registers", "the device reads as all ones"); return; }
    }
    say("pipe A\n");
    group("transcoder", trans_regs, COUNT(trans_regs), 0);
    group("transcoder timings and port", timing_regs, COUNT(timing_regs), 0);
    group("pipe counters", pipe_regs, COUNT(pipe_regs), 0);
    if (kind == NEWER) group("plane 1", plane_regs, COUNT(plane_regs), 0);
    else group("plane 1", older_plane_regs, COUNT(older_plane_regs), 0);
    group("cursor", cursor_regs, 3, 0);             /* control, base, position */
    if (kind != NEWER) { skip("GTT entries", "the global GTT of this family is laid out differently"); return; }
    /* the size from the boot framebuffer: the unit of the stride differs between families */
    announce("pipe A plane 1 surface (0x%x)", IGD_PLANE_SURF(0));
    uint32_t surf = rd(IGD_PLANE_SURF(0)) & ~(IGD_PAGE - 1);
    say("  surface at GTT 0x%08x\n", surf);
    dump_entries(surf, (uint64_t)fb->pitch * fb->height, b, table_entries(pci_cfg_r16(d, IGD_PCI_GGC)), fb);
}

/* ---- Gen8 (Broadwell) ---- */

#define GEN8_PIPES      3

static const struct reg gen8_trans_regs[] = {         /* of a transcoder, from its base */
    { "HTOTAL", IGD8_HTOTAL }, { "HBLANK", IGD8_HBLANK }, { "HSYNC", IGD8_HSYNC },
    { "VTOTAL", IGD8_VTOTAL }, { "VBLANK", IGD8_VBLANK }, { "VSYNC", IGD8_VSYNC },
    { "TRANS_DDI_FUNC_CTL", IGD8_DDI_FUNC_CTL }, { "PIPECONF", IGD8_CONF },
};
static const struct reg gen8_pipe_regs[] = {          /* of pipe A, shifted by p * 0x1000 */
    { "PIPESRC", 0x6001C }, { "PIPEDSL", 0x70000 }, { "PIPE_FRMCOUNT", 0x70040 },
};
static const struct reg gen8_plane_regs[] = {         /* primary plane of pipe A, shifted by p * 0x1000 */
    { "DSPCNTR", IGD8_DSPCNTR(0) }, { "DSPLINOFF", IGD8_DSPLINOFF(0) }, { "DSPSTRIDE", IGD8_DSPSTRIDE(0) },
    { "DSPSURF", IGD8_DSPSURF(0) }, { "DSPTILEOFF", IGD8_DSPOFFSET(0) }, { "DSPSURFLIVE", IGD8_DSPSURFLIVE(0) },
    { "SPRCTL", IGD8_SPRCTL(0) }, { "SPRSURF", IGD8_SPRSURF(0) },
};
static const struct reg gen8_cursor_regs[] = {
    { "CURCNTR", 0x70080 }, { "CURBASE", 0x70084 }, { "CURPOS", 0x70088 },
};

/* Broadwell, listed by the intel_gen8 module or not: wells, fuses, interrupts, the eDP transcoder, each powered pipe
 * and the global GTT entries under its primary plane. The GT's fuse registers may read 0 while the GT sleeps: the
 * dump takes no forcewake, since that is a write. */
static void dump_gen8(const struct bars *b, uint16_t ggc, const struct boot_fb *fb)
{
    announce("power wells (0x%x, 0x%x)", IGD8_PWR_WELL_BIOS, IGD8_PWR_WELL_DRIVER);
    uint32_t bios = rd(IGD8_PWR_WELL_BIOS), drv = rd(IGD8_PWR_WELL_DRIVER);
    say("  PWR_WELL_BIOS = 0x%08x, PWR_WELL_DRIVER = 0x%08x\n", bios, drv);
    if (bios == 0xffffffffu || drv == 0xffffffffu) { skip("all other registers", "the device reads as all ones"); return; }

    static const struct reg fuses[] = {
        { "FUSE2", IGD8_FUSE2 }, { "EU_DISABLE0", IGD8_EU_DISABLE(0) }, { "EU_DISABLE1", IGD8_EU_DISABLE(1) },
        { "EU_DISABLE2", IGD8_EU_DISABLE(2) },
    };
    group("GT fuses", fuses, COUNT(fuses), 0);
    static const struct reg irq[] = {
        { "MASTER_IRQ", IGD8_MASTER_IRQ },
        { "DE_PORT_ISR", IGD8_DE_PORT_IRQ }, { "DE_PORT_IMR", IGD8_DE_PORT_IRQ + 4 },
        { "DE_PORT_IIR", IGD8_DE_PORT_IRQ + 8 }, { "DE_PORT_IER", IGD8_DE_PORT_IRQ + 12 },
        { "DE_MISC_ISR", IGD8_DE_MISC_IRQ }, { "DE_MISC_IMR", IGD8_DE_MISC_IRQ + 4 },
        { "DE_MISC_IIR", IGD8_DE_MISC_IRQ + 8 }, { "DE_MISC_IER", IGD8_DE_MISC_IRQ + 12 },
    };
    group("interrupt control", irq, COUNT(irq), 0);
    static const struct reg wm[] = {
        { "WM0_PIPE_A", IGD8_WM0_PIPE(0) }, { "WM0_PIPE_B", IGD8_WM0_PIPE(1) }, { "WM0_PIPE_C", IGD8_WM0_PIPE(2) },
        { "WM1_LP", IGD8_WM_LP(1) }, { "WM2_LP", IGD8_WM_LP(2) }, { "WM3_LP", IGD8_WM_LP(3) },
    };
    group("watermarks", wm, COUNT(wm), 0);
    static const struct reg backlight[] = {
        { "BLC_PWM_CPU_CTL2", IGD8_BLC_PWM_CPU_CTL2 }, { "BLC_PWM_CPU_CTL", IGD8_BLC_PWM_CPU_CTL },
        { "BLC_PWM_PCH_CTL1", IGD8_BLC_PWM_PCH_CTL1 }, { "BLC_PWM_PCH_CTL2", IGD8_BLC_PWM_PCH_CTL2 },
    };
    group("backlight", backlight, COUNT(backlight), 0);

    group("eDP transcoder", gen8_trans_regs, COUNT(gen8_trans_regs), IGD8_TRANS_EDP);
    int edp = igd8_edp_pipe(rd(IGD8_TRANS_EDP + IGD8_DDI_FUNC_CTL));
    if (edp < 0) say("  the eDP transcoder is off\n");
    else say("  the eDP transcoder takes its picture from pipe %c\n", 'A' + edp);

    bool well = (bios | drv) & IGD8_PWR_WELL_STATE, on[GEN8_PIPES];
    uint32_t table_pages = table_entries(ggc);
    for (int p = 0; p < GEN8_PIPES; p++) {
        on[p] = !p || well;                                     /* pipe A is always powered */
        say("pipe %c: %s\n", 'A' + p, on[p] ? "powered" : "its power well is off");
        if (!on[p]) { skipped++; continue; }
        uint32_t at = (uint32_t)p * 0x1000;
        if (p != edp && well) group("transcoder", gen8_trans_regs, COUNT(gen8_trans_regs), IGD8_TRANS(p));
        else if (p != edp) skip("transcoder A", "its power well is off");
        group("pipe", gen8_pipe_regs, COUNT(gen8_pipe_regs), at);
        group("planes", gen8_plane_regs, COUNT(gen8_plane_regs), at);
        group("cursor", gen8_cursor_regs, COUNT(gen8_cursor_regs), at);
        static const struct reg fitter[] = { { "PF_CTL", IGD8_PF_CTL(0) } };
        group("panel fitter", fitter, 1, (uint32_t)p * 0x800);
    }
    for (int p = 0; p < GEN8_PIPES; p++) {
        if (!on[p]) continue;
        announce("pipe %c primary surface geometry (0x%x)", 'A' + p, IGD8_DSPSURF(p));
        uint32_t ctl = rd(IGD8_DSPCNTR(p));
        if (!(ctl & IGD8_PLANE_ENABLE)) { say("  the primary plane is off\n"); continue; }
        uint32_t surf = rd(IGD8_DSPSURF(p)) & ~(IGD_PAGE - 1), src = rd(IGD_PIPE_SRC(p));
        uint32_t stride = rd(IGD8_DSPSTRIDE(p)) & IGD8_STRIDE_MASK;    /* bytes */
        int width = (int)(src >> 16 & 0x1fff) + 1, height = (int)(src & 0x1fff) + 1;
        uint64_t bytes = igd8_plane_bytes(ctl, (uint32_t)height, stride);
        say("  surface at GTT 0x%08x, %dx%d, stride %u%s\n", surf, width, height, stride,
            ctl & IGD8_PLANE_TILED ? " (X-tiled)" : "");
        if (fb) say("  boot framebuffer: %ux%u, pitch %u: %s\n", fb->width, fb->height, fb->pitch,
                    (int)fb->width == width && (int)fb->height == height && fb->pitch == stride ? "same geometry" : "DIFFERENT geometry");
        dump_entries(surf, bytes, b, table_pages, fb);
    }
}

static void dump_registers(const struct bars *b, uint16_t ggc, const struct boot_fb *fb)
{
    announce("power wells (0x%x, 0x%x)", IGD_PWR_WELL_CTL1, IGD_PWR_WELL_CTL2);
    uint32_t bios = rd(IGD_PWR_WELL_CTL1), drv = rd(IGD_PWR_WELL_CTL2);
    say("  PWR_WELL_CTL1 = 0x%08x, PWR_WELL_CTL2 = 0x%08x\n", bios, drv);
    if (bios == 0xffffffffu || drv == 0xffffffffu) { skip("all other registers", "the device reads as all ones"); return; }

    static const struct reg global[] = {
        { "FUSE_STATUS", IGD_FUSE_STATUS }, { "DC_STATE_EN", IGD_DC_STATE_EN },
        { "DBUF_CTL_S1", IGD_DBUF_CTL_S1 }, { "DBUF_CTL_S2", IGD_DBUF_CTL_S2 },
    };
    for (unsigned i = 0; i < COUNT(global); i++) group(global[i].name, &global[i], 1, 0);

    static const struct reg irq[] = {
        { "GFX_MSTR_IRQ", IGD_GFX_MSTR_IRQ }, { "DISPLAY_INT_CTL", IGD_DISPLAY_INT_CTL },
        { "DE_PORT_ISR", IGD_DE_PORT_ISR }, { "DE_PORT_IMR", IGD_DE_PORT_ISR + 4 },
        { "DE_PORT_IIR", IGD_DE_PORT_ISR + 8 }, { "DE_PORT_IER", IGD_DE_PORT_ISR + 12 },
        { "DE_MISC_ISR", IGD_DE_MISC_ISR }, { "DE_MISC_IMR", IGD_DE_MISC_ISR + 4 },
        { "DE_MISC_IIR", IGD_DE_MISC_ISR + 8 }, { "DE_MISC_IER", IGD_DE_MISC_ISR + 12 },
    };
    group("interrupt control", irq, COUNT(irq), 0);

    static const unsigned well[IGD_NUM_PIPES] = { IGD_PW_INDEX_PIPE_A, IGD_PW_INDEX_PIPE_B, IGD_PW_INDEX_PIPE_C };
    bool on[IGD_NUM_PIPES];
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        on[p] = (bios | drv) & IGD_PWR_WELL_STATE(well[p]);
        say("power well of pipe %c: %s\n", 'A' + p, on[p] ? "on" : "off");
        if (on[p]) dump_pipe(p);
        else skip(p == 0 ? "pipe A" : p == 1 ? "pipe B" : "pipe C", "its power well is off");
    }

    uint32_t table_pages = table_entries(ggc);
    for (int p = 0; p < IGD_NUM_PIPES; p++)
        if (on[p]) dump_surface(p, b, table_pages, fb);
}

static void dump(const struct pci_dev *d)
{
    const struct boot_fb *fb = platform_boot_fb();
    if (fb && fb->addr)
        say("boot framebuffer: 0x%llx, %ux%u, pitch %u, %u bpp, owner %s%02x:%02x.%u\n", (unsigned long long)fb->addr,
            fb->width, fb->height, fb->pitch, fb->bpp, fb->owner_valid ? "" : "not named, ",
            fb->owner_bus, fb->owner_devfn >> 3, fb->owner_devfn & 7);
    else { fb = NULL; say("boot framebuffer: none\n"); }

    /* The driver starts only if this is "off". The platform may read a remapping unit's registers for it. */
    announce("DMA remapping state of 00:02.0 (platform)");
    enum iommu_state iommu = iommu_translation(0, d->bus, d->devfn);
    say("  DMA remapping (VT-d) for 00:02.0: %s\n",
        iommu == IOMMU_OFF ? "off" : iommu == IOMMU_ON ? "on" : "unknown");

    struct bars b;
    if (!dump_pci(d, &b)) return;
    enum kind kind = kind_of(d);
    if (kind != LISTED) {
        static const char *const family[] = { "", "5th generation or newer", "2nd to 4th generation", "older or Atom" };
        if (kind == GEN8)
            say("Gen8 (Broadwell): %s\n", igd8_match(d->vendor, d->device) ? "listed by the module intel_gen8"
                                                                            : "read as Gen8; no driver lists it");
        else say("the driver does not list this chip (%s)\n", family[kind]);
        if (kind == NO_DISPLAY) { skip("all registers", "where this family's display is, is not known here"); return; }
        if (!fb || !fb->owner_valid || fb->owner_bus != d->bus || fb->owner_devfn != d->devfn) {
            skip("all registers", "the firmware's screen is not known to be on this GPU: its pipes may be off");
            return;
        }
        if ((kind == NEWER || kind == GEN8) && (b.bar0 & (IGD_MMIO_SIZE - 1))) {
            skip("all registers", "BAR0 is not aligned as a 16 MB BAR is");
            return;
        }
    }
    void *map = arch_map_io(b.bar0, kind == OLDER ? IGD_MMIO_SIZE_OLDER : IGD_MMIO_SIZE, IO_UNCACHED);
    if (!map) { skip("all registers", "BAR0 cannot be mapped"); return; }
    mmio = (uintptr_t)map;
    if (kind == LISTED) dump_registers(&b, pci_cfg_r16(d, IGD_PCI_GGC), fb);
    else if (kind == GEN8) dump_gen8(&b, pci_cfg_r16(d, IGD_PCI_GGC), fb);
    else dump_unlisted(d, kind, &b, fb);
}

static void dump_task(void *arg)
{
    const struct pci_dev *d = arg;
    task_sleep(IGD_DUMP_START_MS);
    say("start: read-only dump of %04x:%04x, %u ms per step\n", d->vendor, d->device, IGD_DUMP_STEP_MS);
    steps = skipped = 0;
    dump(d);
    say("done: %u steps, %u parts skipped; nothing was written\n", steps, skipped);
}

/* The display layer's native backend in a dump build (include/display.h): it always declines, so the firmware's
 * screen stays in use. The first call starts the dump. */
const struct display *intel_igd_open(void)
{
    static bool started;
    const struct pci_dev *d = pci_at(0, 2, 0);
    if (started || !d || d->class != 0x03) return NULL;
    if (d->vendor != IGD_PCI_VENDOR) {                          /* another vendor's device is left alone */
        say("00:02.0 is %04x:%04x, not an Intel GPU: nothing read\n", d->vendor, d->device);
        return NULL;
    }
    started = true;
    if (task_create("igddump", dump_task, (void *)d, 8192, 2, NULL) < 0) say("cannot create the task\n");
    return NULL;
}
