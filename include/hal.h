/* Hardware abstraction: everything the portable kernel needs from the CPU architecture
 * (arch/<arch>/) and from the chip or board (soc/<soc>/). See docs/development/porting.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "arch.h"       /* from arch/<arch>/: ARCH_NAME, irq_state_t, arch_irq_mask/unmask/on/flags_on/enabled,
                           arch_current_task, arch_set_current_task, arch_cpu_relax */

struct tty;
struct task;

/* ---- kernel addresses and physical addresses ----
 * A kernel pointer is not a physical address: each architecture has its own maps (arch.h). What is handed to a
 * device, a page table, a CPU that is being started or firmware is a physical address: say so with these.
 * KERNEL_VA_OFFSET is where device registers are reached: physical address + the offset (ARM64 has its own phys_to_virt()). */
#ifndef KERNEL_VA_OFFSET
#define KERNEL_VA_OFFSET 0ull           /* arch.h defines it where it is not 0 */
#endif
#ifndef ARCH_OWN_VIRT_TO_PHYS            /* arch.h has its own where one offset is not enough (amd64) */
static inline uint64_t virt_to_phys(const void *p) { return (uint64_t)(uintptr_t)p - KERNEL_VA_OFFSET; }
static inline void *phys_to_virt(uint64_t pa) { return (void *)(uintptr_t)(pa + KERNEL_VA_OFFSET); }
#endif

/* ---- interrupts and the kernel lock (include/smp.h) ----
 * A core holds the kernel lock exactly while its interrupts are masked. These three keep that rule;
 * everything outside arch/ uses them and never the raw arch_irq_mask/unmask/on. Sections must be short
 * (other cores wait for the lock by spinning) and must nest properly. */
void kernel_lock(void);
void kernel_lock_task(void);            /* kernel_lock() for a task: a task that has been killed stops here */
void kernel_unlock(void);
__attribute__((always_inline)) static inline irq_state_t arch_irq_save(void)
{
    irq_state_t f = arch_irq_mask();
    if (arch_irq_flags_on(f)) kernel_lock_task();
    return f;
}
__attribute__((always_inline)) static inline void arch_irq_restore(irq_state_t f)
{
    if (!arch_irq_flags_on(f)) return;
    kernel_unlock();
    arch_irq_unmask(f);
}
__attribute__((always_inline)) static inline void arch_irq_enable(void)
{
    if (arch_irq_enabled()) return;
    kernel_unlock();
    arch_irq_on();
}

/* ---- architecture ---- */
/* Sleep until the next interrupt. Called with interrupts on. Another core hands work to an idle one only by
 * an interrupt, which stays pending until taken, so none is lost on the way into the sleep. An idle core may
 * sleep for a long time: whatever an architecture uses here must end at any interrupt, and a state that stops
 * the core's timer (on x86 MWAIT deeper than C1 without ARAT) must not be entered. */
void  arch_idle(void);
void  arch_yield(void);                 /* trap into the kernel and reschedule */
void  arch_cpu_name(char *out, size_t n);   /* name of the processor this runs on, for people to read (CPU_NAME_MAX) */
/* The CRC32 instructions (arm64, optional in ARMv8.0; false on amd64). Asked of one core: it assumes that all
 * cores are alike. */
bool  arch_has_crc32(void);
/* Random bytes from a CPU instruction (arm64: RNDR, amd64: RDSEED): writes up to n bytes, returns how many.
 * 0 if the CPU has no such instruction. */
size_t arch_entropy(void *buf, size_t n);
/* Make a range of physical device memory (a BAR, a firmware table, a framebuffer) accessible and return a
 * pointer to it; NULL if this architecture cannot map it. IO_WRITE_COMBINE is a hint for framebuffers. */
/* IO_CACHED: ordinary cacheable memory behind a BAR (memory the host shares with a virtual GPU). On arm64 the
 * address and size must then be multiples of 2 MB, and the range stays cacheable. */
enum { IO_UNCACHED, IO_WRITE_COMBINE, IO_CACHED };
void *arch_map_io(uint64_t phys, size_t size, int cache);
uint64_t platform_ram_top(void);        /* amd64: the first address above all RAM */
void  arch_print_interrupted(void);     /* inside an interrupt: print where the interrupted code was */
/* Build the initial context so that the first switch to the task calls entry(fn, arg).
 * Returns the saved stack pointer for struct task. */
void *arch_stack_init(void *stack_top, void (*entry)(void (*fn)(void *), void *arg),
                      void (*fn)(void *), void *arg);

