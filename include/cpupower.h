/* Clock and idle of the processor cores, for every architecture (docs/platforms/cpu-power.md). One front, in
 * kernel/cpupower.c, holds what does not depend on the chip: the governor that asks for a performance level by
 * load, the idle policy and the setting cpu.idle, the package energy count, /proc/power and the [cpu] lines.
 * The platform offers backends for its chips; the front probes them once on the boot core, takes the first
 * that fits of each kind and sets up only that one. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cpupolicy.h"

/* Who picks the clock. Intel HWP, Intel Enhanced SpeedStep; later AMD CPPC, AMD P-states, ARM CPPC or SCMI. */
struct cpu_perf_ops {
    const char *name;
    bool (*probe)(void);                /* boot core, once: this processor has it */
    /* Each core for itself, at boot. true: in use on this core. With set_perf, *range is filled in and the
     * front governs; without, the processor picks its own clock. */
    bool (*start)(unsigned core, struct cpu_perf_range *range);
    void (*set_perf)(unsigned level);   /* the calling core, from its timer interrupt; NULL: the hardware governs */
};

/* How an idle core waits beyond the architecture's plain wait (arch_idle()). Intel MWAIT; later AMD MWAIT,
 * ARM PSCI CPU_SUSPEND. */
struct cpu_idle_ops {
    const char *name;
    /* Boot core, once: true when deep idle can be used, with a few words on what it will ask for in 'what';
     * *tried: the backend has been tried on this kind of processor, so "auto" turns it on. */
    bool (*probe)(char *what, int max, bool *tried);
    void (*enter)(void);                /* the idle task, interrupts on: wait until an interrupt */
};

/* The energy the processor package has used. Intel RAPL; later AMD RAPL, an ARM SCMI sensor. */
struct cpu_energy_ops {
    const char *name;
    bool (*probe)(void);                /* boot core, once */
    uint64_t (*read_uj)(void);          /* microjoules since probe; the front calls it at least once a second */
};

/* What a platform offers, in order of preference; each list ends with NULL. The front's weak default offers
 * nothing, and then the clock stays as the firmware left it and idle cores use arch_idle(). */
struct cpu_power_backends {
    const struct cpu_perf_ops   *const *perf;
    const struct cpu_idle_ops   *const *idle;
    const struct cpu_energy_ops *const *energy;
};
const struct cpu_power_backends *platform_cpu_power(void);

void cpu_power_start(unsigned core);    /* each core for itself at boot, the boot core first */
void cpu_power_tick(void);              /* each core's timer interrupt */
void cpu_idle(void);                    /* the idle task's wait, interrupts on */
void cpu_idle_setting(void);            /* apply cpu.idle (kernel/settings.c, when read and when changed) */
int  cpu_power_text(char *buf, int max);    /* /proc/power */
