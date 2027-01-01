/* Priority + round-robin scheduler for one or several cores, semaphores, sleep.
 * All scheduler state (tasks[], cpus[], semaphore counts) is read and written with interrupts masked,
 * which means under the kernel lock (include/smp.h). One run queue, shared by all cores: sched_pick()
 * on any core takes the best ready task. A core with nothing to do runs its own idle task and waits for
 * an interrupt; whoever makes a task ready sends it one (smp_kick). */
#include "kernel.h"
#include "proc.h"
#include "signal.h"
#include "reliab.h"
#include "cpupower.h"
#include "service.h"
#include "vfs.h"
#include "netapi.h"
#include "schedstat.h"

struct task  tasks[MAX_TASKS];
/* The slots of threads, allocated when first needed and kept for later threads */
#define SLOT_CHUNK 16
static struct task *thread_slots[MAX_SLOTS - MAX_TASKS];
_Static_assert((MAX_SLOTS - MAX_TASKS) % SLOT_CHUNK == 0, "whole chunks");
int task_top = MAX_TASKS;

/* ---- what the scheduler looks at ----
 * Its cost must not grow with the number of tasks that sleep, nor with the slots that were ever used, so the
 * tasks it has to find are in lists. All under the kernel lock.
 *   ready[rank]   tasks in T_READY, rank = 2 * level + woke, the one that waited longest first; level is
 *                 2 * prio + 1 for the threads of the process that has the focus (sched_focus) until they use up
 *                 a time slice without waiting (else such a thread would keep the others of its priority off), else
 *                 2 * prio
 *   waiting[h]    tasks blocked on a semaphore, by a hash of it
 *   timed         tasks with a wake_us; next_wake is the earliest (or earlier), so a tick looks only when one is due
 * A task is taken out when it is woken or picked. One that is ended meanwhile stays where it is until the
 * list is next walked, which sees from its state that it does not belong (a slot, once used, is never freed
 * as memory, so such a link never dangles). */
#define RANKS       (4 * (PRIO_MAX + 1))
#define PRIO_NORMAL 2
#define WAIT_HEADS  64
static struct dlink ready[RANKS], waiting[WAIT_HEADS], timed;
static uint64_t next_wake;              /* meaningful while 'timed' is not empty */

#define TASK_OF(l, member) ((struct task *)((char *)(l) - offsetof(struct task, member)))

static void list_init(struct dlink *head) { head->next = head->prev = head; }
static bool list_empty(const struct dlink *head) { return head->next == head; }

static void list_del(struct dlink *l)
{
    if (!l->next) return;
    l->prev->next = l->next;
    l->next->prev = l->prev;
    l->next = l->prev = NULL;
}

static void list_add(struct dlink *head, struct dlink *l)      /* at the end; out of where it was first */
{
    list_del(l);
    l->next = head;
    l->prev = head->prev;
    head->prev->next = l;
    head->prev = l;
}

/* The process whose window has the keyboard (its first task), 0: none. Its normal priority threads go before
 * the other ones of that priority, and a wake-up of one takes a core from them at once. */
static uint8_t focus_app;

static unsigned level(const struct task *t)
{
    unsigned l = 2u * t->prio + (t->prio == PRIO_NORMAL && focus_app && !t->spent && (t->app ? t->app : t->id) == focus_app);
    return t->lent > l ? t->lent : l;
}

static unsigned rank_of(const struct task *t) { return 2 * level(t) + (t->woke ? 1 : 0); }

static void ready_add(struct task *t) { list_add(&ready[rank_of(t)], &t->ready_link); }

void task_lend(struct task *to)
{
    unsigned l = level(current_task);
    if (l <= level(to)) return;
    to->lent = (uint8_t)l;
    if (to->state == T_READY) ready_add(to);        /* to the list of its new rank */
}

void sched_focus(int task)
{
    irq_state_t f = arch_irq_save();
    focus_app = task > 0 && task < MAX_TASKS ? (tasks[task].app ? tasks[task].app : (uint8_t)task) : 0;
    arch_irq_restore(f);
}

static struct dlink *wait_head(const sem_t *s)
{
    return &waiting[((uint64_t)(uintptr_t)s * 0x9E3779B97F4A7C15ull) >> 58];
}
_Static_assert(WAIT_HEADS == 1 << (64 - 58), "semaphore hash");

static bool boot_ticks = true;          /* the periodic tick of the boot core is on */
static bool boot_alarm;                 /* else: an interrupt is asked for, at boot_due */
static uint64_t boot_due;
#define TICK_US (1000000u / TICK_HZ)

/* A task sleeps until `when` (platform_time_us()). The boot core wakes it; if that core would look only later (it
 * idles with a later alarm, or its next tick comes after `when`), it has to ask for its interrupt again: here on
 * the boot core, where the switch that follows does it, else by a kick. */
static void timer_add(struct task *t, uint64_t when)
{
    t->wake_us = when ? when : 1;
    if (list_empty(&timed) || when < next_wake) next_wake = when;
    list_add(&timed, &t->timer_link);
    bool later = boot_ticks ? when < platform_time_us() + TICK_US : !boot_alarm || when < boot_due;
    if (later && this_cpu()->id) {
        if (!cpus[0].kicked) smp_kick(&cpus[0]);
    } else if (later && !boot_ticks) {
        boot_alarm = false;                 /* this core, between two interrupts: its next pick or tick asks again */
    }
}

struct task *task_at(int id)
{
    if (id < 0 || id >= MAX_SLOTS) return NULL;
    return id < MAX_TASKS ? &tasks[id] : thread_slots[id - MAX_TASKS];
}
static uint64_t tick_base;

uint32_t sched_ticks(void) { return (uint32_t)((platform_time_us() - tick_base) / TICK_US); }

/* ---- the boot core's timer (docs/kernel/scheduler.md, "The tick") ----
 * While it runs a task, the boot core ticks like the others, but a sleeper due before the next tick gets an
 * interrupt of its own at its time (the tick starts again after it). While it idles it asks for one interrupt, at
 * the time the earliest sleeper is due. All of this is under the kernel lock. */
#define SLEEP_MAX_US 3600000000ull      /* a longer wait is split: platforms need not count further */
static int idle_waiting;                /* the boot core's idle task waits for a semaphore: it looks every tick */

static void boot_core_busy(uint64_t now)
{
    if (!list_empty(&timed) && next_wake < now + TICK_US && !idle_waiting) {
        if (boot_ticks || !boot_alarm || next_wake < boot_due) {
            boot_ticks = false;
            boot_alarm = true;
            boot_due = next_wake;
            platform_timer_sleep(next_wake > now ? next_wake - now : 1);
        }
        return;
    }
    if (!boot_ticks) platform_cpu_tick(true);
    boot_ticks = true;
}

/* The boot core is idle: interrupt it when the next sleeper is due, and not at all if there is none */
static void boot_core_idle(void)
{
    uint64_t now = platform_time_us(), earliest = 0;
    if (idle_waiting) {
        if (!boot_ticks) platform_cpu_tick(true);
        boot_ticks = true;
        return;
    }
    bool any = false;
    for (struct dlink *l = timed.next; l != &timed; l = l->next) {
        const struct task *t = TASK_OF(l, timer_link);
        if (!t->wake_us || (t->state != T_SLEEPING && t->state != T_BLOCKED)) continue;
        if (!any || t->wake_us < earliest) earliest = t->wake_us;
        any = true;
    }
    boot_ticks = false;
    boot_alarm = any;
    if (!any) { platform_timer_sleep(0); return; }
    next_wake = boot_due = earliest;
    uint64_t us = earliest > now ? earliest - now : 1;
    platform_timer_sleep(us < SLEEP_MAX_US ? us : SLEEP_MAX_US);
}
extern uint8_t _boot_stack[], _boot_stack_top[], _irq_stack_top[];

