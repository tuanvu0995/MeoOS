/* pstate.h */
#include "pstate.h"

#define CPUID1_ECX_EIST     (1u << 7)
#define CPUID6_EAX_HWP      (1u << 7)

enum clock_path clock_path(uint32_t leaf1_ecx, uint32_t leaf6_eax, bool intel_family6)
{
    if (leaf6_eax & CPUID6_EAX_HWP) return CLOCK_HWP;
    if ((leaf1_ecx & CPUID1_ECX_EIST) && intel_family6) return CLOCK_EIST;
    return CLOCK_NONE;
}

bool eist_range(uint64_t platform_info, uint64_t turbo_ratio_limit, bool turbo_allowed, struct cpu_perf_range *out)
{
    unsigned lowest = platform_info >> 40 & 0xff, base = platform_info >> 8 & 0xff;
    if (!lowest || !base || lowest > base) return false;
    unsigned turbo = turbo_ratio_limit & 0xff;
    out->lowest = lowest;
    out->base = base;
    out->highest = turbo_allowed && turbo > base ? turbo : base;
    return true;
}

uint64_t eist_perf_ctl(uint64_t old, unsigned ratio)
{
    return (old & ~0xffffull) | (uint64_t)(ratio & 0xff) << 8;
}
