/* Interrupts and wake-ups of each core (include/irqstat.h). A core writes its own row only, with interrupts
 * masked, so there is no lock and no atomic operation; readers may see a count that is one behind. */
#include "kernel.h"
#include "irqstat.h"
#include "proc.h"

static uint32_t hits[MAX_CPUS][IRQSTAT_LINES], wakes[MAX_CPUS][IRQSTAT_LINES];

__attribute__((weak)) void platform_irq_name(unsigned line, char *out, unsigned n) { if (n) out[0] = 0; }

void irqstat_count(unsigned line, bool first)
{
    if (!current_task) return;                  /* before the scheduler exists */
    const struct cpu *c = this_cpu();
    if (line >= IRQSTAT_LINES) line = IRQSTAT_LINES - 1;
    hits[c->id][line]++;
    if (first && c->current == c->idle) wakes[c->id][line]++;
}

uint32_t irqstat_hits(int cpu, unsigned line)
{
    return cpu >= 0 && cpu < MAX_CPUS && line < IRQSTAT_LINES ? __atomic_load_n(&hits[cpu][line], __ATOMIC_RELAXED) : 0;
}

uint32_t irqstat_wakes(int cpu, unsigned line)
{
    return cpu >= 0 && cpu < MAX_CPUS && line < IRQSTAT_LINES ? __atomic_load_n(&wakes[cpu][line], __ATOMIC_RELAXED) : 0;
}

/* ---- /proc ---- */
/* The table both /proc files share: a column per core that is online, a row per line that has counted */
static int table(char *b, int max, uint32_t (*get)(int cpu, unsigned line))
{
    int n = ksnprintf(b, max, "    ");
    for (int c = 0; c < MAX_CPUS && n < max; c++)
        if (cpus[c].online) n += ksnprintf(b + n, max - n, "       CPU%-2d", c);
    if (n < max) n += ksnprintf(b + n, max - n, "\n");
    for (unsigned line = 0; line < IRQSTAT_LINES && n < max; line++) {
        bool any = false;
        for (int c = 0; c < MAX_CPUS; c++) any |= hits[c][line] != 0;
        if (!any) continue;
        n += ksnprintf(b + n, max - n, "%3u:", line);
        for (int c = 0; c < MAX_CPUS && n < max; c++)
            if (cpus[c].online) n += ksnprintf(b + n, max - n, " %10u", (unsigned)get(c, line));
        char name[48];
        platform_irq_name(line, name, sizeof(name));
        if (n < max) n += ksnprintf(b + n, max - n, "  %s\n", name);
    }
    return n < max ? n : max - 1;
}

/* Linux's /proc/interrupts */
int irqstat_proc_interrupts(char *b, int max) { return table(b, max, irqstat_hits); }

/* The parts of Linux's /proc/stat that this kernel counts: per core the user and idle columns (time in tasks,
 * kernel tasks included, and in the idle task, in USER_HZ = 1/100 s) and the interrupts, by line */
int irqstat_proc_stat(char *b, int max)
{
    uint64_t busy, idle, all_busy = 0, all_idle = 0, total = 0, per_line[IRQSTAT_LINES];
    for (int c = 0; c < MAX_CPUS; c++)
        if (smp_cpu_times(c, &busy, &idle)) { all_busy += busy; all_idle += idle; }
    int n = ksnprintf(b, max, "cpu  %llu 0 0 %llu 0 0 0 0 0 0\n", (unsigned long long)(all_busy / 10000),
                      (unsigned long long)(all_idle / 10000));
    for (int c = 0; c < MAX_CPUS && n < max; c++)
        if (smp_cpu_times(c, &busy, &idle))
            n += ksnprintf(b + n, max - n, "cpu%d %llu 0 0 %llu 0 0 0 0 0 0\n", c, (unsigned long long)(busy / 10000),
                           (unsigned long long)(idle / 10000));
    unsigned top = 0;
    for (unsigned line = 0; line < IRQSTAT_LINES; line++) {
        per_line[line] = 0;
        for (int c = 0; c < MAX_CPUS; c++) per_line[line] += hits[c][line];
        total += per_line[line];
        if (per_line[line]) top = line + 1;
    }
    if (n < max) n += ksnprintf(b + n, max - n, "intr %llu", (unsigned long long)total);
    for (unsigned line = 0; line < top && n < max; line++)
        n += ksnprintf(b + n, max - n, " %llu", (unsigned long long)per_line[line]);
    if (n < max) n += ksnprintf(b + n, max - n, "\n");
    return n < max ? n : max - 1;
}

/* What woke idle cores: by interrupt line and core, then by task. A process is shown only its own tasks. */
int irqstat_proc_wakeups(char *b, int max)
{
    int n = table(b, max, irqstat_wakes);
    const struct proc *viewer = proc_current();
    if (n < max) n += ksnprintf(b + n, max - n, "\nPID WAKEUPS FROM_IDLE RUNTIME_MS NAME\n");
    for (int i = 1; i < MAX_SLOTS && n < max; i++) {
        const struct task *k = task_at(i);
        if (!k || k->state == T_FREE || k->state == T_NEW || k->state == T_ENDED || !k->wakeups) continue;
        irq_state_t f = arch_irq_save();                    /* the process must not be freed while we look */
        bool seen = proc_may_see(viewer, k);
        arch_irq_restore(f);
        if (!seen) continue;
        n += ksnprintf(b + n, max - n, "%d %u %u %llu %s\n", k->id, (unsigned)k->wakeups, (unsigned)k->idle_wakes,
                       (unsigned long long)(k->runtime / 1000), k->name);
    }
    return n < max ? n : max - 1;
}
