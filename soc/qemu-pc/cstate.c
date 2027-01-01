/* cstate.h. Pure: no MSR, no CPUID. */
#include "cstate.h"

#define CPUID1_ECX_MONITOR      (1u << 3)
#define CPUID5_ECX_EMX          (1u << 0)
#define CPUID5_ECX_IBE          (1u << 1)

int mwait_hint(const struct idle_cpuid *c)
{
    if (!c->intel || !(c->leaf1_ecx & CPUID1_ECX_MONITOR) || !(c->leaf5_ecx & CPUID5_ECX_EMX)) return MWAIT_NONE;
    unsigned deepest = c->arat && c->invariant_tsc ? 7 : 1;
    for (unsigned n = deepest; n >= 1; n--) {
        unsigned subs = c->leaf5_edx >> (4 * n) & 0xf;
        if (subs) return (int)((n - 1) << 4 | (subs - 1));
    }
    return MWAIT_NONE;
}

uint32_t mwait_ecx(const struct idle_cpuid *c)
{
    return c->leaf5_ecx & CPUID5_ECX_IBE ? 1 : 0;
}

unsigned rapl_energy_shift(uint64_t power_unit)
{
    return (unsigned)(power_unit >> 8 & 0x1f);
}

uint64_t rapl_uj(uint32_t before, uint32_t after, unsigned shift)
{
    uint64_t counts = (uint32_t)(after - before);
    return counts * 1000000 >> shift;
}
