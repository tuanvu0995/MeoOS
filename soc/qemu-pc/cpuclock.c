/* The clock of the cores (docs/pc-boot.md, "Processor clock"). A PC started by this firmware runs at its base
 * clock until the system asks for more; with hardware-managed performance states (HWP) the request is one
 * register per core, and the processor then picks the clock itself and lowers it when idle or hot.
 *
 * What is written, and nothing else: IA32_PM_ENABLE bit 0, once, and IA32_HWP_REQUEST; on a processor that
 * reports HWP (CPUID leaf 6) and whose turbo the firmware has not switched off. No voltage, ratio limit, power
 * limit or overclocking register is touched. Everything else here only reads. */
#include "kernel.h"
#include "arch.h"
#include "soc.h"
#include "hwp.h"

#define MSR_MPERF               0x0e7   /* counts at the TSC's rate while the core is not halted */
#define MSR_APERF               0x0e8   /* and this one at the rate the core really runs */
#define MSR_THERM_STATUS        0x19c
#define MSR_MISC_ENABLE         0x1a0
#define MISC_TURBO_DISABLE      (1ull << 38)
#define MSR_PM_ENABLE           0x770   /* bit 0: HWP on; stays set until the processor is reset */
#define MSR_HWP_CAPABILITIES    0x771
#define MSR_HWP_REQUEST         0x774

#define CPUID6_EAX_HWP          (1u << 7)
#define CPUID6_EAX_EPP          (1u << 10)
#define CPUID6_EAX_TURBO        (1u << 1)
#define CPUID6_ECX_APERF        (1u << 0)
#define CPUID1_EDX_THERMAL      (1u << 22)

#define SAMPLE_US               5000
#define ALL_SAMPLE_US           30000

static bool cpu_leaf6(uint32_t r[4])
{
    cpuid(0, 0, r);
    if (r[0] < 6) return false;
    cpuid(6, 0, r);
    return true;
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

/* Ask for the whole range of clocks. Run by each core for itself, at boot and again by a kernel that another
 * kernel started, where HWP is already on. */
void cpu_clock_init(unsigned core)
{
    uint32_t r[4];
    if (!cpu_leaf6(r)) return;                  /* QEMU's emulation reports none of this */
    uint32_t features = r[0];
    bool turbo = features & CPUID6_EAX_TURBO;
    if (!(features & CPUID6_EAX_HWP)) {
        kprintf("[cpu] core %u: no hardware performance states, the clock stays as the firmware left it\n", core);
    } else if (rdmsr(MSR_MISC_ENABLE) & MISC_TURBO_DISABLE) {
        kprintf("[cpu] core %u: the firmware has turbo switched off, the clock is left alone\n", core);
    } else {
        if (!(rdmsr(MSR_PM_ENABLE) & 1)) wrmsr(MSR_PM_ENABLE, 1);
        uint64_t caps = rdmsr(MSR_HWP_CAPABILITIES), request = hwp_request(caps, features & CPUID6_EAX_EPP);
        if (request) wrmsr(MSR_HWP_REQUEST, request);
        kprintf("[cpu] core %u: capabilities 0x%llx, requested 0x%llx\n", core, (unsigned long long)caps,
                (unsigned long long)request);
    }
    unsigned mhz = measure(SAMPLE_US);
    uint32_t id[4];
    cpuid(1, 0, id);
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
}
