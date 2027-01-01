/* The scheduling calls of Linux (docs/kernel/scheduler.md, "Requests of programs"): sched_setattr() and its
 * relatives, setpriority() and affinity, for the caller's own threads.
 *
 * What a thread asks is checked, kept in struct usched and reported back; the scheduler does not act on it. It
 * has strict priorities and no weights: a thread put below the others would not get a smaller share of a busy
 * core but none of it, also while it holds a lock the others wait for. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"

enum { L_SCHED_OTHER = 0, L_SCHED_FIFO = 1, L_SCHED_RR = 2, L_SCHED_BATCH = 3, L_SCHED_IDLE = 5, L_SCHED_DEADLINE = 6 };
#define L_SCHED_RESET_ON_FORK   0x40000000          /* in the policy of sched_setscheduler() */
/* struct sched_attr: sched_flags */
#define FLAG_RESET_ON_FORK      0x01ull
#define FLAG_KEEP_POLICY        0x08ull
#define FLAG_KEEP_PARAMS        0x10ull
#define FLAG_UTIL_CLAMP         0x60ull             /* minimum and maximum: there is no clamping */
#define FLAGS_KNOWN             (FLAG_RESET_ON_FORK | FLAG_KEEP_POLICY | FLAG_KEEP_PARAMS | FLAG_UTIL_CLAMP)

struct sched_attr {
    uint32_t size, policy;
    uint64_t flags;
    int32_t  nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
    uint32_t util_min, util_max;
};
#define ATTR_SIZE_FIRST 48                          /* without the two clamp fields */
_Static_assert(sizeof(struct sched_attr) == 56, "Linux's struct sched_attr");

struct usched sched_inherit(struct usched s)
{
    if (!s.reset_on_fork) return s;
    s.reset_on_fork = false;
    s.policy = L_SCHED_OTHER;
    if (s.nice < 0) s.nice = 0;
    return s;
}

/* The thread `tid` of p (0: the calling one), or NULL: every other id is answered with -ESRCH, so that a program
 * cannot find out which tasks there are. Interrupts masked: the thread cannot be collected meanwhile. */
static struct uthread *own_thread(struct proc *p, int tid)
{
    if (!tid) return uthread_current();
    for (struct uthread *u = &p->first; u; u = u->next)
        if (u->task && u->task->id == tid && !u->sig.ended) return u;
    return NULL;
}

static long read_sched(struct proc *p, int tid, struct usched *s)
{
    irq_state_t f = arch_irq_save();
    const struct uthread *u = own_thread(p, tid);
    if (u) *s = u->sched;
    arch_irq_restore(f);
    return u ? 0 : -C3_ESRCH;
}

static long write_sched(struct proc *p, int tid, struct usched s)
{
    irq_state_t f = arch_irq_save();
    struct uthread *u = own_thread(p, tid);
    if (u) u->sched = s;
    arch_irq_restore(f);
    return u ? 0 : -C3_ESRCH;
}

/* 0, -EPERM for a real-time policy (no program gets one), or -EINVAL */
static long check_policy(uint32_t policy, uint32_t priority)
{
    if (policy == L_SCHED_FIFO || policy == L_SCHED_RR || policy == L_SCHED_DEADLINE) return -C3_EPERM;
    if (policy != L_SCHED_OTHER && policy != L_SCHED_BATCH && policy != L_SCHED_IDLE) return -C3_EINVAL;
    return priority ? -C3_EINVAL : 0;
}

static int8_t clamp_nice(int nice) { return (int8_t)(nice < -20 ? -20 : nice > 19 ? 19 : nice); }

static long sys_sched_setattr(struct proc *p, const uint64_t *a)
{
    int tid = (int)a[0];
    struct sched_attr attr = { 0 };
    uint32_t size;
    if (tid < 0 || !a[1] || a[2]) return -C3_EINVAL;
    if (copy_from_user(p, &size, a[1], sizeof(size))) return -C3_EFAULT;
    if (!size) size = ATTR_SIZE_FIRST;
    if (size < ATTR_SIZE_FIRST || size > PAGE_SIZE) goto wrong_size;
    for (uint32_t at = sizeof(attr); at < size; at++) {     /* a longer one of a newer program: nothing we miss */
        char c;
        if (copy_from_user(p, &c, a[1] + at, 1)) return -C3_EFAULT;
        if (c) goto wrong_size;
    }
    if (copy_from_user(p, &attr, a[1], size < sizeof(attr) ? size : sizeof(attr))) return -C3_EFAULT;
    if (attr.flags & ~FLAGS_KNOWN) return -C3_EINVAL;
    if (attr.flags & FLAG_UTIL_CLAMP) return -C3_EOPNOTSUPP;

    struct usched s;
    long r = read_sched(p, tid, &s);
    if (r) return r;
    uint32_t policy = attr.flags & FLAG_KEEP_POLICY ? s.policy : attr.policy;
    if (!(attr.flags & FLAG_KEEP_PARAMS)) {
        if ((r = check_policy(policy, attr.priority))) return r;
        s.nice = clamp_nice(attr.nice);
    } else if ((r = check_policy(policy, 0))) return r;
    s.policy = (uint8_t)policy;
    s.reset_on_fork = attr.flags & FLAG_RESET_ON_FORK;
    return write_sched(p, tid, s);
wrong_size:
    size = sizeof(attr);                                    /* as Linux: says what it takes */
    return copy_to_user(p, a[1], &size, sizeof(size)) ? -C3_EFAULT : -C3_E2BIG;
}
SYSCALL(SYS_sched_setattr, PERM_NONE, sys_sched_setattr);

