/* Intel integrated graphics as a MeoOS display: glue between the core (igd.c), PCI (include/pci.h), the boot
 * framebuffer (include/bootfb.h) and the display interface (include/display.h). Built by PC platforms
 * (SOC_SRCS += drivers/intel/igd.c drivers/intel/igd_c3os.c). A register dump build (IGD_DUMP=1) contains
 * igd_dump.c in their place (docs/graphics/intel-gpu-design.md, "Register dump").
 *
 * On hardware: "Status" in docs/graphics/intel-gpu-design.md. */
#include "kernel.h"
#include "ksync.h"
#include "pci.h"
#include "iommu.h"
#include "page.h"
#include "mm.h"
#include "hal.h"
#include "bootfb.h"
#include "ksync.h"
#include "igd.h"
#include "igd_c3os.h"
#include "igd_gen.h"
#include "intel_gpu.h"
#include "igd_regs.h"

#if defined(IGD_DUMP) && IGD_DUMP
#error "igd_c3os.c writes the GPU: a register dump build (IGD_DUMP=1) must not contain it"
#endif

/* Bring-up switches, to be turned on one at a time on the real machine (docs/graphics/intel-gpu-design.md):
 * IGD_USE_IRQ     vertical blank by interrupt. Off: the frame counter is polled and the device cannot assert
 *                 its INTx line at all.
 * IGD_USE_CURSOR  hardware cursor plane. Off: the display server keeps drawing its software cursor.
 * IGD_USE_FLIP    page flips from the start on every generation. Off: the generation's table says (flips_at_start);
 *                 where that is false they start with the screenflip command (igd_flipcmd.c). */
#ifndef IGD_USE_IRQ
#define IGD_USE_IRQ 0
#endif
#ifndef IGD_USE_CURSOR
#define IGD_USE_CURSOR 0
#endif
#ifndef IGD_USE_FLIP
#define IGD_USE_FLIP 0
#endif

static struct igd gpu;
static struct display disp;
static sem_t vblank;
static bool have_irq;
static const struct pci_dev *gpu_pci;
/* One caller of the core at a time. restore() does not take it: it runs when the system is dying. */
static struct rmutex lock = RMUTEX_INIT;

/* A flip is seen by polling: a task sleeps until shortly before the vertical blank, then looks every millisecond.
 * An interrupt handler can take its place by calling settle() (there is no MSI yet). */
static uint32_t frame_us = 16667;       /* only for how long to sleep: a wrong figure costs a few looks */
static sem_t flipped;                   /* posted when there is a flip to watch */
static bool watcher;                    /* the task runs */
static void (*waiter)(void);            /* to be called once when no flip is pending */
static uint64_t shown_us;               /* when the newest picture got to the screen */
static uint32_t lost_seen;
/* The caller has asked how old the back buffer is, so it repaints what it owes. One that never does passes only what
 * changed: a flip would show stale parts, and its frames go to the visible buffer instead. */
static bool ages_used;

/* Addresses (docs/graphics/intel-gpu-design.md, "Physical and virtual addresses"): a physical address is not a pointer
 * (on x86-64 a BAR above 4 GB already is not, and the higher-half kernel is not identity mapped at all). The
 * device is given only physical addresses, and they come from virt_to_phys(); the CPU reaches the registers and
 * the aperture only through the pointers pci_map_bar() returns. boot_fb.addr and struct
 * pci_bar.addr are physical: they are compared, never dereferenced. */
static uint64_t alloc_pages(size_t bytes)
{
    /* The second buffer is as large as the screen, so pool pages and not the kernel heap (include/page.h). They
     * are contiguous, as struct igd_host asks, and never freed. The pointer is not kept: the core draws through
     * the aperture. Any address will do, GTT entries hold 46 bits. */
    uint8_t *p = screen_alloc(bytes);
    if (!p) return 0;
    /* The pages were zeroed through the cache, and the display engine does not look there: lines written back
     * later would overwrite what is drawn through the aperture. */
    for (size_t at = 0; at < bytes; at += PAGE_SIZE) mm_flush_dcache(p + at);
    return virt_to_phys(p);
}

