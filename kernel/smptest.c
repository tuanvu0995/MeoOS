/* smptest: checks of the scheduler and the locking on several cores (docs/kernel/smp.md).
 *
 *     smptest [seconds]        default 10; prints one line per check and "smptest: PASS" or "smptest: FAIL"
 *
 * 1. Parallel work: as many busy threads as there are cores must really run at the same time.
 * 2. Stress, for the given time, all at once on all cores: semaphore ping-pong, a counter under an
 *    rmutex (also held across a sleep), a counter under arch_irq_save, heap blocks with a pattern,
 *    sleeps, file writes and reads, calls to the other cores, and threads that are killed at random
 *    moments while they use all of these. Every counter must add up and the locks must still work.
 * 3. Reaping under load: every core busy (no idle task runs), threads created and ended quickly: the reaper
 *    task must free their slots within a bound.
 * 4. A full task table: task_create() called with interrupts masked must fail at once, without sleeping
 *    and with interrupts still masked; once tasks have ended and the reaper has run it must work again.
 * 5. A lock held by a normal task among hogs: a high priority task that waits for it must get it after about
 *    the holder's own work, not after the hogs' time slices (priority inheritance of the rmutex).
 * It is an app so that Ctrl-C ends it; its threads end with it. With one core it runs the same checks
 * (the first only reports the time). */
#include "c3os.h"

#define WORKERS  6                      /* stress threads at most (fewer when the task table is nearly full) */
#define VICTIMS  3                      /* threads that get killed and restarted */
#define MIN_FREE (2 + VICTIMS + 2 + 1)  /* ping, pong, the victims, two workers, one slot to spare */

static volatile bool stop;
static volatile uint32_t failures;
static struct rmutex mtx;
static uint32_t mtx_count;              /* under mtx */
static uint32_t irq_count;              /* under arch_irq_save */
static volatile uint32_t mtx_done[WORKERS + VICTIMS], irq_done[WORKERS + VICTIMS];
static sem_t ping, pong;
static volatile uint32_t pings, pongs, sleeps, heap_rounds, file_rounds, calls, call_hits;
static volatile uint32_t cpu_seen;      /* bit per core a stress thread ran on */

static void wait_gone(int id);

static void fail(const char *what)
{
    failures++;
    kprintf("[smptest] FAILED: %s (task %d)\n", what, current_task->id);
}

static uint32_t rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }

static void note_cpu(void)
{
    irq_state_t f = arch_irq_save();
    cpu_seen |= 1u << this_cpu()->id;
    arch_irq_restore(f);
}

/* ---- 1. parallel work ----
 * Every thread counts, and between two looks a few hundred instructions apart checks whether its
 * neighbour's counter moved. On one core that happens only when the looker is switched out in
 * between, a few times per hundred thousand looks; when the neighbour runs on another core at the same
 * moment it happens nearly every time. This does not depend on how fast the machine is. */
#define BURN_MS 400
static volatile uint32_t burn_left, burn_n;
static volatile uint32_t burn_count[MAX_CPUS];
static uint32_t burn_looks[MAX_CPUS], burn_moved[MAX_CPUS];

static void burn(void *arg)
{
    uint32_t me = (uint32_t)(uintptr_t)arg, other = (me + 1) % burn_n, looks = 0, moved = 0;
    uint64_t end = platform_time_us() + BURN_MS * 1000;
    while (platform_time_us() < end) {
        uint32_t before = burn_count[other];
        for (int i = 0; i < 200; i++) burn_count[me]++;
        if (burn_count[other] != before) moved++;
        looks++;
    }
    note_cpu();
    irq_state_t f = arch_irq_save();
    burn_looks[me] = looks;
    burn_moved[me] = moved;
    burn_left--;
    arch_irq_restore(f);
}

/* Returns the share of looks, in tenths of a percent, in which the neighbour was seen running (the lowest of all threads) */
static uint32_t burn_together(int n)
{
    burn_left = burn_n = (uint32_t)n;
    for (int i = 0; i < n; i++)
        if (thread_start_ex("burn", burn, (void *)(uintptr_t)i, 2048, 3) < 0) { fail("cannot start a thread"); burn_left--; }
    while (burn_left) task_sleep(5);
    uint32_t low = 1000;
    for (int i = 0; i < n; i++) {
        uint32_t pm = burn_looks[i] ? (uint32_t)((uint64_t)burn_moved[i] * 1000 / burn_looks[i]) : 0;
        if (pm < low) low = pm;
    }
    return low;
}

