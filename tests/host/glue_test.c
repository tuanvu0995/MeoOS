/* Host test of the kernel glue: drivers/intel/igd_c3os.c and drivers/video/bootfb.c, the real files, behind
 * display_open(), against a mock machine in which a physical address is never a usable pointer.
 *
 * A physical address is not a pointer: on x86-64 device memory above 4 GB is reached through a mapped window
 * already, and with the higher-half kernel (branch amd64) nothing is identity mapped any more. ARM64 runs
 * identity mapped, which hides mistakes. The rule the glue must keep: a device is given physical addresses
 * only (virt_to_phys of screen_alloc), and the CPU reaches device memory only through the pointer that pci_map_bar() or
 * arch_map_io() returned. Here every physical address
 * lies far above anything the test process has mapped, so using one as a pointer crashes, and the pointers
 * the mock hands out are ordinary heap memory, so handing one to the device shows up in the GTT entries.
 *
 * Built twice (tests/host/Makefile): with the driver's bring-up switches off, as shipped, and with page
 * flips and the hardware cursor on (GLUE_FULL); a third build (GLUE_NO_HOOK) is a platform without
 * iommu_translation(). The register file is plain memory: the mock moves the frame
 * counter and completes flips whenever the driver sleeps. */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "pci.h"
#include "iommu.h"
#include "bootfb.h"
#include "display.h"
#include "page.h"
#include "ksync.h"
#include "igd_regs.h"
#include "intel_gpu.h"
#include "engine_regs.h"
#include "test.h"

/* ---- the mock machine ---- */

#define MMIO_PHYS   0x6000000000ull             /* BAR0, 16 MB */
#define MMIO_SIZE   (16u << 20)
#define AP_PHYS     0x4000000000ull             /* BAR2, 64 MB */
#define AP_SIZE     (64u << 20)
#define VGA_PHYS    0x80000000ull               /* another adapter's framebuffer */
#define POOL_PHYS   0x7000000000ull             /* where the page pool lies */
#define W 1024
#define H 768
#define PITCH (W * 4)

static uint8_t *mmio, *aperture, *vga;
static uint32_t *reg;                           /* mmio as 32-bit registers */
static uint64_t *pte;                           /* the global GTT inside BAR0 */

static char klog[4096];
void kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(klog);
    vsnprintf(klog + n, sizeof(klog) - n, fmt, ap);
    va_end(ap);
}

/* A sleeping driver lets time pass: a vertical blank per millisecond is plenty */
void task_sleep(uint32_t ms)
{
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        reg[IGD_PIPE_FRMCNT(p) / 4] += ms;
        reg[IGD_PLANE_SURFLIVE(p) / 4] = reg[IGD_PLANE_SURF(p) / 4];
    }
}
/* A forcewake domain answers during a busy wait: the request registers are masked (mask in the upper half) */
void platform_delay_us(uint32_t us)
{
    static const uint32_t req[] = { EL_FW_REQ_GT, EL_FW_REQ_RENDER, EL_FW_REQ_VDBOX, EL_FW_REQ_VEBOX };
    static const uint32_t ack[] = { EL_FW_ACK_GT, EL_FW_ACK_RENDER, EL_FW_ACK_VDBOX, EL_FW_ACK_VEBOX };
    for (int i = 0; us < 1000 && i < 4; i++) reg[ack[i] / 4] = reg[req[i] / 4] & reg[req[i] / 4] >> 16;
    task_sleep(us / 1000);
}
/* include/mm.h: which pool pages left the cache */
static uint64_t flushed[8192];
static unsigned n_flushed;
void mm_flush_dcache(const void *page) { if (n_flushed < 8192) flushed[n_flushed++] = virt_to_phys(page); }
/* A platform with a boot console: every display the desktop gets goes through it */
static const struct display *gated_last;
const struct display *platform_screen_gate(const struct display *d) { gated_last = d; return d; }
uint64_t platform_time_us(void) { return 1; }
uint64_t platform_ram_top(void) { return 1ull << 32; }
/* The task that watches flips does not run here: a flip is seen by the next call that looks */
int task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty) { return 1; }
static int locked;
void rmutex_lock(struct rmutex *m) { locked++; }
void rmutex_unlock(struct rmutex *m) { locked--; }
void sem_init(sem_t *s, int count) { s->count = count; }
/* As the kernel's two: sem_wait_timeout() with 0 waits forever, sem_take() with 0 only looks */
bool sem_wait_timeout(sem_t *s, uint32_t ms)
{
    CHECK(ms || s->count > 0);                  /* nothing would end this wait */
    if (s->count <= 0) { task_sleep(ms); return false; }
    s->count--;
    return true;
}
bool sem_take(sem_t *s, uint32_t ms)
{
    if (ms) return sem_wait_timeout(s, ms);
    if (s->count <= 0) return false;
    s->count--;
    return true;
}
void sem_post(sem_t *s) { s->count++; }

