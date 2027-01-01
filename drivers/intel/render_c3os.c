/* The render side of the Intel GPU as the driver behind /dev/gpu0 on a PC: the glue between render.c, the engine
 * back end (execlists.c) and the kernel. Built with IGD_RENDER=1 (soc/qemu-pc/soc.mk,
 * docs/intel-render-design.md, "On a PC").
 *
 * Nothing is written to the GPU before a program submits a batch; at boot only its PCI configuration and the
 * DMA remapping state are read.
 *
 * Run on one PC, a Rocket Lake UHD 730 (docs/intel-render-design.md, "Measured on the PC"). */
#include "kernel.h"
#include "hal.h"
#include "page.h"
#include "pci.h"
#include "iommu.h"
#include "proc.h"
#include "gpu.h"
#include "ksync.h"
#include "arch.h"
#include "chip.h"
#include "execlists.h"
#include "c3os.h"
#include "vfs.h"
#include "igd_regs.h"
#include "igd.h"
#include "igd_guard.h"
#include "intel_gpu.h"
#include "render_guard.h"
#include "render.h"
#include "privtest.h"
#include "tests.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#if defined(IGD_DUMP) && IGD_DUMP
#error "render_c3os.c writes the GPU: a register dump build (IGD_DUMP=1) must not contain it"
#endif

/* IGD_CLOCK=1: the driver asks for the GT clock. Off until the real PC has shown that it is wanted: the clock is then
 * left as the firmware or the last kernel had it. */
#ifndef IGD_CLOCK
#define IGD_CLOCK       0
#endif

#define PCI_CAP_PM      0x01
#define MMIO_SIZE       (16u << 20)

static uintptr_t mmio;
static const struct pci_dev *gpu_dev;
static struct igd_execlists engines;
static const struct igd_engine *active;         /* what the driver submits through */
static struct igd_gpu_info info;
static struct rmutex render_lock = RMUTEX_INIT, engine_lock = RMUTEX_INIT;

/* ---- struct igd_mem ---- */

static void *mem_page(void *ctx) { return gpu_page_alloc(); }

/* A GPU that could not be reset may still write anywhere it was allowed to: those pages stay taken */
static void mem_page_free(void *ctx, void *page)
{
    if (!igd_execlists_lost(&engines)) gpu_page_free(page);
}

static uint64_t mem_phys(void *ctx, const void *page) { return virt_to_phys(page); }

