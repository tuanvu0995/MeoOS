/* futex(): sleep while a word of user memory has a value, wake those who sleep on an address.
 *
 * A wait is keyed by address space and address. A word of a shared object (memfd) is the same word in every
 * process that maps it, wherever it maps it: without FUTEX_PRIVATE_FLAG its key is the kernel's address of the
 * word itself. The page is held while the key is in use, so that the address cannot come to mean another word.
 * A private mapping of an object must not get such a key: its pages change when it is written.
 *
 * The waiters are in hash buckets, each in the struct uthread of
 * the sleeper, so that a thread that is ended while it sleeps leaves nothing behind that could dangle: the
 * reaper takes it out (futex_leave). The buckets and every change of them are under the kernel lock.
 *
 * No wake-up is lost between reading the word and sleeping. The waiter looks the page up first, faulting it in
 * if need be, and keeps the memory lock so that it stays there. Then, in one section of the kernel lock, it
 * reads the word, compares and puts itself in the bucket. A waker stores the new value and only then calls
 * FUTEX_WAKE, which takes the same kernel lock. So either the waker's section comes first, and its store is
 * seen by the read (-EAGAIN), or it comes second and finds the waiter in the bucket. A wake that comes
 * before the sleep stays in the waiter's semaphore. The kernel lock is never held over a page fault. */
#include "proc.h"
#include "page.h"
#include "c3os.h"
#include "c3os_syscall.h"

#define BUCKETS 64

#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_REQUEUE        3
#define FUTEX_CMP_REQUEUE    4
#define FUTEX_WAIT_BITSET    9
#define FUTEX_WAKE_BITSET    10
#define FUTEX_PRIVATE        128        /* the word is this process's alone: no need to look at its mapping */
#define FUTEX_CLOCK_REALTIME 256

static struct futex_waiter *buckets[BUCKETS];

static struct futex_waiter **bucket_of(const struct mm *mm, uint64_t uaddr)
{
    return &buckets[(((uint64_t)(uintptr_t)mm >> 4 ^ uaddr >> 2) * 0x9E3779B97F4A7C15ull) >> 58];
}
_Static_assert(BUCKETS == 1 << (64 - 58), "bucket hash");

/* Both with interrupts masked. At the end of the bucket: the longest waiting is woken first. */
static void enqueue(struct futex_waiter *w)
{
    struct futex_waiter **link = bucket_of(w->mm, w->uaddr);
    while (*link) link = &(*link)->next;
    w->next = NULL;
    w->link = link;
    *link = w;
}

static void dequeue(struct futex_waiter *w)
{
    *w->link = w->next;
    if (w->next) w->next->link = w->link;
    w->link = NULL;
}

struct futex_key { const struct mm *mm; uint64_t addr; void *page; };

/* The key of the word at uaddr, whose kernel address is `word`. With the memory lock. false: the page of a
 * shared word cannot be held. */
static bool key_held(struct proc *p, uint64_t uaddr, const uint32_t *word, bool private, struct futex_key *k)
{
    *k = (struct futex_key){ &p->mem->mm, uaddr, NULL };
    if (private) return true;
    const struct vma *v = vma_find(p, uaddr);
    if (!v || !v->ops || v->ops->cow) return true;     /* a private view of a file is the process's own */
    void *page = (void *)((uintptr_t)word & ~(uintptr_t)(PAGE_SIZE - 1));
    if (!page_ref(page)) return false;
    *k = (struct futex_key){ NULL, (uint64_t)(uintptr_t)word, page };
    return true;
}

/* The same without a word at hand: only a key that may be shared looks at memory. 0 or -errno */
static long key_of(struct proc *p, uint64_t uaddr, bool private, struct futex_key *k)
{
    *k = (struct futex_key){ &p->mem->mm, uaddr, NULL };
    if (private) return 0;
    bool locked;
    const uint32_t *word = user_page_held(p, uaddr, false, &locked);
    if (!word) return -C3_EFAULT;
    bool ok = key_held(p, uaddr, word, false, k);
    proc_mm_unlock(p, locked);
    return ok ? 0 : -C3_ENOMEM;
}