/* arch_map_io: physical ranges that exist, and the memory that stands for them */
struct io_call { uint64_t phys; size_t size; int cache; };
static struct io_call io_calls[8];
static int n_io;
static bool map_fails;

void *arch_map_io(uint64_t phys, size_t size, int cache)
{
    if (n_io < 8) io_calls[n_io++] = (struct io_call){ phys, size, cache };
    if (map_fails) return NULL;
    if (phys >= MMIO_PHYS && phys + size <= MMIO_PHYS + MMIO_SIZE) return mmio + (phys - MMIO_PHYS);
    if (phys >= AP_PHYS && phys + size <= AP_PHYS + AP_SIZE) return aperture + (phys - AP_PHYS);
    if (phys >= VGA_PHYS && phys + size <= VGA_PHYS + (uint64_t)PITCH * H) return vga + (phys - VGA_PHYS);
    return NULL;
}

/* PCI: at most one device, 00:02.0 */
static struct pci_dev gpu_dev = { .bus = 0, .devfn = 2 << 3, .vendor = 0x8086, .device = 0x4C8B, .class = 0x03 };
static bool have_gpu;
static int n_enable;

const struct pci_dev *pci_at(unsigned bus, unsigned dev, unsigned fn)
{
    return have_gpu && bus == 0 && dev == 2 && fn == 0 ? &gpu_dev : NULL;
}
static uint16_t pci_command;
/* The render side, stood in for, and the stop hook the glue registers when it may not be trusted */
static bool render_stops = true;
static int render_asked;
static pci_stop_fn stop_hook;
bool intel_render_shutdown(void) { render_asked++; return render_stops; }
void intel_render_engines_lock(void) { }
void intel_render_engines_unlock(void) { }
void pci_set_stop(const struct pci_dev *d, pci_stop_fn stop) { CHECK(d == &gpu_dev); stop_hook = stop; }
static uint8_t *mmio_before;
uint16_t pci_cfg_r16(const struct pci_dev *d, unsigned off)
{
    return off == IGD_PCI_GGC ? 3 << 6 : off == IGD_PCI_COMMAND ? pci_command : 0xffff;
}
void pci_cfg_w16(const struct pci_dev *d, unsigned off, uint16_t v) { if (off == IGD_PCI_COMMAND) pci_command = v; }
void pci_enable(const struct pci_dev *d) { abort(); }      /* would be switched off at a kexec */
void pci_enable_memory(const struct pci_dev *d) { n_enable++; }
void *pci_map_bar(const struct pci_dev *d, unsigned n, int cache, struct pci_bar *out)
{
    struct pci_bar b = { .flags = PCI_BAR_64 };
    if (n == 0) { b.addr = MMIO_PHYS; b.size = MMIO_SIZE; }
    else if (n == 2) { b.addr = AP_PHYS; b.size = AP_SIZE; }
    else return NULL;
    if (out) *out = b;
    return arch_map_io(b.addr, b.size, cache);
}
/* The platform routes INTx; what the device could assert at that moment is recorded */
static int n_irq_request;
static bool irq_quiet_when_routed;
int pci_irq_request(const struct pci_dev *d, void (*handler)(void *arg), void *arg)
{
    n_irq_request++;
    irq_quiet_when_routed = !reg[IGD_GFX_MSTR_IRQ / 4] && !reg[IGD_DISPLAY_INT_CTL / 4] && !reg[IGD_DE_PIPE_IER(0) / 4] &&
                            !reg[IGD_IRQ_IER(IGD_SDE_IRQ) / 4];
    pci_command &= (uint16_t)~IGD_PCI_CMD_INTX_OFF;
    return PCI_IRQ_INTX;
}