/* The trap entry code of every architecture relies on these offsets */
_Static_assert(offsetof(struct task, sp) == 0 && offsetof(struct task, cpu) == sizeof(void *), "struct task layout");
_Static_assert(offsetof(struct cpu, irq_stack_top) == 0, "struct cpu layout");

void sched_init(void)
{
    for (int i = 0; i < RANKS; i++) list_init(&ready[i]);
    for (int i = 0; i < WAIT_HEADS; i++) list_init(&waiting[i]);
    list_init(&timed);
    struct task *t = &tasks[0];
    t->id = 0;
    strlcpy(t->name, "idle", sizeof(t->name));
    t->state = T_RUNNING;
    t->prio = 0;
    t->flags = TF_ESSENTIAL;
    t->slice_end = TIME_SLICE;
    t->stack = _boot_stack;
    t->stack_size = (uint32_t)(_boot_stack_top - _boot_stack);
    /* fill the unused stack with a pattern to measure usage */
    uint8_t *here = (uint8_t *)__builtin_frame_address(0);
    for (uint8_t *p = _boot_stack; p < here - 256; p++) *p = STACK_FILL;
    for (int i = 1; i < MAX_TASKS; i++) tasks[i].id = i;
    strlcpy(t->cwd, "/", sizeof(t->cwd));
    struct cpu *c = &cpus[0];           /* the boot core; smp_init() adds the others */
    c->irq_stack_top = _irq_stack_top;
    c->current = c->idle = t;
    c->online = true;
    c->started = 1;
    t->cpu = c;
    arch_set_current_task(t);
    arch_cpu_name(c->name, sizeof(c->name));
    c->last_switch = tick_base = platform_time_us();
}

void task_to_boot_core(void)
{
    current_task->boot_core = 1;
    for (;;) {
        irq_state_t f = arch_irq_save();
        int id = this_cpu()->id;
        arch_irq_restore(f);
        if (!id) return;
        task_sleep(1);                  /* its tick wakes the sleeper and takes it */
    }
}

bool task_on_cpu(const struct task *t)
{
    for (int i = 0; i < MAX_CPUS; i++)
        if (cpus[i].current == t) return true;
    return false;
}

/* Wake an idle core that nobody has woken yet, if there is one: the core 'prefer' if it is such a
 * core (the one a task last ran on, so that a task that sleeps and wakes stays where it was), else the
 * first. Interrupts masked. */
static bool kick_idle_cpu(struct cpu *prefer)
{
    struct cpu *me = this_cpu();
    for (int i = -1; i < MAX_CPUS; i++) {
        struct cpu *o = i < 0 ? prefer : &cpus[i];
        if (!o || o == me || !o->online || o->kicked || o->current != o->idle) continue;
        smp_kick(o);
        return true;
    }
    return false;
}

/* Task t can run. Find it a core: this one if it is idle; else an idle one; else this one decides at
 * its next trap (as on one core), and a core that runs something less important than t and than
 * what this core runs is told to look too. Returns true if the choice was left to this core.
 * Interrupts masked. */
static bool make_ready(struct task *t)
{
    struct cpu *me = this_cpu();
    t->state = T_READY;
    t->spent = 0;                       /* it waited */
    t->wakeups++;
    t->ready_us = platform_time_us();
    trace_event(TR_WAKE, (uint32_t)t->id, (uint32_t)me->current->id);
    ready_add(t);
    if (t->boot_core && me->id) {
        /* No other core will take it, and the boot core may sleep for long: tell that one */
        struct cpu *boot = &cpus[0];
        if (!boot->kicked && (boot->current == boot->idle || level(boot->current) < level(t))) smp_kick(boot);
        return false;
    }
    if (me->online && me->current == me->idle) { me->resched = 1; return true; }
    if (kick_idle_cpu(t->cpu)) return false;
    me->resched = 1;
    struct cpu *low = NULL;
    for (int i = 0; i < MAX_CPUS; i++) {
        struct cpu *o = &cpus[i];
        if (o == me || !o->online || o->kicked) continue;
        if (level(o->current) < level(t) && level(o->current) < level((low ? low : me)->current)) low = o;
    }
    if (low) smp_kick(low);
    return true;
}

/* A task was ended from outside (task_kill, the death of its parent) and may be running on another core
 * this very moment: make those cores switch away from it now. Interrupts masked. */
static void kick_zombies(void)
{
    struct cpu *me = this_cpu();
    for (int i = 0; i < MAX_CPUS; i++) {
        struct cpu *o = &cpus[i];
        if (o != me && o->online && o->current->state == T_ZOMBIE) smp_kick(o);
    }
}

static void task_trampoline(void (*fn)(void *), void *arg)
{
    fn(arg);
    task_exit();
}

/* The essential system tasks, by name: without any of them the system is dead or cannot be used, and nothing
 * brings it back, so task_kill() refuses to end them. This is the only list. A task gets the TF_ESSENTIAL flag
 * when its name is here AND the kernel code that creates it says so with task_mark_essential() (a program that
 * merely carries one of these names does not get it); "gui" gets it from init, as an essential service.
 * Everything else looks at the flag, never at names or task numbers.
 *   init         the service supervisor
 *   wdtd         feeds the hardware watchdog: without it the machine resets
 *   timer        runs every software timer
 *   tcpip, vnet  the network stack and its driver: no service can reach the network without them
 *   fsflush      writes the file system's changes to the disk (fs/vfs.c)
 *   gui          the display server: every window, the pointer and the keyboard
 *   scanout      puts the display server's frames on a virtio-gpu screen
 *   reaper       collects dead tasks: without it nobody gives their slots and memory back
 * Idle tasks (priority 0, one per processor) are essential without being listed. */
static const char *const essential_names[] = { "init", "wdtd", "timer", "tcpip", "vnet", "gui", "scanout", "reaper", "fsflush" };

static bool essential_name(const char *name)
{
    for (unsigned i = 0; i < sizeof(essential_names) / sizeof(essential_names[0]); i++)
        if (!strcmp(name, essential_names[i])) return true;
    return false;
}

static bool live(const struct task *t)
{
    return t->state != T_FREE && t->state != T_NEW && t->state != T_ZOMBIE && t->state != T_ENDED;
}

bool task_essential(int id)
{
    const struct task *t = task_at(id);
    return t && live(t) && (t->flags & TF_ESSENTIAL);
}

/* The kernel code that creates a system task on the list marks it with this: a task's name alone, which a
 * program can have too, protects nothing. Does nothing for a name that is not on the list. */
void task_mark_essential(int id)
{
    if (id > 0 && id < MAX_TASKS && essential_name(tasks[id].name)) tasks[id].flags |= TF_ESSENTIAL;
}

/* Set or clear the protection of any task, for the service supervisor (a service declared essential).
 * Only a root task that is not sandboxed may do it. Idle tasks always stay essential. */
