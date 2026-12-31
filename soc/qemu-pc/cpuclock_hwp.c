/* The clock with hardware-managed performance states (HWP, Skylake and later): one request per core, and the
 * processor picks the clock itself. Writes IA32_PM_ENABLE bit 0, once, and IA32_HWP_REQUEST; nothing when the
 * firmware has turbo switched off. */
#include "kernel.h"
#include "arch.h"
#include "cpuclock.h"
#include "hwp.h"
#include "pstate.h"

#define MSR_PM_ENABLE           0x770   /* bit 0: HWP on; stays set until the processor is reset */
#define MSR_HWP_CAPABILITIES    0x771
#define MSR_HWP_REQUEST         0x774

#define CPUID6_EAX_EPP          (1u << 10)

static bool probe(void)
{
    uint32_t id[4];
    cpuid(1, 0, id);
    return clock_path(id[2], cpu_leaf6_eax(), intel_family6()) == CLOCK_HWP;
}

/* Ask for the whole range of clocks. HWP stays on, so a kernel that another kernel started finds it on. */
static bool start(unsigned core, struct cpu_perf_range *unused)
{
    uint32_t features = cpu_leaf6_eax();
    if (rdmsr(MSR_MISC_ENABLE) & MISC_TURBO_DISABLE) {
        kprintf("[cpu] core %u: the firmware has turbo switched off, the clock is left alone\n", core);
    } else {
        if (!(rdmsr(MSR_PM_ENABLE) & 1)) wrmsr(MSR_PM_ENABLE, 1);
        uint64_t caps = rdmsr(MSR_HWP_CAPABILITIES), request = hwp_request(caps, features & CPUID6_EAX_EPP);
        if (request) wrmsr(MSR_HWP_REQUEST, request);
        kprintf("[cpu] core %u: capabilities 0x%llx, requested 0x%llx\n", core, (unsigned long long)caps,
                (unsigned long long)request);
    }
    return true;
}

const struct cpu_perf_ops intel_hwp = { "Intel HWP", probe, start, NULL };