/* Pool pages: the pointer is heap memory of this process, the physical address something else entirely */
struct block { uint8_t *virt; uint64_t phys; size_t size; };
static struct block pool[8];
static int n_pool;
static int pool_allocs_left;                    /* screen_alloc() fails once this many have succeeded */
static uint64_t pool_next;

void *screen_alloc(size_t size)
{
    if (n_pool == 8 || pool_allocs_left <= 0) return NULL;
    pool_allocs_left--;
    size_t bytes = (size + 4095) & ~(size_t)4095;
    struct block *b = &pool[n_pool++];
    *b = (struct block){ calloc(1, bytes), POOL_PHYS + pool_next, bytes };
    pool_next += bytes + 0x10000;               /* blocks are not neighbours */
    return b->virt;
}

uint64_t virt_to_phys(const void *p)
{
    uintptr_t a = (uintptr_t)p;
    for (int i = 0; i < n_pool; i++)
        if (a >= (uintptr_t)pool[i].virt && a < (uintptr_t)pool[i].virt + pool[i].size) return pool[i].phys + (a - (uintptr_t)pool[i].virt);
    abort();                                    /* only pool memory is ever given to the device */
}

/* What the platform says about DMA remapping. GLUE_NO_HOOK: a platform that says nothing, so the weak default
 * of drivers/iommu.c answers; in the other builds this definition replaces it. */
#ifndef GLUE_NO_HOOK
static enum iommu_state remap_state;
static int n_remap_asked;
static bool remap_asked_before_writing;
enum iommu_state iommu_translation(unsigned segment, uint8_t bus, uint8_t devfn)
{
    n_remap_asked++;
    remap_asked_before_writing = !segment && bus == 0 && devfn == 2 << 3 && !n_enable && pci_command == 0x0007 && !n_pool &&
                                 !memcmp(mmio, mmio_before, MMIO_SIZE);
    return remap_state;
}
#endif

static struct boot_fb bfb;
static bool have_bfb;
const struct boot_fb *platform_boot_fb(void) { return have_bfb ? &bfb : NULL; }

