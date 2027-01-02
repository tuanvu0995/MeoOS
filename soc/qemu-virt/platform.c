/* QEMU "virt" (AArch64) implementation of the platform half of include/hal.h */
#include "kernel.h"
#include "irqstat.h"
#include "soc.h"
#include "shell.h"
#include "update.h"
#include "driver.h"
#include "ab.h"
#include "proc.h"
#include "rtc.h"
#include "usb/usb.h"
#include "disks.h"
#include "../../drivers/pl031.h"

const char platform_name[] = "QEMU virt";

static void fdt_probe(void);

void platform_init(void)
{
    gic_init();
    uart_init();
    fdt_probe();
}

unsigned platform_cpu_mhz(void) { return 0; }       /* emulated: no meaningful clock */

/* What the kernel takes from the device tree QEMU leaves at the start of RAM:
 *  - RAM size (-m): the "reg" property of the /memory node, <address size> in 64-bit big-endian cells.
 *    RAM starts at 1 GB. Below the 4 GB mark it is identity mapped (arch/arm64/start.S), and addresses from
 *    there up are user space; the RAM from 4 GB up is seen through the upper half (arch.h).
 *  - the cores (-smp): one /cpus/cpu@N node each, "reg" is the core's MPIDR affinity value.
 *  - how PSCI (the firmware interface that starts cores and resets the machine) is called: the
 *    "method" property of /psci, "hvc" or "smc". */
#define RAM_BASE 0x40000000u
static uint64_t ram_end;                            /* physical; 0: unknown, use the linker script's size */
static int ncpu;                                    /* cpu nodes found */
static uint64_t cpu_mpidr[MAX_CPUS];
static bool psci_smc;
static uint32_t fdt32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void fdt_ram(const uint8_t *reg)
{
    extern uint8_t _heap_start[];
    uint64_t base = (uint64_t)fdt32(reg) << 32 | fdt32(reg + 4);
    uint64_t end = base + ((uint64_t)fdt32(reg + 8) << 32 | fdt32(reg + 12));
    if (base != RAM_BASE || end <= virt_to_phys(_heap_start)) return;
    if (end > KERNEL_HIGH_END) {
        kprintf("[boot] %u MB of RAM, using the first %u MB (what the kernel maps)\n",
                (unsigned)((end - base) >> 20), (unsigned)((KERNEL_HIGH_END - RAM_BASE) >> 20));
        end = KERNEL_HIGH_END;
    }
    ram_end = end;
    arch_map_high_ram(end);
}

static void fdt_probe(void)
{
    const uint8_t *fdt = phys_to_virt(RAM_BASE);
    if (fdt32(fdt) != 0xd00dfeedu) return;                          /* no device tree */
    const uint8_t *p = fdt + fdt32(fdt + 8), *strings = fdt + fdt32(fdt + 12), *limit = fdt + fdt32(fdt + 4);
    enum { OTHER, MEMORY, PSCI, CPUS, CPU } node = OTHER;
    for (int depth = 0; p + 4 <= limit; ) {
        uint32_t tok = fdt32(p);
        p += 4;
        if (tok == 1) {                                             /* FDT_BEGIN_NODE: name, padded to 4 bytes */
            const char *name = (const char *)p;
            depth++;
            if (depth == 2) node = !strncmp(name, "memory", 6) ? MEMORY : !strcmp(name, "psci") ? PSCI :
                                   !strcmp(name, "cpus") ? CPUS : OTHER;
            else if (depth == 3 && node == CPUS && !strncmp(name, "cpu@", 4)) node = CPU;
            p += (strlen(name) + 4) & ~(size_t)3;
        } else if (tok == 2) {                                      /* FDT_END_NODE */
            depth--;
            if (depth == 2 && node == CPU) node = CPUS;
            else if (depth < 2) node = OTHER;
        } else if (tok == 3) {                                      /* FDT_PROP: length, name offset, data */
            uint32_t len = fdt32(p);
            const char *prop = (const char *)strings + fdt32(p + 4);
            const uint8_t *data = p + 8;
            if (node == MEMORY && depth == 2 && len >= 16 && !ram_end && !strcmp(prop, "reg")) fdt_ram(data);
            else if (node == PSCI && !strcmp(prop, "method")) psci_smc = !strcmp((const char *)data, "smc");
            else if (node == CPU && depth == 3 && len >= 4 && !strcmp(prop, "reg")) {
                if (ncpu < MAX_CPUS) cpu_mpidr[ncpu] = fdt32(data + len - 4) | (len >= 8 ? (uint64_t)fdt32(data) << 32 : 0);
                ncpu++;
            }
            p += 8 + ((len + 3) & ~3u);
        } else if (tok != 4) break;                                 /* not FDT_NOP: FDT_END or damaged */
    }
}