/* ---- 2. stress ---- */
static void use_locks(int me, uint32_t *seed)
{
    rmutex_lock(&mtx);
    uint32_t v = mtx_count;
    if ((rnd(seed) & 63) == 0) task_sleep(1);           /* a lock may be held across a sleep */
    else if ((rnd(seed) & 7) == 0) task_yield();
    rmutex_lock(&mtx);                                  /* recursive */
    mtx_count = v + 1;
    mtx_done[me]++;
    rmutex_unlock(&mtx);
    rmutex_unlock(&mtx);

    irq_state_t f = arch_irq_save();
    uint32_t w = irq_count;
    for (volatile int i = 0; i < 8; i++) { }
    irq_count = w + 1;
    irq_done[me]++;
    arch_irq_restore(f);
}

static void use_heap(uint32_t *seed)
{
    uint32_t n = 16 + rnd(seed) % 3000;
    uint8_t *p = kmalloc(n), tag = (uint8_t)rnd(seed);
    if (!p) { fail("kmalloc"); return; }
    memset(p, tag, n);
    if ((rnd(seed) & 15) == 0) task_yield();
    for (uint32_t i = 0; i < n; i++)
        if (p[i] != tag) { fail("heap block changed under its owner"); break; }
    kfree(p);
    heap_rounds++;
}

static void use_file(int me, uint32_t *seed)
{
    char path[32], out[64], in[64];
    ksnprintf(path, sizeof(path), "/tmp/smptest.%d", me);
    int n = ksnprintf(out, sizeof(out), "smptest %d %u\n", me, (unsigned)rnd(seed));
    if (file_write(path, out, n) != n) { fail("file_write"); return; }
    if (file_read(path, in, sizeof(in)) != n || memcmp(in, out, (size_t)n)) fail("file read back differs");
    file_rounds++;
}

static void worker(void *arg)
{
    int me = (int)(uintptr_t)arg;
    uint32_t seed = 0x9e3779b9u * (uint32_t)(me + 1);
    while (!stop) {
        note_cpu();
        switch (rnd(&seed) % 8) {
        case 0: case 1: case 2: use_locks(me, &seed); break;
        case 3: case 4: use_heap(&seed); break;
        case 5: task_sleep(1 + rnd(&seed) % 3); sleeps++; break;
        case 6: if ((rnd(&seed) & 31) == 0) use_file(me, &seed); break;
        default: task_yield(); break;
        }
    }
}

/* A victim does the same work until it is killed, anywhere. Whatever it held must come free. */
static void victim(void *arg)
{
    int me = (int)(uintptr_t)arg;
    uint32_t seed = 0x85ebca6bu * (uint32_t)(me + 1) + ticks;
    for (;;) {
        note_cpu();
        switch (rnd(&seed) % 4) {
        case 0: use_locks(me, &seed); break;
        case 1: use_heap(&seed); break;
        case 2: if ((rnd(&seed) & 15) == 0) use_file(me, &seed); break;
        default: for (volatile int i = 0; i < 2000; i++) { } break;    /* busy on its core, interrupts on */
        }
    }
}

static void ping_task(void *arg)
{
    while (!stop) {
        sem_post(&ping);
        if (!sem_wait_timeout(&pong, 2000)) { if (!stop) fail("no pong within 2 s"); continue; }
        pongs++;
    }
}

static void pong_task(void *arg)
{
    while (!stop) {
        if (!sem_wait_timeout(&ping, 100)) continue;
        pings++;
        sem_post(&pong);
    }
}

static void call_fn(void *arg)
{
    if (!arch_irq_enabled()) call_hits++;       /* runs in the other core's interrupt handler */
}

/* ---- 3. dead tasks are collected while every core is busy ---- */
#define REAP_ROUNDS   40
#define REAP_BATCH    4
#define REAP_BOUND_MS 500               /* from "all threads of a batch have ended" to "no zombie left" */

static void spin(void *arg) { while (!stop) { } }
static void quick(void *arg) { }

static int count_state(int state)
{
    int n = 0;
    irq_state_t f = arch_irq_save();
    for (int i = 1; i < MAX_TASKS; i++) n += tasks[i].state == state;
    arch_irq_restore(f);
    return n;
}

