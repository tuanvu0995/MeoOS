/* Several CPU cores: the kernel lock, starting the other cores, calls between cores, per-core times.
 * The model and the rules are in include/smp.h and docs/kernel/smp.md. */
#include "kernel.h"
#include "igd_guard.h"
#include "schedstat.h"

struct cpu cpus[MAX_CPUS];
int smp_ncpus = 1;

/* ---- the kernel lock ----
 * A plain test-and-set spinlock, not a fair (ticket) one: MeoOS runs in virtual machines, where the host
 * may stop a virtual core at any time, and a fair lock then makes everybody wait for a core that is not
 * running. It starts out held: the boot core runs with interrupts masked until kmain() turns them on. */
static volatile uint32_t klock = 1;
static volatile bool halted;            /* smp_halt_others(): nobody gets the lock any more */

void kernel_lock(void)
{
    while (__atomic_exchange_n(&klock, 1, __ATOMIC_ACQUIRE))
        while (klock) {
            if (halted) for (;;) arch_idle();   /* interrupts are masked: this core is out for good */
            arch_spin_poll();
            igd_guard_tick();
            arch_cpu_relax();
        }
#ifdef CONFIG_LOCKSTAT
    lockstat_taken(__builtin_return_address(0));
#endif
}

/* Taken from task code that had interrupts on (arch_irq_save). A task that was killed from another core
 * keeps running until the interrupt reaches its core; it must not get into a critical section, where it
 * could take a semaphore it will never give back or put itself to sleep and so come back to life. */
void kernel_lock_task(void)
{
    kernel_lock();
#ifdef CONFIG_LOCKSTAT
    lockstat_taken(__builtin_return_address(0));       /* where arch_irq_save() was called */
#endif
    const struct task *t = arch_current_task();
    if (t && t->state == T_ZOMBIE) for (;;) arch_yield();
}

void kernel_unlock(void)
{
#ifdef CONFIG_LOCKSTAT
    lockstat_released();
#endif
    __atomic_store_n(&klock, 0, __ATOMIC_RELEASE);
}

/* ---- platforms with one core provide nothing ---- */
__attribute__((weak)) void arch_spin_poll(void) { }
__attribute__((weak)) bool platform_cpus_park(void) { return true; }
__attribute__((weak)) bool platform_cpus_answer(void) { return true; }
__attribute__((weak)) int  platform_cpu_count(void) { return 1; }
__attribute__((weak)) bool platform_cpu_start(int cpu, struct task *idle) { return false; }
__attribute__((weak)) void platform_cpu_init(void) { }
__attribute__((weak)) void platform_cpu_tick(bool on) { }
__attribute__((weak)) void platform_timer_sleep(uint64_t us) { }      /* none: the boot core's tick goes on */
__attribute__((weak)) void platform_ipi(int cpu) { }
__attribute__((weak)) void platform_cpus_started(void) { }

/* ---- starting the other cores ---- */
#define CPU_STACK 8192          /* bytes, for the idle task and for the interrupt stack of a core */
static struct task idle_tasks[MAX_CPUS - 1];        /* tasks[0] is the idle task of core 0 */
static uint8_t cpu_stacks[MAX_CPUS - 1][2][CPU_STACK] __attribute__((aligned(16)));

void smp_init(void)
{
    int n = platform_cpu_count();
    if (n > MAX_CPUS) n = MAX_CPUS;
    for (int i = 1; i < n; i++) {
        struct cpu *c = &cpus[i];
        struct task *t = &idle_tasks[i - 1];
        strlcpy(t->name, "idle", sizeof(t->name));
        t->state = T_RUNNING;
        t->flags = TF_ESSENTIAL;                    /* id 0, priority 0, essential: like tasks[0] */
        t->stack = cpu_stacks[i - 1][0];
        t->stack_size = CPU_STACK;
        memset(t->stack, STACK_FILL, CPU_STACK);    /* for task_stack_used() and the overflow check */
        t->sp = t->stack + CPU_STACK;               /* arch_secondary_entry starts on it */
        t->cpu = c;
        strlcpy(t->cwd, "/", sizeof(t->cwd));
        c->id = i;
        c->irq_stack_top = cpu_stacks[i - 1][1] + CPU_STACK;
        c->current = c->idle = t;
        if (!platform_cpu_start(i, t)) { kprintf("[smp] cpu %d did not start\n", i); continue; }
        /* It reports as soon as it runs, then waits for the kernel lock, which this core holds until
         * kmain() turns interrupts on. */
        for (uint64_t end = platform_time_us() + 1000000; !c->started && platform_time_us() < end; ) arch_cpu_relax();
        if (!c->started) kprintf("[smp] cpu %d did not start\n", i);
    }
    platform_cpus_started();
}

void smp_secondary_main(void)
{
    struct cpu *c = this_cpu();
    __atomic_store_n(&c->started, 1, __ATOMIC_RELEASE);
    kernel_lock();                      /* interrupts are masked: from here on the usual rule holds */
    platform_cpu_init();
    arch_cpu_name(c->name, sizeof(c->name));
    c->last_switch = platform_time_us();
    c->same_task_since = ticks;
    c->online = true;
    smp_ncpus++;
    kprintf("[smp] cpu %d online\n", c->id);
    arch_irq_enable();
    task_yield();                       /* take a ready task if there is one */
    for (;;) sched_idle();
}