/* The end of RAM, as a physical address on a page boundary */
static uint64_t ram_top(void)
{
    extern uint8_t _ram_end[];
    return (ram_end ? ram_end : virt_to_phys(_ram_end)) & ~(uint64_t)(PAGE_SIZE - 1);
}

/* The end of the identity mapped RAM */
static uintptr_t low_top(void)
{
    uint64_t top = ram_top();
    return (uintptr_t)(top < KERNEL_LOW_END ? top : KERNEL_LOW_END);
}

/* Where the kernel heap ends and the page pool begins: the heap keeps KERNEL_HEAP_BYTES after the image. A
 * machine too small for both has no pool: then this is low_top(). */
static uintptr_t pool_start(void)
{
    extern uint8_t _heap_start[];
    uintptr_t split = (uintptr_t)PAGE_ALIGN((uintptr_t)_heap_start + KERNEL_HEAP_BYTES), top = low_top();
    return split + 16 * PAGE_SIZE <= top ? split : top;
}

void platform_ram(uintptr_t *base, uintptr_t *end)
{
    *base = (uintptr_t)phys_to_virt(RAM_BASE);
    *end = pool_start();
}

uint64_t platform_ram_bytes(void) { return ram_top() - RAM_BASE; }

/* The pool: the RAM above the heap up to 4 GB, then all from there up, through the upper half */
bool platform_ram_pool(unsigned n, uintptr_t *base, uintptr_t *end)
{
    uintptr_t start = pool_start(), low = low_top();
    if (start == low) return false;
    if (n == 0) {
        *base = start;
        *end = low;
        return true;
    }
    if (n != 1 || ram_top() <= KERNEL_LOW_END) return false;
    *base = (uintptr_t)phys_to_virt(KERNEL_LOW_END);
    *end = (uintptr_t)phys_to_virt(ram_top());
    return true;
}

void platform_irq(unsigned unused)
{
    for (bool first = true;; first = false) {
        uint32_t ack = gic_ack();
        unsigned irq = ack & 0x3ff;
        if (irq >= 1020) return;                    /* spurious: nothing left */
        irqstat_count(irq, first);
        if (irq == IRQ_IPI) {
            smp_ipi();
        } else if (irq == IRQ_TIMER_VIRT) {
            timer_ack();
            sched_tick();
            syspage_tick();             /* any core that ticks: the boot core may be asleep (the kernel lock is held) */
        } else if (irq == IRQ_UART0) {
            uart_isr();
        } else if (irq >= IRQ_VIRTIO0 && irq < IRQ_VIRTIO0 + VIRTIO_SLOTS) {
            virtio_mmio_isr(irq);
        } else {
            pci_intx_dispatch(irq);
        }
        gic_eoi(ack);
    }
}

/* Names for the interrupt counters (include/irqstat.h) */
void platform_irq_name(unsigned line, char *out, unsigned n)
{
    if (line == IRQ_IPI) strlcpy(out, "ipi", n);
    else if (line == IRQ_TIMER_VIRT) strlcpy(out, "timer", n);
    else if (line == IRQ_UART0) strlcpy(out, "uart", n);
    else if (line >= IRQ_VIRTIO0 && line < IRQ_VIRTIO0 + VIRTIO_SLOTS) {
        static const struct { uint8_t id; const char *name; } devices[] = {
            { 1, "virtio-net" }, { 2, "virtio-blk" }, { 4, "virtio-rng" }, { 16, "virtio-gpu" },
            { 18, "virtio-input" }, { 25, "virtio-sound" },
        };
        uint32_t id = mmio_read32(VIRTIO_BASE + 0x200u * (line - IRQ_VIRTIO0) + 8);     /* DeviceID */
        strlcpy(out, "virtio", n);
        for (unsigned i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
            if (devices[i].id == id) strlcpy(out, devices[i].name, n);
    } else strlcpy(out, "pci-intx", n);
}

void     platform_irq_enable(unsigned irq) { gic_enable(irq); }
void     platform_timer_start(void)     { timer_start(); }
uint64_t platform_time_us(void)         { return timer_now_us(); }
void     platform_console_putc(char c)  { uart_putc_raw(c); }

void platform_delay_us(uint32_t us)
{
    uint64_t end = timer_now_us() + us;
    while (timer_now_us() < end) { }
}

/* PSCI call, by the instruction the device tree names (hvc on QEMU virt, which has no EL3 by default) */
static int64_t psci(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
    register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;
    if (psci_smc) __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "memory");
    else __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "memory");
    return (int64_t)x0;
}
#define PSCI_SYSTEM_OFF   0x84000008u
#define PSCI_SYSTEM_RESET 0x84000009u
#define PSCI_CPU_ON       0xc4000003u

