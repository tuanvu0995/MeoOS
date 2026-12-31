/* Waiting for any of several objects (poll.h).
 *
 * Every task has one slot: a 64-bit mask with a bit for each key it watches (by hash) and a semaphore. Each of
 * the 64 bits has the set of the tasks that watch it, one bit per task slot, so that a notification visits the
 * watchers of its bit and nobody else, and beginning and ending a wait touch only the sets of the task's own
 * mask: the cost follows the number of waiters, not the number of task slots. There are no list nodes, so
 * nothing can dangle. A wait that returns, also with -EINTR for a signal or a kill, leaves its sets in
 * poll_end(). A task that is ended while it waits does not: its entries stay until a notification meets them or
 * the next wait in its slot begins, whichever comes first.
 *
 * No lost wake-up, also on two cores: the waiter enters the set and sets the bit in `armed` (poll_watch), then
 * a full barrier, then reads the object's state. The notifier changes the state, then a full barrier, then
 * reads `armed` (poll_notify). With both barriers at least one of the two sees what the other wrote: either the
 * waiter sees the new state, or the notifier sees the bit. It then takes the lock and reads the set, and finds
 * the waiter there: a waiter that entered only after that has taken the lock after the notifier gave it back,
 * so it reads the new state. A post that comes before the sleep stays in the semaphore, so the sleep returns at
 * once. A signal does not go through the sets: poll_wake() posts the semaphore of the task, and poll_sleep()
 * looks for a pending signal first, as the post may have come before poll_begin() cleared it. Slots, sets and
 * `armed` are only changed with interrupts masked, which holds the kernel lock.
 *
 * Edges: each of the 64 bits also has a count of the notifications it got. A waiter that compares counts learns
 * that something was announced since it last looked, also when what it looks at reads the same (EPOLLET). The
 * count is raised before the notifier looks at `armed`, so an announcement made while nobody waited is not
 * lost. Keys that share a bit share its count: an edge may be reported that did not happen, never the reverse. */
#include "kernel.h"
#include "poll.h"
#include "smp.h"
#include "signal.h"

static struct waiter {
    uint64_t mask;          /* bits of the watched keys; 0: not waiting */
    uint64_t recent;        /* those watched since poll_watch_mark() */
    uint32_t serial;        /* the task that set them */
    sem_t    wake;          /* at most one post is kept */
} waiters[MAX_SLOTS];               /* by task id */

#define WORDS (MAX_SLOTS / 64)
_Static_assert(MAX_SLOTS % 64 == 0, "whole words of task slots");
static uint64_t watchers[64][WORDS];    /* by poll bit: the task slots whose mask has it */
static uint16_t nwatchers[64];
static volatile uint64_t armed;     /* the bits somebody watches: poll_notify() returns at once for the others */
static uint32_t notified[64];       /* notifications of each bit, ever; atomic */

static uint64_t bit_of(const void *key)
{
    return 1ull << (((uint64_t)(uintptr_t)key * 0x9E3779B97F4A7C15ull) >> 58);
}

/* Take the task out of the sets of every bit it watches. Call with interrupts masked. */
static void leave(int task)
{
    for (uint64_t m = waiters[task].mask; m; m &= m - 1) {
        unsigned b = (unsigned)__builtin_ctzll(m);
        watchers[b][task / 64] &= ~(1ull << (task % 64));
        if (!--nwatchers[b]) armed &= ~(1ull << b);
    }
    waiters[task].mask = 0;
}

void poll_begin(void)
{
    struct waiter *w = &waiters[current_task->id];
    irq_state_t f = arch_irq_save();
    leave(current_task->id);        /* what a task that was ended while it waited left in this slot */
    w->serial = current_task->serial;
    sem_init(&w->wake, 0);
    arch_irq_restore(f);
}

void poll_watch(const void *key)
{
    uint64_t bit = bit_of(key);
    int task = current_task->id;
    irq_state_t f = arch_irq_save();
    if (!(waiters[task].mask & bit)) {
        unsigned b = (unsigned)__builtin_ctzll(bit);
        watchers[b][task / 64] |= 1ull << (task % 64);
        nwatchers[b]++;
        waiters[task].mask |= bit;
        armed |= bit;
    }
    waiters[task].recent |= bit;
    arch_irq_restore(f);
    smp_mb();                       /* before the caller reads the state (see the top of the file) */
}

void poll_watch_mark(void) { waiters[current_task->id].recent = 0; }
uint64_t poll_watch_since(void) { return waiters[current_task->id].recent; }

uint32_t poll_edges(uint64_t bits)
{
    uint32_t sum = 0;                           /* counts only grow: an unchanged sum is unchanged counts */
    while (bits) {
        sum += __atomic_load_n(&notified[__builtin_ctzll(bits)], __ATOMIC_ACQUIRE);
        bits &= bits - 1;
    }
    smp_mb();                                   /* before the caller reads the state */
    return sum;
}

void poll_wake(int task)
{
    irq_state_t f = arch_irq_save();
    if (waiters[task].wake.count <= 0) sem_post(&waiters[task].wake);
    arch_irq_restore(f);
}

void poll_sleep_until(uint64_t until_us)
{
    struct waiter *w = &waiters[current_task->id];
    if (signal_pending()) return;               /* it may have been sent before poll_begin() cleared the post */
    sem_wait_until(&w->wake, until_us);
}

void poll_sleep(uint32_t ms) { poll_sleep_until(ms ? platform_time_us() + (uint64_t)ms * 1000 : 0); }

void poll_end(void)
{
    irq_state_t f = arch_irq_save();
    leave(current_task->id);
    arch_irq_restore(f);
}

void poll_notify(const void *key)
{
    uint64_t bit = bit_of(key);
    smp_mb();                       /* after the caller changed the state */
    __atomic_add_fetch(&notified[__builtin_ctzll(bit)], 1, __ATOMIC_SEQ_CST);
    smp_mb();                       /* as for the state: before armed is read */
    if (!(armed & bit)) return;
    irq_state_t f = arch_irq_save();
    const uint64_t *set = watchers[__builtin_ctzll(bit)];
    for (int i = 0; i < WORDS; i++)
        for (uint64_t m = set[i]; m; m &= m - 1) {
            int task = i * 64 + __builtin_ctzll(m);
            struct waiter *w = &waiters[task];
            if (!task_alive(task, w->serial)) leave(task);         /* ended while it waited */
            else if (w->wake.count <= 0) sem_post(&w->wake);
        }
    arch_irq_restore(f);
}

#ifdef C3_TESTS
int poll_test_bits(int task)
{
    irq_state_t f = arch_irq_save();
    int n = __builtin_popcountll(waiters[task].mask);
    arch_irq_restore(f);
    return n;
}
#endif
