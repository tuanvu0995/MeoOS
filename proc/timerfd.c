/* timerfd_create(), timerfd_settime(), timerfd_gettime() (Linux 85, 86, 87): a timer behind a descriptor, for
 * read(), ppoll() and epoll.
 *
 * A timer keeps when it is due; nothing runs when that time comes. read() and poll work out how many times it
 * has passed. Whoever waits is woken by the kernel timer of the object (ksync.h), which only tells poll_notify().
 * One mutex for all timers. */
#include "proc.h"
#include "ksync.h"
#include "poll.h"
#include "signal.h"
#include "c3os_syscall.h"

#define L_CLOCK_REALTIME    0
#define L_CLOCK_MONOTONIC   1
#define L_CLOCK_BOOTTIME    7
#define L_TFD_NONBLOCK      04000
#define L_TFD_CLOEXEC       02000000
#define L_TFD_ABSTIME       1
#define LONGEST_US          (1ull << 60)

struct timerfd {
    struct ktimer timer;
    uint64_t due;               /* platform_time_us() of the next expiry; 0: not armed */
    uint64_t every;             /* us; 0: once */
    uint64_t passed;            /* expiries counted and not yet read */
    int      clock;
    bool     nonblock;
};

struct itimerspec_abi { int64_t every_s, every_ns, value_s, value_ns; };

static struct rmutex lock = RMUTEX_INIT;
static void enter(void) { task_nokill_enter(); rmutex_lock(&lock); }
static void leave(void) { rmutex_unlock(&lock); task_nokill_leave(); }

/* In the "timer" task */
static void fire(void *arg) { poll_notify(arg); }

/* Count what has passed and set when the next is due. Lock held. */
static void count(struct timerfd *t)
{
    uint64_t now = platform_time_us();
    if (!t->due || now < t->due) return;
    if (!t->every) { t->passed++; t->due = 0; return; }
    uint64_t times = (now - t->due) / t->every + 1;
    t->passed += times;
    t->due += times * t->every;
}

/* Wake the waiters when it is next due. Lock held. */
static void rearm(struct timerfd *t)
{
    ktimer_stop(&t->timer);
    if (!t->due) return;
    uint64_t now = platform_time_us();
    ktimer_start(&t->timer, t->due > now ? t->due - now : 1, false);
}

static long tf_read(void *obj, void *buf, size_t n)
{
    struct timerfd *t = obj;
    uint64_t passed = 0;
    long r = sizeof(passed);
    if (n < sizeof(passed)) return -C3_EINVAL;
    poll_begin();
    for (;;) {
        poll_watch(t);
        enter();
        count(t);
        passed = t->passed;
        t->passed = 0;
        if (t->due) rearm(t);
        leave();
        if (passed) break;
        if (t->nonblock) { r = -C3_EAGAIN; break; }
        if (task_kill_pending() || signal_pending()) { r = -C3_EINTR; break; }
        poll_sleep(0);
    }
    poll_end();
    if (r > 0) memcpy(buf, &passed, sizeof(passed));
    return r;
}

static unsigned tf_poll(void *obj)
{
    struct timerfd *t = obj;
    poll_watch(t);
    enter();
    count(t);
    unsigned r = t->passed ? POLLIN : 0;
    if (!r && t->due) rearm(t);             /* someone is about to sleep on it */
    leave();
    return r;
}

static long tf_nonblock(void *obj, bool on)
{
    ((struct timerfd *)obj)->nonblock = on;
    return 0;
}

static void tf_close(void *obj)
{
    struct timerfd *t = obj;
    enter();
    ktimer_stop(&t->timer);
    leave();
    kfree(t);
}

/* No .ref: a timer stays in its process */
static const struct fdops timerfd_ops = { .read = tf_read, .close = tf_close, .nonblock = tf_nonblock, .poll = tf_poll };

