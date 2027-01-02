/* ppoll() and eventfd2() (docs/kernel/syscall-design.md, "Waiting for several things"). The waiting itself is
 * kernel/poll.c; what each kind of descriptor is ready for is its fdops.poll. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "poll.h"

struct pollfd_abi { int32_t fd; int16_t events, revents; };     /* Linux's struct pollfd */

/* One look at every descriptor, watching it first. Returns how many have something to report. */
static int scan(struct proc *p, struct pollfd_abi *set, unsigned n)
{
    int found = 0;
    for (unsigned i = 0; i < n; i++) {
        set[i].revents = 0;
        if (set[i].fd < 0) continue;
        struct pfd *f = proc_fd(p, set[i].fd);
        unsigned r = POLLNVAL;
        if (f) {
            r = POLLIN | POLLOUT;                               /* a file, a folder: never to be waited for */
            if (f->ops && f->ops->poll) {
                poll_watch(f->obj);
                r = f->ops->poll(f->obj);
            }
            r &= (uint16_t)set[i].events | POLLERR | POLLHUP;
        }
        set[i].revents = (int16_t)r;
        found += r != 0;
    }
    return found;
}

/* Wait until one of the set has something to report, or until `end` (platform_time_us(); 0: no limit) */
static long wait_on(struct proc *p, uint64_t uset, struct pollfd_abi *set, uint64_t n, uint64_t end)
{
    long found;
    poll_begin();
    for (;;) {
        found = scan(p, set, (unsigned)n);
        if (found) break;
        if (end && platform_time_us() >= end) break;
        if (task_kill_pending() || signal_pending()) { found = -C3_EINTR; break; }
        poll_sleep_until(end);                                  /* 0: no limit */
    }
    poll_end();
    if (found >= 0 && uset && n && copy_to_user(p, uset, set, n * sizeof(set[0]))) return -C3_EFAULT;
    return found;
}

/* The set of n descriptors at uset, waited on until `end` */
static long poll_set(struct proc *p, uint64_t uset, uint64_t n, uint64_t end)
{
    struct pollfd_abi few[PROC_FD_CHUNK], *set = few;
    if (n > PROC_FD_CHUNK && !(set = kmalloc(n * sizeof(*set)))) return -C3_ENOMEM;     /* the task's */
    long r = n && copy_from_user(p, set, uset, n * sizeof(set[0])) ? -C3_EFAULT : wait_on(p, uset, set, n, end);
    if (set != few) kfree(set);
    return r;
}

static bool too_many(const struct proc *p, uint64_t n)
{
    return n > PROC_FD_MAX || (n > PROC_FD_CHUNK && n > p->fd_limit);
}

long proc_poll(struct proc *p, uint64_t uset, uint64_t n, int timeout_ms)
{
    if (too_many(p, n)) return -C3_EINVAL;
    return poll_set(p, uset, n, timeout_ms < 0 ? 0 : platform_time_us() + (uint64_t)timeout_ms * 1000);
}

/* The end of a wait that lasts as long as the timespec at uts says (0: no limit), or -errno */
static long wait_end(struct proc *p, uint64_t uts, uint64_t *end)
{
    int64_t ts[2];
    *end = 0;
    if (!uts) return 0;
    if (copy_from_user(p, ts, uts, sizeof(ts))) return -C3_EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -C3_EINVAL;
    uint64_t s = (uint64_t)ts[0] < 1ull << 32 ? (uint64_t)ts[0] : 1ull << 32;   /* keeps the sum in range */
    *end = platform_time_us() + s * 1000000 + (uint64_t)(ts[1] + 999) / 1000;
    return 0;
}

/* The timeout is not written back. */
static long sys_ppoll(struct proc *p, const uint64_t *a)
{
    uint64_t end;
    if (too_many(p, a[1])) return -C3_EINVAL;
    long r = signal_temp_mask(p, a[3], a[4]);
    if (!r) r = wait_end(p, a[2], &end);
    return r ? r : poll_set(p, a[0], a[1], end);
}
SYSCALL(SYS_ppoll, PERM_NONE, sys_ppoll);

/* ---- pselect6(): the same wait, with sets of bits ---- */
#define SET_WORDS (PROC_FD_MAX / 64)

/* Read, write, exceptional: the events each set asks for, and those that put a descriptor into its answer */
static const uint16_t select_asks[3] = { POLLIN, POLLOUT, POLLPRI };
static const uint16_t select_says[3] = { POLLIN | POLLHUP | POLLERR, POLLOUT | POLLERR, POLLPRI };