/* ---- a freshly booted machine: the firmware lit 1024 x 768 on pipe A of the Intel GPU, surface at GTT 0 ---- */
static void boot(void)
{
    memset(mmio, 0, MMIO_SIZE);
    memset(aperture, 0x11, AP_SIZE);
    memset(vga, 0x22, (size_t)PITCH * H);
    reg[IGD_TRANS_CONF(0) / 4] = IGD_TRANS_ENABLE;
    reg[IGD_PIPE_SRC(0) / 4] = (uint32_t)(W - 1) << 16 | (uint32_t)(H - 1);
    reg[IGD_PLANE_CTL(0) / 4] = IGD_PLANE_ENABLE | IGD_PLANE_FMT_XRGB8888;
    reg[IGD_PLANE_STRIDE(0) / 4] = PITCH / 64;
    reg[IGD_PLANE_SIZE(0) / 4] = (uint32_t)(H - 1) << 16 | (uint32_t)(W - 1);
    reg[IGD_PLANE_BUF_CFG_N(0, 0) / 4] = 0x009F0000;
    reg[IGD_DBUF_CTL_S1 / 4] = 1u << 31 | IGD_DBUF_POWERED;
    for (size_t i = 0; i <= (size_t)PITCH * H / 4096; i++) pte[i] = (0x7b800000ull + i * 4096) | 1;    /* stolen memory */
    /* interrupts the firmware left enabled */
    reg[IGD_GFX_MSTR_IRQ / 4] = IGD_MSTR_ENABLE;
    reg[IGD_DISPLAY_INT_CTL / 4] = IGD_DISPLAY_INT_ENABLE;
    reg[IGD_DE_PIPE_IER(0) / 4] = reg[IGD_IRQ_IER(IGD_SDE_IRQ) / 4] = 0xffffffffu;
    memcpy(mmio_before, mmio, MMIO_SIZE);
    pci_command = 0x0007;
    n_irq_request = 0;

    for (int i = 0; i < n_pool; i++) free(pool[i].virt);
    n_pool = 0; n_flushed = 0; gated_last = NULL; pool_allocs_left = 8; n_io = 0; n_enable = 0; map_fails = false; klog[0] = 0;
    have_gpu = true;
    have_bfb = true;
#ifndef GLUE_NO_HOOK
    remap_state = IOMMU_OFF;
    n_remap_asked = 0;
#endif
    bfb = (struct boot_fb){ .addr = AP_PHYS, .width = W, .height = H, .pitch = PITCH, .bpp = 32, .red_shift = 16,
                            .green_shift = 8, .blue_shift = 0, .owner_valid = true, .owner_bus = 0, .owner_devfn = 2 << 3 };
}

/* The firmware's framebuffer on another adapter (as QEMU's -device VGA under OVMF: PCI 00:01.0) */
static void other_adapter_owns_screen(void)
{
    bfb.addr = VGA_PHYS;
    bfb.owner_devfn = 1 << 3;
    reg[IGD_TRANS_CONF(0) / 4] = 0;             /* and the Intel GPU shows nothing */
    memcpy(mmio_before, mmio, MMIO_SIZE);
}

static bool io_called(uint64_t phys, size_t size, int cache)
{
    for (int i = 0; i < n_io; i++) if (io_calls[i].phys == phys && io_calls[i].size == size && io_calls[i].cache == cache) return true;
    return false;
}

static uint32_t frame[H][W];
static bool shows(const uint8_t *px, int swapped)
{
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        uint32_t s = frame[y][x], got;
        if (swapped) s = (s & 0xFF00FF00u) | (s >> 16 & 0xFF) | (s & 0xFF) << 16;
        memcpy(&got, px + (size_t)y * PITCH + (size_t)x * 4, 4);
        if (got != s) return false;
    }
    return true;
}

#ifdef GLUE_FULL
/* Is 'addr' inside memory the mock handed out as a pointer? A device must never be given such a value. */
static bool is_host_pointer(uint64_t addr)
{
    for (int i = 0; i < n_pool; i++)
        if (addr >= (uint64_t)(uintptr_t)pool[i].virt && addr < (uint64_t)(uintptr_t)pool[i].virt + pool[i].size) return true;
    return false;
}
#endif

/* ---- tests ---- */