static long sys_sched_getattr(struct proc *p, const uint64_t *a)
{
    int tid = (int)a[0];
    uint32_t size = (uint32_t)a[2];
    if (tid < 0 || !a[1] || a[3] || size < ATTR_SIZE_FIRST || size > PAGE_SIZE) return -C3_EINVAL;
    struct usched s;
    long r = read_sched(p, tid, &s);
    if (r) return r;
    struct sched_attr attr = { .size = size < sizeof(attr) ? size : (uint32_t)sizeof(attr), .policy = s.policy,
                               .flags = s.reset_on_fork ? FLAG_RESET_ON_FORK : 0, .nice = s.nice };
    return copy_to_user(p, a[1], &attr, attr.size) ? -C3_EFAULT : 0;
}
SYSCALL(SYS_sched_getattr, PERM_NONE, sys_sched_getattr);

/* sched_setscheduler(tid, policy, param) and sched_setparam(tid, param): param is one int, the priority */
static long set_scheduler(struct proc *p, int tid, int policy, uint64_t uparam)
{
    int32_t priority;
    if (tid < 0 || !uparam) return -C3_EINVAL;
    if (copy_from_user(p, &priority, uparam, sizeof(priority))) return -C3_EFAULT;
    struct usched s;
    long r = read_sched(p, tid, &s);
    if (r) return r;
    if (policy >= 0) {
        s.reset_on_fork = policy & L_SCHED_RESET_ON_FORK;
        policy &= ~L_SCHED_RESET_ON_FORK;
    } else if (policy == -1) policy = s.policy;             /* sched_setparam() keeps it */
    if ((r = check_policy((uint32_t)policy, (uint32_t)priority))) return r;
    s.policy = (uint8_t)policy;
    return write_sched(p, tid, s);
}

static long sys_sched_setscheduler(struct proc *p, const uint64_t *a)
{
    return (int)a[1] < 0 ? -C3_EINVAL : set_scheduler(p, (int)a[0], (int)a[1], a[2]);
}
SYSCALL(SYS_sched_setscheduler, PERM_NONE, sys_sched_setscheduler);
static long sys_sched_setparam(struct proc *p, const uint64_t *a) { return set_scheduler(p, (int)a[0], -1, a[1]); }
SYSCALL(SYS_sched_setparam, PERM_NONE, sys_sched_setparam);

static long sys_sched_getscheduler(struct proc *p, const uint64_t *a)
{
    struct usched s;
    if ((int)a[0] < 0) return -C3_EINVAL;
    long r = read_sched(p, (int)a[0], &s);
    return r ? r : s.policy | (s.reset_on_fork ? L_SCHED_RESET_ON_FORK : 0);
}
SYSCALL(SYS_sched_getscheduler, PERM_NONE, sys_sched_getscheduler);

static long sys_sched_getparam(struct proc *p, const uint64_t *a)
{
    struct usched s;
    int32_t priority = 0;
    if ((int)a[0] < 0 || !a[1]) return -C3_EINVAL;
    long r = read_sched(p, (int)a[0], &s);
    if (r) return r;
    return copy_to_user(p, a[1], &priority, sizeof(priority)) ? -C3_EFAULT : 0;
}
SYSCALL(SYS_sched_getparam, PERM_NONE, sys_sched_getparam);

static long priority_limit(int policy, long real_time)
{
    if (policy == L_SCHED_FIFO || policy == L_SCHED_RR) return real_time;
    return policy == L_SCHED_DEADLINE || !check_policy((uint32_t)policy, 0) ? 0 : -C3_EINVAL;
}
static long sys_sched_get_priority_max(struct proc *p, const uint64_t *a) { return priority_limit((int)a[0], 99); }
SYSCALL(SYS_sched_get_priority_max, PERM_NONE, sys_sched_get_priority_max);
static long sys_sched_get_priority_min(struct proc *p, const uint64_t *a) { return priority_limit((int)a[0], 1); }
SYSCALL(SYS_sched_get_priority_min, PERM_NONE, sys_sched_get_priority_min);