static long select_on(struct proc *p, const uint64_t *a, unsigned n, uint64_t (*sets)[SET_WORDS], uint64_t end)
{
    size_t bytes = (n + 63) / 64 * sizeof(uint64_t);
    unsigned count = 0;
    for (unsigned w = 0; w < bytes / 8; w++)
        count += (unsigned)__builtin_popcountll(sets[0][w] | sets[1][w] | sets[2][w]);
    struct pollfd_abi few[PROC_FD_CHUNK], *set = few;
    if (count > PROC_FD_CHUNK && !(set = kmalloc(count * sizeof(*set)))) return -C3_ENOMEM;    /* the task's */
    unsigned used = 0;
    for (unsigned fd = 0; fd < n && used < count; fd++) {
        uint16_t events = 0;
        for (int k = 0; k < 3; k++) if (sets[k][fd / 64] >> (fd % 64) & 1) events |= select_asks[k];
        if (events) set[used++] = (struct pollfd_abi){ .fd = (int)fd, .events = (int16_t)events };
    }
    long r = wait_on(p, 0, set, used, end);
    if (r >= 0) {
        uint64_t out[3][SET_WORDS];
        memset(out, 0, sizeof(out));
        r = 0;
        for (unsigned i = 0; i < used && r >= 0; i++) {
            unsigned fd = (unsigned)set[i].fd, got = (uint16_t)set[i].revents;
            if (got & POLLNVAL) r = -C3_EBADF;
            for (int k = 0; k < 3 && r >= 0; k++)
                if ((sets[k][fd / 64] >> (fd % 64) & 1) && (got & select_says[k])) {
                    out[k][fd / 64] |= 1ull << (fd % 64);
                    r++;
                }
        }
        for (int k = 0; k < 3 && r >= 0; k++)
            if (a[1 + k] && bytes && copy_to_user(p, a[1 + k], out[k], bytes)) r = -C3_EFAULT;
    }
    if (set != few) kfree(set);
    return r;
}

/* The sets of a = { n, readfds, writefds, exceptfds }, copied in: the number of descriptors looked at, or -errno */
static long read_sets(struct proc *p, const uint64_t *a, uint64_t (*sets)[SET_WORDS])
{
    if ((int)a[0] < 0) return -C3_EINVAL;
    unsigned n = (int)a[0] > PROC_FD_MAX ? PROC_FD_MAX : (unsigned)a[0];
    size_t bytes = (n + 63) / 64 * sizeof(uint64_t);
    memset(sets, 0, 3 * sizeof(sets[0]));
    for (int k = 0; k < 3; k++) {
        if (a[1 + k] && bytes && copy_from_user(p, sets[k], a[1 + k], bytes)) return -C3_EFAULT;
        if (n % 64) sets[k][n / 64] &= (1ull << (n % 64)) - 1;
    }
    return (long)n;
}

long proc_select(struct proc *p, const uint64_t *a, const int64_t *tv)
{
    uint64_t sets[3][SET_WORDS], end = 0;
    long n = read_sets(p, a, sets);
    if (n < 0) return n;
    if (tv) {
        uint64_t s = (uint64_t)tv[0] < 1ull << 32 ? (uint64_t)tv[0] : 1ull << 32;   /* as in wait_end() */
        uint64_t us = (uint64_t)tv[1] < 1ull << 40 ? (uint64_t)tv[1] : 1ull << 40;
        end = platform_time_us() + s * 1000000 + us;
    }
    return select_on(p, a, (unsigned)n, sets, end);
}

/* pselect6(n, readfds, writefds, exceptfds, timeout, { mask, size }). The timeout is not written back. */
static long sys_pselect6(struct proc *p, const uint64_t *a)
{
    uint64_t sets[3][SET_WORDS], mask[2] = { 0, 0 }, end;
    long n = read_sets(p, a, sets);
    if (n < 0) return n;
    if (a[5] && copy_from_user(p, mask, a[5], sizeof(mask))) return -C3_EFAULT;
    long r = signal_temp_mask(p, mask[0], mask[1]);       /* one step with the wait: no signal is lost between */
    if (!r) r = wait_end(p, a[4], &end);
    return r ? r : select_on(p, a, (unsigned)n, sets, end);
}
SYSCALL(SYS_pselect6, PERM_NONE, sys_pselect6);

