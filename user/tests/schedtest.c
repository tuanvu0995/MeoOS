/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): the scheduling calls, as a web engine and glibc use them.
 *
 *   schedtest      all checks, one line each, then "schedtest: all passed" */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "c3os_syscall.h"

#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define THREAD_FLAGS  (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x100000 | 0x200000)
#define STACK_BYTES   8192
enum { EPERM_ = 1, ESRCH_ = 3, E2BIG_ = 7, EINVAL_ = 22, EOPNOTSUPP_ = 95 };
enum { OTHER, FIFO, RR, BATCH, IDLE = 5 };
#define RESET_POLICY  0x40000000

struct attr { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t priority; uint64_t runtime, deadline, period;
              uint32_t util_min, util_max; };

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static long set_attr(long tid, struct attr a) { return SC3(SYS_sched_setattr, tid, &a, 0); }
static struct attr get_attr(long tid)
{
    struct attr a = { 0 };
    if (SC4(SYS_sched_getattr, tid, &a, sizeof(a), 0)) a.policy = ~0u;
    return a;
}

/* a thread that waits to be looked at */
static volatile int tid, go;
static volatile long seen_policy, seen_nice;
static void thread(void)
{
    while (!go) SC0(SYS_sched_yield);
    seen_policy = SC1(SYS_sched_getscheduler, 0);
    seen_nice = 20 - SC2(SYS_getpriority, 0, 0);
}

static long clone_thread(void (*fn)(void), char *stack_top)
{
    return test_clone(THREAD_FLAGS, stack_top, &tid, &tid, (void *)fn, NULL);
}

static void attributes(void)
{
    struct attr wanted = { .size = 56, .policy = OTHER, .flags = 0x01 | 0x20, .nice = 5, .util_min = 1024 };
    check("a clamped request is refused with EOPNOTSUPP", set_attr(0, wanted) == -EOPNOTSUPP_);
    wanted.flags = 0x01;
    check("the same without the clamp is taken", set_attr(0, wanted) == 0);
    struct attr got = get_attr(0);
    check("and reported back", got.size == 56 && got.policy == OTHER && got.nice == 5 && got.flags == 0x01);
    wanted.flags = 0x100;
    check("an unknown flag is EINVAL", set_attr(0, wanted) == -EINVAL_);
    wanted.flags = 0;
    wanted.policy = FIFO;
    wanted.priority = 1;
    check("real time is EPERM", set_attr(0, wanted) == -EPERM_);
    wanted.policy = 4;
    check("an unknown policy is EINVAL", set_attr(0, wanted) == -EINVAL_);
    wanted = (struct attr){ .size = 20 };
    long r = SC3(SYS_sched_setattr, 0, &wanted, 0);
    check("a size too small is E2BIG and says the size", r == -E2BIG_ && wanted.size == 56);
    wanted = (struct attr){ .size = 48, .policy = IDLE, .nice = 100 };
    check("the first size of the structure, nice kept in range",
          set_attr(0, wanted) == 0 && get_attr(0).policy == IDLE && get_attr(0).nice == 19);
}

static void older_calls(void)
{
    int priority = 0;
    check("sched_setscheduler(SCHED_BATCH)", SC3(SYS_sched_setscheduler, 0, BATCH, &priority) == 0 &&
          SC1(SYS_sched_getscheduler, 0) == BATCH);
    check("real time is refused there too", SC3(SYS_sched_setscheduler, 0, RR, &priority) == -EPERM_);
    priority = 3;
    check("a priority without real time is EINVAL", SC2(SYS_sched_setparam, 0, &priority) == -EINVAL_);
    check("sched_getparam gives 0", SC2(SYS_sched_getparam, 0, &priority) == 0 && priority == 0);
    check("priority ranges", SC1(SYS_sched_get_priority_max, FIFO) == 99 && SC1(SYS_sched_get_priority_min, RR) == 1 &&
          SC1(SYS_sched_get_priority_max, OTHER) == 0 && SC1(SYS_sched_get_priority_max, 4) == -EINVAL_);
    check("setpriority and getpriority", SC3(SYS_setpriority, 0, 0, -5) == 0 && SC2(SYS_getpriority, 0, 0) == 25);

    uint64_t all = 0, mask = 1, got = 0, none = 1ull << 63;
    check("affinity starts as every core", SC3(SYS_sched_getaffinity, 0, 8, &all) == 8 && all);
    check("one core is taken and reported",
          SC3(SYS_sched_setaffinity, 0, 8, &mask) == 0 && SC3(SYS_sched_getaffinity, 0, 8, &got) == 8 && got == 1);
    check("a mask without an online core is EINVAL", SC3(SYS_sched_setaffinity, 0, 8, &none) == -EINVAL_);
    SC3(SYS_sched_setaffinity, 0, 8, &all);
}

static void threads(void)
{
    static char stack[STACK_BYTES], second[STACK_BYTES];
    int priority = 0;
    SC3(SYS_setpriority, 0, 0, 3);
    SC3(SYS_sched_setscheduler, 0, BATCH, &priority);
    go = 0;
    if (clone_thread(thread, stack + STACK_BYTES) <= 0) { check("a thread", false); return; }
    long id = tid;
    check("another thread of the process can be set",
          SC3(SYS_setpriority, 0, id, 7) == 0 && SC2(SYS_getpriority, 0, id) == 13 && get_attr(id).policy == BATCH);
    go = 1;
    while (tid) SC0(SYS_sched_yield);
    check("a new thread starts with its maker's", seen_policy == BATCH && seen_nice == 7);
    /* The kernel clears the tid word before the thread is gone, as Linux does: ask again for up to a second */
    const int64_t pause[2] = { 0, 10000000 };
    long found = SC1(SYS_sched_getscheduler, id);
    for (int i = 0; i < 100 && found >= 0; i++) {
        SC2(SYS_nanosleep, pause, 0);
        found = SC1(SYS_sched_getscheduler, id);
    }
    check("an ended thread is not found", found == -ESRCH_);

    SC3(SYS_sched_setscheduler, 0, BATCH | RESET_POLICY, &priority);
    SC3(SYS_setpriority, 0, 0, -4);
    go = 0;
    if (clone_thread(thread, second + STACK_BYTES) <= 0) { check("a thread", false); return; }
    go = 1;
    while (tid) SC0(SYS_sched_yield);
    check("reset on fork: it starts with the defaults", seen_policy == OTHER && seen_nice == 0);
    check("another task looks like no task", SC1(SYS_sched_getscheduler, 1) == -ESRCH_);
    check("no such thread", SC1(SYS_sched_getscheduler, 5000) == -ESRCH_);
}

int main(void)
{
    attributes();
    older_calls();
    threads();
    if (failed) printf("schedtest: %d failed\n", failed);
    else printf("schedtest: all passed\n");
    return failed != 0;
}
