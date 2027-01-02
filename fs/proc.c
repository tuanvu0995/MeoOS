/* /proc: read-only files generated when they are opened */
#include "vfs.h"
#include "fsdrv.h"
#include "reliab.h"
#include "service.h"
#include "proc.h"
#include "page.h"
#include "irqstat.h"
#include "schedstat.h"
#include "driver.h"
#include "gpu_desktop.h"
#include "pagecache.h"
#include "cpupower.h"
#include "firmware.h"
#ifdef CONFIG_AUDIO
#include "audio.h"
#endif
#ifdef CONFIG_MODULES
#include "kmod.h"
#endif

static int gen_version(char *b, int max)
{
    return ksnprintf(b, max, "MeoOS version %s (gcc %s) #%s\n", C3OS_VERSION, __VERSION__, os_build);
}

static int gen_clock(char *b, int max)
{
    return ksnprintf(b, max, "backward_reads: %u\nworst_us: %u\n", (unsigned)time_steps_back, (unsigned)time_worst_back_us);
}

static int gen_uptime(char *b, int max)
{
    uint32_t t = ticks;
    uint32_t idle = (uint32_t)(smp_idle_us() / 10000);  /* averaged over the cores: 100% busy = all cores busy */
    return ksnprintf(b, max, "%u.%02u %u.%02u\n", (unsigned)(t / 1000), (unsigned)(t % 1000 / 10),
                     (unsigned)(idle / 100), (unsigned)(idle % 100));
}

/* The page pool of user processes (proc/page.c); kernels without one report nothing */
__attribute__((weak)) void page_stats(uint32_t *total_kb, uint32_t *free_kb) { *total_kb = *free_kb = 0; }
__attribute__((weak)) uint32_t page_cached_kb(void) { return 0; }
__attribute__((weak)) uint32_t page_reserve_kb(void) { return 0; }

/* What programs and the kernel hold, in kB: MemUsed below, which Task Manager shows, and the top bar's figure */
static uint32_t used_of(size_t heap_used, uint32_t pool_kb, uint32_t pool_free_kb)
{
    return (uint32_t)(heap_used / 1024) + pool_kb - pool_free_kb;
}

uint32_t mem_used_kb(void)
{
    size_t total, used, big;
    uint32_t blocks, pt, pf;
    heap_stats(&total, &used, &big, &blocks);
    page_stats(&pt, &pf);
    return used_of(used, pt, pf);
}

uint32_t mem_total_kb(void)
{
    size_t total, used, big;
    uint32_t blocks, pt, pf;
    heap_stats(&total, &used, &big, &blocks);
    page_stats(&pt, &pf);
    return (uint32_t)(total / 1024) + pt;
}

/* Memory = the kernel heap plus the page pool that user processes and window surfaces live in. MemUsed is what
 * programs and the kernel hold; Cached is file data in the page cache. What of it is clean and unused is given back
 * when they need it and counts in MemFree; dirty pages (write-back) count in MemUsed until they are written out. */
static int gen_meminfo(char *b, int max)
{
    size_t total, used, big;
    uint32_t blocks, pt, pf;
    heap_stats(&total, &used, &big, &blocks);
    page_stats(&pt, &pf);
    return ksnprintf(b, max, "MemTotal:     %8u kB\nMemFree:      %8u kB\nMemAvailable: %8u kB\nMemUsed:      %8u kB\nLargestFree:  %8u kB\nHeapBlocks:   %8u\n"
                     "KernelHeap:   %8u kB\nKernelUsed:   %8u kB\nPagesTotal:   %8u kB\nPagesFree:    %8u kB\n"
                     "FsCache:      %8u kB\nCached:       %8u kB\n",
                     (unsigned)(total / 1024 + pt), (unsigned)((total - used) / 1024 + pf),
                     (unsigned)(pf > page_reserve_kb() ? pf - page_reserve_kb() : 0), (unsigned)used_of(used, pt, pf),
                     (unsigned)(big / 1024), (unsigned)blocks, (unsigned)(total / 1024), (unsigned)(used / 1024),
                     (unsigned)pt, (unsigned)pf, (unsigned)(fsd_cache_bytes() / 1024),
                     (unsigned)(page_cached_kb() + pagecache_wb_dirty() * (PAGE_SIZE / 1024)));
}

/* User processes (proc/proc.c); kernels without them list none */
__attribute__((weak)) int proc_gen_procs(char *b, int max) { if (max > 0) b[0] = 0; return 0; }