int task_set_essential(int id, bool on)
{
    if (current_task->uid) return KILL_DENIED;
    struct task *t = task_at(id);
    if (!t) return KILL_NO_TASK;
    irq_state_t f = arch_irq_save();
    int r = KILL_NO_TASK;
    if (live(t)) {
        r = 0;
        if (on) t->flags |= TF_ESSENTIAL;
        else if (t->prio == 0) r = KILL_PROTECTED;
        else t->flags &= (uint8_t)~TF_ESSENTIAL;
    }
    arch_irq_restore(f);
    return r;
}

#define ROOT_RESERVE 6          /* task slots that only root can take */
static uint32_t next_serial;    /* serial of the last task created */
static sem_t reap_wake;         /* posted whenever a task became a zombie: the reaper task waits on it */

/* How a task ended is written once, as a whole and with interrupts masked: the first record stays (a task
 * that is killed while it exits keeps whichever came first, never a mix of the two). */
void task_exit_note(struct task *t, int code, int reason, uint64_t addr)
{
    irq_state_t f = arch_irq_save();
    if (!t->exit_set) {
        t->exit = (struct task_exit){ (int16_t)code, (uint8_t)reason, addr };
        t->exit_set = true;
    }
    arch_irq_restore(f);
}

/* A process that ran in this task is over, but the task goes on: the record stays as the answer for a task
 * that now just ends, and a later fault, kill or process replaces it. A kill that is already waiting keeps
 * its record. */
void task_exit_reopen(struct task *t)
{
    irq_state_t f = arch_irq_save();
    if (!(t->flags & TF_KILLED)) t->exit_set = false;
    arch_irq_restore(f);
}

/* The free slots that a new task can have, and into *first the first of them (0: none). Every reserve is counted with
 * this. The number of a process group that some task is in is not one of them, although its slot is free: a newcomer
 * would be taken for the group's leader. Interrupts masked. */
static int slots_free(int *first)
{
    uint64_t groups[MAX_TASKS / 64] = { 0 };
    int n = 0;
    *first = 0;
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state != T_FREE && tasks[i].pgrp) groups[tasks[i].pgrp / 64] |= 1ull << (tasks[i].pgrp % 64);
    for (int i = 1; i < MAX_TASKS; i++) {
        if (tasks[i].state != T_FREE || (groups[i / 64] >> (i % 64) & 1)) continue;
        if (!n++) *first = i;
    }
    return n;
}

/* Wait, for a moment at most, until the caller could create a task: with a full table the dead tasks in it
 * are collected, and if the reaper is at it already, it is given time to finish. Returns at once when there
 * is room, when nothing is left to collect, and for a caller that must not wait (interrupts masked, or an
 * idle task). For task_create(), and for callers that mask interrupts around task_create(). */
#define ROOM_WAIT_MS 1000
void task_make_room(void)
{
    if (!arch_irq_enabled()) return;
    for (int waited = 0; ; waited++) {
        int first, dead = 0;
        irq_state_t f = arch_irq_save();
        int nfree = slots_free(&first);
        for (int i = 1; i < MAX_TASKS; i++) dead += tasks[i].state == T_ZOMBIE;
        arch_irq_restore(f);
        if (nfree > (current_task->uid ? ROOT_RESERVE : 0) || !dead || waited == ROOM_WAIT_MS) return;
        task_reap();
        if (current_task->prio == 0) return;
        if (waited) task_sleep(1);              /* first look again at once: the call above may have done it */
    }
}

int task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty)
{
    struct task *t = NULL;
    /* Each priority has its ready lists: one out of range would write outside them */
    if (prio < 0 || prio > PRIO_MAX) {
        kprintf("[sched] no task %s: priority %d is not 0 to %d\n", name, prio, PRIO_MAX);
#ifdef C3_TESTS
        __builtin_trap();               /* a caller's mistake: a test build does not go on */
#endif
        return -1;
    }
    for (int attempt = 0; attempt < 2 && !t; attempt++) {
        int slot;
        bool dead = false;
        irq_state_t f = arch_irq_save();
        for (int i = 1; i < MAX_TASKS; i++) dead |= tasks[i].state == T_ZOMBIE;
        /* Keep some slots for root: otherwise any user can fill the table and nobody can log in to stop it */
        if (slots_free(&slot) > (current_task->uid ? ROOT_RESERVE : 0)) { t = &tasks[slot]; t->state = T_NEW; }
        /* the slot and its serial change hands together: nobody can match the old task's serial on the new one.
         * A refused request leaves the slot, and the record of the task that had it, as they were. */
        if (t) {
            t->serial = ++next_serial;
            t->exit = (struct task_exit){ 0, EXIT_NORMAL, 0 };
            t->exit_set = false;
            t->waitable = false;
            t->dev_uid = 0;
            t->maker = 0;
            const struct task *by = task_home(current_task);    /* a process passes its group on */
            t->pgrp = by->proc ? (uint8_t)(by->pgrp ? by->pgrp : by->id) : 0;
            sem_init(&t->child_ended, 0);
        }
        arch_irq_restore(f);
        if (t) break;
        /* The table is full, perhaps of dead tasks the reaper has not got to yet: make room.
         * Not for a caller with interrupts masked: reaping closes files and may wait for a lock, and a wait
         * there would hand the kernel lock on in the middle of the caller's critical section. Such a
         * caller gets "no slot", and the reaper is woken if there is something to collect (only then: the reaper
         * itself comes here, through net_close_retry(), and must not keep itself awake). */
        if (!arch_irq_flags_on(f)) { if (dead) sem_post(&reap_wake); break; }
        task_make_room();
    }
    if (!t) return -1;

    stack_size = (stack_size + 15) & ~15u;
    uint8_t *stack = kmalloc_owner(stack_size, OWNER_KERNEL);
    if (!stack) { t->state = T_FREE; return -1; }
    memset(stack, STACK_FILL, stack_size);

    void *frame = arch_stack_init(stack + stack_size, task_trampoline, fn, arg);

    strlcpy(t->name, name, sizeof(t->name));
    t->sp = frame;
    t->prio = (uint8_t)prio;
    t->slice_end = 0;
    t->wake_us = 0;
    t->wait_obj = NULL;
    t->timed_out = false;
    t->stack = stack;
    t->stack_size = stack_size;
    t->runtime = 0;
    t->wakeups = t->idle_wakes = 0;
    t->boot_core = 0;
    t->tty = tty;
    strlcpy(t->cwd, current_task->cwd, sizeof(t->cwd));
    t->uid = current_task->uid;
    t->gid = current_task->gid;
    /* an idle task; any other is essential only when whoever creates it says so (task_mark_essential) */
    t->flags = prio == 0 ? TF_ESSENTIAL : 0;
    t->woke = 0;
    t->last_run = 0;
    t->parent = 0;
    t->app = 0;
    t->envp = NULL;
    t->nokill = 0;
    t->raised = 0;
    t->lent = t->rmutexes = 0;
    t->proc = t->thread = NULL;
    t->threads = 0;
    t->threads_runtime = 0;
    t->cpu = NULL;

    irq_state_t f = arch_irq_save();
    make_ready(t);
    arch_irq_restore(f);
    return t->id;
}

static void end_children(void);
static bool zombie_on_other_cpu(void);

__attribute__((weak)) void task_thread_reap(struct task *t) { }
__attribute__((weak)) void task_proc_leave(void) { }
__attribute__((weak)) void *task_proc_leave_frame(struct task *t) { return t->sp; }

