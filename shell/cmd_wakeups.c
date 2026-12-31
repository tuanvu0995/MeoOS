/* wakeups [seconds]: what brought the processors out of idle during some seconds, per second: by interrupt and
 * by task. The counters are the kernel's (include/irqstat.h); this command sleeps once between two readings, so
 * that it adds next to nothing to what it measures. */
#include "kernel.h"
#include "shell.h"
#include "irqstat.h"

#define USAGE (-2)

struct sample {
    uint64_t us, idle[MAX_CPUS];
    uint32_t hits[MAX_CPUS][IRQSTAT_LINES], wakes[MAX_CPUS][IRQSTAT_LINES];
    struct { uint32_t serial, wakeups, idle_wakes; uint64_t runtime; } task[MAX_SLOTS];
};

static void take(struct sample *s)
{
    uint64_t busy;
    s->us = platform_time_us();
    for (int c = 0; c < MAX_CPUS; c++) {
        if (!smp_cpu_times(c, &busy, &s->idle[c])) s->idle[c] = 0;
        for (unsigned l = 0; l < IRQSTAT_LINES; l++) {
            s->hits[c][l] = irqstat_hits(c, l);
            s->wakes[c][l] = irqstat_wakes(c, l);
        }
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
        const struct task *k = task_at(i);
        if (!k || k->state == T_FREE || k->state == T_NEW) { s->task[i].serial = 0; continue; }
        s->task[i].serial = k->serial;
        s->task[i].wakeups = k->wakeups;
        s->task[i].idle_wakes = k->idle_wakes;
        s->task[i].runtime = k->runtime;
    }
}

/* count over 'us' microseconds as a rate in tenths per second */
static uint32_t tenths(uint64_t count, uint64_t us) { return (uint32_t)(count * 10000000 / (us ? us : 1)); }

static void rate(struct tty *t, uint32_t r) { tprintf(t, " %6u.%u", (unsigned)(r / 10), (unsigned)(r % 10)); }

static void print_lines(struct tty *t, const struct sample *a, const struct sample *b, uint64_t us)
{
    tputs(t, "line name            ");
    for (int c = 0; c < MAX_CPUS; c++) if (cpus[c].online) tprintf(t, "     cpu%-2d", c);
    tputs(t, "   woke idle    all\n");
    for (unsigned l = 0; l < IRQSTAT_LINES; l++) {
        uint32_t hits = 0, wakes = 0;
        for (int c = 0; c < MAX_CPUS; c++) {
            hits += b->hits[c][l] - a->hits[c][l];
            wakes += b->wakes[c][l] - a->wakes[c][l];
        }
        if (!hits) continue;
        char name[48];
        platform_irq_name(l, name, sizeof(name));
        tprintf(t, "%4u %-16s", l, name);
        for (int c = 0; c < MAX_CPUS; c++) if (cpus[c].online) rate(t, tenths(b->wakes[c][l] - a->wakes[c][l], us));
        tputs(t, "  ");
        rate(t, tenths(wakes, us));
        rate(t, tenths(hits, us));
        tputs(t, "\n");
    }
}

/* The tasks that woke most: first those that took an idle core, then those that only became ready */
static void print_tasks(struct tty *t, const struct sample *a, const struct sample *b, uint64_t us)
{
    static const int ROWS = 25;
    uint8_t done[(MAX_SLOTS + 7) / 8] = { 0 };
    tputs(t, "\n  PID NAME             from idle  woken  cpu ms     (per second)\n");
    for (int row = 0; row < ROWS; row++) {
        int best = -1;
        uint64_t best_key = 0;
        for (int i = 1; i < MAX_SLOTS; i++) {
            if (!b->task[i].serial || (done[i / 8] & 1 << i % 8)) continue;
            bool same = a->task[i].serial == b->task[i].serial;          /* else it was started in between */
            uint32_t idle = b->task[i].idle_wakes - (same ? a->task[i].idle_wakes : 0);
            uint32_t woken = b->task[i].wakeups - (same ? a->task[i].wakeups : 0);
            uint64_t key = (uint64_t)idle << 32 | woken;
            if (key > best_key) { best = i; best_key = key; }
        }
        if (best < 0) return;
        done[best / 8] |= (uint8_t)(1 << best % 8);
        bool same = a->task[best].serial == b->task[best].serial;
        uint64_t ran = b->task[best].runtime - (same ? a->task[best].runtime : 0);
        const struct task *k = task_at(best);
        tprintf(t, "%5d %-16s", best, k->name);
        rate(t, tenths(best_key >> 32, us));
        rate(t, tenths(best_key & 0xffffffffu, us));
        rate(t, tenths(ran, us) / 1000);
        tputs(t, "\n");
    }
}

int cmd_wakeups(struct tty *t, int argc, char **argv)
{
    uint32_t sec = 5;
    if (argc > 2 || (argc == 2 && (!parse_u32(argv[1], &sec) || !sec || sec > 600))) return USAGE;
    struct sample *a = kmalloc(sizeof(*a)), *b = kmalloc(sizeof(*b));
    if (!a || !b) {
        kfree(a);
        kfree(b);
        tputs(t, "wakeups: out of memory\n");
        return 1;
    }
    take(a);
    task_sleep(sec * 1000);
    take(b);
    uint64_t us = b->us - a->us;
    tprintf(t, "%u s. Idle time of each core:", (unsigned)(us / 1000000));
    for (int c = 0; c < MAX_CPUS; c++)
        if (cpus[c].online) {
            uint32_t idle = (uint32_t)((b->idle[c] - a->idle[c]) * 1000 / (us ? us : 1));
            tprintf(t, "  cpu%d %u.%u%%", c, (unsigned)(idle / 10), (unsigned)(idle % 10));
        }
    tputs(t, "\nInterrupts per second; per core and \"woke idle\": the ones that found the core idle\n");
    print_lines(t, a, b, us);
    print_tasks(t, a, b, us);
    kfree(a);
    kfree(b);
    return 0;
}