/* Before a part that counts slots: what the part before it left behind must be gone */
static void wait_collected(void)
{
    for (int w = 0; w < 4000 && count_state(T_ZOMBIE); w++) task_sleep(5);
    if (count_state(T_ZOMBIE)) fail("dead threads of the part before were still there after 20 s");
}

static void reap_under_load(int ncpu)
{
    int spinner[MAX_CPUS], made = 0;
    uint32_t worst = 0;
    wait_collected();                           /* threads that were killed while they held a lock take longest */
    uint32_t before = failures;
    stop = false;
    for (int i = 0; i < ncpu; i++) spinner[i] = thread_start_ex("smp-spin", spin, NULL, 1024, 2);
    for (int r = 0; r < REAP_ROUNDS && failures == before; r++) {
        int id[REAP_BATCH];
        for (int i = 0; i < REAP_BATCH; i++)
            if ((id[i] = thread_start_ex("smp-quick", quick, NULL, 1024, 2)) >= 0) made++;
        for (int i = 0; i < REAP_BATCH; i++)                /* first let them run and end ... */
            for (int w = 0; id[i] > 0 && thread_running(id[i]) && w < 1000; w++) task_sleep(2);
        uint32_t t0 = ticks;                                /* ... then time how long they stay dead and uncollected */
        while (count_state(T_ZOMBIE) && ticks - t0 < REAP_BOUND_MS) task_sleep(2);
        if (count_state(T_ZOMBIE)) fail("dead threads were not collected within the bound while every core was busy");
        if (ticks - t0 > worst) worst = ticks - t0;
    }
    stop = true;
    for (int i = 0; i < ncpu; i++) if (spinner[i] > 0) wait_gone(spinner[i]);
    printf("reaping: %d threads ended under load on %d core%s, slowest collection %u ms\n", made, ncpu, ncpu == 1 ? "" : "s", (unsigned)worst);
}

/* ---- 4. task_create with interrupts masked and no free slot ---- */
static void filler(void *arg) { while (!stop) task_sleep(20); }
static void nothing(void *arg) { }

static void full_table(void)
{
    int made = 0;
    wait_collected();                           /* with interrupts masked a dead thread's slot is refused, and free a moment later */
    stop = false;
    while (made < MAX_TASKS && thread_start_ex("smp-fill", filler, NULL, 1024, 1) >= 0) made++;
    int free_before = count_state(T_FREE);

    irq_state_t f = arch_irq_save();
    uint32_t run = current_task->last_run;      /* changes whenever this task is given a core again */
    int id = task_create("smp-none", nothing, NULL, 1024, 1, NULL);
    bool masked = !arch_irq_enabled(), slept = current_task->last_run != run;
    arch_irq_restore(f);
    if (id >= 0) fail("task_create found a slot in a full table");
    if (!masked) fail("task_create with interrupts masked came back with interrupts on");
    if (slept) fail("task_create with interrupts masked gave up the core");

    stop = true;                                /* the fillers end; the reaper, woken by each, frees their slots */
    uint32_t t0 = ticks;
    while (count_state(T_FREE) < free_before + made && ticks - t0 < 5000) task_sleep(5);
    if (count_state(T_FREE) < free_before + made) fail("the slots of ended tasks did not come back within 5 s");
    f = arch_irq_save();
    id = task_create("smp-none", nothing, NULL, 1024, 1, NULL);
    arch_irq_restore(f);
    if (id < 0) fail("task_create with interrupts masked failed although slots were free");
    printf("full table: %d fillers, masked task_create refused, slots back after %u ms\n", made, (unsigned)(ticks - t0));
}

/* ---- 5. a lock that a high priority task waits for, held by a normal one among hogs ---- */
#define LEND_ROUNDS  40
#define LEND_WORK_US 2000               /* what the holder computes with the lock held */
#define LEND_BOUND_US 10000             /* the worst wait allowed: its work, and a tick or two */
static struct rmutex lend_mtx;
static volatile uint32_t lend_iters;    /* loop rounds of about LEND_WORK_US, measured alone */
static volatile uint32_t lend_sink;

static void lend_work(uint32_t n) { for (uint32_t i = 0; i < n; i++) lend_sink += i; }

static void lend_holder(void *arg)
{
    while (!stop) {
        rmutex_lock(&lend_mtx);
        lend_work(lend_iters);
        rmutex_unlock(&lend_mtx);
        task_sleep(1);
    }
}

static volatile uint32_t lend_worst, lend_sum, lend_n;

