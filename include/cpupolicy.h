/* The vendor-neutral choices of the processor power front (kernel/cpupower.c): the performance level for a
 * load, and whether idle cores wait in deep idle. Pure, so it is tested on the development computer
 * (tests/host/cpupolicy_test.c). docs/platforms/cpu-power.md. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* A core's performance range in the backend's own unit, which grows in step with the clock: a ratio of the
 * bus clock on Intel, a CPPC performance level on AMD and ARM. */
struct cpu_perf_range {
    unsigned lowest;    /* the most efficient level */
    unsigned base;      /* the highest the core holds on all cores at once (non-turbo) */
    unsigned highest;   /* asked for at full load: turbo when it may be used, else base */
};

/* The level for a core that was busy 'busy_permille' of the last period: the highest from 80 % up, below that a
 * share of the lowest-to-base range in proportion to the load, rounded up, never under the lowest. */
unsigned perf_for_load(const struct cpu_perf_range *r, unsigned busy_permille);

/* The setting cpu.idle */
enum idle_mode {
    IDLE_AUTO,          /* "auto", empty or unknown: deep idle where the backend has been tried on this processor */
    IDLE_DEEP,          /* "deep": deep idle wherever the processor offers it */
    IDLE_LIGHT,         /* "light": the architecture's plain wait (HLT, WFI) everywhere */
};
enum idle_mode idle_mode(const char *setting);

/* Whether idle cores use the deep-idle backend: 'possible' is what the processor offers, 'tried' whether the
 * backend counts this processor as tried. */
bool idle_deep(enum idle_mode mode, bool possible, bool tried);
