/* QEMU "q35" PC implementation of the platform half of include/hal.h: 8259 interrupt controller, PIT tick,
 * TSC clock, reset and power-off */
#include "kernel.h"
#include "irqstat.h"
#include "proc.h"
#include "soc.h"
#include "igd_guard.h"
#include "shell.h"
#include "update.h"
#include "driver.h"
#include "pci.h"
#include "bootinfo.h"
#include "usb/usb.h"
#include "display.h"
#include "diskdrv.h"
#include "cpupower.h"

const char platform_name[] = "PC";        /* real machines and QEMU alike */

#define PIC1 0x20
#define PIC2 0xa0
#define PIT_HZ 1193182u

static uint64_t tsc_hz;
static bool apic_tick;
static const char *tsc_source;

/* Both 8259s: vectors 32-47, everything masked except the lines we handle */
static void pic_init(void)
{
    outb(PIC1, 0x11);     outb(PIC2, 0x11);             /* start initialisation, ICW4 follows */
    outb(PIC1 + 1, VEC_IRQ0); outb(PIC2 + 1, VEC_IRQ0 + 8);
    outb(PIC1 + 1, 4);    outb(PIC2 + 1, 2);            /* the second controller hangs on line 2 */
    outb(PIC1 + 1, 1);    outb(PIC2 + 1, 1);            /* 8086 mode */
    outb(PIC1 + 1, (uint8_t)~((1 << IRQ_COM1) | (1 << 2)));     /* the timer: platform_timer_start() */
    outb(PIC2 + 1, 0xff);
}

/* The TSC rate as the processor states it (CPUID 0x15, else the base frequency of 0x16); 0: it does not */
static uint64_t tsc_from_cpuid(void)
{
    uint32_t r[4], max;
    cpuid(0, 0, r);
    max = r[0];
    if (max >= 0x15) {
        cpuid(0x15, 0, r);
        if (r[0] && r[1] && r[2]) return (uint64_t)r[2] * r[1] / r[0];
    }
    if (max >= 0x16) {
        cpuid(0x16, 0, r);
        if (r[0] & 0xffff) return (uint64_t)(r[0] & 0xffff) * 1000000;
    }
    return 0;
}

/* Measure the TSC against PIT channel 2 for 10 ms. Newer PC firmware may gate the PIT's clock: then its
 * output never rises, or an absent device reads as risen at once. A measurement counts only if the output was
 * low first and the rate is one a processor can have; otherwise take the processor's word. */
static void tsc_calibrate(void)
{
    unsigned count = PIT_HZ / 100;
    outb(0x61, (uint8_t)((inb(0x61) & ~2) | 1));        /* gate on, speaker off */
    outb(0x43, 0xb0);                                   /* channel 2, mode 0: output goes high at zero */
    outb(0x42, (uint8_t)count);
    outb(0x42, (uint8_t)(count >> 8));
    uint64_t t0 = rdtsc();
    bool low = !(inb(0x61) & 0x20), high = false;
    uint64_t t1 = t0;
    while (low && !high && t1 - t0 < 1000000000ull) {   /* bounded: a fraction of a second */
        high = inb(0x61) & 0x20;
        t1 = rdtsc();
    }
    tsc_hz = high ? (t1 - t0) * 100 : 0;
    tsc_source = "measured against the PIT";
    if (tsc_hz < 400000000ull || tsc_hz > 10000000000ull) {
        tsc_source = low ? high ? "from CPUID: the PIT's rate is not one a processor has"
                                : "from CPUID: the PIT does not count"
                         : "from CPUID: the PIT's output does not go low";
        tsc_hz = tsc_from_cpuid();
    }
    if (!tsc_hz) {                                      /* a wrong clock is better than none */
        tsc_hz = 2500000000ull;
        tsc_source = low ? high ? "assumed: implausible PIT rate, nothing in CPUID" : "assumed: no PIT, nothing in CPUID"
                         : "assumed: PIT output stays high, nothing in CPUID";
    }
    x86_tsc_hz = tsc_hz;
}