/* ---- interrupts between cores: one interrupt, two meanings (reschedule, run a function) ---- */
static struct {
    void (*fn)(void *arg);
    void *arg;
    const void *mm;                     /* only cores that have this address space loaded (NULL: all) */
    volatile uint32_t pending;          /* bit per core that has not run fn yet */
    bool busy;
} call;

void smp_kick(struct cpu *c)
{
    c->kicked = true;
    c->resched = 1;
    platform_ipi(c->id);
}

void smp_ipi(void)
{
    struct cpu *c = this_cpu();
    if (call.pending & (1u << c->id)) {
        call.fn(call.arg);
        call.pending &= ~(1u << c->id);
    }
    /* a reschedule request needs nothing here: need_resched is set and the end of the trap acts on it */
}

static void call_others(const void *mm, void (*fn)(void *arg), void *arg)
{
    irq_state_t f;
    for (;;) {                          /* one call at a time; while waiting, this core serves the other caller */
        f = arch_irq_save();
        if (!call.busy) break;
        arch_irq_restore(f);
        arch_cpu_relax();
    }
    struct cpu *me = this_cpu();
    uint32_t mask = 0;
    for (int i = 0; i < MAX_CPUS; i++)
        if (&cpus[i] != me && cpus[i].online && (!mm || cpus[i].mm == mm)) mask |= 1u << i;
    call.fn = fn;
    call.arg = arg;
    call.mm = mm;
    call.pending = mask;
    call.busy = mask != 0;
    for (int i = 0; i < MAX_CPUS; i++)
        if (mask & (1u << i)) platform_ipi(i);
    arch_irq_restore(f);
    if (!mask) return;
    while (call.pending) arch_cpu_relax();
    f = arch_irq_save();
    call.busy = false;
    arch_irq_restore(f);
}

void smp_call_others(void (*fn)(void *arg), void *arg) { call_others(NULL, fn, arg); }

/* ---- taking cores out of work ---- */
void smp_stop_others(void)
{
    static bool stopping;               /* one caller: a second one would take the first one's core away too */
    irq_state_t f = arch_irq_save();
    if (stopping) {                     /* it sleeps for good; its task goes on living on the first caller's core */
        arch_irq_restore(f);
        for (;;) task_sleep(1000);
    }
    stopping = true;
    struct cpu *me = this_cpu();
    for (int i = 0; i < MAX_CPUS; i++) {
        struct cpu *o = &cpus[i];
        if (o == me || !o->online) continue;
        o->online = false;              /* sched_pick() gives it only its idle task from now on */
        smp_ncpus--;
        smp_kick(o);
    }
    arch_irq_restore(f);
    for (int i = 0; i < MAX_CPUS; i++)
        while (&cpus[i] != me && cpus[i].started && cpus[i].current != cpus[i].idle) arch_cpu_relax();
}

void smp_halt_others(void)
{
    const struct cpu *me = arch_current_task() ? this_cpu() : &cpus[0];    /* also before the scheduler exists */
    halted = true;
    for (int i = 0; i < MAX_CPUS; i++)
        if (cpus[i].started && &cpus[i] != me) platform_ipi(i);     /* out of code that runs with interrupts on */
}

/* ---- address spaces ---- */
void smp_mm_set(void *mm) { this_cpu()->mm = mm; }

bool smp_mm_live_elsewhere(const void *mm)
{
    irq_state_t f = arch_irq_save();
    struct cpu *me = this_cpu();
    bool live = false;
    for (int i = 0; i < MAX_CPUS; i++)
        if (&cpus[i] != me && cpus[i].online && cpus[i].mm == mm) live = true;
    arch_irq_restore(f);
    return live;
}

void smp_tlb_shootdown(const void *mm, void (*flush)(void *arg), void *arg)
{
    if (mm && smp_mm_live_elsewhere(mm)) call_others(mm, flush, arg);
}

/* ---- per-core times ---- */
bool smp_cpu_times(int cpu, uint64_t *busy_us, uint64_t *idle_us)
{
    if (cpu < 0 || cpu >= MAX_CPUS || !cpus[cpu].online) return false;
    struct cpu *c = &cpus[cpu];
    irq_state_t f = arch_irq_save();
    uint64_t now = platform_time_us(), run = now > c->last_switch ? now - c->last_switch : 0;
    *busy_us = c->busy_us + (c->current == c->idle ? 0 : run);
    *idle_us = c->idle_us + (c->current == c->idle ? run : 0);
    arch_irq_restore(f);
    return true;
}

uint64_t smp_idle_us(void)
{
    uint64_t sum = 0, busy, idle;
    int n = 0;
    for (int i = 0; i < MAX_CPUS; i++)
        if (smp_cpu_times(i, &busy, &idle)) { sum += idle; n++; }
    return n ? sum / n : 0;
}