int task_thread_create(void *stack, uint32_t stack_size, void (*fn)(void *), void *arg, void *thread)
{
    struct task *me = current_task, *first = task_home(me), *t = NULL;
    irq_state_t f = arch_irq_save();
    for (int i = MAX_TASKS; i < task_top && !t; i++)
        if (task_at(i)->state == T_FREE) t = task_at(i);
    if (!t && task_top < MAX_SLOTS && (t = kmalloc_owner(SLOT_CHUNK * sizeof(*t), OWNER_KERNEL))) {
        /* a chunk at a time: a heap block per slot would lengthen every later search of the heap */
        memset(t, 0, SLOT_CHUNK * sizeof(*t));
        for (int i = 0; i < SLOT_CHUNK; i++, task_top++) {
            t[i].id = task_top;
            thread_slots[task_top - MAX_TASKS] = &t[i];
        }
    }
    if (t) {
        t->state = T_NEW;
        t->serial = ++next_serial;
        t->exit = (struct task_exit){ 0, EXIT_NORMAL, 0 };
        t->exit_set = false;
        t->waitable = false;
        sem_init(&t->child_ended, 0);
        first->threads++;
        t->prio = first->raised ? first->own_prio : first->prio;    /* not what a lock lends it */
    }
    arch_irq_restore(f);
    if (!t) return -1;

    memset(stack, STACK_FILL, stack_size);
    t->sp = arch_stack_init((uint8_t *)stack + stack_size, task_trampoline, fn, arg);
    strlcpy(t->name, first->name, sizeof(t->name));
    t->slice_end = 0;
    t->wake_us = 0;
    t->wait_obj = NULL;
    t->timed_out = false;
    t->stack = stack;
    t->stack_size = stack_size;
    t->runtime = 0;
    t->wakeups = t->idle_wakes = 0;
    t->tty = me->tty;
    strlcpy(t->cwd, me->cwd, sizeof(t->cwd));
    t->uid = me->uid;
    t->gid = me->gid;
    t->flags = TF_THREAD | (first->flags & TF_BG);
    t->woke = 0;
    t->last_run = 0;
    t->parent = t->app = (uint8_t)first->id;
    t->nokill = 0;
    t->raised = 0;
    t->lent = t->rmutexes = 0;
    t->threads = 0;
    t->threads_runtime = 0;
    t->proc = first->proc;
    t->thread = thread;
    t->cpu = NULL;
    return t->id;
}

void task_thread_start(int id)
{
    struct task *t = task_at(id);
    irq_state_t f = arch_irq_save();
    struct task *first = &tasks[t->app];
    /* the process may have been ended while the thread was being made: end_threads() saw no live task */
    if (!live(first) || (first->flags & TF_KILLED)) {
        t->state = T_ZOMBIE;
        sem_post(&reap_wake);
    } else make_ready(t);
    arch_irq_restore(f);
}

/* End the further threads of the process whose first task is 'first', but not 'but'. Interrupts masked. One
 * inside a no-kill section ends when it leaves. */
static void end_threads(const struct task *first, const struct task *but)
{
    bool ended = false;
    for (int i = MAX_TASKS; i < task_top && first->threads; i++) {
        struct task *t = task_at(i);
        if (!(t->flags & TF_THREAD) || t->app != first->id || t == but || !live(t)) continue;
        task_exit_note(t, 128 + 9, EXIT_KILLED, 0);
        if (t->nokill) t->flags |= TF_KILLED;
        else { t->state = T_ZOMBIE; ended = true; }
    }
    if (ended) end_children();
}

void task_threads_end(void)
{
    irq_state_t f = arch_irq_save();
    end_threads(task_home(current_task), current_task);
    arch_irq_restore(f);
    if (arch_irq_flags_on(f))
        while (zombie_on_other_cpu()) arch_cpu_relax();
}

/* The first task of a process is made to leave user_run(): wherever it is in user mode or in a system call,
 * what it was doing there is given up, as for a kill, but the task itself goes on. Interrupts masked, and the
 * task not on a core (or this is sched_pick(), on the interrupt stack, after its registers were saved). */
static void leave(struct task *t)
{
    t->flags &= (uint8_t)~TF_EXIT;
    t->sp = task_proc_leave_frame(t);
    t->wait_obj = NULL;
    t->wake_us = 0;
}

void task_process_exit(void)
{
    irq_state_t f = arch_irq_save();
    struct task *first = task_home(current_task);
    if (live(first) && !(first->flags & TF_KILLED)) {
        first->flags |= TF_EXIT;
        if (task_on_cpu(first)) {                   /* its sched_pick() does it */
            struct cpu *c = first->cpu;
            c->resched = 1;
            smp_kick(c);
        } else if (!first->nokill) {                /* else task_nokill_leave() does */
            bool asleep = first->state != T_READY;
            leave(first);
            if (asleep) make_ready(first);
        }
    }
    arch_irq_restore(f);
}

uint64_t task_runtime_all(const struct task *t)
{
    irq_state_t f = arch_irq_save();
    uint64_t us = t->runtime + t->threads_runtime;
    for (int i = MAX_TASKS; i < task_top && t->threads; i++) {
        const struct task *o = task_at(i);
        if ((o->flags & TF_THREAD) && o->app == t->id && o->state != T_FREE) us += o->runtime;
    }
    arch_irq_restore(f);
    return us;
}

uint32_t task_stack_used(const struct task *t)
{
    const uint8_t *stack = t->stack;        /* task_reap() on another core may take it away meanwhile */
    uint32_t i = 0;
    if (!stack) return 0;
    while (i < t->stack_size && stack[i] == STACK_FILL) i++;
    return t->stack_size - i;
}

static void end_children(void);

/* Pick the next task for this core. Only called inside a trap (interrupts off).
 * A task is ready only while no core runs it (a running task is T_RUNNING, and a task that blocks keeps
 * interrupts masked, so the lock, until this function has switched away from it), so two cores can never
 * pick the same task. The idle tasks are not in the scan: each core falls back to its own. */