static void key_drop(struct futex_key *k)
{
    if (k->page) page_free(k->page);
    k->page = NULL;
}

void futex_leave(struct uthread *u)
{
    irq_state_t f = arch_irq_save();
    if (u->futex.link) dequeue(&u->futex);
    void *page = u->futex.page;
    u->futex.page = NULL;
    arch_irq_restore(f);
    if (page) page_free(page);
}

/* Interrupts masked */
static int wake_locked(const struct mm *mm, uint64_t uaddr, int count, uint32_t bitset)
{
    int n = 0;
    for (struct futex_waiter *w = *bucket_of(mm, uaddr), *next; w && n < count; w = next) {
        next = w->next;
        if (w->mm != mm || w->uaddr != uaddr || !(w->bitset & bitset)) continue;
        dequeue(w);
        sem_post(&w->wake);
        n++;
    }
    return n;
}

long futex_wake(struct proc *p, uint64_t uaddr, int count, uint32_t bitset, bool private)
{
    struct futex_key k;
    task_nokill_enter();                /* a held page is nobody's if the thread is ended here */
    long n = key_of(p, uaddr, private, &k);
    if (!n) {
        irq_state_t f = arch_irq_save();
        n = wake_locked(k.mm, k.addr, count, bitset);
        arch_irq_restore(f);
        key_drop(&k);
    }
    task_nokill_leave();
    return n;
}

/* end: platform_time_us() at which to give up, 0: never */
static long futex_wait(struct proc *p, uint64_t uaddr, uint32_t value, uint32_t bitset, bool private,
                       uint64_t end)
{
    struct futex_waiter *w = &uthread_current()->futex;
    bool locked;
    const uint32_t *word = user_page_held(p, uaddr, false, &locked);
    if (!word) return -C3_EFAULT;
    sem_init(&w->wake, 0);
    w->bitset = bitset;
    struct futex_key k;
    task_nokill_enter();                /* until the held page is recorded where the reaper finds it */
    bool keyed = key_held(p, uaddr, word, private, &k), same = false;
    irq_state_t f = arch_irq_save();
    if (keyed) {
        w->mm = k.mm;
        w->uaddr = k.addr;
        w->page = k.page;
        same = __atomic_load_n(word, __ATOMIC_SEQ_CST) == value;
        if (same) enqueue(w);
    }
    arch_irq_restore(f);
    proc_mm_unlock(p, locked);
    task_nokill_leave();
    if (!same) {
        futex_leave(uthread_current());
        return keyed ? -C3_EAGAIN : -C3_ENOMEM;
    }

    long r = 0;
    for (;;) {
        if (task_kill_pending() || signal_pending()) { r = -C3_EINTR; break; }
        if (!end) {
            sem_wait(&w->wake);
        } else {
            if (platform_time_us() >= end) { r = -C3_ETIMEDOUT; break; }
            sem_wait_until(&w->wake, end);
        }
        if (!w->link) break;            /* woken; a post for a signal leaves the waiter queued */
    }
    f = arch_irq_save();
    if (w->link) dequeue(w);
    else r = 0;                         /* woken: that wake is used up, whatever else happened */
    arch_irq_restore(f);
    futex_leave(uthread_current());     /* gives the held page back */
    return r;
}