/* QEMU has no register that tells why the machine started. A system reset (PSCI SYSTEM_RESET) keeps the RAM
 * outside the kernel image as it was, and a newly started QEMU has it zeroed, so a mark left in the .noinit
 * section just before the reset tells the two apart at the next boot. */
#define RESET_MARK_SOFTWARE 0x52535431u
static volatile uint32_t reset_mark __attribute__((section(".noinit")));

void platform_reboot(void)
{
    reset_mark = RESET_MARK_SOFTWARE;
    psci(PSCI_SYSTEM_RESET, 0, 0, 0);
    for (;;) arch_idle();
}

void platform_poweroff(void)
{
    reset_mark = 0;
    psci(PSCI_SYSTEM_OFF, 0, 0, 0);
    for (;;) arch_idle();
}

void platform_restart(void) { platform_reboot(); }
void platform_log_flush(void) { usb_log_flush(); }

/* ---- several cores (include/hal.h, docs/kernel/smp.md) ---- */
int platform_cpu_count(void)
{
    if (ncpu > MAX_CPUS)
        kprintf("[smp] %d processors found, %d used: %d over the limit of %d\n", ncpu, MAX_CPUS, ncpu - MAX_CPUS, MAX_CPUS);
    return ncpu ? ncpu : 1;
}

bool platform_cpu_start(int cpu, struct task *idle)
{
    uint64_t entry = virt_to_phys((const void *)(uintptr_t)arch_secondary_entry);
    return psci(PSCI_CPU_ON, cpu_mpidr[cpu], entry, (uintptr_t)idle) == 0;        /* idle: read with the MMU on */
}

void platform_cpu_init(void) { timer_enable(false); gic_cpu_init(); }
void platform_cpu_tick(bool on) { timer_enable(on); }
void platform_timer_sleep(uint64_t us) { timer_oneshot(us); }
void platform_ipi(int cpu) { gic_send_ipi(cpu, cpu_mpidr[cpu]); }

size_t platform_entropy(void *buf, size_t n) { return hw_entropy(buf, n); }

void *platform_exec_addr(void *ram) { return ram; }
void  platform_idle_check(void) { }

/* No hardware watchdog */
bool platform_watchdog_present(void) { return false; }
void platform_watchdog_start(uint32_t timeout_ms) { }
void platform_watchdog_feed(void) { }
void platform_watchdog_stop(void) { }

enum reset_kind platform_reset_reason(unsigned *raw, const char **name)
{
    static bool read;
    static bool software;
    if (!read) {                        /* the mark is consumed by the first call of a boot */
        software = reset_mark == RESET_MARK_SOFTWARE;
        reset_mark = 0;
        read = true;
    }
    if (raw) *raw = software ? 1 : 0;
    if (name) *name = software ? "system reset" : "power-on";
    return software ? RESET_SOFTWARE : RESET_POWERON;
}

/* Root filesystem when QEMU has no disk: a RAM disk. Contents are lost at reboot. It starts as zeros (.bss), so
 * the VFS takes it for a blank disk and formats it. */
#define RD_BLOCK  4096u
#define RD_BLOCKS 1024u                                     /* 4 MB */
static uint8_t ramdisk[RD_BLOCK * RD_BLOCKS] __attribute__((aligned(16)));