static void lend_waiter(void *arg)
{
    for (int r = 0; r < LEND_ROUNDS && !stop; r++) {
        task_sleep(7);
        uint64_t t0 = platform_time_us();
        rmutex_lock(&lend_mtx);
        uint32_t w = (uint32_t)(platform_time_us() - t0);
        rmutex_unlock(&lend_mtx);
        lend_sum += w;
        lend_n++;
        if (w > lend_worst) lend_worst = w;
    }
}

static void lock_lending(int ncpu)
{
    wait_collected();
    uint64_t t0 = platform_time_us();
    lend_work(1000000);
    uint64_t took = platform_time_us() - t0;
    lend_iters = (uint32_t)(1000000ull * LEND_WORK_US / (took ? took : 1));
    rmutex_init(&lend_mtx);
    lend_worst = lend_sum = lend_n = 0;
    stop = false;
    int id[2 * MAX_CPUS + 2], n = 0;
    for (int i = 0; i < 2 * ncpu; i++) id[n++] = thread_start_ex("smp-hog", spin, NULL, 1024, 2);
    id[n++] = thread_start_ex("smp-holder", lend_holder, NULL, 2048, 2);
    int waiter = thread_start_ex("smp-waiter", lend_waiter, NULL, 2048, 3);
    for (int i = 0; i < n; i++) if (id[i] < 0) fail("cannot start a thread");
    if (waiter < 0) fail("cannot start a thread");
    else wait_gone(waiter);
    stop = true;
    for (int i = 0; i < n; i++) if (id[i] > 0) wait_gone(id[i]);
    if (lend_n && lend_worst > LEND_BOUND_US) fail("a high priority task waited too long for a lock a normal one held");
    printf("lending: a priority 3 task waited for a lock held %u us by a normal task among %d hogs: mean %u us, worst %u us\n",
           LEND_WORK_US, 2 * ncpu, (unsigned)(lend_n ? lend_sum / lend_n : 0), (unsigned)lend_worst);
}

static void wait_gone(int id)
{
    for (int i = 0; i < 2000 && thread_running(id); i++) task_sleep(5);
    if (thread_running(id)) fail("a thread did not end");
}

