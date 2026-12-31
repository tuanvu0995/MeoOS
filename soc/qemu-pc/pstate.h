/* The Intel side of the processor clock (cpuclock.c): which way it is driven, and for Enhanced SpeedStep the ratio
 * range and the IA32_PERF_CTL value; the ratio for a load is the front's (include/cpupolicy.h). Pure, so it is tested on the development computer (tests/host/pstate_test.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cpupolicy.h"

enum clock_path {
    CLOCK_NONE,         /* the clock stays as the firmware left it */
    CLOCK_HWP,          /* the processor picks the clock (hwp.c) */
    CLOCK_EIST,         /* the system picks a ratio per core in IA32_PERF_CTL */
};

/* Which way the clock is driven, from CPUID: leaf 1 ECX (bit 7, EIST), leaf 6 EAX (bit 7, HWP; 0 when the
 * processor has no leaf 6) and whether the processor is an Intel family 6 one, the only kind whose
 * MSR_PLATFORM_INFO is read. HWP wins where both are reported. */
enum clock_path clock_path(uint32_t leaf1_ecx, uint32_t leaf6_eax, bool intel_family6);

/* The ratios from MSR_PLATFORM_INFO and MSR_TURBO_RATIO_LIMIT (bits 7:0, one core active). false: they are not
 * sound, and nothing is written. */
bool eist_range(uint64_t platform_info, uint64_t turbo_ratio_limit, bool turbo_allowed, struct cpu_perf_range *out);

/* IA32_PERF_CTL with 'ratio' in bits 15:8 and bits 7:0 clear; every bit above 15 is kept as read */
uint64_t eist_perf_ctl(uint64_t old, unsigned ratio);