void platform_init(void)
{
    pic_init();
    uart_init();
    tsc_calibrate();
    cpu_clock_init(0);
    lapic_init();
}

unsigned platform_cpu_mhz(void) { return (unsigned)(tsc_hz / 1000000); }

/* The kernel heap is at the start of the largest range of the boot loader's memory map below 4 GB (arch/x86_64/boot.c),
 * below 4 GB for 32-bit devices; everything else is for the page pool. The heap's share: a 32nd of the usable RAM,
 * 64 to 128 MB, in whole megabytes so that the pool behind it starts on a page. A PC's screen alone takes several megabytes of it. */
static size_t heap_share(void)
{
    uint64_t usable = 0;
    for (uint32_t i = 0; i < boot_info.nmem; i++)
        if (boot_info.mem[i].type == BOOT_MEM_USABLE) usable += boot_info.mem[i].size;
    uint64_t share = (usable / 32) & ~0xfffffull;
    return share < (64u << 20) ? 64u << 20 : share > (128u << 20) ? 128u << 20 : (size_t)share;
}

void platform_ram(uintptr_t *base, uintptr_t *end)
{
    x86_heap_range(base, end);
    if (*end - *base > heap_share()) *end = *base + heap_share();
}

bool platform_ram_more(unsigned n, uintptr_t *base, uintptr_t *end)
{
    (void)n; (void)base; (void)end;             /* what is not the heap's belongs to the page pool */
    return false;
}

uint64_t platform_ram_bytes(void)
{
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < boot_info.nmem; i++)
        if (boot_info.mem[i].type == BOOT_MEM_USABLE) bytes += boot_info.mem[i].size;
    return bytes;
}

bool platform_ram_pool(unsigned n, uintptr_t *base, uintptr_t *end)
{
    uintptr_t heap, heap_end;
    platform_ram(&heap, &heap_end);
    return x86_ram_piece(n, virt_to_phys((void *)heap), heap_end - heap, base, end);
}

/* ---- PCI (include/pci.h): configuration mechanism 1 through ports 0xCF8/0xCFC, which reaches offsets 0-255.
 * The firmware has assigned every BAR, so no window is given. Interrupts: the legacy INTx line that the
 * firmware routed to the PIC (several devices may share one line), or MSI through the local APIC (lapic.c). ---- */
static uint32_t cfg_read(unsigned bus, unsigned devfn, unsigned off)
{
    irq_state_t f = arch_irq_save();
    outl(0xcf8, 0x80000000u | (bus << 16) | (devfn << 8) | off);
    uint32_t v = inl(0xcfc);
    arch_irq_restore(f);
    return v;
}
static void cfg_write(unsigned bus, unsigned devfn, unsigned off, uint32_t v)
{
    irq_state_t f = arch_irq_save();
    outl(0xcf8, 0x80000000u | (bus << 16) | (devfn << 8) | off);
    outl(0xcfc, v);
    arch_irq_restore(f);
}

bool platform_pci_host(struct pci_host *h)
{
    memset(h, 0, sizeof(*h));
    h->cfg_read = cfg_read;
    h->cfg_write = cfg_write;
    h->bus_end = 255;
    return true;
}

static struct { uint8_t irq; const struct pci_dev *dev; void (*handler)(void *); void *arg; } shared[8];
static int nshared;

#define ELCR            0x4d0               /* one bit per 8259 input, two ports: set = level triggered */
#define PCI_CMD_INTX_OFF (1u << 10)

static bool has_handler(const struct pci_dev *d)
{
    for (int i = 0; i < nshared; i++)
        if (shared[i].dev == d) return true;
    return false;
}

