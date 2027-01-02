/* The PC's backends of the processor power front (include/cpupower.h): Intel HWP and Enhanced SpeedStep for the
 * clock (cpuclock_hwp.c, cpuclock_eist.c), MWAIT for deep idle (cpuidle_mwait.c) and RAPL for the package energy
 * (rapl.c). The list and the CPUID helpers they share are in cpuclock.c. docs/platforms/cpu-power.md. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cpupower.h"

#define MSR_MISC_ENABLE         0x1a0
#define MISC_TURBO_DISABLE      (1ull << 38)

#define CPUID6_EAX_TURBO        (1u << 1)

bool     cpu_leaf6(uint32_t r[4]);      /* CPUID leaf 6; false: the processor has none */
bool     intel_family6(void);
uint32_t cpu_leaf6_eax(void);           /* 0 without leaf 6 */

extern const struct cpu_perf_ops intel_hwp, intel_eist;
extern const struct cpu_idle_ops intel_mwait;
extern const struct cpu_energy_ops intel_rapl;
