/* The processor power front (include/cpupower.h, docs/platforms/cpu-power.md): picks one backend of each kind on the boot
 * core, sets up only those, governs the clock by load where the backend leaves that to the system, chooses how
 * idle cores wait, and keeps the package energy count. Nothing here touches hardware itself. */
#include "kernel.h"
#include "settings.h"
#include "cpupower.h"

#define GOVERN_US       20000           /* a governed core is asked for a new level this often */
#define ENERGY_US       1000000         /* and the energy counter read this often, by the boot core */

__attribute__((weak)) const struct cpu_power_backends *platform_cpu_power(void) { return NULL; }

static const struct cpu_perf_ops *perf;
static const struct cpu_idle_ops *idle;
static const struct cpu_energy_ops *energy;
static bool idle_possible, idle_tried;
static volatile bool idle_on;           /* idle cores call idle->enter() */
static char idle_what[48];

static struct governor {
    struct cpu_perf_range range;
    uint64_t at, busy;                  /* when the period began (0: not yet), and the core's busy time then */
    unsigned level;                     /* the one asked for */
    bool on;
} gov[MAX_CPUS];

static volatile uint64_t energy_uj, energy_at;  /* the last reading and its platform_time_us() */

static const struct cpu_perf_ops *pick_perf(const struct cpu_perf_ops *const *list)
{
    for (int i = 0; list && list[i]; i++) if (list[i]->probe()) return list[i];
    return NULL;
}

static const struct cpu_energy_ops *pick_energy(const struct cpu_energy_ops *const *list)
{
    for (int i = 0; list && list[i]; i++) if (list[i]->probe()) return list[i];
    return NULL;
}

/* The first backend of each list that fits, on the boot core */
static void choose(void)
{
    const struct cpu_power_backends *b = platform_cpu_power();
    if (!b) return;
    perf = pick_perf(b->perf);
    energy = pick_energy(b->energy);
    for (int i = 0; b->idle && b->idle[i]; i++)
        if (b->idle[i]->probe(idle_what, sizeof(idle_what), &idle_tried)) { idle = b->idle[i]; break; }
    idle_possible = idle != NULL;
    kprintf("[cpu] clock: %s; deep idle: %s%s%s; package energy: %s\n",
            perf ? perf->name : "none, as the firmware left it",
            idle ? idle->name : "none, plain wait", idle ? " " : "", idle ? idle_what : "",
            energy ? energy->name : "not readable");
}

void cpu_power_start(unsigned core)
{
    if (core == 0) choose();
    if (!perf) return;
    struct governor *g = &gov[core];
    if (!perf->start(core, &g->range) || !perf->set_perf) return;
    g->level = g->range.highest;        /* the start is busy */
    perf->set_perf(g->level);
    g->at = 0;
    g->on = true;
    kprintf("[cpu] core %u: %s, levels %u to %u, highest %u, by load every %u ms\n", core, perf->name,
            g->range.lowest, g->range.base, g->range.highest, GOVERN_US / 1000);
}

/* From the timer interrupt of a core. An idle core without a tick keeps its last level until it runs again. */
void cpu_power_tick(void)
{
    unsigned core = (unsigned)this_cpu()->id;
    uint64_t now = platform_time_us();
    if (core == 0 && energy && now - energy_at >= ENERGY_US) {
        energy_uj = energy->read_uj();
        energy_at = now;
    }
    struct governor *g = &gov[core];
    uint64_t busy, idle_us;
    if (!g->on || now - g->at < GOVERN_US || !smp_cpu_times((int)core, &busy, &idle_us)) return;
    if (g->at) {
        uint64_t permille = (busy - g->busy) * 1000 / (now - g->at);
        unsigned level = perf_for_load(&g->range, permille > 1000 ? 1000 : (unsigned)permille);
        if (level != g->level) { perf->set_perf(level); g->level = level; }
    }
    g->at = now;
    g->busy = busy;
}

void cpu_idle(void)
{
    if (idle_on) idle->enter();
    else arch_idle();
}

void cpu_idle_setting(void)
{
    char mode[16] = "";
    setting_get_str("cpu.idle", mode, sizeof(mode));
    idle_on = idle_deep(idle_mode(mode), idle_possible, idle_tried);
    kprintf("[cpu] idle: %s (cpu.idle %s)\n", idle_on ? idle_what : "plain wait", mode[0] ? mode : "auto");
}

/* Two reads some time apart give the package's average power: the energy difference over the time difference */
int cpu_power_text(char *b, int max)
{
    int n = ksnprintf(b, max, "clock: %s\nidle: %s\n", perf ? perf->name : "as the firmware left it",
                      idle_on ? idle_what : "plain wait");
    if (energy)
        n += ksnprintf(b + n, (size_t)(max - n), "package_energy_uj: %llu\nenergy_at_us: %llu\n",
                       (unsigned long long)energy_uj, (unsigned long long)energy_at);
    return n;
}