static void test_intel(void)
{
    SECTION("Intel GPU owns the boot framebuffer: the native driver starts, BARs are mapped, never dereferenced raw");
    boot();
    const struct display *d = display_open(800, 600);
    CHECK(d && !strcmp(d->name, "intel-igd"));
    if (!d || strcmp(d->name, "intel-igd")) return;
    CHECK(d->mode.width == W && d->mode.height == H && d->mode.pitch == PITCH);
    CHECK(n_enable == 1 && n_io == 2);
    CHECK(io_called(MMIO_PHYS, MMIO_SIZE, IO_UNCACHED) && io_called(AP_PHYS, AP_SIZE, IO_WRITE_COMBINE));
    CHECK(d->caps & DISPLAY_CAP_VSYNC);
#ifndef GLUE_FULL
    SECTION("as shipped: no interrupt is asked for and the device cannot assert its line");
    CHECK(n_irq_request == 0 && (pci_command & IGD_PCI_CMD_INTX_OFF) && (pci_command & 7) == 7);
    CHECK(d->wait_vsync && d->wait_vsync(20));          /* polls the frame counter */
#else
    SECTION("interrupts: everything is off before the line is routed");
    CHECK(n_irq_request == 1 && irq_quiet_when_routed && !(pci_command & IGD_PCI_CMD_INTX_OFF));
    CHECK(reg[IGD_GFX_MSTR_IRQ / 4] == IGD_MSTR_ENABLE);

    SECTION("interrupts that never arrive are given up, and the frame counter is polled");
    CHECK(d->wait_vsync && d->wait_vsync(50));
    CHECK(reg[IGD_GFX_MSTR_IRQ / 4] == 0 && (pci_command & IGD_PCI_CMD_INTX_OFF));
    CHECK(strstr(klog, "no interrupt arrives") && d->wait_vsync(20));
#endif
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) frame[y][x] = (uint32_t)(y * W + x) * 2654435761u;

#ifndef GLUE_FULL
    SECTION("one buffer: mode.front is the mapped aperture, not the physical address, and nothing was written");
    CHECK(d->mode.front == aperture);
    CHECK((uint64_t)(uintptr_t)d->mode.front != bfb.addr);
    CHECK(!(d->caps & (DISPLAY_CAP_HW_CURSOR | DISPLAY_CAP_ASYNC)) && !d->cursor_set);
    d->present(frame, W * 4, NULL, 0);
    CHECK(shows(aperture, 0));
    CHECK(d->buffer_age() == 1 && d->try_present(frame, W * 4, NULL, 0, NULL));
    uint64_t when = 0;
    CHECK(d->presented(d->mark(), &when, NULL) && when == 1 && !locked);
    for (int p = 0; p < IGD_NUM_PIPES; p++) reg[IGD_PIPE_FRMCNT(p) / 4] = 0;    /* the mock's own clock */
    CHECK(!memcmp(mmio, mmio_before, MMIO_SIZE) && n_pool == 0);
