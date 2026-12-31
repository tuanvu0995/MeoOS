/* epoll_create1(), epoll_ctl() and epoll_pwait() (Linux 20, 21, 22) over the waiting of kernel/poll.c: a kept
 * list of descriptors, each with the events asked for. What a descriptor is ready for is its fdops.poll, as for
 * ppoll().
 *
 * Level-triggered entries are reported while they are ready. Edge-triggered ones (EPOLLET) are reported when
 * they are ready and something was announced for them since the last report (poll_edges()); that may report
 * an edge that did not happen, never lose one.
 *
 * An entry is for a descriptor number: closing that descriptor (close, dup3) removes it, also when a duplicate
 * keeps the object open, which Linux would still report. The object's identity is checked at every look as well.
 *
 * One lock for all instances. It is held while objects are asked for their state (they never wait for long), never
 * while sleeping. An instance that is closed by the looking task itself, which happens when another thread closed
 * its descriptor and the look lets go of it, is freed when the look is over. */
#include "proc.h"
#include "ksync.h"
#include "c3os_syscall.h"
#include "abi.h"
#include "poll.h"

#define EPOLL_MAX       1024        /* entries of one instance */
#define EVENTS_STEP     32          /* events given by one call, at most */

#define L_EPOLLET       (1u << 31)
#define L_EPOLLONESHOT  (1u << 30)
#define L_EPOLL_CLOEXEC 02000000
enum { L_CTL_ADD = 1, L_CTL_DEL = 2, L_CTL_MOD = 3 };

struct item {
    const struct fdops *ops;        /* NULL: a free entry */
    void    *obj;
    int      fd;
    uint32_t events;                /* as asked for, with EPOLLET and EPOLLONESHOT */
    uint64_t data;
    uint64_t bits;                  /* what poll_watch() was called for, at the last look */
    uint32_t edges;                 /* poll_edges() of those at the last report */
    bool     off;                   /* a one-shot entry that was reported */
};

struct epoll {
    struct item *items;
    unsigned size, next;            /* entries allocated; where the next look starts, so that none is starved */
    bool     looking, closed;
};

static struct rmutex lock = RMUTEX_INIT;

static void enter(void) { task_nokill_enter(); rmutex_lock(&lock); }
static void leave(void) { rmutex_unlock(&lock); task_nokill_leave(); }

static void destroy(struct epoll *e)
{
    kfree(e->items);
    kfree(e);
}

static void ep_close(void *obj)
{
    struct epoll *e = obj;
    enter();
    if (e->looking) e->closed = true;
    else destroy(e);
    leave();
}

static const struct fdops epoll_ops = { .close = ep_close };

static struct epoll *epoll_of(struct proc *p, int fd)
{
    struct pfd *f = proc_fd(p, fd);
    return f && f->ops == &epoll_ops ? f->obj : NULL;
}

static struct item *find(struct epoll *e, int fd)
{
    for (unsigned i = 0; i < e->size; i++)
        if (e->items[i].ops && e->items[i].fd == fd) return &e->items[i];
    return NULL;
}

/* A free entry, growing the list if it must; NULL: no memory or full */
static struct item *room(struct epoll *e)
{
    for (unsigned i = 0; i < e->size; i++)
        if (!e->items[i].ops) return &e->items[i];
    if (e->size >= EPOLL_MAX) return NULL;
    unsigned size = e->size ? e->size * 2 : 8;
    struct item *items = kmalloc_owner(size * sizeof(*items), OWNER_KERNEL);
    if (!items) return NULL;
    memset(items, 0, size * sizeof(*items));
    if (e->size) memcpy(items, e->items, e->size * sizeof(*items));
    kfree(e->items);
    e->items = items;
    struct item *free = &items[e->size];
    e->size = size;
    return free;
}

void epoll_forget(struct proc *p, int fd)
{
    for (int i = 0; i < p->fd_slots; i++) {
        if (!proc_fd_used(p, i) || proc_slot(p, i)->ops != &epoll_ops) continue;
        enter();
        struct epoll *e = epoll_of(p, i);       /* again: another thread may have closed it */
        struct item *it = e ? find(e, fd) : NULL;
        if (it) it->ops = NULL;
        leave();
    }
}

static long sys_epoll_create1(struct proc *p, const uint64_t *a)
{
    if (a[0] & ~(uint64_t)L_EPOLL_CLOEXEC) return -C3_EINVAL;
    task_nokill_enter();                        /* nobody's until it is in the table */
    long fd = -C3_ENOMEM;
    struct epoll *e = kmalloc_owner(sizeof(*e), OWNER_KERNEL);
    if (e) {
        *e = (struct epoll){ 0 };
        fd = proc_fd_install(p, &epoll_ops, e);
        if (fd < 0) kfree(e);
        else proc_slot(p, fd)->flags = (uint32_t)(2 | (a[0] & PFD_CLOEXEC));   /* O_RDWR */
    }
    task_nokill_leave();
    return fd;
}

