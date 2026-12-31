/* Scheduling latency, kernel lock hold times and the trace ring (include/schedstat.h).
 * schedlat: a core writes its own rows only, with interrupts masked, so there is no lock and no atomic
 * operation; a reader may see a count that is one behind. */
#include "kernel.h"
#include "schedstat.h"

static uint32_t lat[MAX_CPUS][SCHEDLAT_CLASSES][SCHEDLAT_BUCKETS];
static uint32_t lat_max[MAX_CPUS][SCHEDLAT_CLASSES];

static unsigned bucket(uint64_t us)
{
    unsigned b = us ? 64 - (unsigned)__builtin_clzll(us) : 0;     /* 1 -> 1, 2..3 -> 2, 4..7 -> 3 */
    return b < SCHEDLAT_BUCKETS ? b : SCHEDLAT_BUCKETS - 1;
}

void schedlat_count(unsigned cls, uint64_t us)
{
    unsigned c = (unsigned)this_cpu()->id;
    if (cls >= SCHEDLAT_CLASSES || c >= MAX_CPUS) return;
    lat[c][cls][bucket(us)]++;
    if (us > lat_max[c][cls]) lat_max[c][cls] = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

/* The upper end of the bucket that holds the given share (per mille) of the waits: a bound, not a mean */
static uint64_t share_below(const uint64_t *h, uint64_t total, unsigned per_mille)
{
    uint64_t want = (total * per_mille + 999) / 1000, seen = 0;
    for (unsigned b = 0; b < SCHEDLAT_BUCKETS; b++)
        if ((seen += h[b]) >= want && want) return b ? (1ull << b) - 1 : 0;
    return 0;
}

/* One line per class: the sums of all cores. The raw buckets let a tool take differences between two readings. */
int schedlat_proc(char *b, int max)
{
    int n = ksnprintf(b, max, "# microseconds from ready to running; bucket i counts waits up to 2^i - 1 us\n"
                              "# class      count  p50<=  p99<=      max  buckets 0..%d\n", SCHEDLAT_BUCKETS - 1);
    for (unsigned cls = 0; cls < SCHEDLAT_CLASSES && n < max; cls++) {
        uint64_t h[SCHEDLAT_BUCKETS] = { 0 }, total = 0;
        uint32_t most = 0;
        for (int c = 0; c < MAX_CPUS; c++) {
            for (unsigned i = 0; i < SCHEDLAT_BUCKETS; i++) h[i] += __atomic_load_n(&lat[c][cls][i], __ATOMIC_RELAXED);
            uint32_t m = __atomic_load_n(&lat_max[c][cls], __ATOMIC_RELAXED);
            if (m > most) most = m;
        }
        for (unsigned i = 0; i < SCHEDLAT_BUCKETS; i++) total += h[i];
        if (!total) continue;
        char name[24];
        ksnprintf(name, sizeof name, "prio%u%s%s", cls / 4, cls & 2 ? "-focus" : "", cls & 1 ? "-woke" : "");
        n += ksnprintf(b + n, max - n, "%-16s %8llu %6llu %6llu %8u ", name,
                       (unsigned long long)total, (unsigned long long)share_below(h, total, 500),
                       (unsigned long long)share_below(h, total, 990), (unsigned)most);
        for (unsigned i = 0; i < SCHEDLAT_BUCKETS && n < max; i++)
            n += ksnprintf(b + n, max - n, " %llu", (unsigned long long)h[i]);
        if (n < max) n += ksnprintf(b + n, max - n, "\n");
    }
    return n < max ? n : max - 1;
}

#ifdef CONFIG_LOCKSTAT
/* Only the holder of the kernel lock writes these, so they need no lock of their own */
#define LOCK_SITES 16
static uint64_t held_since;
static void *held_from;
static uint32_t hold[SCHEDLAT_BUCKETS];
static struct { void *from; uint32_t max, count, over; } site[LOCK_SITES];     /* the longest holders */

void lockstat_taken(void *from) { held_since = platform_time_us(); held_from = from; }

void lockstat_released(void)
{
    if (!held_since) return;
    uint64_t us = platform_time_us() - held_since;
    held_since = 0;
    hold[bucket(us)]++;
    if (us < 16) return;                    /* only holds of 16 us and more are told apart by site */
    unsigned i, low = 0;
    for (i = 0; i < LOCK_SITES && site[i].from != held_from; i++)
        if (site[i].max < site[low].max) low = i;
    if (i == LOCK_SITES) {                  /* a new site replaces the one with the shortest hold */
        if (site[low].max >= us) return;
        i = low;
        site[i].from = held_from;
        site[i].max = site[i].count = site[i].over = 0;
    }
    site[i].count++;
    if (us >= 50) site[i].over++;
    if (us > site[i].max) site[i].max = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

int lockstat_proc(char *b, int max)
{
    int n = ksnprintf(b, max, "# kernel lock hold times; bucket i counts holds up to 2^i - 1 us\nholds");
    for (unsigned i = 0; i < SCHEDLAT_BUCKETS && n < max; i++) n += ksnprintf(b + n, max - n, " %u", (unsigned)hold[i]);
    if (n < max) n += ksnprintf(b + n, max - n, "\n# site (address of the taker)  max_us  holds>=16us  holds>=50us\n");
    for (unsigned i = 0; i < LOCK_SITES && n < max; i++)
        if (site[i].from)
            n += ksnprintf(b + n, max - n, "site %p %u %u %u\n", site[i].from, (unsigned)site[i].max,
                           (unsigned)site[i].count, (unsigned)site[i].over);
    return n < max ? n : max - 1;
}
#endif

#ifdef CONFIG_TRACE
struct trace_ev { uint64_t us; uint16_t kind; uint8_t cpu; uint8_t pad; uint32_t a, b; };
static struct trace_ev ring[TRACE_EVENTS];
static uint32_t ring_next;              /* index of the next event; the ring holds the last TRACE_EVENTS */

void trace_event(unsigned kind, uint32_t a, uint32_t b)
{
    irq_state_t f = arch_irq_save();
    uint32_t i = __atomic_fetch_add(&ring_next, 1, __ATOMIC_RELAXED) % TRACE_EVENTS;
    const struct task *t = arch_current_task();
    ring[i] = (struct trace_ev){ platform_time_us(), (uint16_t)kind, (uint8_t)(t && t->cpu ? t->cpu->id : 0), 0, a, b };
    arch_irq_restore(f);
}

/* "task <id> <name>" for the tasks there are, then the events, oldest first: "<us> <cpu> <kind> <a> <b>" */
int trace_proc(char *b, int max)
{
    int n = ksnprintf(b, max, "# trace: kinds 1 switch, 2 wake, 3 compose, 4 present, 5 frame, 6 input\n");
    for (int id = 0; id < task_top && n < max; id++) {
        const struct task *t = task_at(id);
        if (t && t->state != T_FREE) n += ksnprintf(b + n, max - n, "task %d %s\n", id, t->name);
    }
    uint32_t end = __atomic_load_n(&ring_next, __ATOMIC_ACQUIRE), start = end > TRACE_EVENTS ? end - TRACE_EVENTS : 0;
    for (uint32_t i = start; i < end && n < max; i++) {
        const struct trace_ev *e = &ring[i % TRACE_EVENTS];
        n += ksnprintf(b + n, max - n, "%llu %u %u %u %u\n", (unsigned long long)e->us, e->cpu, e->kind, e->a, e->b);
    }
    return n < max ? n : max - 1;
}
#endif