#else
    SECTION("flips and cursor: every GTT entry of ours holds a physical address from screen_alloc");
    CHECK((d->caps & DISPLAY_CAP_ASYNC) && (d->caps & DISPLAY_CAP_HW_CURSOR) && d->mode.front == NULL);
    CHECK(n_pool == 4);                                  /* cursor image, scratch page, two screen buffers */
    size_t fw = (size_t)PITCH * H / 4096 + 1;           /* the firmware's entries and the one after them */
    size_t ours = 0;
    int ok = 1, fw_ok = 1;
    for (size_t i = 0; i < fw; i++) if (pte[i] != ((0x7b800000ull + i * 4096) | 1)) fw_ok = 0;
    for (size_t i = fw; i < AP_SIZE / 4096; i++) {
        if (!pte[i]) continue;
        uint64_t a = pte[i] & IGD_PTE_ADDR_MASK;
        bool in_pool = false;
        for (int k = 0; k < n_pool; k++) if (a >= pool[k].phys && a < pool[k].phys + pool[k].size) in_pool = true;
        if (!(pte[i] & IGD_PTE_PRESENT) || !in_pool || is_host_pointer(a) || is_host_pointer(pte[i])) ok = 0;
        ours++;
    }
    CHECK(fw_ok && ok);
    unsigned want = 0, have = 0;                        /* every page of ours left the cache */
    for (int k = 0; k < n_pool; k++)
        for (size_t off = 0; off < pool[k].size; off += 4096, want++)
            for (unsigned i = 0; i < n_flushed; i++) if (flushed[i] == pool[k].phys + off) { have++; break; }
    CHECK(want && have == want);
    CHECK(ours == 4 + 1 + 3 * 8 + 2 * (size_t)(PITCH * H / 4096));  /* cursor image and its guard, the flip range */

    SECTION("flips and cursor: the registers hold GTT offsets, the pixels go through the aperture mapping");
    CHECK(d->try_present && d->buffer_age && d->draw_begin && d->draw_end && d->mark && d->presented);
    CHECK(d->mode.front == NULL || d->mode.front == aperture);
    uint32_t before = reg[IGD_PLANE_SURF(0) / 4];
    CHECK(d->try_present(frame, W * 4, NULL, 0, NULL));  /* no age was ever asked for: no flip */
    CHECK(reg[IGD_PLANE_SURF(0) / 4] == before && shows(aperture + before, 0));
    CHECK(d->buffer_age() == 0 && d->try_present(frame, W * 4, NULL, 0, NULL));
    uint32_t surf = reg[IGD_PLANE_SURF(0) / 4];
    CHECK(surf >= fw * 4096 && surf < AP_SIZE && !(surf & 4095));
    CHECK(shows(aperture + surf, 0));
    task_sleep(16);
    uint64_t when = 0;
    CHECK(d->presented(d->mark(), &when, NULL) && when == 1);
    uint32_t age = 9;
    uint8_t *back = d->draw_begin(&age, NULL);
    CHECK(back && back != aperture + surf && age == 0);
    d->draw_end();
    CHECK(reg[IGD_PLANE_SURF(0) / 4] == (uint32_t)(back - aperture) && !locked);

    uint32_t img[4] = { 0xFF0000FF, 0xFF00FF00, 0xFFFF0000, 0xFFFFFFFF };
    CHECK(d->cursor_set && d->cursor_set(img, 2, 2, 0, 0));
    d->cursor_move(10, 10);
    uint32_t base = reg[IGD_CUR_BASE(0) / 4], first;
    CHECK(base >= fw * 4096 && base < AP_SIZE && pte[base / 4096] == (pool[0].phys | 1));
    memcpy(&first, aperture + base, 4);
    CHECK(first == 0xFF0000FF);

    SECTION("giving the screen back before a kexec");
    d->present(frame, W * 4, NULL, 0);
    display_restore_firmware(true);
    CHECK(reg[IGD_PLANE_SURF(0) / 4] == 0 && reg[IGD_CUR_CTL(0) / 4] == 0 && !pte[base / 4096] && !pte[surf / 4096]);
#endif
}