/* Battery, charger and lid (soc/qemu-pc/acpi_battery.c); a machine without them has none */
__attribute__((weak)) int platform_power_status(char *b, int max)
{
    return ksnprintf(b, (size_t)max, "battery=none\nac=unknown\nlid=unknown\nchanges=0\n");
}

__attribute__((weak)) bool platform_power_info(struct power_info *out) { return false; }

/* Temperatures and fans (soc/qemu-pc/sensors.c); a machine without a known sensor chip lists none */
__attribute__((weak)) int platform_sensors_status(char *b, int max)
{
    if (max > 0) b[0] = 0;
    return 0;
}

static int gen_cpuinfo(char *b, int max)
{
    int n = 0;
    unsigned mhz = platform_cpu_mhz();                  /* 0: not known (an emulated machine) */
    for (int i = 0; i < MAX_CPUS && n < max; i++) {
        if (!cpus[i].online) continue;
        n += ksnprintf(b + n, max - n, "%sprocessor\t: %d\nmodel name\t: %s\narch\t\t: %s\nplatform\t: %s\n",
                       n ? "\n" : "", i, cpus[i].name, ARCH_NAME, platform_name);
        if (mhz && n < max) n += ksnprintf(b + n, max - n, "cpu MHz\t\t: %u\n", mhz);
    }
    return n < max ? n : max - 1;
}

/* Per-core times for monitors: "cpus N", then one line per online core: "cpuI busy_us idle_us",
 * microseconds since boot spent in tasks and in the idle task. busy + idle is the time the core has
 * been online; the load over an interval is the gain of busy divided by the gain of both. */
static int gen_cpus(char *b, int max)
{
    int n = ksnprintf(b, max, "cpus %d\n", smp_ncpus);
    uint64_t busy, idle;
    for (int i = 0; i < MAX_CPUS && n < max; i++)
        if (smp_cpu_times(i, &busy, &idle))
            n += ksnprintf(b + n, max - n, "cpu%d %llu %llu\n", i, (unsigned long long)busy, (unsigned long long)idle);
    return n;
}

static int gen_tasks(char *b, int max)
{
    /* ESSENTIAL (1: task_kill refuses, see kernel/sched.c), SERIAL (names exactly this task, not a later one with
     * its PID) and UID (the user task_kill compares with the caller's) were added after NAME, so that readers of
     * the columns before them keep working; new columns go at the end */
    int n = ksnprintf(b, max, "PID PRI STATE STACK_USED STACK_SIZE RUNTIME_MS NAME ESSENTIAL SERIAL UID\n");
    const struct proc *viewer = proc_current();             /* an app is listed its own processes only */
    for (int i = 0; i < MAX_TASKS && n < max; i++) {
        struct task *k = &tasks[i];
        if (k->state == T_FREE || k->state == T_NEW || k->state == T_ENDED) continue;
        irq_state_t f = arch_irq_save();                    /* the process must not be freed while we look */
        bool seen = proc_may_see(viewer, k);
        arch_irq_restore(f);
        if (!seen) continue;
        n += ksnprintf(b + n, max - n, "%d %d %d %u %u %u %s %d %u %u\n", k->id, k->prio, k->state,
                       (unsigned)task_stack_used(k), (unsigned)k->stack_size, (unsigned)(task_runtime_all(k) / 1000), k->name,
                       (k->flags & TF_ESSENTIAL) ? 1 : 0, (unsigned)k->serial, (unsigned)k->uid);
    }
    /* The idle tasks of the other cores (priority 0, essential, like task 0) are not in tasks[]: they are
     * listed last, as idle1, idle2, ... with the numbers MAX_TASKS, MAX_TASKS + 1, ..., which no task has. */
    for (int i = 1; i < MAX_CPUS && n < max && !proc_confined(viewer); i++) {
        const struct task *k = cpus[i].idle;
        if (!cpus[i].online) continue;
        n += ksnprintf(b + n, max - n, "%d %d %d %u %u %u idle%d 1 %u 0\n", MAX_TASKS + i - 1, k->prio, k->state,
                       (unsigned)task_stack_used(k), (unsigned)k->stack_size, (unsigned)(k->runtime / 1000), i,
                       (unsigned)k->serial);
    }
    return n < max ? n : max - 1;
}

static int gen_mounts(char *b, int max)
{
    /* no line for / while no file system is mounted there */
    uint32_t block_size;
    uint64_t blocks, used;
    int n = vfs_statfs(&block_size, &blocks, &used) ? 0 : ksnprintf(b, max, "disk0 / %s rw 0 0\n", vfs_fsname());
    return n + ksnprintf(b + n, max - n, "proc /proc proc ro 0 0\ndev /dev devfs rw 0 0\n");
}