void sched_pick(void)
{
    struct cpu *c = this_cpu();
    struct task *cur = c->current;
    uint64_t now = platform_time_us();
    cur->runtime += now - c->last_switch;
    *(cur == c->idle ? &c->idle_us : &c->busy_us) += now - c->last_switch;
    c->last_switch = now;

    if (cur->state != T_ZOMBIE && cur->stack[0] != STACK_FILL) {
        if (cur == c->idle) {                   /* nothing to kill: the kernel itself is damaged. Say so once. */
            static cpumask_t told;
            if (!(told & (1u << c->id))) kprintf("[sched] idle stack of cpu %d overflowed\n", c->id);
            told |= (cpumask_t)(1u << c->id);
        } else {
            kprintf("[sched] task %d (%s) stack overflow, killed\n", cur->id, cur->name);
            task_exit_note(cur, 128 + 11, EXIT_FAULT, 0);
            cur->state = T_ZOMBIE;
            end_children();
        }
    }
    /* a kill that was postponed (task_nokill_enter) and whose reason is gone, whoever noted it and when */
    if ((cur->flags & TF_KILLED) && !cur->nokill && cur->state != T_ZOMBIE) {
        cur->state = T_ZOMBIE;
        end_children();
    }
    if ((cur->flags & TF_EXIT) && !cur->nokill && cur->state != T_ZOMBIE) {
        leave(cur);
        cur->state = T_RUNNING;                 /* whatever it was about to wait for */
    }
    if (cur->state == T_RUNNING) cur->state = T_READY;
    if (cur->state == T_READY && cur != c->idle) { cur->ready_us = now; ready_add(cur); }

    /* The most important ready task runs. Among equally important ones:
     *  - one that has just woken up (its I/O finished, its sleep ended) goes before one that only
     *    used up its time, so a task that computes without ever waiting cannot make every wait
     *    of its equals cost a whole time slice;
     *  - otherwise the one that has waited longest in its list. */
    static uint32_t run_seq;
    struct task *next = c->idle;
    for (int rank = RANKS - 1; rank >= 0 && next == c->idle && c->online; rank--)
        for (struct dlink *l = ready[rank].next, *after; l != &ready[rank]; l = after) {
            after = l->next;
            struct task *t = TASK_OF(l, ready_link);
            if (t->boot_core && c->id && t->state == T_READY) continue;     /* stays listed for the boot core */
            list_del(&t->ready_link);
            if (t->state == T_READY) { next = t; break; }       /* else it was ended while it waited */
        }
    bool left = false;                  /* are ready tasks left for other cores? */
    for (int rank = 0; rank < RANKS; rank++) left |= !list_empty(&ready[rank]);
    /* A core taken out of work (smp_stop_others) runs only its idle task: what is ready, the task it gave up
     * included, stays listed for the others */
    if (cur == c->idle && next != c->idle) next->idle_wakes++;
    if (next != c->idle) schedlat_count(rank_of(next), now - next->ready_us);
    if (next != cur) trace_event(TR_SWITCH, (uint32_t)next->id, (uint32_t)cur->id);
    next->last_run = ++run_seq;
    next->woke = 0;
    /* for the 3 s diagnostic in sched_tick: the clock runs while one task keeps this core and others wait */
    if (next != cur || !left) c->same_task_since = ticks;
    next->state = T_RUNNING;
    next->slice_end = ticks + TIME_SLICE;
    next->cpu = c;
    c->current = next;
    arch_set_current_task(next);
    c->resched = 0;
    c->kicked = false;
    /* Ready tasks are left over (the one just preempted, for example): an idle core can take one */
    if (left) kick_idle_cpu(NULL);
    /* A program reads the system page without asking: the core that changes something in it may be the last
     * one awake, so publish when a core stops or starts idling */
    if ((cur == c->idle) != (next == c->idle)) syspage_tick();
    /* The boot core wakes the sleepers; any other core needs its tick only to end time slices: an idle one
     * turns it off and sleeps until it is sent an interrupt. */
    if (c->id == 0) {
        if (next == c->idle) boot_core_idle();
        else boot_core_busy(now);
    } else if ((cur == c->idle) != (next == c->idle)) platform_cpu_tick(next != c->idle);
}

/* Called from the timer interrupt of a core: every 1 ms while it runs a task, and on an idle core 0 when the
 * next sleeper is due. Core 0 wakes sleepers. Every core ends the time slice of the task it runs. */
void sched_tick(void)
{
    struct cpu *c = this_cpu();
    struct task *cur = c->current;
    if (c->id == 0) {
        uint64_t now = platform_time_us();
        /* Without the tick this is the alarm, which is spent: whatever is due next asks for its own. It may also
         * come a little before boot_due, when the timer counts on another clock (the local APIC's). */
        if (!boot_ticks) boot_alarm = false;
        if (!list_empty(&timed) && now >= next_wake) {
            uint64_t earliest = 0;
            bool any = false;
            for (struct dlink *l = timed.next, *after; l != &timed; l = after) {
                after = l->next;
                struct task *t = TASK_OF(l, timer_link);
                if (!t->wake_us || (t->state != T_SLEEPING && t->state != T_BLOCKED)) {
                    list_del(l);                        /* woken or ended since */
                } else if (now >= t->wake_us) {
                    list_del(l);
                    if (t->state == T_BLOCKED) { t->timed_out = true; list_del(&t->sem_link); }
                    t->woke = 1;
                    t->wake_us = 0;
                    t->wait_obj = NULL;
                    make_ready(t);
                } else if (!any || t->wake_us < earliest) {
                    earliest = t->wake_us;
                    any = true;
                }
            }
            next_wake = earliest;
        }
        /* nothing to pick: ask for the next time (else sched_pick() does) */
        if (!c->resched) {
            if (cur == c->idle) boot_core_idle();
            else boot_core_busy(now);
        }
    } else if (cur == c->idle && !c->resched) {
        /* An idle core ticks only while the GPU guard is armed, which the platform knows: the first tick after
         * the guard is disarmed turns it off. */
        platform_cpu_tick(false);
    }
    if (cur != c->idle && (int32_t)(ticks - cur->slice_end) >= 0) c->resched = cur->spent = 1;

    /* Diagnostics: a task that has held a core for 3 s while ready tasks waited is almost certainly stuck */
    if (cur != c->idle && ticks - c->same_task_since >= 3000) {
        c->same_task_since = ticks;
        kprintf("[sched] task %d (%s, prio %d) has kept cpu %d for 3 s while others wait: ", cur->id, cur->name, cur->prio, c->id);
        arch_print_interrupted();
        kprintf("\n");
    }
}

void task_yield(void) { arch_yield(); }

/* A wake-up of this core is an interrupt, and its handler picks the task. Only a request that the idle task
 * made itself is left to be seen here, before a wait that may now be long. */
void sched_idle(void)
{
    if (this_cpu()->resched) task_yield();
    else cpu_idle();
}

void task_sleep_until(uint64_t until_us)
{
    irq_state_t f = arch_irq_save();
    if (platform_time_us() < until_us) {
        timer_add(current_task, until_us);
        current_task->state = T_SLEEPING;
        task_yield();
    }
    arch_irq_restore(f);
}

void task_sleep(uint32_t ms) { task_sleep_until(platform_time_us() + (uint64_t)(ms ? ms : 1) * 1000); }

/* A task that ends takes its children with it (threads of an app, the app a shell waits for).
 * Call with interrupts off after marking a task T_ZOMBIE. Tasks that run on other cores are told. */
static void end_children(void)
{
    for (bool again = true; again; ) {
        again = false;
        for (int i = 1; i < task_top; i++) {
            struct task *t = task_at(i);
            if (!t->parent || t->state == T_FREE || t->state == T_NEW || t->state == T_ZOMBIE || t->state == T_ENDED) continue;
            if (tasks[t->parent].state != T_ZOMBIE) continue;
            task_exit_note(t, 128 + 9, EXIT_KILLED, 0);             /* ended with its parent, not by itself */
            if (t->nokill) { t->flags |= TF_KILLED; continue; }     /* ends in task_nokill_leave() */
            t->state = T_ZOMBIE;
            again = true;
        }
    }
    kick_zombies();
    sem_post(&reap_wake);       /* every path that makes a zombie comes through here */
}

/* The rule: a task is never torn down while it holds a kernel lock.
 *
 * A task that is ended while it holds one leaves the lock taken and the data behind it half changed: every
 * later file operation, and the idle task that collects dead tasks, then waits for ever. So a kill that
 * arrives inside such a section is only noted (TF_KILLED) and carried out when the task has left its last
 * section: in task_nokill_leave(), or at the next scheduling decision (sched_pick), whichever comes first.
 * The count is per task and only changed with interrupts masked. A kill from another core therefore
 * sees the count as it is; and a task that was ended while it ran on another core stops at its next
 * arch_irq_save() (kernel_lock_task), so it never gets a lock it was about to take. Every rmutex and the VFS lock count
 * themselves; code that holds another kind of lock across a point where it can be descheduled calls
 * task_nokill_enter()/task_nokill_leave() around it. */