static void intx_off(void)
{
    pci_cfg_w16(gpu_pci, IGD_PCI_COMMAND, (uint16_t)(pci_cfg_r16(gpu_pci, IGD_PCI_COMMAND) | IGD_PCI_CMD_INTX_OFF));
}

static void irq(void *arg)
{
    if (igd_irq(&gpu) & (IGD_EV_VBLANK | IGD_EV_IRQ_OFF)) sem_post(&vblank);    /* IRQ_OFF: let the waiter see it */
}

/* From now on the frame counter is polled. The registers are already off or are switched off here. */
static void stop_using_irq(void)
{
    static const char *const why[] = { "", "a source nobody enabled", "an interrupt storm", "no interrupt arrives" };
    have_irq = false;
    intx_off();
    kprintf("[igd] interrupts given up (%s; master %08x, display %08x): vsync by polling\n",
            why[gpu.irq_fault], (unsigned)gpu.irq_master, (unsigned)gpu.irq_display);
}


/* The GPU's stop hook (include/pci.h), registered only when it could not be stopped: pci_stop_all() then switches its
 * bus mastering off, and a kexec restarts through the firmware instead. */
static bool not_stopped(const struct pci_dev *d)
{
    (void)d;
    kprintf("[igd] the GPU may still use memory: only a reset of the machine clears it\n");
    return false;
}

/* Before a kexec, a restart or a power-off (final), and when the boot console takes the screen for a fault
 * (include/display.h). The system has no other call into this GPU then, so the render side is stopped from here. */
static void restore(bool final)
{
    const struct pci_dev *d = pci_at(0, 2, 0);
    const struct igd_gen *gen = d ? igd_gen_for(d->vendor, d->device) : NULL;
    bool safe = !final || !gen || !gen->render_stop || gen->render_stop();     /* the engines first */
    if (gpu_pci) {                                              /* the display side was started */
        if (final && have_irq) {
            igd_irq_quiesce(&gpu);
            have_irq = false;
            intx_off();
        }
        if (!igd_release(&gpu, final)) {
            kprintf("[igd] the display did not confirm the firmware's buffer: its mappings stay\n");
            if (final) safe = false;
        }
        disp.caps &= ~DISPLAY_CAP_ASYNC;                        /* flips have ended: the firmware's buffer is shown */
        disp.mode.front = gpu.buf[0].px;
    }
    if (!safe && d) pci_set_stop(d, not_stopped);
}

/* Lock held. Notes a flip that has happened (or was given up). The caller to be woken, or NULL: call it after
 * unlocking. */
static void (*settle(void))(void)
{
    if (!gpu.flip_pending || !igd_flip_done(&gpu)) return NULL;
    shown_us = platform_time_us();
    if (gpu.lost_flips != lost_seen) {
        lost_seen = gpu.lost_flips;
        kprintf("[igd] a page flip did not happen within %u ms: flips are off\n", IGD_FLIP_TIMEOUT_US / 1000);
        disp.caps &= ~DISPLAY_CAP_ASYNC;
        disp.mode.front = gpu.buf[0].px;
    }
    void (*wake)(void) = waiter;
    waiter = NULL;
    return wake;
}

static void unlock_and_wake(void (*wake)(void))
{
    rmutex_unlock(&lock);
    if (wake) wake();
}

static void watch(void *arg)
{
    for (;;) {
        sem_wait_timeout(&flipped, 1000);
        while (gpu.flip_pending) {
            rmutex_lock(&lock);
            if (display_native_is_lost()) {     /* this module faulted, maybe with 'gpu' half written */
                rmutex_unlock(&lock);
                return;
            }
            uint32_t ms = igd_us_to_vblank(&gpu, frame_us) / 1000;
            rmutex_unlock(&lock);
            task_sleep(ms > 1 ? ms - 1 : 1);
            rmutex_lock(&lock);
            unlock_and_wake(display_native_is_lost() ? NULL : settle());
        }
    }
}