static void test_fallback(void)
{
    const struct display *d;
    SECTION("another adapter owns the screen: the Intel driver declines before touching the device");
    boot();
    other_adapter_owns_screen();
    d = display_open(800, 600);
    CHECK(d && !strcmp(d->name, "boot framebuffer"));
    CHECK(strstr(klog, "[igd] the screen belongs to PCI 00:01.0: not started"));
    CHECK(n_enable == 0 && n_pool == 0 && !memcmp(mmio, mmio_before, MMIO_SIZE));

    SECTION("boot framebuffer: mapped once, write-combining, exactly its size; drawn through the mapping");
    CHECK(n_io == 1 && io_called(VGA_PHYS, (size_t)PITCH * H, IO_WRITE_COMBINE));
    CHECK(d && d->mode.front == vga && (uint64_t)(uintptr_t)d->mode.front != bfb.addr);
    CHECK(d && d->mode.width == W && d->mode.height == H && d->mode.pitch == PITCH && d->caps == 0);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) frame[y][x] = (uint32_t)(y * W + x) * 40503u;
    if (d) d->present(frame, W * 4, NULL, 0);
    CHECK(shows(vga, 0));

    SECTION("no Intel GPU at all (QEMU): boot framebuffer, no message");
    boot();
    other_adapter_owns_screen();
    have_gpu = false;
    d = display_open(800, 600);
    CHECK(d && !strcmp(d->name, "boot framebuffer") && d->mode.front == vga && klog[0] == 0);

    SECTION("Intel GPU present but the framebuffer is not its plane and has no owner: untouched, boot framebuffer");
    boot();
    bfb.addr = VGA_PHYS;
    bfb.owner_valid = false;
    d = display_open(800, 600);
    CHECK(d && !strcmp(d->name, "boot framebuffer") && d->mode.front == vga);
    CHECK(strstr(klog, "the boot framebuffer belongs to another device"));
    CHECK(n_pool == 0 && !memcmp(mmio, mmio_before, MMIO_SIZE));

    SECTION("boot framebuffer in R, G, B, X order: no direct drawing, present() swaps into the mapping");
    boot();
    other_adapter_owns_screen();
    bfb.red_shift = 0; bfb.blue_shift = 16;
    d = display_open(800, 600);
    CHECK(d && d->mode.front == NULL);
    if (d) d->present(frame, W * 4, NULL, 0);
    CHECK(shows(vga, 1));

    SECTION("no framebuffer, an unusable format, or a mapping that fails: no display rather than a raw pointer");
    boot();
    other_adapter_owns_screen();
    map_fails = true;
    CHECK(display_open(800, 600) == NULL && strstr(klog, "cannot map the boot framebuffer"));
    boot();
    other_adapter_owns_screen();
    bfb.bpp = 24;
    CHECK(display_open(800, 600) == NULL && n_io == 0);
    boot();
    have_bfb = false;
    CHECK(display_open(800, 600) == NULL && n_io == 0 && n_enable == 0);
    CHECK(strstr(klog, "[igd] no boot framebuffer: not started"));

    SECTION("Intel GPU owns the screen but its BARs cannot be mapped: declined, nothing allocated");
    boot();
    map_fails = true;
    CHECK(display_open(800, 600) == NULL && n_pool == 0);
    CHECK(strstr(klog, "[igd] cannot map"));
}

/* With DMA remapping on, or nobody able to tell, the driver must not write anything to the device */
static void check_declined(const char *state)
{
    const struct display *d = display_open(800, 600);
    char line[96];
    snprintf(line, sizeof(line), "[igd] DMA remapping (VT-d) for 00:02.0 is %s: not started", state);
    CHECK(d && !strcmp(d->name, "boot framebuffer") && strstr(klog, line));
    CHECK(n_enable == 0 && pci_command == 0x0007 && n_pool == 0 && n_irq_request == 0);
    CHECK(n_io == 1);                                    /* the boot framebuffer only: no BAR was sized or mapped */
    CHECK(!memcmp(mmio, mmio_before, MMIO_SIZE));       /* no register, no GTT entry */
}

#ifdef GLUE_NO_HOOK
static void test_dma_remap(void)
{
    SECTION("a platform without iommu_translation(): unknown, so the driver declines");
    boot();
    check_declined("unknown");
}
#else
static void test_dma_remap(void)
{
    SECTION("DMA remapping on: declined before anything is written");
    boot();
    remap_state = IOMMU_ON;
    check_declined("on");
    CHECK(n_remap_asked == 1 && remap_asked_before_writing);

    SECTION("DMA remapping unknown: declined the same way");
    boot();
    remap_state = IOMMU_UNKNOWN;
    check_declined("unknown");

    SECTION("DMA remapping off: asked once, before the first write, and the driver starts");
    boot();
    const struct display *d = display_open(800, 600);
    CHECK(d && !strcmp(d->name, "intel-igd"));
    CHECK(n_remap_asked == 1 && remap_asked_before_writing);
}
#endif