/* ---- platform ---- */
/* Several cores (docs/kernel/smp.md). A platform with one core provides none of these: the defaults in
 * kernel/smp.c report one core. All are called with interrupts masked.
 *   platform_cpu_count   cores the machine has (the kernel uses at most MAX_CPUS)
 *   platform_cpu_start   start core 'cpu' (1..count-1) at arch_secondary_entry with 'idle' as its argument;
 *                        false if it cannot be started
 *   platform_cpu_init    on the started core itself: its interrupt controller interface, the
 *                        inter-processor interrupt and its tick source (left off)
 *   platform_cpu_tick    turn the calling core's periodic sched_tick() on or off (the boot core's is
 *                        started by platform_timer_start)
 *   platform_timer_sleep boot core only: stop the periodic tick and ask for one sched_tick() in 'us'
 *                        microseconds, or none for 0; it may come early (the caller asks again). Asked while
 *                        idle, and while busy for a sleeper due before the next tick.
 *                        platform_cpu_tick(true) starts the periodic tick again. A platform that cannot does
 *                        nothing and keeps ticking, as one does that needs the tick for the moment
 *   platform_ipi         raise the inter-processor interrupt on core 'cpu'; its handler calls smp_ipi() */
int      platform_cpu_count(void);
bool     platform_cpu_start(int cpu, struct task *idle);
void     platform_cpu_init(void);
void     platform_cpu_tick(bool on);
void     platform_timer_sleep(uint64_t us);
void     platform_ipi(int cpu);
void     platform_cpus_started(void);        /* optional: smp_init() is done with the other cores */
/* optional: battery, charger and lid as /proc/power shows them (docs/system/filesystem.md); its length */
int      platform_power_status(char *b, int max);
/* optional: temperatures and fans as /proc/sensors shows them; its length */
int      platform_sensors_status(char *b, int max);
/* Before the machine is handed to another kernel or switched off, after smp_stop_others(), on the boot core:
 * stop the other cores so that they run nothing. False: one did not confirm. */
bool     platform_cpus_park(void);
/* Do all cores answer just now? Asked while the system can still carry on, before a shutdown that needs them to. */
bool     platform_cpus_answer(void);

extern const char platform_name[];
void     platform_init(void);           /* clocks, watchdogs, interrupt controller, console */
void     platform_timer_start(void);    /* start calling sched_tick() TICK_HZ times per second (boot core) */
uint64_t platform_time_us(void);        /* monotonic time: the CPU counter in microseconds, as micros() in programs */
/* How often the counter behind it was read lower than a value already handed out, and by how much at most.
 * platform_time_us() hides these steps; the numbers keep them visible (/proc/clock). */
extern uint32_t time_steps_back, time_worst_back_us;
void     platform_delay_us(uint32_t us);
void     platform_reboot(void) __attribute__((noreturn));       /* reset at once: the crash path too */
/* The ordered ways down, called by kernel/power.c when everything is on disk: they stop the devices first */
void     platform_restart(void) __attribute__((noreturn));
void     platform_poweroff(void) __attribute__((noreturn));     /* switch the machine off */
void     platform_log_flush(void);                              /* the kernel log so far reaches its file, if any */
/* Hardware entropy for the kernel CSPRNG (lib/random.c): fill buf with up to n bytes from a true random
 * source and return how many were written. 0 means "no source (yet)"; never return made-up bytes. */
size_t   platform_entropy(void *buf, size_t n);
/* The usual implementation (drivers/vrng.c): virtio-rng and arch_entropy(), XORed where both deliver */
size_t   hw_entropy(void *buf, size_t n);
unsigned platform_cpu_mhz(void);
/* The kernel heap's first range of RAM, [*base, *end), from what the machine reports (device tree, firmware
 * memory map); it ends where the page pool of user processes begins. If the range holds the kernel image, free
 * memory starts at the linker script's _heap_start; if the image lies elsewhere (amd64), the whole range is free.
 * A platform that cannot ask returns the range fixed in its linker script. */
void     platform_ram(uintptr_t *base, uintptr_t *end);
/* RAM beyond that one range, for the kernel heap: the n-th further range as kernel addresses, already mapped;
 * false when there is none. A platform with one range provides nothing (kernel/heap.c). */
bool     platform_ram_more(unsigned n, uintptr_t *base, uintptr_t *end);
/* How much RAM the machine has, for limits that grow with it (open files, sockets, caches): not the range above,
 * which may be the kernel heap's share only. */
uint64_t platform_ram_bytes(void);
/* The RAM left for the page pool of user processes (proc/page.c): the n-th range, all of the usable RAM that the
 * heap does not have, never overlapping the heap's ranges, as kernel addresses, mapped, those below 4 GB first.
 * False when there is no n-th range: a machine with none has no pool, and the heap gets everything. */
bool     platform_ram_pool(unsigned n, uintptr_t *base, uintptr_t *end);
void     platform_console_putc(char c); /* polled, usable with interrupts off */
void    *platform_exec_addr(void *ram);  /* the address at which code stored at 'ram' can be executed */
void     platform_idle_check(void);     /* called by the idle task before each sleep */
extern struct tty console_tty;          /* interactive console */