static void present(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    rmutex_lock(&lock);
    void (*wake)(void) = settle();
    igd_present(&gpu, src, src_pitch, rects, n);
    if (!gpu.flip_pending) shown_us = platform_time_us();
    unlock_and_wake(wake);
}

/* After a frame was drawn and handed over: wake the watcher, or note that it is out already */
static void handed_over(void)
{
    if (gpu.flip_pending) sem_post(&flipped);
    else shown_us = platform_time_us();
}

static bool try_present(const void *src, int src_pitch, const struct display_rect *rects, int n, void (*wake)(void))
{
    rmutex_lock(&lock);
    void (*late)(void) = settle();
    bool done = true;
    if (!ages_used) {
        igd_present(&gpu, src, src_pitch, rects, n);
        if (!gpu.flip_pending) shown_us = platform_time_us();
    } else if ((done = igd_try_present(&gpu, src, src_pitch, rects, n))) handed_over();
    else waiter = wake;
    unlock_and_wake(late);
    return done;
}

static void *draw_begin(uint32_t *age, void (*wake)(void))
{
    rmutex_lock(&lock);
    void (*late)(void) = settle();
    ages_used = true;
    uint8_t *px = igd_draw_begin(&gpu, age);
    if (!px) waiter = wake;
    unlock_and_wake(late);
    return px;
}

static void draw_end(void)
{
    rmutex_lock(&lock);
    igd_draw_end(&gpu);
    handed_over();
    rmutex_unlock(&lock);
}

static uint32_t buffer_age(void)
{
    rmutex_lock(&lock);
    void (*wake)(void) = settle();
    ages_used = true;
    uint32_t age = igd_buffer_age(&gpu);
    unlock_and_wake(wake);
    return age;
}

static uint32_t mark(void) { return igd_mark(&gpu); }

static bool presented(uint32_t m, uint64_t *when_us, void (*wake)(void))
{
    rmutex_lock(&lock);
    void (*late)(void) = settle();
    bool out = igd_presented(&gpu, m);
    if (out) *when_us = shown_us;
    else waiter = wake;
    unlock_and_wake(late);
    return out;
}

/* For the render side, which looks at what the display engine reads before it takes anything (execlists.c). No
 * lock: the two figures are set once. */
bool intel_igd_screen_range(int which, uint32_t *from, uint32_t *to)
{
    if (which) {                                        /* the cursor, mapped from the top down */
        if (which != 1 || gpu.ggtt_top == gpu.ggtt_end) return false;
        *from = gpu.ggtt_top / IGD_PAGE;
        *to = gpu.ggtt_end / IGD_PAGE;
        return true;
    }
    if (!gpu.flip_entries) return false;
    *from = gpu.flip_from;
    *to = gpu.flip_from + gpu.flip_entries;
    return true;
}

bool igd_c3os_ages_used(void) { return ages_used; }

struct igd *igd_c3os_lock(void)
{
    if (!gpu_pci) return NULL;
    rmutex_lock(&lock);
    return &gpu;
}

void igd_c3os_unlock(void) { rmutex_unlock(&lock); }

int igd_c3os_flip(bool on)
{
    if (!on) {
        (void)settle();
        if (!igd_flip_stop(&gpu)) kprintf("[igd] the display did not confirm the firmware's buffer\n");
        disp.caps &= ~DISPLAY_CAP_ASYNC;
        disp.mode.front = gpu.buf[0].px;
        return IGD_FLIP_OK;
    }
    if (!watcher) {
        sem_init(&flipped, 0);
        watcher = task_create("igdflip", watch, NULL, 8192, 2, NULL) >= 0;
        if (!watcher) return IGD_FLIP_E_MEMORY;
    }
    if (gpu.gen->render_lock) gpu.gen->render_lock();
    int err = igd_flip_start(&gpu);
    if (gpu.gen->render_unlock) gpu.gen->render_unlock();
    /* a simple caller that draws into mode.front would not be seen: with flips there is none */
    if (!err) disp.caps |= DISPLAY_CAP_ASYNC, disp.mode.front = NULL;
    return err;
}