/* ---- eventfd: a 64-bit counter to wait on ---- */
#define EFD_MAX (UINT64_MAX - 1)

struct efd {
    uint64_t count;             /* changed with interrupts masked */
    uint16_t refs;              /* processes that hold it */
    bool     nonblock, semaphore;
};

/* One step on the counter. False: it has to wait. */
static bool efd_take(struct efd *e, uint64_t *value)
{
    irq_state_t f = arch_irq_save();
    bool ok = e->count != 0;
    if (ok) {
        *value = e->semaphore ? 1 : e->count;
        e->count -= *value;
    }
    arch_irq_restore(f);
    return ok;
}

static bool efd_add(struct efd *e, uint64_t value)
{
    irq_state_t f = arch_irq_save();
    bool ok = value <= EFD_MAX - e->count;
    if (ok) e->count += value;
    arch_irq_restore(f);
    return ok;
}

/* read() and write() move exactly one uint64_t. The wait is the one ppoll() uses, with the object as the key. */
static long efd_io(struct efd *e, uint64_t *value, bool write)
{
    long r = sizeof(*value);
    poll_begin();
    for (;;) {
        poll_watch(e);
        if (write ? efd_add(e, *value) : efd_take(e, value)) break;
        if (e->nonblock) { r = -C3_EAGAIN; break; }
        if (task_kill_pending() || signal_pending()) { r = -C3_EINTR; break; }
        poll_sleep(0);
    }
    poll_end();
    if (r > 0) poll_notify(e);
    return r;
}

static long efd_read(void *obj, void *buf, size_t n)
{
    uint64_t v = 0;
    if (n < sizeof(v)) return -C3_EINVAL;
    long r = efd_io(obj, &v, false);
    if (r > 0) memcpy(buf, &v, sizeof(v));
    return r;
}

static long efd_write(void *obj, const void *buf, size_t n)
{
    uint64_t v;
    if (n < sizeof(v)) return -C3_EINVAL;
    memcpy(&v, buf, sizeof(v));
    return v > EFD_MAX ? -C3_EINVAL : efd_io(obj, &v, true);
}

static unsigned efd_poll(void *obj)
{
    struct efd *e = obj;
    irq_state_t f = arch_irq_save();
    unsigned r = (e->count ? POLLIN : 0) | (e->count < EFD_MAX ? POLLOUT : 0);
    arch_irq_restore(f);
    return r;
}

static long efd_nonblock(void *obj, bool on)
{
    ((struct efd *)obj)->nonblock = on;
    return 0;
}

static bool efd_ref(void *obj)
{
    struct efd *e = obj;
    irq_state_t f = arch_irq_save();
    bool ok = e->refs < UINT16_MAX;
    if (ok) e->refs++;
    arch_irq_restore(f);
    return ok;
}

static void efd_close(void *obj)
{
    struct efd *e = obj;
    irq_state_t f = arch_irq_save();
    bool last = !--e->refs;
    arch_irq_restore(f);
    if (last) kfree(e);
}

static const struct fdops efd_ops = { .read = efd_read, .write = efd_write, .close = efd_close,
                                      .nonblock = efd_nonblock, .ref = efd_ref, .poll = efd_poll };

static long sys_eventfd2(struct proc *p, const uint64_t *a)
{
    uint64_t flags = a[1];
    if (flags & ~(uint64_t)(C3_EFD_SEMAPHORE | C3_EFD_NONBLOCK | C3_EFD_CLOEXEC)) return -C3_EINVAL;
    task_nokill_enter();                        /* nobody's until it is in the table */
    long fd = -C3_ENOMEM;
    struct efd *e = kmalloc_owner(sizeof(*e), OWNER_KERNEL);
    if (e) {
        *e = (struct efd){ (uint32_t)a[0], 1, (flags & C3_EFD_NONBLOCK) != 0, (flags & C3_EFD_SEMAPHORE) != 0 };
        fd = proc_fd_install(p, &efd_ops, e);
        if (fd < 0) kfree(e);
        else proc_slot(p, fd)->flags = (uint32_t)(2 | (flags & (C3_EFD_NONBLOCK | C3_EFD_CLOEXEC)));      /* O_RDWR */
    }
    task_nokill_leave();
    return fd;
}
SYSCALL(SYS_eventfd2, PERM_NONE, sys_eventfd2);