/* ---- affinity: every thread may run on every core ---- */
static uint64_t online_cores(void) { return (1ull << smp_ncpus) - 1; }

static long sys_sched_setaffinity(struct proc *p, const uint64_t *a)
{
    uint64_t mask = 0;
    size_t len = a[1] < sizeof(mask) ? (size_t)a[1] : sizeof(mask);
    if ((int)a[0] < 0) return -C3_EINVAL;
    if (copy_from_user(p, &mask, a[2], len)) return -C3_EFAULT;
    mask &= online_cores();
    if (!mask) return -C3_EINVAL;
    struct usched s;
    long r = read_sched(p, (int)a[0], &s);
    if (r) return r;
    s.cores = mask == online_cores() ? 0 : (uint32_t)mask;
    return write_sched(p, (int)a[0], s);
}
SYSCALL(SYS_sched_setaffinity, PERM_NONE, sys_sched_setaffinity);

static long sys_sched_getaffinity(struct proc *p, const uint64_t *a)
{
    struct usched s;
    if ((int)a[0] < 0 || a[1] < sizeof(uint64_t)) return -C3_EINVAL;
    long r = read_sched(p, (int)a[0], &s);
    if (r) return r;
    uint64_t mask = s.cores ? s.cores : online_cores();
    return copy_to_user(p, a[2], &mask, sizeof(mask)) ? -C3_EFAULT : (long)sizeof(mask);
}
SYSCALL(SYS_sched_getaffinity, PERM_NONE, sys_sched_getaffinity);

/* getrusage(who, usage): the CPU time of the process, of the calling thread, or of the children (not kept: 0). The
 * kernel does not split it, so all of it is user time, and the other fields of the record are 0. */
static long sys_getrusage(struct proc *p, const uint64_t *a)
{
    enum { L_RUSAGE_CHILDREN = -1, L_RUSAGE_SELF = 0, L_RUSAGE_THREAD = 1 };
    int who = (int)a[0];
    if (who < L_RUSAGE_CHILDREN || who > L_RUSAGE_THREAD) return -C3_EINVAL;
    irq_state_t f = arch_irq_save();
    uint64_t us = who == L_RUSAGE_SELF ? task_runtime_all(task_home(current_task))
                : who == L_RUSAGE_THREAD ? current_task->runtime : 0;
    arch_irq_restore(f);
    struct { int64_t user_sec, user_usec, system_sec, system_usec, rest[14]; } r;
    memset(&r, 0, sizeof(r));
    r.user_sec = (int64_t)(us / 1000000);
    r.user_usec = (int64_t)(us % 1000000);
    return copy_to_user(p, a[1], &r, sizeof(r)) ? -C3_EFAULT : 0;
}
SYSCALL(165, PERM_NONE, sys_getrusage);

/* ---- nice ---- */
enum { L_PRIO_PROCESS = 0, L_PRIO_PGRP = 1 };

/* setpriority(which, who, nice): a thread of the caller; with "its process group" (0), all of them */
static long sys_setpriority(struct proc *p, const uint64_t *a)
{
    int which = (int)a[0], who = (int)a[1], nice = clamp_nice((int)a[2]);
    if (which != L_PRIO_PROCESS && which != L_PRIO_PGRP) return which == 2 ? -C3_EPERM : -C3_EINVAL;
    if (which == L_PRIO_PGRP && who) return -C3_EPERM;
    irq_state_t f = arch_irq_save();
    const struct uthread *only = which == L_PRIO_PROCESS ? own_thread(p, who) : NULL;
    bool found = false;
    for (struct uthread *u = &p->first; u; u = u->next) {
        if (which == L_PRIO_PROCESS && u != only) continue;
        u->sched.nice = (int8_t)nice;
        found = true;
    }
    arch_irq_restore(f);
    return found ? 0 : -C3_ESRCH;
}
SYSCALL(SYS_setpriority, PERM_NONE, sys_setpriority);

static long sys_getpriority(struct proc *p, const uint64_t *a)
{
    int which = (int)a[0], who = (int)a[1];
    if (which != L_PRIO_PROCESS && which != L_PRIO_PGRP) return which == 2 ? -C3_EPERM : -C3_EINVAL;
    if (which == L_PRIO_PGRP && who) return -C3_EPERM;
    struct usched s;
    long r = read_sched(p, which == L_PRIO_PGRP ? 0 : who, &s);
    return r ? r : 20 - s.nice;                             /* the system call's way to give it */
}
SYSCALL(SYS_getpriority, PERM_NONE, sys_getpriority);