void task_nokill_enter(void)
{
    irq_state_t f = arch_irq_save();
    current_task->nokill++;
    arch_irq_restore(f);
}

void task_nokill_leave(void)
{
    struct task *t = current_task;
    irq_state_t f = arch_irq_save();
    if (t->nokill && --t->nokill == 0 && (t->flags & TF_KILLED)) {
        t->state = T_ZOMBIE;
        end_children();
        for (;;) task_yield();
    }
    bool exit = !t->nokill && (t->flags & TF_EXIT);
    if (exit) t->flags &= (uint8_t)~TF_EXIT;
    arch_irq_restore(f);
    if (exit) task_proc_leave();
}

bool task_kill_pending(void) { return (current_task->flags & TF_KILLED) != 0; }

/* A task that has been ended counts as alive until no core runs it any more: only then is it safe to
 * free what it was using. */
bool task_alive(int id, uint32_t serial)
{
    const struct task *t = id > 0 ? task_at(id) : NULL;
    if (!t) return false;
    irq_state_t f = arch_irq_save();
    bool alive = t->serial == serial && t->state != T_FREE && t->state != T_ENDED && (t->state != T_ZOMBIE || task_on_cpu(t));
    arch_irq_restore(f);
    return alive;
}

void task_exit(void)
{
    arch_irq_save();
    current_task->state = T_ZOMBIE;
    end_children();
    for (;;) task_yield();
}

const char *task_kill_strerror(int err)
{
    switch (err) {
    case 0:              return "ended";
    case KILL_PROTECTED: return "essential system task, cannot be ended";
    case KILL_DENIED:    return "Operation not permitted";
    default:             return "No such process";
    }
}

/* Is a task that has been ended still running on a core other than the caller's? (No lock: a hint.) */
static bool zombie_on_other_cpu(void)
{
    for (int i = 0; i < MAX_CPUS; i++) {
        const struct task *t = cpus[i].current;
        if (cpus[i].online && t && t != current_task && t->state == T_ZOMBIE) return true;
    }
    return false;
}

/* task_kill() and task_kill_serial(): with check, only if the slot still holds the task with that serial.
 * A task that runs on another core is sent an interrupt and waited for: when this returns no core runs
 * the task or its children any more, so the caller may free what they used. Two exceptions: a task inside
 * a no-kill section (it ends when it leaves), and a caller with interrupts masked, which holds the kernel
 * lock the other core needs to switch away: there the tasks stop right after the caller unmasks. */
static int kill_task(int id, bool check, uint32_t serial)
{
    struct task *t = task_at(id);
    if (!t) return KILL_NO_TASK;
    irq_state_t f = arch_irq_save();
    int r = KILL_NO_TASK;
    if (check && t->serial != serial) {
        /* another task has the slot by now: not the one that was meant */
    } else if (live(t)) {
        if (t->flags & TF_THREAD) t = &tasks[t->app];       /* a thread ends with its process, never alone */
        r = 0;
        if (id == 0 || (t->flags & TF_ESSENTIAL)) {
            r = KILL_PROTECTED;
        } else if (current_task->uid && t->uid != current_task->uid) {
            r = KILL_DENIED;
        } else {
            task_exit_note(t, 128 + 9, EXIT_KILLED, 0);
            if (t->nokill) {
                t->flags |= TF_KILLED;      /* postponed: see task_nokill_enter() */
                end_threads(t, NULL);       /* its other threads do not wait for it */
            } else {
                t->state = T_ZOMBIE;
                end_children();
            }
            if (current_task->state == T_ZOMBIE) task_yield();
        }
    }
    arch_irq_restore(f);
    if (r == 0 && arch_irq_flags_on(f))
        while (zombie_on_other_cpu()) arch_cpu_relax();
    return r;
}

int task_kill(int id) { return kill_task(id, false, 0); }
int task_kill_serial(int id, uint32_t serial) { return kill_task(id, true, serial); }

/* The current task did something illegal: kill it, or halt if it was the kernel itself */
void task_fault(void)
{
    struct task *t = current_task;
    if (fault_is_kernel()) fault_kernel();      /* crash_save() has run: reset (or halt if built for debugging) */
    kprintf("    task killed, kernel keeps running.\n");
    if (t->flags & TF_THREAD) {                 /* the process is what ends, with this thread's reason */
        struct task *first = &tasks[t->app];
        task_exit_note(first, t->exit_set ? t->exit.code : 128 + 11, t->exit_set ? t->exit.reason : EXIT_FAULT,
                       t->exit.addr);
        if (first->nokill) { first->flags |= TF_KILLED; end_threads(first, t); }
        else first->state = T_ZOMBIE;
    }
    task_exit_note(t, 128 + 11, EXIT_FAULT, 0);
    t->state = T_ZOMBIE;
    end_children();
    need_resched = 1;
}

/* Provided by the process layer on platforms that have one (proc/proc.c) */
__attribute__((weak)) void task_proc_reap(struct task *t) { }

/* ---- learning that a task has ended (task_wait, task_exit_hook) ----
 * Both are served from the one place where a dead task is collected, task_reap(). */
#define TASK_EXIT_HOOKS 4
#define TASK_WAITERS    8       /* tasks inside task_wait() at the same time */
static void (*exit_hooks[TASK_EXIT_HOOKS])(int id, uint32_t serial, const struct task_exit *how);
static struct waiter {
    bool used, done;
    int id;                             /* the task waited for */
    uint32_t serial;
    int owner;                          /* the task that waits: a slot whose owner was killed is taken over */
    uint32_t owner_serial;
    struct task_exit how;
    sem_t sem;
} waiters[TASK_WAITERS];

int task_exit_hook(void (*fn)(int id, uint32_t serial, const struct task_exit *how))
{
    int r = -1;
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < TASK_EXIT_HOOKS && r; i++) if (!exit_hooks[i]) { exit_hooks[i] = fn; r = 0; }
    arch_irq_restore(f);
    return r;
}

/* A child of parent can be waited for. Every thread inside task_child_wait() sleeps on its own semaphore: with
 * one for all of them, a thread could take the wake-up that another one needs. Interrupts masked. */
static void wake_child_waiters(const struct task *parent)
{
    for (int i = 1; i < task_top; i++) {
        struct task *t = task_at(i);
        if (t && (t->flags & TF_WAIT4) && task_home(t) == parent) sem_post(&t->child_ended);
    }
}

/* The dead task in slot t has given everything back. In one step with interrupts masked, so that no waiter
 * can register in between and be missed: hand the record to everybody who waits for it, wake them, and free
 * the slot. (sem_post with interrupts masked only marks the waiter ready; it switches nowhere.) */