/* A file is generated into a buffer of `size` bytes when it is opened (0: PROC_BUF). The two lists are sized
 * for a full task table or every core, so that they are never cut short:
 *   cpuinfo  a block per core: the five labels and numbers (under 80 bytes), the model name (CPU_NAME_MAX), the
 *          architecture and platform names (under 48 together)
 *   cpus   "cpus N", then per core "cpuN" and two numbers of at most 20 digits
 *   tasks  a line is at most 2+1 + 3+1 + 1+1 + 3 * (10+1) + 15+1 + 1+1 + 10+1 + 5+1 = 77 bytes
 *   procs  a line is at most 10 numbers of 10 digits, 4 short ones, LABEL (15), APP_ID (31), the separators and
 *          EXE: under 176 + VPATH_MAX bytes; its header line is under 160 (proc/proc.c) */
#define PROC_BUF    1536
#define LIST_HEADER 64
#define CPUINFO_PER_CORE (128 + CPU_NAME_MAX)
#define CPUS_PER_CORE    48
static const struct { const char *name; int (*gen)(char *b, int max); int size; } entries[] = {
#ifdef CONFIG_AUDIO
    { "audio", audio_proc, 224 + 20 * 100 },    /* a few lines, then at most 100 bytes for each of the 20 streams */
#endif
    { "clock", gen_clock }, { "cpuinfo", gen_cpuinfo, MAX_CPUS * CPUINFO_PER_CORE }, { "cpus", gen_cpus, 16 + MAX_CPUS * CPUS_PER_CORE },
    { "firmware", firmware_proc, FIRMWARE_PROC_SIZE },
    { "gpudesktop", gpudesktop_proc },
    { "hardware", hardware_proc, HARDWARE_PROC_SIZE },
    { "interrupts", irqstat_proc_interrupts, IRQSTAT_PROC_SIZE },
    { "meminfo", gen_meminfo },
#ifdef CONFIG_MODULES
    { "modules", modules_proc, MODULES_PROC_SIZE },
#endif
#ifdef CONFIG_LOCKSTAT
    { "lockstat", lockstat_proc, LOCKSTAT_PROC_SIZE },
#endif
    { "mounts", gen_mounts }, { "power", platform_power_status }, { "sensors", platform_sensors_status }, { "power", cpu_power_text },
    { "procs", proc_gen_procs, 160 + MAX_TASKS * (176 + VPATH_MAX) },
    { "reset", reliab_proc_reset }, { "schedlat", schedlat_proc, SCHEDLAT_PROC_SIZE },
    { "services", init_proc_services, SVC_PROC_SIZE }, { "syslog", reliab_proc_syslog },
    { "stat", irqstat_proc_stat, IRQSTAT_STAT_SIZE },
    { "tasks", gen_tasks, LIST_HEADER + (MAX_TASKS + MAX_CPUS - 1) * 77 },
#ifdef CONFIG_TRACE
    { "trace", trace_proc, TRACE_PROC_SIZE },
#endif
    { "uptime", gen_uptime }, { "version", gen_version },
    { "wakeups", irqstat_proc_wakeups, IRQSTAT_WAKEUPS_SIZE }, { "watchdog", reliab_proc_watchdog },
};
#define NENTRIES ((int)(sizeof(entries) / sizeof(entries[0])))

int proc_count(void) { return NENTRIES; }
const char *proc_name(int i) { return entries[i].name; }

int proc_find(const char *name)
{
    for (int i = 0; i < NENTRIES; i++)
        if (!strcmp(name, entries[i].name)) return i;
    return -1;
}

/* The devices of a machine, the drivers added for them and what its GPU can do help to recognise it: not for the code
 * of a package, nor for one that gave up rights */
bool proc_may_open(int i)
{
    const struct proc *p = (const struct proc *)current_task->proc;
    bool closed = entries[i].gen == hardware_proc || entries[i].gen == gpudesktop_proc ||
                  entries[i].gen == firmware_proc;
#ifdef CONFIG_MODULES
    closed |= entries[i].gen == modules_proc;
#endif
    return !closed || !p || (!proc_confined(p) && !p->restrict_level);
}

int proc_size(int i) { return entries[i].size ? entries[i].size : PROC_BUF; }

int proc_generate(int i, char *buf, int max)
{
    int n = entries[i].gen(buf, max);
    return n < max ? n : max - 1;
}