static bool wait_vsync(uint32_t timeout_ms)
{
    if (have_irq && !gpu.irq_fault) {
        while (sem_take(&vblank, 0)) { }                        /* forget vertical blanks nobody waited for */
        uint32_t first = igd_frame_count(&gpu);
        bool got = sem_take(&vblank, timeout_ms);       /* sem_wait_timeout() would take 0 as "forever" */
        if (got && !gpu.irq_fault) return true;
        /* Two new frames and no interrupt for them: it is routed wrongly or does not work */
        if (!got && !gpu.irq_fault) {
            if (igd_frame_count(&gpu) - first < 2) return false;
            igd_irq_give_up(&gpu, IGD_IRQ_LOST);
        }
    }
    if (have_irq) stop_using_irq();
    /* No interrupt: watch the frame counter, a millisecond at a time */
    uint32_t start = igd_frame_count(&gpu);
    for (uint32_t ms = 0; ms < timeout_ms; ms++) {
        task_sleep(1);
        if (igd_frame_count(&gpu) != start) return true;
    }
    return false;
}

static bool cursor_set(const uint32_t *argb, int w, int h, int hx, int hy) { return igd_cursor_set(&gpu, argb, w, h, hx, hy); }
static void cursor_move(int x, int y) { igd_cursor_move(&gpu, x, y); }
static void cursor_hide(void) { igd_cursor_hide(&gpu); }