#ifdef GLUE_FULL
/* The second buffer and the cursor image are extras: without memory for them the driver still starts */
static void test_no_memory(void)
{
    SECTION("no pages at all: one buffer, software cursor, no GTT entry of ours");
    boot();
    pool_allocs_left = 0;
    const struct display *d = display_open(800, 600);
    CHECK(d && !strcmp(d->name, "intel-igd"));
    CHECK(d && d->mode.front == aperture && !(d->caps & (DISPLAY_CAP_ASYNC | DISPLAY_CAP_HW_CURSOR)) && !d->cursor_set);
    CHECK(strstr(klog, "[igd] no page flips: no contiguous memory"));
    for (size_t i = (size_t)PITCH * H / 4096 + 1; i < AP_SIZE / 4096; i++) if (pte[i]) { CHECK(!pte[i]); break; }

    SECTION("pages for the cursor image but not for the screen buffers: hardware cursor, one buffer");
    boot();
    pool_allocs_left = 1;
    d = display_open(800, 600);
    CHECK(d && n_pool == 1 && d->mode.front == aperture);
    CHECK(d && (d->caps & DISPLAY_CAP_HW_CURSOR) && !(d->caps & DISPLAY_CAP_ASYNC));
}
#endif

/* The boot screen opens a display before multitasking (gui/splash.c); the display server's opener upgrades it */
static void test_upgrade(void)
{
    SECTION("early boot framebuffer on an Intel GPU: the native driver takes over afterwards, same screen");
    boot();
    const struct display *early = display_open_early(800, 600);
    CHECK(early && !strcmp(early->name, "boot framebuffer"));
    if (!early) return;
    const struct display *d = display_open_native(early);
    CHECK(d && !strcmp(d->name, "intel-igd"));
    CHECK(d && d->mode.width == W && d->mode.height == H && d->mode.pitch == PITCH);
    CHECK(gated_last == d);                             /* the boot console sits in front of it too */

    SECTION("the screen belongs to another adapter: the early display stays");
    boot();
    other_adapter_owns_screen();
    early = display_open_early(800, 600);
    CHECK(early && display_open_native(early) == early);
}

static void test_render_stop(void)
{
    SECTION("a kexec, a restart or a power-off stops the render side; a fault screen does not");
    boot();
    render_asked = 0, render_stops = true, stop_hook = NULL;
    display_restore_firmware(false);
    CHECK(!render_asked && !stop_hook);
    display_restore_firmware(true);
    CHECK(render_asked == 1 && !stop_hook);             /* stopped: bus mastering is left alone */

    SECTION("a fault screen has a visible buffer to draw in, also after page flips");
    boot();
    render_asked = 0;
    const struct display *d = display_open(800, 600);
    display_restore_firmware(false);
    CHECK(d && d->mode.front && !(d->caps & DISPLAY_CAP_ASYNC));

    SECTION("a GPU that cannot be stopped: pci_stop_all() is told, and a kexec goes through the firmware");
    render_stops = false;
    display_restore_firmware(true);
    CHECK(stop_hook && !stop_hook(&gpu_dev));
    render_stops = true;
}

int main(void)
{
    mmio = malloc(MMIO_SIZE);
    mmio_before = malloc(MMIO_SIZE);
    aperture = malloc(AP_SIZE);
    vga = malloc((size_t)PITCH * H);
    reg = (uint32_t *)mmio;
    pte = (uint64_t *)(mmio + IGD_GGTT_OFFSET);
    display_native_register(&intel_igd_display);
#ifdef GLUE_NO_HOOK
    (void)test_intel, (void)test_fallback, (void)test_upgrade;      /* they need a driver that starts */
    test_dma_remap();
    return test_end("glue_test (no DMA remapping hook)");
#endif
#ifdef GLUE_FULL
    test_no_memory();           /* first: the glue fills its one struct display once, and keeps the cursor calls */
#endif
    test_dma_remap();
    test_intel();
    test_fallback();
    test_upgrade();
    test_render_stop();
#ifdef GLUE_FULL
    return test_end("glue_test (page flips and hardware cursor on)");
#else
    return test_end("glue_test");
#endif
}
