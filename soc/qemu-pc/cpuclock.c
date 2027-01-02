/* The PC's side of the processor power front (include/cpupower.h, docs/platforms/cpu-power.md): its backends, in order of
 * preference, the CPUID helpers they share, and the clock each core is measured to run at. The front picks one
 * backend of each kind and sets up only that one: Intel HWP (cpuclock_hwp.c) or Enhanced SpeedStep
 * (cpuclock_eist.c) for the clock, MWAIT (cpuidle_mwait.c) for deep idle, RAPL (rapl.c) for the energy.
 *
 * No voltage, ratio limit, power limit or overclocking register is touched; what each backend writes is listed
 * in its file. Everything here only reads. */
#include "kernel.h"
#include "arch.h"
#include "soc.h"
#include "cpuclock.h"

#define MSR_MPERF               0x0e7   /* counts at the TSC's rate while the core is not halted */
#define MSR_APERF               0x0e8   /* and this one at the rate the core really runs */
#define MSR_THERM_STATUS        0x19c

#define CPUID6_ECX_APERF        (1u << 0)
#define CPUID1_EDX_THERMAL      (1u << 22)

#define SAMPLE_US               5000
#define ALL_SAMPLE_US           30000

bool cpu_leaf6(uint32_t r[4])
{
    cpuid(0, 0, r);
    if (r[0] < 6) return false;
    cpuid(6, 0, r);
    return true;
}

uint32_t cpu_leaf6_eax(void)
{
    uint32_t r[4];
    return cpu_leaf6(r) ? r[0] : 0;
}

/* The clock of this core in MHz over 'us' of busy waiting; 0: it cannot be measured (no APERF and MPERF) */
static unsigned measure(uint32_t us)
{
    uint32_t r[4];
    if (!cpu_leaf6(r) || !(r[2] & CPUID6_ECX_APERF)) return 0;
    uint64_t a = rdmsr(MSR_APERF), m = rdmsr(MSR_MPERF);
    platform_delay_us(us);              /* busy, so that the core is measured at work */
    a = rdmsr(MSR_APERF) - a;
    m = rdmsr(MSR_MPERF) - m;
    return m ? (unsigned)(a * platform_cpu_mhz() / m) : 0;
}

/* Only an Intel family 6 processor has MSR_PLATFORM_INFO and the other registers read here */
bool intel_family6(void)
{
    uint32_t r[4];
    cpuid(0, 0, r);
    if (r[1] != 0x756e6547 || r[3] != 0x49656e69 || r[2] != 0x6c65746e) return false;     /* "GenuineIntel" */
    cpuid(1, 0, r);
    return (r[0] >> 8 & 0xf) == 6;
}

static const struct cpu_perf_ops *const perf[] = { &intel_hwp, &intel_eist, NULL };
static const struct cpu_idle_ops *const idle[] = { &intel_mwait, NULL };
static const struct cpu_energy_ops *const energy[] = { &intel_rapl, NULL };
static const struct cpu_power_backends backends = { perf, idle, energy };

const struct cpu_power_backends *platform_cpu_power(void) { return &backends; }

/* Run by each core for itself, at boot and again by a kernel that another kernel started, where HWP is already
 * on: the front sets up the clock, then the core's clock is measured. */
void cpu_clock_init(unsigned core)
{
    cpu_power_start(core);
    uint32_t r[4], id[4];
    if (!cpu_leaf6(r)) return;                  /* QEMU's emulation reports none of this */
    bool turbo = r[0] & CPUID6_EAX_TURBO;
    cpuid(1, 0, id);
    unsigned mhz = measure(SAMPLE_US);
    if (mhz)
        kprintf("[cpu] core %u runs at %u MHz with the others idle (TSC %u MHz), turbo %s, thermal status 0x%x\n",
                core, mhz, platform_cpu_mhz(), turbo ? "available" : "not available",
                id[3] & CPUID1_EDX_THERMAL ? (unsigned)rdmsr(MSR_THERM_STATUS) : 0);
}

/* ---- every core busy at once ---- */
static volatile unsigned sampled[MAX_CPUS];
static uint32_t start_at;

static void load_task(void *unused)
{
    while ((int32_t)(ticks - start_at) < 0) task_sleep(1);
    irq_state_t f = arch_irq_save();
    int before = this_cpu()->id;
    arch_irq_restore(f);
    unsigned mhz = measure(ALL_SAMPLE_US);       /* interrupts on: the cores run this together */
    f = arch_irq_save();
    if (this_cpu()->id == before) sampled[before] = mhz;        /* else it moved and the counters are two cores' */
    arch_irq_restore(f);
}

static void report_task(void *unused)
{
    int n = smp_ncpus;
    start_at = ticks + TICK_HZ / 10;
    for (int i = 0; i < n; i++) task_create("clockload", load_task, NULL, 4096, 2, NULL);
    task_sleep(500);
    unsigned got = 0, low = ~0u, high = 0;
    for (int i = 0; i < MAX_CPUS; i++)
        if (sampled[i]) { got++; if (sampled[i] < low) low = sampled[i]; if (sampled[i] > high) high = sampled[i]; }
    if (got) kprintf("[cpu] all cores busy: %u to %u MHz (%u of %d cores sampled)\n", low, high, got, n);
}

void platform_cpus_started(void)
{
    uint32_t r[4];
    if (cpu_leaf6(r) && (r[2] & CPUID6_ECX_APERF)) task_create("clock", report_task, NULL, 4096, 3, NULL);
    acpi_battery_start();
    sensors_start();
}