static void mem_flush(void *ctx, const void *at, size_t n)
{
    __asm__ volatile("mfence" ::: "memory");
    for (uintptr_t a = (uintptr_t)at & ~(uintptr_t)63; a < (uintptr_t)at + n; a += 64)
        __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

static void mem_invalidate(void *ctx, uint64_t pml4) { igd_execlists_invalidate(&engines, pml4); }
static void *mem_alloc(void *ctx, size_t n) { return kmalloc_owner(n, OWNER_KERNEL); }
static void mem_free(void *ctx, void *p) { kfree(p); }
/* The program that asks: its user and its application, or its process where it has none */
static uint32_t mem_owner(void *ctx)
{
    const struct proc *p = proc_current();
    uint32_t h = 2166136261u ^ (current_task ? current_task->uid : 0);
    if (p && p->app_id[0])
        for (const char *c = p->app_id; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    else if (current_task) h = (h ^ (uint32_t)(current_task->app ? current_task->app : current_task->id)) * 16777619u;
    return h;
}

static void mem_lock(void *ctx) { rmutex_lock(&render_lock); }
static void mem_unlock(void *ctx) { rmutex_unlock(&render_lock); }

static uint64_t mem_time_us(void *ctx) { return platform_time_us(); }

static void mem_times(void *ctx, bool composer, const struct igd_submit_times *t)
{
    kprintf("[igd-render] %s: %u jobs, mean us: prepare %u, place %u, waiting %u, start %u, run %u; longest %u\n",
            composer ? "composer" : "programs", (unsigned)t->jobs, (unsigned)(t->prepare_us / t->jobs),
            (unsigned)(t->place_us / t->jobs), (unsigned)(t->deps_us / t->jobs), (unsigned)(t->queue_us / t->jobs),
            (unsigned)(t->run_us / t->jobs), (unsigned)t->longest_us);
}

static struct igd_mem mem = {
    .page = mem_page, .page_free = mem_page_free, .phys = mem_phys, .flush = mem_flush, .invalidate = mem_invalidate,
    .alloc = mem_alloc, .free = mem_free, .lock = mem_lock, .unlock = mem_unlock, .owner = mem_owner,
    .time_us = mem_time_us, .times = mem_times,
    .from_user = gpu_from_user, .to_user = gpu_to_user,
};

/* ---- struct igd_hw ---- */

/* Above every byte of memory, rounded up generously; a platform that cannot say: every address counts */
static uint64_t ram_top(void)
{
    uint64_t top = platform_ram_top(), limit = 1ull << 32;
    if (!top) return ~0ull;
    while (limit < top) limit <<= 1;
    return limit;
}

static uint32_t hw_rd(void *ctx, uint32_t reg) { return mmio_read32(mmio + reg); }
static void hw_wr(void *ctx, uint32_t reg, uint32_t v) { mmio_write32(mmio + reg, v); }
static uint64_t hw_time_us(void *ctx) { return platform_time_us(); }
static bool hw_root(void *ctx) { return igd_guard_caller_is_root(); }
static void hw_delay_us(void *ctx, uint32_t us) { platform_delay_us(us); }
static void hw_sleep_ms(void *ctx, uint32_t ms) { task_sleep(ms); }

static bool hw_dma_direct(void *ctx)
{
    return iommu_translation(0, gpu_dev->bus, gpu_dev->devfn) == IOMMU_OFF;
}

static bool hw_powered(void *ctx)
{
    unsigned pm = pci_find_cap(gpu_dev, PCI_CAP_PM, 0);
    return !pm || !(pci_cfg_r16(gpu_dev, pm + 4) & 3);     /* PMCSR bits 1:0: D0 */
}

/* The display driver's screen buffers, where this image has that driver (igd_c3os.c) */
static bool hw_screen_range(void *ctx, int which, uint32_t *from, uint32_t *to)
{
    return intel_igd_screen_range(which, from, to);
}

static void hw_lock(void *ctx) { rmutex_lock(&engine_lock); }
static void hw_unlock(void *ctx) { rmutex_unlock(&engine_lock); }
static bool hw_try_lock(void *ctx) { return rmutex_trylock(&engine_lock); }

/* The GT clock goes down from the "timer" task, after the batches have stopped */
static void clock_idle(void *arg) { igd_execlists_idle(&engines); }
static struct ktimer clock_timer = { .fn = clock_idle };
static void hw_idle_timer(void *ctx, uint32_t us) { ktimer_start(&clock_timer, us, false); }

static void hw_log(void *ctx, const char *what, uint32_t value)
{
    kprintf("[igd-render] %s (0x%x)\n", what, (unsigned)value);
}

static void hw_entry(void *ctx, uint32_t index, uint64_t value)
{
    kprintf("[igd-render]   global GTT entry 0x%05x = 0x%08x%08x\n", (unsigned)index, (unsigned)(value >> 32), (unsigned)value);
}

/* Guarded mode only. After each announcement, so that the screen and an open SSH session can show it */
#ifndef IGD_RENDER_STEP_MS
#define IGD_RENDER_STEP_MS 1500
#endif

static void hw_step(void *ctx, const char *what)
{
    static unsigned steps;
    kprintf("[igd-render] step %u: %s\n", ++steps, what);
    igd_guard_step();
    task_sleep(IGD_RENDER_STEP_MS);
}

/* For the display driver's glue: no batch and no forcewake of the render side's while it looks at the engines */
void intel_render_engines_lock(void) { rmutex_lock(&engine_lock); }
void intel_render_engines_unlock(void) { rmutex_unlock(&engine_lock); }

/* For the display driver's glue (igd_c3os.c), before a kexec, a restart or a power-off: it is the one thing of this
 * GPU the system calls then. False: the GPU may still reach memory, only a reset of the machine may follow. */
bool intel_render_shutdown(void) { return !active || igd_execlists_shutdown(&engines); }

/* ---- the mode, the tests of this machine, and who may submit ---- */

APP_DEFINE(igdmode, "[guarded|normal]", "Intel GPU: show or choose how batches are run", CMD_ROOT, 0)
{
    if (!active) { printf("igdmode: no Intel GPU was taken\n"); return 1; }
    if (argc == 2 && (!strcmp(argv[1], "normal") || !strcmp(argv[1], "guarded"))) {
        int err = igd_render_guard_normal(argv[1][0] == 'n');
        if (err) {
            printf("igdmode: not changed (%d)%s\n", err, err == -C3_EBUSY ? ": close the programs that use the GPU" : "");
            return 1;
        }
    } else if (argc != 1) { printf("usage: igdmode [guarded|normal]\n"); return 2; }
    printf("igdmode: %s\n", igd_render_guard_is_normal() ? "normal" : "guarded");
    return 0;
}

/* ---- the GT clock ---- */

#define CLOCK_SAMPLE_MS     5
#define CLOCK_MAX_S         60

static void clock_say_lost(void)
{
    printf("igdclock: the GPU is LOST: RPNSWREQ, RP_CONTROL and RC_CONTROL are not read; their figures show as 0\n");
}

static void clock_say_limits(const char *what, uint32_t bits)
{
    char names[128];
    printf("%s %s", what, igd_clock_limit_names(bits, names, sizeof(names)));
}

static void clock_show(void)
{
    struct igd_clock_reading r;
    struct igd_clock_range range;
    igd_execlists_clock(&engines, &r, true);
    if (r.lost) clock_say_lost();
    printf("igdclock: actual %u MHz, requested %u MHz\n", (unsigned)igd_clock_mhz(igd_clock_actual(r.status)),
           (unsigned)igd_clock_mhz(igd_clock_requested(r.request)));
    if (igd_clock_range_of(r.cap, &range))
        printf("igdclock: range RPn %u, RP1 %u, RP0 %u MHz\n", (unsigned)igd_clock_mhz(range.rpn),
               (unsigned)igd_clock_mhz(range.rp1), (unsigned)igd_clock_mhz(range.rp0));
    else printf("igdclock: range not usable\n");
    printf("igdclock: GT %s, RC6 %s; ring %u MHz, memory %u MHz\n", igd_clock_in_rc6(r.core) ? "asleep (RC6)" : "awake",
           r.rc_control & 1u << 31 || r.rc_control & 1u << 18 ? "enabled" : "not enabled",
           (unsigned)igd_clock_ring_mhz(r.sa), (unsigned)igd_clock_memory_mhz(r.sa));
    if (!IGD_CLOCK) printf("igdclock: the driver leaves the clock alone (built without IGD_CLOCK=1)\n");
    else if (!engines.clock.on) printf("igdclock: the driver has not taken the clock (no program on the GPU)\n");
    else printf("igdclock: the driver asked for %u MHz\n", (unsigned)igd_clock_mhz(engines.clock.asked));
    clock_say_limits("igdclock: limited now by", r.limits & 0xffff);
    clock_say_limits("; since the machine or the firmware cleared it:", r.limits >> 16);
    printf("\nigdclock: RP_STATE_CAP 0x%08x RPNSWREQ 0x%08x RP_CONTROL 0x%08x RPSTAT1 0x%08x LIMITS 0x%08x\n",
           (unsigned)r.cap, (unsigned)r.request, (unsigned)r.control, (unsigned)r.status, (unsigned)r.limits);
    printf("igdclock: GT_CORE_STATUS 0x%08x RC_CONTROL 0x%08x RC6_TIME 0x%08x SA_PERF_STATUS 0x%08x\n",
           (unsigned)r.core, (unsigned)r.rc_control, (unsigned)r.rc6_time, (unsigned)r.sa);
}

static void clock_line(const char *what, const struct igd_clock_stats *s)
{
    printf("igdclock: %s: actual %u to %u MHz, mean %u (%u of %u samples awake), requested %u to %u MHz, ", what,
           (unsigned)igd_clock_mhz(s->actual_min), (unsigned)igd_clock_mhz(s->actual_max),
           (unsigned)igd_clock_mhz(s->awake ? (uint32_t)(s->actual_sum / s->awake) : 0), (unsigned)s->awake,
           (unsigned)s->samples, (unsigned)igd_clock_mhz(s->request_min), (unsigned)igd_clock_mhz(s->request_max));
    clock_say_limits("limits", s->limits & 0xffff);
    printf("\nigdclock: %s: RC6 %u ms (%u of %u samples), ring %u to %u MHz, memory %u to %u MHz\n", what,
           (unsigned)(s->rc6_us / 1000), (unsigned)s->in_rc6, (unsigned)s->samples, (unsigned)s->ring_min,
           (unsigned)s->ring_max, (unsigned)s->memory_min, (unsigned)s->memory_max);
}

/* Samples without forcewake and without a lock, so that the load beside it is neither woken nor made to wait */
static void clock_watch(unsigned seconds)
{
    struct igd_clock_stats all = { 0 };
    bool said_lost = false;
    for (unsigned s = 0; s < seconds; s++) {
        struct igd_clock_stats second = { 0 };
        uint64_t end = platform_time_us() + 1000000;
        do {
            struct igd_clock_reading r;
            igd_execlists_clock(&engines, &r, false);
            if (r.lost && !said_lost) { clock_say_lost(); said_lost = true; }
            igd_clock_sample(&second, &r);
            igd_clock_sample(&all, &r);
            task_sleep(CLOCK_SAMPLE_MS);
        } while (platform_time_us() < end);
        char what[24];
        ksnprintf(what, sizeof(what), "second %u", s + 1);
        clock_line(what, &second);
    }
    clock_line("all", &all);
}

APP_DEFINE(igdclock, "[seconds]", "Intel GPU: show the GT clock, or sample it for some seconds (reads only)", CMD_ROOT, 0)
{
    if (!active) { printf("igdclock: no Intel GPU was taken\n"); return 1; }
    unsigned seconds = 0;
    if (argc == 2)
        for (const char *p = argv[1]; *p && seconds <= CLOCK_MAX_S; p++)
            seconds = *p >= '0' && *p <= '9' ? seconds * 10 + (unsigned)(*p - '0') : CLOCK_MAX_S + 1;
    if (argc > 2 || (argc == 2 && (!seconds || seconds > CLOCK_MAX_S))) {
        printf("usage: igdclock [seconds, 1 to %u]\n", CLOCK_MAX_S);
        return 2;
    }
    if (seconds) clock_watch(seconds);
    else clock_show();
    return 0;
}

#if !IGD_RENDER_TEST
/* What this boot has seen pass, on both engines. Programs without root are let in only with all five. */
#define PASSED_PERMISSION   1u
#define PASSED_HANG         2u
#define PASSED_ISOLATION    4u
#define PASSED_SPECIAL      8u
#define PASSED_DENY         16u
#define PASSED_ALL          31u
static unsigned passed;

/* To the terminal and to the log */
static void test_say(void *ctx, const char *what, uint32_t value)
{
    printf("%s: %s (0x%x)\n", (const char *)ctx, what, (unsigned)value);
    kprintf("[%s] %s (0x%x)\n", (const char *)ctx, what, (unsigned)value);
}

APP_DEFINE(igdperm, "", "Intel GPU: try what a program's batch may not do, and say whether it was blocked", CMD_ROOT, 0)
{
    if (!active) { printf("igdperm: FAIL: no Intel GPU was taken\n"); return 1; }
    int worst = PRIV_BLOCKED;
    passed &= ~PASSED_PERMISSION;
    for (int copy = 0; copy < 2 && worst != PRIV_OPEN; copy++) {
        test_say("igdperm", copy ? "copy engine" : "render engine", 0);
        int result = igd_priv_test(&engines, active, &mem, copy ? I915_ENGINE_CLASS_COPY : I915_ENGINE_CLASS_RENDER,
                                   test_say, "igdperm");
        if (result == PRIV_OPEN || result < 0) worst = result;
        if (result < 0) break;
    }
    if (worst == PRIV_BLOCKED) passed |= PASSED_PERMISSION;
    printf("igdperm: %s\n", worst == PRIV_BLOCKED ? "PASS: BLOCKED on both engines" : worst == PRIV_OPEN ?
           "FAIL: OPEN, a batch got through" : "FAIL: INCONCLUSIVE, nothing is known");
    return worst == PRIV_BLOCKED ? 0 : 1;
}

/* One of the tests of tests.h on the render and then the copy engine */
static int machine_test(const char *name, int (*test)(const struct gputest *, uint8_t), unsigned bit)
{
    if (!active) { printf("%s: FAIL: no Intel GPU was taken\n", name); return 1; }
    struct gputest t = { &engines, active, &mem, test_say, (void *)name };
    passed &= ~bit;
    int result = GPUTEST_PASS;
    /* a leak on one engine is no harm to look for on the other: igdiso says all it finds in one run */
    for (int copy = 0; copy < 2 && (result == GPUTEST_PASS || (result == GPUTEST_FAIL && bit == PASSED_ISOLATION)); copy++) {
        test_say((void *)name, copy ? "copy engine" : "render engine", 0);
        int r = test(&t, copy ? I915_ENGINE_CLASS_COPY : I915_ENGINE_CLASS_RENDER);
        if (r != GPUTEST_PASS) result = r;
    }
    if (result == GPUTEST_PASS) passed |= bit;
    printf("%s: %s\n", name, result == GPUTEST_PASS ? "PASS on both engines" : result == GPUTEST_FAIL ? "FAIL" :
           "FAIL: INCONCLUSIVE, nothing is known");
    return result == GPUTEST_PASS ? 0 : 1;
}

APP_DEFINE(igdhang, "", "Intel GPU: run batches that never end and see that only they are stopped", CMD_ROOT, 0)
{
    return machine_test("igdhang", igd_hang_test, PASSED_HANG);
}

APP_DEFINE(igdiso, "", "Intel GPU: see that a program reads nothing the last one left", CMD_ROOT, 0)
{
    return machine_test("igdiso", igd_isolation_test, PASSED_ISOLATION);
}

APP_DEFINE(igdspec, "", "Intel GPU: try the commands the manual leaves open", CMD_ROOT, 0)
{
    return machine_test("igdspec", igd_special_test, PASSED_SPECIAL);
}

APP_DEFINE(igddeny, "[look]", "Intel GPU: see that a batch cannot reach the registers the driver denies", CMD_ROOT, 0)
{
    if (argc == 2 && !strcmp(argv[1], "look")) {
        if (!active) { printf("igddeny: FAIL: no Intel GPU was taken\n"); return 1; }
        struct gputest t = { &engines, active, &mem, test_say, (void *)"igddeny" };
        int err = igd_deny_look(&t);
        printf("igddeny: %s\n", err ? "FAIL: the registers could not be read" : "looked, nothing was tried; the engines were taken over for it");
        return err ? 1 : 0;
    }
    if (argc != 1) { printf("usage: igddeny [look]\n"); return 2; }
    int failed = machine_test("igddeny", igd_deny_test, PASSED_DENY);
    if (!failed && engines.deny.inferred)
        printf("igddeny: PASS, by inference: see which of 0x18590 and 0x185a0 is inferred, and on which engine\n");
    return failed;
}

APP_DEFINE(igddefault, "[on|off]", "Intel GPU: whether a new context starts from the default state (for debugging)", CMD_ROOT, 0)
{
    if (argc == 2 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) {
        if (!igd_execlists_at_rest(&engines)) { printf("igddefault: not changed: close the programs that use the GPU\n"); return 1; }
        engines.no_default = argv[1][1] == 'f';
        if (engines.no_default) passed = 0, igd_render_guard_programs(false);
    } else if (argc != 1) { printf("usage: igddefault [on|off]\n"); return 2; }
    printf("igddefault: %s\n", engines.no_default ? "off" : "on");
    return 0;
}

APP_DEFINE(igdaccess, "[root|programs]", "Intel GPU: who may submit: root only, or every program with the gpu permission", CMD_ROOT, 0)
{
    if (argc == 2 && !strcmp(argv[1], "programs")) {
        if (passed != PASSED_ALL || engines.no_default || !igd_render_guard_is_normal()) {
            printf("igdaccess: refused:%s%s%s%s%s%s have not passed since this boot, or the mode is guarded\n",
                   passed & PASSED_PERMISSION ? "" : " igdperm", passed & PASSED_HANG ? "" : " igdhang",
                   passed & PASSED_ISOLATION ? "" : " igdiso", passed & PASSED_SPECIAL ? "" : " igdspec",
                   passed & PASSED_DENY ? "" : " igddeny",
                   passed == PASSED_ALL ? " the tests" : "");
            return 1;
        }
        igd_render_guard_programs(true);
    } else if (argc == 2 && !strcmp(argv[1], "root")) igd_render_guard_programs(false);
    else if (argc != 1) { printf("usage: igdaccess [root|programs]\n"); return 2; }
    printf("igdaccess: %s\n", igd_render_guard_has_programs() ? "programs with the gpu permission" : "root only");
    return 0;
}
#endif

/* ---- start ---- */

/* The registers, found by reading the configuration space only: the firmware left the device enabled */
static void *map_registers(const struct pci_dev *d)
{
    uint32_t cmd = pci_cfg_r32(d, IGD_PCI_COMMAND);
    if (!(cmd & 0x2) || !(cmd & 0x4)) return NULL;      /* memory space, bus master */
    return pci_map_firmware_bar(d, 0, MMIO_SIZE);
}

/* ---- ggttdump: the table and what the choice of a range reads, to a file. Reads only, no forcewake, so what
 * lives in the GT domain (engine and fence registers) reads as 0. tests/host/ggtt_check.c reads the file. ---- */

struct dump_head { char magic[8] __attribute__((nonstring)); uint32_t entries, nregs; uint64_t ram_top; };
#define DUMP_REGS       128

static unsigned dump_registers(uint32_t (*out)[2])
{
    unsigned n = 0;
#define REG(r)  do { out[n][0] = (r); out[n][1] = mmio_read32(mmio + (r)); n++; } while (0)
    REG(IGD_PWR_WELL_CTL1);
    REG(IGD_PWR_WELL_CTL2);
    for (int p = 0; p < IGD_NUM_PIPES; p++) {
        for (int k = 0; k < IGD_NUM_PLANES; k++) {
            REG(IGD_PLANE_CTL_N(p, k));
            REG(IGD_PLANE_SIZE_N(p, k));
            REG(IGD_PLANE_STRIDE_N(p, k));
            REG(IGD_PLANE_SURF_N(p, k));
            REG(IGD_PLANE_SURFLIVE_N(p, k));
        }
        REG(IGD_CUR_CTL(p));
        REG(IGD_CUR_BASE(p));
        REG(IGD_CUR_SURFLIVE(p));
    }
#undef REG
    return n;
}

static bool put(int fd, const void *data, uint32_t n) { return vfs_write(fd, data, n) == (int)n; }

APP_DEFINE(ggttdump, "<file>", "write the Intel GPU's global GTT to a file (reads only)", CMD_ROOT, 0)
{
    if (argc != 2) { printf("usage: ggttdump <file>\n"); return 2; }
    if (!mmio) { printf("ggttdump: no Intel GPU was taken\n"); return 1; }
    static uint32_t regs[DUMP_REGS][2];
    static uint64_t block[512];
    struct dump_head head = { .magic = "SENGGTT1", .ram_top = ram_top() };
    unsigned ggms = pci_cfg_r16(gpu_dev, IGD_PCI_GGC) >> IGD_GGC_GGMS_SHIFT & IGD_GGC_GGMS_MASK;
    head.entries = ggms ? (1u << 20 << ggms) / 8 : 0;
    head.nregs = dump_registers(regs);
    int fd = vfs_open(argv[1], VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) { printf("ggttdump: cannot open %s\n", argv[1]); return 1; }
    bool ok = put(fd, &head, sizeof(head)) && put(fd, regs, head.nregs * sizeof(regs[0]));
    for (uint32_t at = 0; ok && at < head.entries; at += 512) {
        for (unsigned i = 0; i < 512; i++) {
            uint32_t reg = IGD_GGTT_OFFSET + (at + i) * 8;
            block[i] = mmio_read32(mmio + reg) | (uint64_t)mmio_read32(mmio + reg + 4) << 32;
        }
        ok = put(fd, block, sizeof(block));
    }
    ok &= !vfs_close(fd);
    printf("ggttdump: %u entries %s %s\n", (unsigned)head.entries, ok ? "written to" : "NOT written to", argv[1]);
    return ok ? 0 : 1;
}

bool intel_render_init(void)
{
    const struct pci_dev *d = pci_at(0, 2, 0);
    if (!d || d->class != 0x03 || !igd_match(d->vendor, d->device)) return false;
    info = (struct igd_gpu_info){ .device_id = d->device, .revision = d->revision };
    if (!igd_chip_from_table(&info)) {
        kprintf("[igd-render] %04x: the figures of this chip are not known: not started\n", d->device);
        return false;
    }
    gpu_dev = d;
    void *regs = map_registers(d);
    if (!regs) {
        kprintf("[igd-render] 00:02.0 is not enabled or its registers cannot be mapped: not started\n");
        return false;
    }
    mmio = (uintptr_t)regs;
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    mem.ram = (uint64_t)total_kb * 1024;
    struct igd_hw hw = {
        .rd = hw_rd, .wr = hw_wr, .time_us = hw_time_us, .delay_us = hw_delay_us, .sleep_ms = hw_sleep_ms,
        .dma_direct = hw_dma_direct, .powered = hw_powered, .screen_range = hw_screen_range,
        .lock = hw_lock, .unlock = hw_unlock, .try_lock = hw_try_lock, .log = hw_log, .entry = hw_entry,
        .step = hw_step, .root = hw_root,
    };
    if (IGD_CLOCK) {
        ktimer_init();
        hw.idle_timer = hw_idle_timer;
    }
    unsigned ggms = pci_cfg_r16(gpu_dev, IGD_PCI_GGC) >> IGD_GGC_GGMS_SHIFT & IGD_GGC_GGMS_MASK;
    hw.ggtt_entries = ggms ? (1u << 20 << ggms) / 8 : 0;    /* 2, 4 or 8 MB of 8-byte entries */
    hw.ram_top = ram_top();
    const struct igd_engine *engine = igd_execlists_init(&engines, &hw, &mem);
    engine = igd_render_guard(&engines, engine);
    mem.invalidate = igd_render_guard_invalidate;
#if !IGD_RENDER_GUARD
    igd_render_guard_boot_normal();
#endif
#if IGD_RENDER_TEST
    static const uint32_t test_batch[] = IGD_TEST_BATCH;
    igd_render_fixed_batch(test_batch, sizeof(test_batch) / sizeof(*test_batch), IGD_TEST_BATCH_AT);
    kprintf("[igd-render] test build: root only, and only the kernel's own batch runs\n");
#endif
    active = engine;
#ifdef CONFIG_IGD
    igd_render_guard_stoppable(true);
#else
    igd_render_guard_stoppable(false);      /* nothing calls intel_render_shutdown() */
#endif
    if (!gpu_register(igd_render_driver(&mem, &info, engine))) return false;
    kprintf("[igd-render] %04x: /dev/gpu0, engines untouched until the first batch\n", d->device);
    return true;
}