/* Hardware watchdog: resets the chip unless platform_watchdog_feed() is called within timeout_ms.
 * Disabled at boot. start(0) is the same as stop. Starting it again re-programs and feeds it. */
bool     platform_watchdog_present(void);    /* false: the three calls below do nothing on this machine */
void     platform_watchdog_start(uint32_t timeout_ms);
void     platform_watchdog_feed(void);
void     platform_watchdog_stop(void);

/* Why the chip started. 'raw' (optional) gets the chip's own code, 'name' (optional) its mnemonic. */
enum reset_kind { RESET_UNKNOWN, RESET_POWERON, RESET_SOFTWARE, RESET_WATCHDOG, RESET_BROWNOUT, RESET_OTHER };
enum reset_kind platform_reset_reason(unsigned *raw, const char **name);
const char *arch_trap_name(uint32_t cause);     /* exception cause number -> text */

/* A disk, or a partition of one. Addresses and counts are in sectors; buf needs no alignment.
 *
 * read, write   whole sectors, 1..max_count of them per call, inside the device. 0 or a BLK_E* error.
 * sync          returns when every write that has returned is on stable storage. It may take seconds and
 *               the driver may give up (BLK_EIO); a failed sync must reach whoever asked for durability.
 *               A device without a volatile cache returns 0 at once. Never NULL.
 * release       NULL for devices that never go away. A removable device stays valid, answering
 *               BLK_ENODEV, until its single holder (the file system at unmount) calls release.
 * flags         constant after the device is handed out; a driver that cannot tell whether there is a
 *               write cache says BLK_WRITE_CACHE and flushes.
 *
 * Calls may come from several tasks (the file system, the updater); the driver serialises them with its
 * own rmutex. Lock order: the VFS lock, then the driver lock, never the other way round. Callers never
 * call with interrupts masked. The driver waits for the device asleep on a semaphore that its interrupt
 * handler posts, or by polling with interrupts on; it never busy-waits with interrupts masked (the one
 * exception is the boot CPU before multitasking starts). While the file system waits in sync() it holds
 * the VFS lock, so other file calls wait too.
 * Any call can fail. After BLK_ENODEV the device is gone for good: no retry, nothing cached counts as
 * written. Writes into a protected range (the A/B system area, docs/system/updates.md) fail with BLK_EROFS. */
struct blockdev {
    int  (*read)(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count);
    int  (*write)(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count);
    int  (*sync)(const struct blockdev *dev);
    void (*release)(const struct blockdev *dev);
    uint32_t sector_size;               /* bytes: 512 or 4096 */
    uint32_t max_count;                 /* most sectors in one call; at least 4096 bytes worth */
    uint64_t sectors;                   /* size of the device */
    uint32_t flags;                     /* BLK_* below */
    void    *ctx;                       /* the driver's own */
};
#define BLK_WRITE_CACHE 1u              /* a write may still be in a volatile cache when it returns: sync() matters */
#define BLK_NO_FLUSH    2u              /* ... and the device cannot flush it: sync() does nothing */
#define BLK_REMOVABLE   4u
#define BLK_READONLY    8u
#define BLK_RAM         32u             /* the data is in memory: holding writes back would only cost a copy */
#define BLK_KEEP_BLANK  16u             /* never format this device on its own, even if it looks blank */
#define BLK_EIO     (-5)                /* this request failed */
#define BLK_ENODEV  (-19)               /* the device is gone; every later call returns this too */
#define BLK_EINVAL  (-22)               /* outside the device, count 0 or above max_count, unaligned bytes */
#define BLK_ESHUTDOWN (-108)            /* block_shutdown() was called: no more writes and syncs */
#define BLK_EROFS   (-30)               /* read-only device or protected range */
/* For callers that think in bytes (lib/blockio.c). Both split long runs by max_count. Reads may start and
 * end anywhere. Writes must cover whole sectors (else BLK_EINVAL): there is no silent read-modify-write. */
int blk_read_bytes(const struct blockdev *dev, uint64_t addr, void *buf, uint32_t len);
int blk_write_bytes(const struct blockdev *dev, uint64_t addr, const void *buf, uint32_t len);
/* Last step before power off or restart, after the file system is unmounted. From this call on every new
 * write and sync fails at once with BLK_ESHUTDOWN; reads still work. A write already at the device finishes,
 * then the device's cache is flushed. Returns 0 when everything accepted is on stable storage (or there is no
 * disk), else a BLK_E* error: it never reports success after a reset that may have lost writes. Bounded by
 * the driver's time limits. There is no way back short of a restart. */
int block_shutdown(void);
const struct blockdev *platform_rootdev(void);  /* NULL if the platform has no storage */

/* Add the platform's network interfaces to lwIP: start the link drivers (DRIVER_NET, include/driver.h). May add
 * none. Called once: in the tcpip thread as the stack comes up, or with driver modules (MODULES=1) from the init
 * task after they are loaded. */
void platform_net_start(void);