/* A PCI line is level triggered: every device on it holds it until that device's handler has answered. The 8259
 * takes edges unless told otherwise, and QEMU's UEFI firmware does not tell it: once two devices held a line at
 * the same time it stayed high, and no further interrupt ever arrived. With a level, a device that nobody
 * answers would interrupt without end, so the others on the line have their INTx switched off until they ask
 * for it (pci_irq_request() switches it on). */
static void pci_line_level(const struct pci_dev *d, unsigned irq)
{
    for (unsigned i = 0; i < pci_count(); i++) {
        const struct pci_dev *o = pci_get(i);
        if (o == d || has_handler(o) || !pci_cfg_r8(o, 0x3d) || pci_cfg_r8(o, 0x3c) != irq) continue;
        pci_cfg_w16(o, 0x04, (uint16_t)(pci_cfg_r16(o, 0x04) | PCI_CMD_INTX_OFF));
    }
    uint16_t port = (uint16_t)(ELCR + irq / 8);
    outb(port, (uint8_t)(inb(port) | 1u << irq % 8));
}

int platform_pci_intx(const struct pci_dev *d, void (*handler)(void *arg), void *arg)
{
    unsigned irq = pci_cfg_r8(d, 0x3c);                 /* interrupt line: the PIC input the firmware chose */
    /* 8 (clock) and 13 (arithmetic unit) are never PCI lines and have no level setting */
    if (irq < 3 || irq > 15 || irq == 8 || irq == 13 || irq == IRQ_COM1 || nshared == 8) return -1;
    irq_state_t f = arch_irq_save();
    shared[nshared].irq = (uint8_t)irq;
    shared[nshared].dev = d;
    shared[nshared].handler = handler;
    shared[nshared].arg = arg;
    nshared++;
    pci_line_level(d, irq);
    if (irq >= 8) outb(PIC2 + 1, (uint8_t)(inb(PIC2 + 1) & ~(1 << (irq - 8))));
    else outb(PIC1 + 1, (uint8_t)(inb(PIC1 + 1) & ~(1 << irq)));
    arch_irq_restore(f);
    return 0;
}

void platform_irq(unsigned irq)
{
    if (irq == 7 || irq == 15) {                        /* spurious unless the in-service bit is set */
        unsigned pic = irq == 7 ? PIC1 : PIC2;
        outb((uint16_t)pic, 0x0b);
        if (!(inb((uint16_t)pic) & 0x80)) {
            if (irq == 15) outb(PIC1, 0x20);
            return;
        }
    }
    irqstat_count(irq, true);
    if (irq == VEC_IPI - VEC_IRQ0) {
        lapic_eoi();
        if (igd_guard_armed()) lapic_secondary_tick(true);
        smp_ipi();
        return;
    }
    if (irq >= MSI_LINE0 && irq < MSI_LINE0 + MSI_LINES) { lapic_msi_irq(irq); return; }
    if (irq == IRQ_TIMER && apic_tick) {
        lapic_eoi();
        sched_tick();
        syspage_tick();         /* any core that ticks: the boot core may be asleep */
        cpu_power_tick();
        return;
    }
    if (irq == IRQ_TIMER) { sched_tick(); syspage_tick(); cpu_power_tick(); }
    else if (irq == IRQ_COM1) uart_isr();
    else for (int i = 0; i < nshared; i++) if (shared[i].irq == irq) shared[i].handler(shared[i].arg);
    if (irq >= 8) outb(PIC2, 0x20);
    outb(PIC1, 0x20);                                   /* end of interrupt */
}