const struct display *intel_igd_open(void)
{
    const struct pci_dev *d = pci_at(0, 2, 0);                  /* the integrated GPU is always 00:02.0 */
    if (!d || d->class != 0x03 || !igd_gen_for(d->vendor, d->device)) return NULL;

    /* Take over only the screen the firmware lit on this GPU (include/bootfb.h). With a graphics card in
     * charge, or without a boot framebuffer at all, stay out: nothing here can light a dark screen. */
    const struct boot_fb *bfb = platform_boot_fb();
    if (!bfb || !bfb->addr) { kprintf("[igd] no boot framebuffer: not started\n"); return NULL; }
    if (bfb->owner_valid && (bfb->owner_bus != d->bus || bfb->owner_devfn != d->devfn)) {
        kprintf("[igd] the screen belongs to PCI %02x:%02x.%d: not started\n", bfb->owner_bus, bfb->owner_devfn >> 3, bfb->owner_devfn & 7);
        return NULL;
    }

    /* MeoOS programs no IOMMU, so with DMA remapping on the pages written into the GTT are not what the
     * display engine would reach. Ask before the first write: enabling the device and sizing its BARs already
     * write its configuration space. */
    enum iommu_state iommu = iommu_translation(0, d->bus, d->devfn);
    if (iommu != IOMMU_OFF) {
        kprintf("[igd] DMA remapping (VT-d) for 00:02.0 is %s: not started\n", iommu == IOMMU_ON ? "on" : "unknown");
        return NULL;
    }

    struct igd_host h = { .pci_device = d->device, .pci_ggc = pci_cfg_r16(d, IGD_PCI_GGC), .boot_fb_phys = bfb->addr,
                          .alloc_pages = alloc_pages, .sleep_ms = task_sleep, .time_us = platform_time_us,
                          .ram_top = platform_ram_top(),
                          .delay_us = platform_delay_us };
    struct pci_bar mmio, ap;
    /* Memory decoding only: the firmware has bus mastering on, and a function this system made a master is
     * switched off at a kexec (pci_stop_all()), with the screen still being scanned out */
    pci_enable_memory(d);
    h.mmio = pci_map_bar(d, 0, IO_UNCACHED, &mmio);
    h.aperture = pci_map_bar(d, 2, IO_WRITE_COMBINE, &ap);
    if (!h.mmio || !h.aperture || mmio.size < 2 * IGD_GGTT_OFFSET) {
        kprintf("[igd] cannot map the registers or the aperture: not started\n");
        return NULL;
    }
    h.aperture_phys = ap.addr;
    h.aperture_size = ap.size;

    int err = igd_attach(&gpu, &h, IGD_USE_CURSOR ? IGD_F_CURSOR : 0);
    if (err) { kprintf("[igd] %04x: %s: not started\n", d->device, igd_strerror(err)); return NULL; }

    /* Whatever the firmware left enabled must not reach a line that nobody, or another driver, listens on */
    gpu_pci = d;
    intx_off();
    sem_init(&vblank, 0);
    have_irq = false;
    if (IGD_USE_IRQ) {
        igd_irq_quiesce(&gpu);                                  /* before the line is routed to irq() */
        have_irq = pci_irq_request(d, irq, NULL) >= 0;          /* switches INTx on again */
        if (have_irq) igd_irq_enable(&gpu, true);
    }

    disp.name = "intel-igd";
    disp.caps = DISPLAY_CAP_VSYNC | (gpu.has_cursor ? DISPLAY_CAP_HW_CURSOR : 0);
    disp.mode.width = gpu.width;
    disp.mode.height = gpu.height;
    disp.mode.pitch = gpu.pitch;
    disp.mode.format = DISPLAY_XRGB8888;
    disp.mode.refresh_mhz = igd_refresh_mhz(&gpu);         /* the display server paces its frames on it */
    if (disp.mode.refresh_mhz) frame_us = 1000000000u / disp.mode.refresh_mhz;
    disp.mode.front = gpu.buf[0].px;           /* the firmware's; NULL while flips are on */
    disp.present = present;
    disp.mark = mark;
    disp.presented = presented;
    disp.try_present = try_present;
    disp.buffer_age = buffer_age;
    disp.draw_begin = draw_begin;
    disp.draw_end = draw_end;
    disp.wait_vsync = wait_vsync;
    if (gpu.has_cursor) { disp.cursor_set = cursor_set; disp.cursor_move = cursor_move; disp.cursor_hide = cursor_hide; }
    if (IGD_USE_FLIP || gpu.gen->flips_at_start) {
        err = igd_c3os_flip(true);
        if (err) kprintf("[igd] no page flips: %s\n", igd_flip_strerror(err));
    }
    kprintf("[igd] %04x pipe %c: %dx%d at %u.%03u Hz%s, %s, %s, vsync by %s\n", d->device, 'A' + gpu.pipe, gpu.width,
            gpu.height, disp.mode.refresh_mhz / 1000, disp.mode.refresh_mhz % 1000, gpu.scaled ? " (scaled by the firmware)" : "", gpu.flip ? "page flips" : "one buffer",
            gpu.has_cursor ? "hardware cursor" : "software cursor", have_irq ? "interrupt" : "polling");
    struct igd_backlight bl;
    if (gpu.gen->backlight_read && gpu.gen->backlight_read(&gpu, &bl))
        kprintf("[igd] backlight: duty from the %s PWM (%05x), period %u, duty %u%s: %d%%\n", bl.cpu ? "CPU" : "PCH",
                (unsigned)bl.duty_reg, (unsigned)bl.period, (unsigned)bl.duty, bl.inverted ? " (active low)" : "",
                igd_brightness(&gpu, -1));
    else if (gpu.gen->backlight_read)
        kprintf("[igd] backlight: the PWM is off or has no period: no brightness control\n");
    return &disp;
}

/* For the composer (kernel/gpudesktop.c): page flips on or off, and the figures about them */
static bool flips(bool set, bool on, uint32_t *frames, uint32_t *lost)
{
    struct igd *g = igd_c3os_lock();
    if (!g) return false;
    int err = set ? igd_c3os_flip(on) : 0;
    if (frames) *frames = igd_frame_count(g);
    if (lost) *lost = g->lost_flips;
    bool is = g->flip;
    igd_c3os_unlock();
    return !err && (!set || is == on);
}

static int brightness(int percent)
{
    struct igd *g = igd_c3os_lock();
    if (!g) return -1;
    int now = igd_brightness(g, percent);
    igd_c3os_unlock();
    return now;
}

const struct display_native intel_igd_display = { .open = intel_igd_open, .restore = restore, .flips = flips,
                                                   .brightness = brightness };
