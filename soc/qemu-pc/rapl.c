/* The package energy of Intel processors (RAPL), read only: MSR_RAPL_POWER_UNIT for the unit and the 32-bit
 * MSR_PKG_ENERGY_STATUS counter, kept as microjoules across its wraps (cstate.c). */
#include "kernel.h"
#include "arch.h"
#include "soc.h"
#include "cpuclock.h"
#include "cstate.h"

#define MSR_RAPL_POWER_UNIT     0x606
#define MSR_PKG_ENERGY_STATUS   0x611
#define MODEL_SANDY_BRIDGE      0x2a

static unsigned shift;
static uint32_t last;
static uint64_t total;

/* Intel has no CPUID bit for RAPL and reading a missing MSR faults, so this goes by model: every family 6 model
 * from Sandy Bridge on has these two. Not under a hypervisor, which seldom passes them through. */
static bool probe(void)
{
    if (!intel_family6() || under_hypervisor()) return false;
    uint32_t r[4];
    cpuid(1, 0, r);
    unsigned model = (r[0] >> 4 & 0xf) | (r[0] >> 12 & 0xf0);
    if (model < MODEL_SANDY_BRIDGE) return false;
    shift = rapl_energy_shift(rdmsr(MSR_RAPL_POWER_UNIT));
    last = (uint32_t)rdmsr(MSR_PKG_ENERGY_STATUS);
    return true;
}

static uint64_t read_uj(void)
{
    uint32_t now = (uint32_t)rdmsr(MSR_PKG_ENERGY_STATUS);
    total += rapl_uj(last, now, shift);
    last = now;
    return total;
}

const struct cpu_energy_ops intel_rapl = { "Intel RAPL", probe, read_uj };