static long sys_timerfd_create(struct proc *p, const uint64_t *a)
{
    int clock = (int)a[0];
    if (clock != L_CLOCK_REALTIME && clock != L_CLOCK_MONOTONIC && clock != L_CLOCK_BOOTTIME) return -C3_EINVAL;
    if (a[1] & ~(uint64_t)(L_TFD_NONBLOCK | L_TFD_CLOEXEC)) return -C3_EINVAL;
    task_nokill_enter();                    /* nobody's until it is in the table */
    long fd = -C3_ENOMEM;
    struct timerfd *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    if (t) {
        memset(t, 0, sizeof(*t));
        t->clock = clock;
        t->nonblock = (a[1] & L_TFD_NONBLOCK) != 0;
        t->timer.fn = fire;
        t->timer.arg = t;
        fd = proc_fd_install(p, &timerfd_ops, t);
        if (fd < 0) kfree(t);
        else proc_slot(p, (int)fd)->flags = (uint32_t)(a[1] & (L_TFD_NONBLOCK | L_TFD_CLOEXEC));
    }
    task_nokill_leave();
    return fd;
}

static struct timerfd *timer_of(struct proc *p, int fd, long *error)
{
    const struct pfd *f = proc_fd(p, fd);
    *error = !f ? -C3_EBADF : f->ops != &timerfd_ops ? -C3_EINVAL : 0;
    return *error ? NULL : f->obj;
}

/* What is left until the next expiry, and the interval. Lock held. */
static void left(struct timerfd *t, struct itimerspec_abi *s)
{
    count(t);
    uint64_t now = platform_time_us(), rest = t->due > now ? t->due - now : t->due ? 1 : 0;
    *s = (struct itimerspec_abi){ (int64_t)(t->every / 1000000), (int64_t)(t->every % 1000000) * 1000,
                                  (int64_t)(rest / 1000000), (int64_t)(rest % 1000000) * 1000 };
}

static bool to_us(int64_t s, int64_t ns, uint64_t *us)
{
    if (s < 0 || ns < 0 || ns >= 1000000000) return false;
    *us = (uint64_t)s >= LONGEST_US / 1000000 ? LONGEST_US : (uint64_t)s * 1000000 + (uint64_t)(ns + 999) / 1000;
    return true;
}

/* timerfd_settime(fd, flags, new, old) */
static long sys_timerfd_settime(struct proc *p, const uint64_t *a)
{
    struct itimerspec_abi set, old;
    uint64_t every, value;
    long e;
    if (a[1] & ~(uint64_t)L_TFD_ABSTIME) return -C3_EINVAL;
    if (copy_from_user(p, &set, a[2], sizeof(set))) return -C3_EFAULT;
    if (!to_us(set.every_s, set.every_ns, &every) || !to_us(set.value_s, set.value_ns, &value)) return -C3_EINVAL;
    struct timerfd *t = timer_of(p, (int)a[0], &e);
    if (!t) return e;
    enter();
    left(t, &old);
    uint64_t now = platform_time_us(), due = 0;
    if (value) {
        if (!(a[1] & L_TFD_ABSTIME)) due = now + value;
        else {
            /* the clock's own time, as time from boot. A later change of the wall clock does not move it. */
            uint64_t clock = proc_clock_us((uint64_t)t->clock);
            due = value > clock ? now + (value - clock) : now;
        }
        if (!due) due = 1;
    }
    t->due = due;
    t->every = every;
    t->passed = 0;
    rearm(t);
    leave();
    poll_notify(t);                         /* a waiter looks at the new time */
    return a[3] && copy_to_user(p, a[3], &old, sizeof(old)) ? -C3_EFAULT : 0;
}

static long sys_timerfd_gettime(struct proc *p, const uint64_t *a)
{
    struct itimerspec_abi now;
    long e;
    struct timerfd *t = timer_of(p, (int)a[0], &e);
    if (!t) return e;
    enter();
    left(t, &now);
    leave();
    return copy_to_user(p, a[1], &now, sizeof(now)) ? -C3_EFAULT : 0;
}

SYSCALL(85, PERM_NONE, sys_timerfd_create);
SYSCALL(86, PERM_NONE, sys_timerfd_settime);
SYSCALL(87, PERM_NONE, sys_timerfd_gettime);