#define RD_SECTOR 512u
static bool rd_inside(uint64_t sector, uint32_t count) { return sector <= sizeof(ramdisk) / RD_SECTOR && count <= sizeof(ramdisk) / RD_SECTOR - sector; }
static int rd_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    (void)dev;
    if (!rd_inside(sector, count)) return BLK_EINVAL;
    memcpy(buf, ramdisk + sector * RD_SECTOR, count * RD_SECTOR);
    return 0;
}
static int rd_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    (void)dev;
    if (!rd_inside(sector, count)) return BLK_EINVAL;
    memcpy(ramdisk + sector * RD_SECTOR, buf, count * RD_SECTOR);
    return 0;
}
static int rd_sync(const struct blockdev *dev) { (void)dev; return 0; }

const struct blockdev *vblk_init(void);
bool vblk_undecided(void);
bool platform_is_virtual(void) { return true; }     /* QEMU virt is all there is of it */
extern bool root_on_usb;                           /* update_port.c */

/* ---- the slot the system was started from, for reading the system programs (proc/sysimg.c) ---- */
static const struct blockdev *raw_disk;
static int raw_read(uint64_t addr, void *buf, uint32_t len) { return blk_read_bytes(raw_disk, addr, buf, len); }

/* The whole disk, and where on it the running image lies and how long it is; NULL without the loader */
const struct blockdev *platform_slot(uint64_t *at, uint64_t *size)
{
    const struct ab_handoff *ho = (const struct ab_handoff *)(uintptr_t)AB_HANDOFF_ADDR;
    static uint8_t block[AB_BLOCK] __attribute__((aligned(AB_BLOCK)));
    struct ab_io io = { .read = raw_read };
    struct ab_super sb;
    if (!raw_disk || ho->magic != AB_HANDOFF_MAGIC || ho->crc != ab_crc32(ho, offsetof(struct ab_handoff, crc)) ||
        ho->slot > 1 || ab_super_load(&io, &sb) || raw_read(sb.slot_off[ho->slot], block, sizeof(block))) return NULL;
    const struct ab_image *h = (const struct ab_image *)block;
    if (ab_image_check_header(h, sb.slot_size)) return NULL;
    *at = sb.slot_off[ho->slot] + AB_IMG_HDR;
    *size = h->payload_size;
    return raw_disk;
}

const struct blockdev *platform_rootdev(void)
{
    const struct blockdev *disk = vblk_init();      /* persistent disk if QEMU has one, else the RAM disk below */
    const uint8_t *guid = qemu_boot_disk_guid();    /* tests: as a PC's loader would pass it; normally NULL */
    disks_boot_guid(guid);
    /* No virtio disk: a USB disk (drivers/usb/usb_root.c). With a boot disk GUID only that disk, as on a PC.
     * Virtio disks of which none can be told to be the system are not a reason to take a USB one instead. */
    if (!disk && !vblk_undecided() && (disk = usb_root_wait(guid, 2000)) != NULL) {
        root_on_usb = true;
        kprintf("[blk] the system disk is a USB disk\n");
        usb_log_attach(guid ? guid : usb_root_guid(), NULL);       /* a stick-shaped image: the kernel log goes to its log file */
    }
    raw_disk = disk;
    if (disk) return update_rootdev(disk);
    kprintf("[blk] no disk: the root filesystem is a RAM disk and is lost at reboot\n");
    static const struct blockdev dev = {
        .read = rd_read, .write = rd_write, .sync = rd_sync,
        .sector_size = RD_SECTOR, .max_count = 1024, .sectors = sizeof(ramdisk) / RD_SECTOR,
        .flags = BLK_RAM,
    };
    return &dev;
}
/* Hardware clock: the PL031 of the virt machine (drivers/pl031.c) */
int platform_rtc_read(uint64_t *unix_seconds)  { return pl031_read(RTC_BASE, unix_seconds); }
int platform_rtc_write(uint64_t unix_seconds)  { return pl031_write(RTC_BASE, unix_seconds); }

/* Network: virtio-net if QEMU has the device (drivers/vnet.c), and an Intel controller (drivers/e1000e.c) */
void platform_net_start(void)
{
    if (!drivers_start_all(DRIVER_NET))
        kprintf("[net] no network device (QEMU: -netdev user,id=n0 -device virtio-net-device,netdev=n0)\n");
}

int cmd_rng(struct tty *t, int argc, char **argv);

const struct cmd platform_cmds[] = {
    { "rng", "[test]", "random number generator: state, entropy sources, self test", cmd_rng, 0 },
    { 0 }
};