/* Names for the interrupt counters (include/irqstat.h): a PCI line is named by the devices that share it */
void platform_irq_name(unsigned line, char *out, unsigned n)
{
    if (line == VEC_IPI - VEC_IRQ0) strlcpy(out, "ipi", n);
    else if (line == VEC_TLB - VEC_IRQ0) strlcpy(out, "ipi-tlb", n);
    else if (line == IRQ_TIMER) strlcpy(out, "timer", n);
    else if (line == IRQ_COM1) strlcpy(out, "uart", n);
    else if (line >= MSI_LINE0 && line < MSI_LINE0 + MSI_LINES) ksnprintf(out, n, "msi-%u", line - MSI_LINE0);
    else {
        int len = 0;
        if (n) out[0] = 0;
        for (int i = 0; i < nshared && len < (int)n; i++)
            if (shared[i].irq == line)
                len += ksnprintf(out + len, n - len, "%spci-%04x:%04x", len ? "," : "", shared[i].dev->vendor, shared[i].dev->device);
    }
}

/* The tick comes from the local APIC; only a processor without one uses the PIT through the 8259 */
void platform_timer_start(void)
{
    if ((apic_tick = lapic_timer_start())) return;
    outb(PIC1 + 1, (uint8_t)(inb(PIC1 + 1) & ~(1 << IRQ_TIMER)));
    unsigned reload = PIT_HZ / TICK_HZ;
    outb(0x43, 0x34);                                   /* channel 0, rate generator */
    outb(0x40, (uint8_t)reload);
    outb(0x40, (uint8_t)(reload >> 8));
}

/* Never goes backwards, as on ARM64 (soc/qemu-virt/gic.c): nothing orders RDTSC with the reads before it, and
 * the counters of two processors need not agree. One shared word, raised by compare-and-swap. */
