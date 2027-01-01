/* The clock with Enhanced SpeedStep (Broadwell and older, no HWP): the front asks each core for a ratio by its
 * load (kernel/cpupower.c), written to IA32_PERF_CTL. Writes IA32_MISC_ENABLE bit 16 (Enhanced SpeedStep on),
 * only if it is clear and not locked, and IA32_PERF_CTL. */
#include "kernel.h"
#include "arch.h"
#include "cpuclock.h"
#include "pstate.h"

#define MISC_EIST_ENABLE        (1ull << 16)
#define MISC_EIST_LOCK          (1ull << 20)    /* bit 16 is read-only */
#define MSR_PLATFORM_INFO       0x0ce
#define MSR_PERF_CTL            0x199
#define MSR_TURBO_RATIO_LIMIT   0x1ad

static bool probe(void)
{
    uint32_t id[4];
    cpuid(1, 0, id);
    return clock_path(id[2], cpu_leaf6_eax(), intel_family6()) == CLOCK_EIST;
}

static bool start(unsigned core, struct cpu_perf_range *range)
{
    uint64_t misc = rdmsr(MSR_MISC_ENABLE);
    if (!(misc & MISC_EIST_ENABLE) && !(misc & MISC_EIST_LOCK)) {
        wrmsr(MSR_MISC_ENABLE, misc | MISC_EIST_ENABLE);
        misc = rdmsr(MSR_MISC_ENABLE);
    }
    if (!(misc & MISC_EIST_ENABLE)) {
        kprintf("[cpu] core %u: Enhanced SpeedStep is switched off by the firmware%s, the clock stays as it left it\n",
                core, misc & MISC_EIST_LOCK ? " and locked" : "");
        return false;
    }
    bool turbo = (cpu_leaf6_eax() & CPUID6_EAX_TURBO) && !(misc & MISC_TURBO_DISABLE);
    uint64_t info = rdmsr(MSR_PLATFORM_INFO);
    if (!eist_range(info, turbo ? rdmsr(MSR_TURBO_RATIO_LIMIT) : 0, turbo, range)) {
        kprintf("[cpu] core %u: Enhanced SpeedStep, but platform info 0x%llx gives no ratios, the clock is left alone\n",
                core, (unsigned long long)info);
        return false;
    }
    return true;
}

static void set_perf(unsigned ratio)
{
    wrmsr(MSR_PERF_CTL, eist_perf_ctl(rdmsr(MSR_PERF_CTL), ratio));
}

const struct cpu_perf_ops intel_eist = { "Intel Enhanced SpeedStep", probe, start, set_perf };