static void exit_finish(struct task *t)
{
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < TASK_WAITERS; i++) {
        struct waiter *w = &waiters[i];
        if (!w->used || w->done || w->id != t->id || w->serial != t->serial) continue;
        w->how = t->exit;
        w->done = true;
        sem_post(&w->sem);
    }
    t->stack = NULL;
    /* a child somebody can still wait for keeps its slot, and with it its pid, until wait4() or the parent's end */
    struct task *parent = &tasks[t->parent];
    if (t->waitable && parent->serial == t->parent_serial && live(parent)) {
        t->state = T_ENDED;
        wake_child_waiters(parent);
        signal_child_exit(parent, t);   /* SIGCHLD, now that it can be waited for */
    } else {
        t->waitable = false;
        t->state = T_FREE;
    }
    arch_irq_restore(f);
}

/* ---- children that wait4() collects ---- */
static bool child_of(const struct task *t, const struct task *parent)
{
    return t->waitable && t->state != T_FREE && t->parent == parent->id && t->parent_serial == parent->serial;
}

bool task_descends(const struct task *t, const struct task *from)
{
    bool yes = false;
    irq_state_t f = arch_irq_save();
    for (int n = 0; t && n < MAX_TASKS && !yes; n++) {
        yes = t == from;
        const struct task *up = t->parent ? &tasks[t->parent] : NULL;
        t = up && up->serial == t->parent_serial ? up : NULL;       /* not a later task in the parent's slot */
    }
    arch_irq_restore(f);
    return yes;
}

void task_child_adopt(int id)
{
    tasks[id].parent = (uint8_t)task_home(current_task)->id;
    tasks[id].parent_serial = task_home(current_task)->serial;
    tasks[id].waitable = true;
}

int task_slots_free(uint32_t maker, unsigned uid, int *made)
{
    int first;
    *made = 0;
    for (int i = 1; i < MAX_TASKS; i++) *made += tasks[i].state != T_FREE && tasks[i].maker == maker && tasks[i].uid == uid;
    return slots_free(&first);
}

int task_child_count(void)
{
    int n = 0;
    irq_state_t f = arch_irq_save();
    for (int i = 1; i < MAX_TASKS; i++) n += child_of(&tasks[i], task_home(current_task));
    arch_irq_restore(f);
    return n;
}

bool task_child_serial(int id, uint32_t *serial)
{
    if (id <= 0 || id >= MAX_TASKS) return false;
    irq_state_t f = arch_irq_save();
    bool mine = child_of(&tasks[id], task_home(current_task));
    if (mine) *serial = tasks[id].serial;
    arch_irq_restore(f);
    return mine;
}

static int child_wait(int id, bool nohang, struct task_exit *out)
{
    for (bool reaped = false;;) {
        bool any = false, dead = false;
        irq_state_t f = arch_irq_save();
        for (int i = 1; i < MAX_TASKS; i++) {
            struct task *t = &tasks[i];
            if ((id >= 0 && i != id) || !child_of(t, task_home(current_task))) continue;
            any = true;
            dead |= t->state == T_ZOMBIE;
            if (t->state != T_ENDED) continue;
            *out = t->exit;
            t->waitable = false;
            t->state = T_FREE;
            arch_irq_restore(f);
            return i;
        }
        arch_irq_restore(f);
        if (!any) return -1;
        if (dead && !reaped) {          /* dead but not collected yet (the reaper may not have run): do it now */
            task_reap();
            reaped = true;
            continue;
        }
        if (nohang) return 0;
        if (signal_pending()) return -2;    /* asked after the children: one that has ended is still given */
        sem_wait(&current_task->child_ended);   /* posted for every child that ends; posts that pile up only loop */
        reaped = false;
    }
}

/* Marked from before the first look at the children, so that no end between a look and the sleep is missed */
int task_child_wait(int id, bool nohang, struct task_exit *out)
{
    irq_state_t f = arch_irq_save();
    current_task->flags |= TF_WAIT4;
    arch_irq_restore(f);
    int r = child_wait(id, nohang, out);
    f = arch_irq_save();
    current_task->flags &= (uint8_t)~TF_WAIT4;
    arch_irq_restore(f);
    return r;
}

void task_children_drop(struct task *parent)
{
    irq_state_t f = arch_irq_save();
    bool ended = false;
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task *t = &tasks[i];
        if (!child_of(t, parent)) continue;
        t->waitable = false;
        if (t->state == T_ENDED) { t->state = T_FREE; continue; }
        if (!live(t)) continue;                             /* dead already: collected as any task */
        task_exit_note(t, 128 + 9, EXIT_KILLED, 0);
        if (t->nokill) t->flags |= TF_KILLED;
        else { t->state = T_ZOMBIE; ended = true; }
    }
    if (ended) end_children();                              /* theirs too */
    arch_irq_restore(f);
}

int task_wait(int id, uint32_t serial, struct task_exit *out, uint32_t timeout_ms)
{
    if (id <= 0 || id >= MAX_TASKS) return -2;
    struct task *t = &tasks[id];
    struct waiter *w = NULL;
    irq_state_t f = arch_irq_save();
    if (t->serial != serial) { arch_irq_restore(f); return -2; }        /* its slot has another task already */
    if (t->state == T_FREE || t->state == T_ENDED) {                    /* collected, the record is still there */
        if (out) *out = t->exit;
        arch_irq_restore(f);
        return 0;
    }
    for (int i = 0; i < TASK_WAITERS && !w; i++) {
        const struct task *o = task_at(waiters[i].owner);
        bool orphan = o->serial != waiters[i].owner_serial || o->state == T_FREE || o->state == T_ZOMBIE || o->state == T_ENDED;
        if (!waiters[i].used || orphan) w = &waiters[i];
    }
    if (w) {
        *w = (struct waiter){ .used = true, .id = id, .serial = serial,
                              .owner = current_task->id, .owner_serial = current_task->serial };
    }
    arch_irq_restore(f);
    if (!w) return -2;
    sem_wait_timeout(&w->sem, timeout_ms);
    f = arch_irq_save();
    bool done = w->done;                    /* decides, not the wait: the post may have come after a timeout */
    if (done && out) *out = w->how;
    w->used = false;
    arch_irq_restore(f);
    return done ? 0 : -1;
}

/* Reclaim the stack and memory of dead tasks. The reaper task calls it whenever a task has ended; a
 * task creator that finds the table full calls it too (task_make_room). Any task on any core may, except an
 * idle task: one caller at a time works, the others return, and an idle task that is preempted here by
 * busy tasks would keep everybody from collecting for as long as they run.
 * For each dead task, in this order: it must be off every core (one that a core still runs, killed from
 * another core a moment ago, is left for the next round: its stack is in use); then the process layer
 * releases the process (descriptors, address space); then its files, stack and heap blocks; then the exit
 * hooks, while the slot is still taken; and last, in one step, the waiters get the record and the slot is
 * free (exit_finish), so the task id is not reused before everything that belonged to it is gone. */