uint64_t platform_time_us(void)
{
    static uint64_t latest;
    uint64_t seen = __atomic_load_n(&latest, __ATOMIC_ACQUIRE);
    /* the counter from 0 and the same sum as micros() of the programs (user/lib/start.c), so the two clocks agree:
     * win_event.time_us is compared with micros() */
    if (!tsc_hz) return 0;                              /* not measured yet */
    uint64_t c = rdtsc(), f = tsc_hz;
    uint64_t now = (c / f) * 1000000u + (c % f) * 1000000u / f;
    if (now < seen) {
        __atomic_add_fetch(&time_steps_back, 1, __ATOMIC_RELAXED);
        if (seen - now > time_worst_back_us) time_worst_back_us = (uint32_t)(seen - now);
        return seen;
    }
    while (now > seen)
        if (__atomic_compare_exchange_n(&latest, &seen, now, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return now;
    return seen;
}

void platform_console_putc(char c) { uart_putc_raw(c); bootcon_putc(c); }

void platform_delay_us(uint32_t us)
{
    uint64_t end = platform_time_us() + us;
    while (platform_time_us() < end) { }
}

/* Reset without asking any table: the crash path, and a kexec that cannot go on */
void platform_reboot(void)
{
    __asm__ volatile("cli");
    outb(0xcf9, 0x06);                                  /* reset control register (chipset) */
    outb(0x64, 0xfe);                                   /* keyboard controller reset line */
    for (;;) arch_idle();
}

/* The boot listing of the internal disks (drivers/storage/report.c) reads every one of them, which takes long on a
 * slow disk, so it runs in a task of its own once root is mounted. Nothing uses its result: lsdisk and the Disks
 * app scan for themselves and keep a disk locked until they have judged it. Several readers are safe: the disk
 * list lets one at a time into a disk (include/disks.h). */
#define LISTING_WAIT_MS 15000           /* longer than the 10 s the drivers give one command */
static bool listing_running;

static void listing_task(void *arg)
{
    (void)arg;
    task_nokill_enter();                /* a killed task would leave its buffers behind */
    disks_report_log();
    __atomic_store_n(&listing_running, false, __ATOMIC_RELEASE);
    task_nokill_leave();
}

static void listing_start(void)
{
    listing_running = true;
    if (task_create("disk-list", listing_task, NULL, 16384, 1, &console_tty) >= 0) return;
    listing_running = false;
    kprintf("[disks] no free task: the disks are not listed at boot (lsdisk lists them)\n");
}

/* Before a restart, a power-off or a kexec, while interrupts are still on: let the listing finish. One that takes
 * longer is left where it is: the caller masks interrupts and stops the controllers, so it never runs again. */
void platform_listing_wait(void)
{
    for (unsigned ms = 0; ms < LISTING_WAIT_MS; ms += 10) {
        if (!__atomic_load_n(&listing_running, __ATOMIC_ACQUIRE)) return;
        task_sleep(10);
    }
    kprintf("[disks] the listing did not finish: going on\n");
}

/* For an ordered restart or power-off: no device may still write to memory when the machine changes under it */
static void stop_devices(void)
{
    __asm__ volatile("cli");
    display_restore_firmware(true);                     /* the last words go into the firmware's buffer */
    if (!pci_stop_all()) kprintf("[power] a device did not stop\n");
}

/* The machine is still on. Say so on an empty screen and stop for good. */
static void __attribute__((noreturn)) stay_off(const char *why)
{
    bootcon_last_words();
    kprintf("[power] %s\n\nIt is now safe to turn off the computer.\n", why);
    for (;;) arch_idle();
}

/* A restart that was asked for: the FADT's reset register, then the chipset's reset control register, then the
 * keyboard controller's reset line */
void platform_restart(void)
{
    platform_listing_wait();
    stop_devices();
    acpi_reset();
    outb(0xcf9, 0x02);                                  /* system reset selected ... */
    platform_delay_us(50);
    outb(0xcf9, 0x06);                                  /* ... and done */
    platform_delay_us(200000);
    outb(0x64, 0xfe);
    platform_delay_us(200000);
    stay_off("the machine did not restart");
}

void platform_poweroff(void)
{
    platform_listing_wait();
    stop_devices();
    /* After QEMU's own loader (-kernel: no screen, no boot disk) ACPI mode is off and no firmware switched it on:
     * QEMU's power-off port, under a hypervisor only */
    if (!boot_info.have_fb && !boot_info.have_boot_disk && under_hypervisor()) outw(0x604, 0x2000);
    stay_off(acpi_power_off());
}

void platform_log_flush(void) { usb_log_flush(); }

/* Hardware entropy for the kernel CSPRNG: virtio-rng and RDSEED/RDRAND (QEMU: -cpu max), see hw_entropy().
 * 0 when the machine has neither: nothing is made up here. */
size_t platform_entropy(void *buf, size_t n) { return hw_entropy(buf, n); }

uint32_t platform_random(void)
{
    uint32_t v;
    if (platform_entropy(&v, sizeof(v)) == sizeof(v)) return v;
    /* Not a cryptographic source: xorshift seeded from the TSC, for CPUs without RDRAND */
    static uint64_t s;
    if (!s) s = rdtsc() * 0x9E3779B97F4A7C15ull | 1;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return (uint32_t)(s >> 16);
}

void *platform_exec_addr(void *ram) { return ram; }
void  platform_idle_check(void) { }

/* No hardware watchdog */
bool platform_watchdog_present(void) { return false; }
void platform_watchdog_start(uint32_t timeout_ms) { }
void platform_watchdog_feed(void) { }
void platform_watchdog_stop(void) { }

enum reset_kind platform_reset_reason(unsigned *raw, const char **name)
{
    if (raw) *raw = 0;
    if (name) *name = "power-on";
    return RESET_POWERON;
}

const struct blockdev *vblk_init(void);
bool platform_is_virtual(void) { return under_hypervisor(); }
extern bool root_on_usb;                /* update_port.c */
#define USB_ROOT_WAIT_MS 5000           /* a real stick can take seconds to answer after the controller reset */


const struct blockdev *platform_rootdev(void)
{
    size_t total, used, big;
    uint32_t blocks, usable = x86_ram_report();
    heap_stats(&total, &used, &big, &blocks);
    kprintf("[mem] %u MB usable, %u MB of it in the kernel heap, image at %p\n", usable, (unsigned)(total >> 20),
            (void *)(uintptr_t)x86_kernel_phys);
    boot_report();
    kprintf("[boot] TSC %u MHz, %s\n", (unsigned)(tsc_hz / 1000000), tsc_source);
    dmar_report();
    acpi_power_init();
    for (unsigned i = 0; i < pci_count(); i++) {        /* what is in the machine, for reading the log later */
        const struct pci_dev *d = pci_get(i);
        kprintf("[pci] %02x:%02x.%u %04x:%04x class %02x%02x%02x\n", d->bus, PCI_DEV(d), PCI_FN(d), d->vendor, d->device,
                d->class, d->subclass, d->prog_if);
    }
    nvme_probe();                                       /* the internal disks: read only */
    ahci_probe();
    /* Started from a GPT disk: if that disk is a USB disk, the system lives in its MeoOS partition
     * (drivers/usb/usb_root.c) and the kernel log goes to its log file. Only the disk with that GUID is
     * looked at. The GUID comes from the UEFI entry, or in tests from QEMU's command line. Without one no
     * USB disk is ever used: nothing says which one is ours. Otherwise the virtio disk of the QEMU
     * development setup is the system disk. */
    const uint8_t *guid = boot_disk_guid();
    if (!guid && under_hypervisor()) guid = qemu_boot_disk_guid();   /* reads QEMU's fw_cfg ports: never on a real PC */
    disks_boot_guid(guid);
    /* The firmware read the image from a SATA or NVMe disk: that disk is looked at first, so that nothing waits
     * for a USB disk that does not exist. Only what the firmware said decides this, never the GUID: a copy of a
     * stick inside the machine has the stick's GUID, and a system started from the stick must get the stick. */
    const struct blockdev *disk = NULL, *internal = NULL;
    if (guid && boot_info.boot_bus == BOOT_BUS_INTERNAL && (internal = disk_root_open(guid)) != NULL) usb_init();
    else disk = guid ? usb_root_wait(guid, USB_ROOT_WAIT_MS) : NULL;
    if (disk) {
        root_on_usb = true;
        kprintf("[blk] the system disk is the USB disk this system was started from\n");
    } else if ((disk = internal) != NULL || (guid && (disk = disk_root_open(guid)) != NULL)) {
        kprintf("[blk] the system disk is the internal disk this system was started from%s\n",
                disk->flags & BLK_READONLY ? ", which this build cannot write" : "");
    } else disk = vblk_init();
    usb_log_attach(internal ? NULL : guid, boot_info.have_boot_disk ? boot_info.esp_guid : NULL);
    if (!disk) kprintf("[blk] no system disk: no MeoOS partition on a USB boot disk, no virtio-blk disk\n");
    if (!disk) update_no_rootdev();
    return disk ? update_rootdev(disk) : NULL;
}

/* Network: virtio-net if QEMU has the device (drivers/vnet.c), and an Intel controller (drivers/e1000e.c) */
/* Called once, from a task, after root is mounted (include/hal.h) */
void platform_net_start(void)
{
    listing_start();
    if (!drivers_start_all(DRIVER_NET))
        kprintf("[net] no network device (QEMU: -netdev user,id=n0 -device virtio-net-pci,netdev=n0)\n");
}

int cmd_rng(struct tty *t, int argc, char **argv);

int cmd_module(struct tty *t, int argc, char **argv);

const struct cmd platform_cmds[] = {
#ifdef CONFIG_MODULES
    { "module", "[install <file> | remove <name>]", "driver modules: list, install a signed one for the next start", cmd_module, CMD_ROOT },
#endif
    { "rng", "[test]", "random number generator: state, entropy sources, self test", cmd_rng, 0 },
#ifdef CONFIG_KEXEC
    { "kexec", "[-d] <kernel file> <sha256>", "start another kernel without the firmware", cmd_kexec, CMD_ROOT },
#endif
    { 0 }
};