/* Wake up to 'wake' waiters of uaddr and move up to 'move' of the rest to uaddr2 */
static long futex_requeue(struct proc *p, uint64_t uaddr, int wake, int move, uint64_t uaddr2, bool private,
                          const uint32_t *expect)
{
    if ((uaddr2 & 3) || wake < 0 || move < 0) return -C3_EINVAL;
    struct futex_key from = { 0 }, to = { 0 };
    task_nokill_enter();
    long r = key_of(p, uaddr, private, &from);
    if (!r) r = key_of(p, uaddr2, private, &to);
    bool locked = false;
    const uint32_t *word = !r && expect ? user_page_held(p, uaddr, false, &locked) : NULL;
    if (!r && expect && !word) r = -C3_EFAULT;
    if (!r) {
        irq_state_t f = arch_irq_save();
        if (expect && __atomic_load_n(word, __ATOMIC_SEQ_CST) != *expect) r = -C3_EAGAIN;
        else {
            bool same = from.mm == to.mm && from.addr == to.addr;
            r = wake_locked(from.mm, from.addr, wake, ~0u);
            int moved = 0;
            for (struct futex_waiter *w = *bucket_of(from.mm, from.addr), *next; w && moved < move && !same; w = next) {
                next = w->next;
                if (w->mm != from.mm || w->uaddr != from.addr) continue;
                if (to.page && !page_ref(to.page)) break;       /* it stays where it is */
                dequeue(w);
                if (w->page) page_free(w->page);
                w->mm = to.mm;
                w->uaddr = to.addr;
                w->page = to.page;
                enqueue(w);
                moved++;
            }
            if (expect) r += moved;
        }
        arch_irq_restore(f);
    }
    if (word) proc_mm_unlock(p, locked);
    key_drop(&from);
    key_drop(&to);
    task_nokill_leave();
    return r;
}

/* The end of a wait in platform_time_us() from a timespec: 'absolute' on a clock, else from now */
static long deadline(struct proc *p, uint64_t utime, bool absolute, bool realtime, uint64_t *end)
{
    int64_t ts[2];
    if (copy_from_user(p, ts, utime, sizeof(ts))) return -C3_EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -C3_EINVAL;
    uint64_t s = (uint64_t)ts[0] < 1ull << 40 ? (uint64_t)ts[0] : 1ull << 40;   /* keeps the sum in range */
    uint64_t us = s * 1000000 + (uint64_t)(ts[1] + 999) / 1000;
    uint64_t now = platform_time_us();
    if (!absolute) us += now;
    else if (realtime) {
        uint64_t clock = proc_clock_us(0);                                      /* CLOCK_REALTIME */
        us = us > clock ? now + (us - clock) : now;
    }
    *end = us ? us : 1;
    return 0;
}

static long sys_futex(struct proc *p, const uint64_t *a)
{
    uint64_t uaddr = a[0];
    int cmd = (int)a[1] & ~(FUTEX_PRIVATE | FUTEX_CLOCK_REALTIME);
    bool realtime = (a[1] & FUTEX_CLOCK_REALTIME) != 0, private = (a[1] & FUTEX_PRIVATE) != 0;
    uint32_t value = (uint32_t)a[2], bitset = ~0u;
    int count = a[2] > INT32_MAX ? INT32_MAX : (int)a[2];
    if (uaddr & 3) return -C3_EINVAL;
    if (uaddr < USER_BASE || uaddr >= USER_TOP) return -C3_EFAULT;
    if (realtime && cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET) return -C3_ENOSYS;

    switch (cmd) {
    case FUTEX_WAIT_BITSET:
    case FUTEX_WAKE_BITSET:
        bitset = (uint32_t)a[5];
        if (!bitset) return -C3_EINVAL;
        if (cmd == FUTEX_WAKE_BITSET) return futex_wake(p, uaddr, count, bitset, private);
        /* fall through */
    case FUTEX_WAIT: {
        uint64_t end = 0;
        if (a[3]) {
            long r = deadline(p, a[3], cmd == FUTEX_WAIT_BITSET, realtime, &end);
            if (r) return r;
        }
        return futex_wait(p, uaddr, value, bitset, private, end);
    }
    case FUTEX_WAKE:
        return futex_wake(p, uaddr, count, bitset, private);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        uint32_t expect = (uint32_t)a[5];
        return futex_requeue(p, uaddr, (int)a[2], (int)a[3], a[4], private,
                             cmd == FUTEX_CMP_REQUEUE ? &expect : NULL);
    }
    default:
        return -C3_ENOSYS;
    }
}
SYSCALL(SYS_futex, PERM_NONE, sys_futex);