void task_reap(void)
{
    static volatile bool reaping;               /* the reaper and task creators may all come here: one at a time */
    task_nokill_enter();                        /* a collector killed half way would leave `reaping` set for ever */
    irq_state_t g = arch_irq_save();
    bool busy = reaping;
    reaping = true;
    arch_irq_restore(g);
    if (busy) { task_nokill_leave(); return; }
    for (int i = 1; i < task_top; i++) {
        struct task *t = task_at(i);
        g = arch_irq_save();
        bool dead = t->state == T_ZOMBIE && !task_on_cpu(t);
        arch_irq_restore(g);
        if (!dead) continue;
        if (t->flags & TF_THREAD) {             /* what it used belongs to its process: nothing else to close */
            task_thread_reap(t);
            g = arch_irq_save();
            struct task *first = &tasks[t->app];
            first->threads_runtime += t->runtime;
            if (!--first->threads) sem_post(&first->child_ended);      /* it may wait for that */
            t->proc = t->thread = NULL;
            t->stack = NULL;
            t->state = T_FREE;
            arch_irq_restore(g);
            continue;
        }
        if (t->threads) continue;               /* they use its process: a later round, when they are gone */
        if (t->proc) task_proc_reap(t);         /* a user process: its address space */
        vfs_close_owner(t->id);
        net_close_owner(t->id);         /* sockets an app opened through netapi.h (net/netapi.c) */
        kfree(t->stack);
        heap_free_owner(t->id);
        /* the hooks: interrupts on, everything of the task released, the slot still taken (T_ZOMBIE) */
        for (int k = 0; k < TASK_EXIT_HOOKS; k++) if (exit_hooks[k]) exit_hooks[k](t->id, t->serial, &t->exit);
        exit_finish(t);
        init_wake();                            /* a service may have ended: init looks at its table */
    }
    reaping = false;
    task_nokill_leave();
}

/* The reaper: a kernel task that sleeps until a task has ended and then collects it, so that dead tasks
 * do not wait for a core to become idle (under constant load none ever does). No polling, except for the
 * moment a dead task is still being switched out by another core, and the once-a-second look for sockets to close. */
static bool zombies_left(void)
{
    bool any = false;
    irq_state_t f = arch_irq_save();
    for (int i = 1; i < task_top && !any; i++) any = task_at(i)->state == T_ZOMBIE;
    arch_irq_restore(f);
    return any;
}

static void reaper(void *arg)
{
    for (;;) {
        if (sem_wait_timeout(&reap_wake, 1000)) {
            /* one pass collects all that are dead by now: hundreds may have ended at once */
            for (int tries = 0; ; tries++) {
                irq_state_t f = arch_irq_save();
                reap_wake.count = 0;
                arch_irq_restore(f);
                task_reap();
                if (!zombies_left()) break;
                task_sleep(tries < 1000 ? 1 : 100);     /* another core still runs it, or another caller reaps */
            }
            if (gui_wake) gui_wake();       /* a dead task may have had a window */
        }
        /* Sockets that ended tasks left are closed by a task of the network layer, started here and never
         * waited for. Also without a death: a start that found no free slot is tried again. One read when
         * there is nothing to close. */
        net_close_retry();
    }
}

#define REAPER_STACK 8192       /* bytes: task_reap() closes files and frees an address space, that fits in 8 KB */
void reaper_init(void)
{
    task_mark_essential(task_create("reaper", reaper, NULL, REAPER_STACK, 3, NULL));
}

/* ---- a lock that low priority tasks share with others ----
 * A task below the normal priority gets no core while others are busy. Holding such a lock it would keep
 * everybody who waits for it off as well, so it runs as a normal task from before it waits until it has given the
 * lock back: task_prio_raise() and task_prio_restore() around that. They nest. */
void task_prio_raise(void)
{
    irq_state_t f = arch_irq_save();
    struct task *me = current_task;
    if (!me->raised++) {
        me->own_prio = me->prio;
        if (me->prio && me->prio < PRIO_NORMAL) me->prio = PRIO_NORMAL;     /* 0: an idle task stays one */
    }
    arch_irq_restore(f);
}

void task_prio_restore(void)
{
    irq_state_t f = arch_irq_save();
    struct task *me = current_task;
    if (!--me->raised) me->prio = me->own_prio;
    arch_irq_restore(f);
}

/* Lowers t to prio, at once or, while it is raised, when it is restored. Interrupts masked by the caller. */
void task_prio_lower(struct task *t, int prio)
{
    uint8_t *own = t->raised ? &t->own_prio : &t->prio;
    if (*own > prio) *own = (uint8_t)prio;
}

/* ---- semaphore ---- */
void sem_init(sem_t *s, int count) { s->count = count; }

bool sem_wait_timeout(sem_t *s, uint32_t ms)
{
    return sem_wait_until(s, ms ? platform_time_us() + (uint64_t)ms * 1000 : 0);
}

bool sem_wait_until(sem_t *s, uint64_t deadline)
{
    struct task *me = current_task;
    irq_state_t f = arch_irq_save();
    bool ok = true;
    for (;;) {
        if (s->count > 0) { s->count--; break; }
        if (deadline && platform_time_us() >= deadline) { ok = false; break; }
        if (me->id == 0) {
            /* An idle task cannot be put to sleep (it is what runs when nobody else can), and nothing wakes
             * it. It looks again after every interrupt instead, with interrupts on: with them off, a lock
             * holder that itself waits for the timer would never run again. Only the idle task of core 0
             * gets here (task_reap), and its tick goes on while it waits. */
            idle_waiting++;
            arch_irq_enable();
            task_yield();
            arch_idle();
            arch_irq_save();
            idle_waiting--;
            continue;
        }
        me->wait_obj = s;
        me->timed_out = false;
        me->granted = false;
        if (deadline) timer_add(me, deadline);
        else me->wake_us = 0;
        list_add(wait_head(s), &me->sem_link);
        me->state = T_BLOCKED;
        task_yield();
        if (me->granted) { me->granted = false; break; }         /* sem_pass(): not in the count */
    }
    list_del(&me->sem_link);
    list_del(&me->timer_link);
    arch_irq_restore(f);
    return ok;
}

void sem_wait(sem_t *s) { sem_wait_until(s, 0); }

/* One more to take from s, or, with pass, one that is the woken task's at once */
static struct task *post(sem_t *s, bool pass)
{
    irq_state_t f = arch_irq_save();
    bool preempt = false;
    if (!pass) s->count++;
    /* Wake one waiter: the most important one, and among equals the one that has not run for the longest
     * time. (Taking the first in the table would let waiters with low task numbers that come back for the
     * semaphore again and again keep it from the others for ever.) */
    struct task *w = NULL;
    struct dlink *head = wait_head(s);
    for (struct dlink *l = head->next, *after; l != head; l = after) {
        after = l->next;
        struct task *t = TASK_OF(l, sem_link);
        if (t->state != T_BLOCKED || !t->wait_obj) { list_del(l); continue; }       /* ended while it waited */
        if (t->wait_obj != s) continue;
        if (!w || t->prio > w->prio || (t->prio == w->prio && (int32_t)(t->last_run - w->last_run) < 0)) w = t;
    }
    if (w) {
        list_del(&w->sem_link);
        list_del(&w->timer_link);
        w->woke = 1;
        w->wait_obj = NULL;
        w->wake_us = 0;
        w->granted = pass;
        /* If no idle core takes the waiter, this core gives way to it. Also for an equally important
         * waiter: otherwise a task that releases a lock and takes it again right away (a loop of
         * file reads) keeps it for ever and the waiter starves. */
        preempt = make_ready(w) && level(w) >= level(current_task);
    } else if (pass) {
        s->count++;
    }
    arch_irq_restore(f);
    /* let the task that was waiting run now instead of at the next tick. Not from an interrupt handler
     * or inside a caller's critical section (both have interrupts masked, also after the restore above):
     * the end of the trap, or the next tick, switches there. */
    if (preempt && arch_irq_enabled()) task_yield();
    return w;
}

void sem_post(sem_t *s) { post(s, false); }

struct task *sem_pass(sem_t *s) { return post(s, true); }