static long sys_epoll_ctl(struct proc *p, const uint64_t *a)
{
    int op = (int)a[1], fd = (int)a[2];
    struct linux_epoll_event ev = { 0 };
    if (op != L_CTL_DEL && copy_from_user(p, &ev, a[3], sizeof(ev))) return -C3_EFAULT;
    struct epoll *e;
    long r = 0;
    enter();
    const struct pfd *f = proc_fd(p, fd);
    struct pfd target = f ? *f : (struct pfd){ 0 };
    e = epoll_of(p, (int)a[0]);                 /* last: proc_fd() keeps this one from being closed */
    if (!e) r = proc_fd(p, (int)a[0]) ? -C3_EINVAL : -C3_EBADF;
    else if (!target.ops) r = -C3_EBADF;
    else if (target.ops == &epoll_ops) r = -C3_EINVAL;         /* instances are not nested */
    else {
        struct item *it = find(e, fd);
        if (it && (it->ops != target.ops || it->obj != target.obj)) {   /* what it was for is gone */
            it->ops = NULL;
            it = NULL;
        }
        if (op == L_CTL_DEL) {
            if (it) it->ops = NULL;
            else r = -C3_ENOENT;
        } else if (op != L_CTL_ADD && op != L_CTL_MOD) r = -C3_EINVAL;
        else if (op == L_CTL_ADD && it) r = -C3_EEXIST;
        else if (op == L_CTL_MOD && !it) r = -C3_ENOENT;
        else if (!it && !(it = room(e))) r = -C3_ENOMEM;
        else {
            /* What it is announced by is learned at the first look; an edge-triggered entry that is ready
             * already is reported once */
            *it = (struct item){ .ops = target.ops, .obj = target.obj, .fd = fd, .events = ev.events, .data = ev.data };
        }
    }
    leave();
    if (!r) poll_notify(e);                     /* a thread that waits on this instance looks again */
    return r;
}

/* One look at the entries, watching each before asking it. Returns how many events were put in out. The lock is
 * held, and e->looking is set. */
static unsigned look(struct proc *p, struct epoll *e, struct linux_epoll_event *out, unsigned max)
{
    unsigned found = 0, size = e->size, from = size ? e->next % size : 0;
    for (unsigned n = 0; n < size && found < max && !e->closed; n++) {
        unsigned i = (from + n) % size;
        struct item *it = &e->items[i];
        if (!it->ops || it->off) continue;
        const struct pfd *f = proc_fd(p, it->fd);
        if (!f || f->ops != it->ops || f->obj != it->obj) { it->ops = NULL; continue; }
        bool first = !it->bits;
        uint32_t edges = poll_edges(it->bits);
        unsigned ready = POLLIN | POLLOUT;                      /* no poll operation: never to be waited for */
        poll_watch_mark();
        if (f->ops->poll) {
            poll_watch(f->obj);
            ready = f->ops->poll(f->obj);
        }
        it->bits = poll_watch_since();
        ready &= (it->events & 0xFFFF) | POLLERR | POLLHUP;
        if (!ready) continue;
        if (it->events & L_EPOLLET) {
            if (!first && edges == it->edges) continue;
            /* at the first look the bits were not known before: count from after it, and report it */
            it->edges = first ? poll_edges(it->bits) : edges;
        }
        if (it->events & L_EPOLLONESHOT) it->off = true;
        out[found++] = (struct linux_epoll_event){ .events = ready, .data = it->data };
        e->next = i + 1;
    }
    return found;
}

/* epoll_pwait(epfd, events, maxevents, timeout_ms, sigmask, size) */
static long sys_epoll_pwait(struct proc *p, const uint64_t *a)
{
    struct linux_epoll_event out[EVENTS_STEP];
    int max = (int)a[2], timeout = (int)a[3];
    if (max <= 0) return -C3_EINVAL;
    if (max > EVENTS_STEP) max = EVENTS_STEP;
    long masked = signal_temp_mask(p, a[4], a[5]);
    if (masked) return masked;
    uint64_t end = timeout > 0 ? platform_time_us() + (uint64_t)timeout * 1000 : 0;
    long found;
    poll_begin();
    for (;;) {
        enter();
        struct epoll *e = epoll_of(p, (int)a[0]);
        if (!e) {
            found = proc_fd(p, (int)a[0]) ? -C3_EINVAL : -C3_EBADF;
            leave();
            break;
        }
        poll_watch(e);                          /* epoll_ctl() by another thread */
        e->looking = true;
        found = look(p, e, out, (unsigned)max);
        e->looking = false;
        if (e->closed) destroy(e);
        leave();
        if (found || !timeout) break;
        if (end && platform_time_us() >= end) break;
        if (task_kill_pending() || signal_pending()) { found = -C3_EINTR; break; }
        poll_sleep_until(end);                  /* 0: no limit */
    }
    poll_end();
    if (found > 0 && copy_to_user(p, a[1], out, (size_t)found * sizeof(out[0]))) return -C3_EFAULT;
    return found;
}

SYSCALL(20, PERM_NONE, sys_epoll_create1);
SYSCALL(21, PERM_NONE, sys_epoll_ctl);
SYSCALL(22, PERM_NONE, sys_epoll_pwait);