APP_DEFINE(smptest, "[seconds]", "test the scheduler and the locks on all cores", 0, 0)
{
    uint32_t secs = 10;
    if (argc > 2 || (argc == 2 && !parse_u32(argv[1], &secs))) return USAGE;
    int ncpu = smp_ncpus, nfree = 0;
    for (int i = 1; i < MAX_TASKS; i++) nfree += tasks[i].state == T_FREE;
    int need = ncpu + REAP_BATCH + 1 > MIN_FREE ? ncpu + REAP_BATCH + 1 : MIN_FREE;     /* part 3: a thread per core and a batch */
    if (need < 2 * ncpu + 3) need = 2 * ncpu + 3;                       /* part 5: two hogs per core, two threads */
    if (nfree < need) { printf("smptest: needs %d free task slots, there are %d: close some apps\n", need, nfree); return 1; }
    int nwork = nfree - MIN_FREE + 2 < WORKERS ? nfree - MIN_FREE + 2 : WORKERS;
    failures = 0;
    cpu_seen = 0;
    printf("smptest: %d core%s, %u s of stress with %d workers\n", ncpu, ncpu == 1 ? "" : "s", (unsigned)secs, nwork);

    /* 1. parallel work. On one core the share is a few hundredths of a percent; several percent already
     * mean cores running at the same time (a busy host does not run all virtual cores all the time). */
    uint32_t pm = burn_together(ncpu > 1 ? ncpu : 2);
    bool par = ncpu == 1 || pm >= 20;
    printf("parallel: %d busy threads saw each other running in %u.%u%% of their looks: %s\n", ncpu > 1 ? ncpu : 2,
           (unsigned)(pm / 10), (unsigned)(pm % 10), ncpu == 1 ? "one core, nothing to check" : par ? "ok" : "NOT PARALLEL");
    if (!par) failures++;

    /* 2. stress */
    stop = false;
    mtx_count = irq_count = 0;
    pings = pongs = sleeps = heap_rounds = file_rounds = calls = call_hits = 0;
    memset((void *)mtx_done, 0, sizeof(mtx_done));
    memset((void *)irq_done, 0, sizeof(irq_done));
    rmutex_init(&mtx);
    sem_init(&ping, 0);
    sem_init(&pong, 0);
    vfs_mkdir("/tmp");
    int ids[WORKERS + 2], nid = 0, vid[VICTIMS];
    uint32_t kills = 0, slow_kills = 0, slowest_kill = 0, seed = 0xc0ffee ^ ticks;
    for (int i = 0; i < nwork; i++) ids[nid++] = thread_start_ex("smp-work", worker, (void *)(uintptr_t)i, 4096, 2);
    ids[nid++] = thread_start_ex("smp-ping", ping_task, NULL, 2048, 2);
    ids[nid++] = thread_start_ex("smp-pong", pong_task, NULL, 2048, 2);
    for (int i = 0; i < VICTIMS; i++) vid[i] = thread_start_ex("smp-victim", victim, (void *)(uintptr_t)(WORKERS + i), 4096, 2);
    for (int i = 0; i < nid; i++) if (ids[i] < 0) fail("cannot start a thread");

    uint32_t end = ticks + secs * 1000;
    while ((int32_t)(end - ticks) > 0) {
        task_sleep(3 + rnd(&seed) % 40);
        int v = (int)(rnd(&seed) % VICTIMS);
        if (vid[v] > 0) {
            task_kill(vid[v]);
            /* it must be off every core now, unless the kill was postponed because it holds a kernel lock:
             * then it ends when it releases the lock, and its successor waits for that (not for ever) */
            if (tasks[vid[v]].flags & TF_KILLED) {
                slow_kills++;
                /* It may be waiting for the file system behind a disk request, and a busy host can hold one
                 * request for seconds (drivers/vblk.c gives it 15 s): the limit is above that. */
                uint32_t t0 = ticks;
                while (thread_running(vid[v]) && ticks - t0 < 20000) task_sleep(2);
                if (thread_running(vid[v])) fail("a task killed while it held a lock was still there after 20 s");
                if (ticks - t0 > slowest_kill) slowest_kill = ticks - t0;
            } else if (task_on_cpu(&tasks[vid[v]])) fail("a killed task still runs after task_kill returned");
            kills++;
        }
        vid[v] = thread_start_ex("smp-victim", victim, (void *)(uintptr_t)(WORKERS + v), 4096, 2);
        if (vid[v] < 0) task_sleep(20);         /* the table is full until the idle task has reaped */
        if ((rnd(&seed) & 3) == 0) {
            uint32_t before = call_hits;
            smp_call_others(call_fn, NULL);
            calls++;
            if (call_hits - before != (uint32_t)(smp_ncpus - 1)) fail("smp_call_others did not run on every other core");
        }
    }
    for (int i = 0; i < VICTIMS; i++) if (vid[i] > 0) task_kill(vid[i]);
    stop = true;
    for (int i = 0; i < nid; i++) if (ids[i] > 0) wait_gone(ids[i]);

    /* the locks must be free and every count must add up */
    if (!sem_wait_timeout(&mtx.sem, 1500)) fail("the rmutex was left locked by a killed task");
    else sem_post(&mtx.sem);
    uint32_t m = 0, q = 0;
    for (int i = 0; i < WORKERS + VICTIMS; i++) { m += mtx_done[i]; q += irq_done[i]; }
    if (m != mtx_count) fail("the counter under the rmutex lost updates");
    if (q != irq_count) fail("the counter under arch_irq_save lost updates");
    char probe[8];
    if (file_write("/tmp/smptest.end", "ok\n", 3) != 3 || file_read("/tmp/smptest.end", probe, sizeof(probe)) != 3)
        fail("the file system does not answer after the kills");
    cpumask_t all = 0;
    for (int i = 0; i < MAX_CPUS; i++) if (cpus[i].online) all |= (cpumask_t)1 << i;
    if (ncpu > 1 && cpu_seen != all) fail("not every core ran a test thread");

    printf("stress: rmutex %u, irq_save %u, heap %u, sleeps %u, files %u, ping-pong %u/%u, kills %u (%u postponed, slowest %u ms), calls %u, cores used 0x%x\n",
           (unsigned)mtx_count, (unsigned)irq_count, (unsigned)heap_rounds, (unsigned)sleeps, (unsigned)file_rounds,
           (unsigned)pings, (unsigned)pongs, (unsigned)kills, (unsigned)slow_kills, (unsigned)slowest_kill, (unsigned)calls, (unsigned)cpu_seen);
    /* 3. reaping under load */
    reap_under_load(ncpu);

    /* 4. a full task table */
    full_table();

    /* 5. a lock held among hogs */
    lock_lending(ncpu);

    printf("smptest: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
