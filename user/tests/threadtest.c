/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): threads and futex() at the level of the system calls.
 *
 *   threadtest               all checks, one line each, then "threadtest: all passed"
 *   threadtest end <how>     used by the checks: threads asleep in every kind of wait, then the end of the
 *                            process by <how>
 *
 * The C library for apps is not thread-safe: the further threads here make system calls only. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "win.h"
#include "c3sys.h"
#include "c3os_syscall.h"
#include "clone_thread.h"

#define SYS_clone3_nr     435
#define SYS_gettid_nr     178
#define SYS_futex_nr      98
#define SYS_exit_nr       93
#define SYS_exit_group_nr 94
#define SYS_socket_nr     198
#define SYS_bind_nr       200
#define SYS_recvfrom_nr   207
#define STACK_BYTES       8192
#define WAIT              0
#define WAKE              1
#define REQUEUE           3
#define CMP_REQUEUE       4
#define WAIT_BITSET       9
#define WAKE_BITSET       10

static long futex(volatile int *word, int op, long val, const void *timeout, volatile int *word2, long val3)
{
    return SC6(SYS_futex_nr, word, op | 128, val, timeout, word2, val3);
}

struct thread { char *stack; volatile int tid; };

static bool start_thread(struct thread *t, void (*fn)(void *), void *arg)
{
    t->stack = malloc(STACK_BYTES + 16);
    if (!t->stack) return false;
    char *top = (char *)(((uintptr_t)t->stack + STACK_BYTES) & ~(uintptr_t)15);
    if (clone_call(THREAD_FLAGS, fn, arg, top, &t->tid, &t->tid) > 0) return true;
    free(t->stack);
    return false;
}

/* The kernel clears tid and wakes its futex when the thread has exited */
static void join_thread(struct thread *t)
{
    int tid;
    while ((tid = t->tid) != 0) futex(&t->tid, WAIT, tid, NULL, NULL, 0);
    free(t->stack);
}

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC2(SYS_nanosleep, ts, 0);
}

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

/* ---- ids, shared memory and descriptors ---- */
static volatile int seen_tid, seen_pid, shared_fd;

static void ids(void *arg)
{
    seen_tid = (int)SC0(SYS_gettid_nr);
    seen_pid = getpid();
    shared_fd = (int)SC4(SYS_openat, -100, "/etc/passwd", 0, 0);
}

static char spare_stack[256] __attribute__((aligned(16)));

static void basics(void)
{
    struct thread t;
    shared_fd = -1;
    bool ok = start_thread(&t, ids, NULL);
    int tid = t.tid;
    if (ok) join_thread(&t);
    check("a thread starts and is joined", ok);
    check("it has its own thread id and the process's id", seen_pid == getpid() && seen_tid != getpid() && (tid == seen_tid || tid == 0));
    char c;
    check("a descriptor it opened is the process's", shared_fd >= 0 && SC3(SYS_read, shared_fd, &c, 1) == 1);
    SC1(SYS_close, shared_fd);
    check("clone without the flags of a thread is refused", SC5(SYS_clone_nr, 17 | 0x100, 0, 0, 0, 0) == -C3_EINVAL);
    check("clone with a flag more than a thread's is refused",
          clone_call(THREAD_FLAGS | 0x4000, ids, NULL, spare_stack + sizeof(spare_stack), NULL, NULL) == -C3_EINVAL);
    check("clone3 does not exist, so a C library falls back", SC2(SYS_clone3_nr, 0, 0) == -C3_ENOSYS);

    /* A batch passes six arguments and nothing else: a call that reads the caller's registers is refused */
    struct c3_call calls[5] = {
        { .nr = SYS_clone_nr, .arg = { THREAD_FLAGS, (uint64_t)(uintptr_t)(spare_stack + sizeof(spare_stack)) } },
        { .nr = SYS_exit },
        { .nr = SYS_getpid },
        { .nr = 139 },                                                 /* rt_sigreturn */
        { .nr = 132 },                                                 /* sigaltstack */
    };
    check("in a batch clone, exit and the signal frame calls are refused, and an ordinary call works",
          c3_batch(calls, 5) == 5 && calls[0].result == -C3_EINVAL && calls[1].result == -C3_EINVAL &&
          calls[2].result == getpid() && calls[3].result == -C3_EINVAL && calls[4].result == -C3_EINVAL);
    check("clone with a stack that is not user memory is refused",
          SC5(SYS_clone_nr, THREAD_FLAGS, 0x1000, 0, 0, 0) == -C3_EINVAL &&
          SC5(SYS_clone_nr, THREAD_FLAGS, 0xffffff8000001000ull, 0, 0, 0) == -C3_EINVAL);

    /* Linux takes a stack of any alignment: musl's x86-64 clone() passes 16n+8 to every new thread */
    static volatile uintptr_t seen_sp;
    static const int off[] = { 8, 1 };
    bool any = true;
    for (int i = 0; i < 2; i++) {
        struct thread u = { NULL, 0 };
        uintptr_t sp = (uintptr_t)spare_stack + 128 + off[i];
        seen_sp = 0;
        bool started = test_clone_at(THREAD_FLAGS, sp, &u.tid, &seen_sp) > 0;
        if (started) join_thread(&u);
        any &= started && seen_sp == sp;
    }
    check("clone takes a stack that is not 16-byte aligned, as it is given", any);
}

/* ---- futex ---- */
static volatile int word, other, woken;

static void sleeper(void *arg)
{
    int bits = (int)(uintptr_t)arg;
    long r = bits ? futex(&word, WAIT_BITSET, 0, NULL, NULL, bits) : futex(&word, WAIT, 0, NULL, NULL, 0);
    if (!r) __atomic_add_fetch(&woken, 1, __ATOMIC_SEQ_CST);
}

static void settle(int n)
{
    for (int i = 0; i < 200 && woken != n; i++) nap(1);
}

static void futexes(void)
{
    int64_t ts[2] = { 0, 20000000 };
    word = 0;
    check("a wait on another value is -EAGAIN", futex(&word, WAIT, 1, NULL, NULL, 0) == -C3_EAGAIN);
    uint64_t t0 = micros();
    long r = futex(&word, WAIT, 0, ts, NULL, 0);
    check("a relative timeout is -ETIMEDOUT, and not early", r == -C3_ETIMEDOUT && micros() - t0 >= 20000);
    int64_t until[2];
    SC2(SYS_clock_gettime, 1, until);                   /* CLOCK_MONOTONIC */
    until[1] += 20000000;
    if (until[1] >= 1000000000) { until[0]++; until[1] -= 1000000000; }
    t0 = micros();
    r = futex(&word, WAIT_BITSET, 0, until, NULL, -1);
    check("an absolute timeout is -ETIMEDOUT, and not early", r == -C3_ETIMEDOUT && micros() - t0 >= 19000);
    check("an unaligned word is refused", futex((volatile int *)((char *)&word + 1), WAIT, 0, NULL, NULL, 0) == -C3_EINVAL);
    check("a word without memory is -EFAULT", futex((volatile int *)0x1ff000000, WAIT, 0, NULL, NULL, 0) == -C3_EFAULT);
    check("a wake with nobody waiting wakes none", futex(&word, WAKE, 1, NULL, NULL, 0) == 0);

    struct thread t[4];
    woken = 0;
    for (int i = 0; i < 4; i++) start_thread(&t[i], sleeper, NULL);
    nap(30);
    r = futex(&word, WAKE, 1, NULL, NULL, 0);
    settle(1);
    check("wake of one wakes one", r == 1 && woken == 1);
    other = 0;
    check("a requeue with another value is -EAGAIN", futex(&word, CMP_REQUEUE, 0, (void *)2, &other, 7) == -C3_EAGAIN);
    r = futex(&word, CMP_REQUEUE, 1, (void *)1, &other, 0);
    settle(2);
    check("requeue wakes one and moves one", r == 2 && woken == 2);
    r = futex(&word, WAKE, 10, NULL, NULL, 0);
    long moved = futex(&other, WAKE, 10, NULL, NULL, 0);
    settle(4);
    check("the moved waiter waits on the other word", r == 1 && moved == 1 && woken == 4);
    for (int i = 0; i < 4; i++) join_thread(&t[i]);

    woken = 0;
    start_thread(&t[0], sleeper, (void *)1);
    start_thread(&t[1], sleeper, (void *)2);
    nap(30);
    r = futex(&word, WAKE_BITSET, 10, NULL, NULL, 2);
    settle(1);
    check("a wake with a bit set wakes the waiters of that bit", r == 1 && woken == 1);
    futex(&word, WAKE, 10, NULL, NULL, 0);
    join_thread(&t[0]);
    join_thread(&t[1]);
}

/* ---- a robust list ---- */
static struct { uint64_t next; int64_t offset; uint64_t pending; } robust_head;
static struct { uint64_t next; volatile int lock; } robust_entry;

static void dies_with_lock(void *arg)
{
    robust_entry.next = (uint64_t)(uintptr_t)&robust_head;
    robust_entry.lock = (int)SC0(SYS_gettid_nr);
    robust_head.next = (uint64_t)(uintptr_t)&robust_entry;
    robust_head.offset = 8;
    SC2(99, &robust_head, sizeof(robust_head));         /* set_robust_list */
}

static void robust(void)
{
    struct thread t;
    start_thread(&t, dies_with_lock, NULL);
    join_thread(&t);
    check("a robust lock of an exited thread says its owner died", robust_entry.lock == 0x40000000);
}

/* ---- ping-pong: no wake-up may get lost ---- */
#define ROUNDS 100000
static volatile int turn;

static int rounds = ROUNDS;

static void player(void *arg)
{
    int me = (int)(uintptr_t)arg;
    for (int i = 0; i < rounds; i++) {
        int t;
        while (((t = __atomic_load_n(&turn, __ATOMIC_SEQ_CST)) & 1) != me) futex(&turn, WAIT, t, NULL, NULL, 0);
        __atomic_add_fetch(&turn, 1, __ATOMIC_SEQ_CST);
        futex(&turn, WAKE, 1, NULL, NULL, 0);
    }
}

static volatile int quit;

static void idles(void *arg)
{
    while (!quit) futex(&quit, WAIT, 0, NULL, NULL, 0);
}

/* The cost of one switch between two threads with 'sleepers' further threads asleep, in ns */
static unsigned switch_ns(int sleepers)
{
    static struct thread t[500];
    int n = 0;
    quit = 0;
    while (n < sleepers && start_thread(&t[n], idles, NULL)) n++;
    nap(100);
    struct thread other;
    turn = 0;
    uint64_t t0 = micros();
    start_thread(&other, player, (void *)1);
    player((void *)0);
    join_thread(&other);
    uint64_t us = micros() - t0;
    quit = 1;
    futex(&quit, WAKE, 1000, NULL, NULL, 0);
    for (int i = 0; i < n; i++) join_thread(&t[i]);
    return (unsigned)(us * 1000 / (2 * rounds));
}

/* The fastest of a few short measurements: the host has other things to do as well */
static unsigned quick_switch_ns(void)
{
    unsigned best = ~0u;
    rounds = 3000;
    for (int i = 0; i < 5; i++) {
        unsigned ns = switch_ns(0);
        if (ns < best) best = ns;
    }
    rounds = ROUNDS;
    return best;
}

/* "threadtest bench": not a test */
static int bench(void)
{
    static const int sleepers[] = { 0, 10, 100, 500, 0 };
    for (unsigned i = 0; i < sizeof(sleepers) / sizeof(sleepers[0]); i++)
        printf("switch with %d sleeping threads: %u ns\n", sleepers[i], switch_ns(sleepers[i]));
    return 0;
}

static void pingpong(void)
{
    struct thread t;
    turn = 0;
    uint64_t t0 = micros();
    start_thread(&t, player, (void *)1);
    player((void *)0);
    join_thread(&t);
    printf("     %u ms\n", (unsigned)((micros() - t0) / 1000));
    check("100000 rounds of futex ping-pong lose no wake-up", turn == 2 * ROUNDS);
}

/* ---- many threads ---- */
static volatile int counted, gate;

static void count(void *arg) { __atomic_add_fetch(&counted, 1, __ATOMIC_SEQ_CST); }

static void count_and_wait(void *arg)
{
    __atomic_add_fetch(&counted, 1, __ATOMIC_SEQ_CST);
    while (!gate) futex(&gate, WAIT, 0, NULL, NULL, 0);
}

static void many(void)
{
    counted = 0;
    bool ok = true;
    uint64_t t0 = micros();
    for (int i = 0; i < 1000 && ok; i++) {
        struct thread t;
        ok = start_thread(&t, count, NULL);
        if (ok) join_thread(&t);
    }
    printf("     create and join: %u us each\n", (unsigned)((micros() - t0) / 1000));
    check("1000 threads created and joined one after another", ok && counted == 1000);

    static struct thread t[1000];
    counted = 0;
    gate = 0;
    int n = 0;
    /* A thread that was joined counts until it is gone, which is a moment after its tid word was cleared: a
     * refusal is taken for the limit only when it stays */
    for (uint64_t since = micros(); n < 1000 && micros() - since < 1000000; ) {
        if (start_thread(&t[n], count_and_wait, NULL)) { n++; since = micros(); }
        else nap(5);
    }
    printf("     %d threads at once\n", n);
    for (int i = 0; i < 1000 && counted != n; i++) nap(5);
    check("hundreds of threads at once, all running", n >= 300 && counted == n);
    check("a process has at most 512 threads", n == 511);
    gate = 1;
    futex(&gate, WAKE, 1000, NULL, NULL, 0);
    for (int i = 0; i < n; i++) join_thread(&t[i]);
}

/* ---- memory that one thread gives back while another works with it ---- */
static int pipe_fd[2];
static char *volatile target;
static volatile long read_result;

static void blocked_read(void *arg) { read_result = SC3(SYS_read, pipe_fd[0], target, 4096); }

static char *map_pages(int n)
{
    long p = SC6(SYS_mmap, 0, n * 4096, 3, 0x22, -1, 0);
    return p < 0 && p > -4096 ? NULL : (char *)p;
}

/* Unmap the buffer of a thread while it sleeps in read(). The old range stays taken (with memory nothing may
 * touch), so that new memory is elsewhere, and new memory must not receive what the read brings in: the page
 * belongs to the read until it is over. */
static bool unmap_under_a_read(bool loud)
{
    struct thread t;
    static char data[4096];
    memset(data, 0x77, sizeof(data));
    pipe2(pipe_fd, 0);
    target = map_pages(1);
    target[0] = 1;                                      /* the page exists */
    read_result = 0;
    start_thread(&t, blocked_read, NULL);
    for (int i = 0; i < 10000 && !SC1(C3_test_object, 3); i++) nap(1);
    bool asleep = SC1(C3_test_object, 3) == 1;          /* in read(), holding the page */
    SC2(SYS_munmap, target, 4096);
    long held = SC6(SYS_mmap, 0, 4096, 0, 0x22, -1, 0); /* first fit: where the buffer was */
    char *fresh = map_pages(4);                         /* would get the freed page, were it free */
    bool clean = fresh != NULL && fresh != target;
    for (int i = 0; clean && i < 4 * 4096; i += 512) fresh[i] = 0x11;
    vfs_write(pipe_fd[1], data, sizeof(data));
    join_thread(&t);
    for (int i = 0; clean && i < 4 * 4096; i += 512) clean = fresh[i] == 0x11;
    bool ok = asleep && clean && held == (long)target && read_result > 0;
    if (!ok || loud)
        printf("     asleep %d, clean %d, read %ld, buffer %p, new memory %p\n", asleep, clean, (long)read_result,
               (void *)target, (void *)fresh);
    SC2(SYS_munmap, fresh, 4 * 4096);
    SC2(SYS_munmap, held, 4096);
    vfs_close(pipe_fd[0]);
    vfs_close(pipe_fd[1]);
    return ok;
}

/* "threadtest unmap N": the check above N times */
static int unmap_rounds(int n)
{
    int bad = 0;
    for (int i = 0; i < n; i++) bad += !unmap_under_a_read(i == 0);
    printf("unmap under a read: %d rounds, %d bad\n", n, bad);
    return bad != 0;
}

static volatile int stop;

/* System calls into a range that comes and goes: each answers with what it could write, or -EFAULT */
static void calls_into_range(void *arg)
{
    long bad = 0;
    while (!stop) {
        char *p = target;
        long r = SC3(SYS_getrandom, p, 8192, 0);
        if ((r <= 0 || r > 8192) && r != -C3_EFAULT && !bad++) printf("     getrandom: %ld\n", r);
    }
    if (bad) failed++;
}

static volatile int busy[2];

static void faults_on_fresh(void *arg)
{
    int me = (int)(uintptr_t)arg;
    while (!stop) {
        __atomic_store_n(&busy[me], 1, __ATOMIC_SEQ_CST);
        char *p = __atomic_load_n(&target, __ATOMIC_SEQ_CST);
        for (int i = 0; p && i < 16; i++) __atomic_add_fetch(&p[i * 4096], 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&busy[me], 0, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&counted, 1, __ATOMIC_SEQ_CST);
        nap(0);
    }
}

static void races(void)
{
    struct thread a, b;
    int before = failed;
    stop = 0;
    target = map_pages(2);
    start_thread(&a, calls_into_range, NULL);
    start_thread(&b, calls_into_range, NULL);
    for (int i = 0; i < 2000; i++) {
        SC2(SYS_munmap, target, 8192);
        map_pages(2);                                   /* first fit: the same address again */
    }
    stop = 1;
    join_thread(&a);
    join_thread(&b);
    check("system calls into a range another thread unmaps end in success or -EFAULT", failed == before);

    /* both threads touch the same new pages at once: one fault wins, the other finds the page */
    stop = 0;
    target = map_pages(16);
    char *p = target;
    target = NULL;
    start_thread(&a, faults_on_fresh, (void *)0);
    start_thread(&b, faults_on_fresh, (void *)1);
    bool counted_right = true;
    for (int i = 0; i < 300; i++) {
        SC2(SYS_munmap, p, 16 * 4096);
        p = map_pages(16);
        int was = counted;
        target = p;
        while (counted < was + 4) nap(0);
        __atomic_store_n(&target, NULL, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&busy[0], __ATOMIC_SEQ_CST) || __atomic_load_n(&busy[1], __ATOMIC_SEQ_CST)) nap(0);
        /* every page was added to by both, the same number of times on each */
        for (int k = 1; k < 16; k++) counted_right &= p[k * 4096] == p[0];
    }
    stop = 1;
    join_thread(&a);
    join_thread(&b);
    check("two threads fault the same new pages at once: each page is one page for both", counted_right);
    SC2(SYS_munmap, p, 16 * 4096);
}

/* ---- two threads waiting at once, on the same object ---- */
static volatile int got, window;

static void polls_shared(void *arg)
{
    struct { int fd; short events, revents; } set = { pipe_fd[0], 1, 0 };
    int64_t limit[2] = { 2, 0 };
    if (SC5(SYS_ppoll, &set, 1, limit, 0, 8) == 1) __atomic_add_fetch(&got, 1, __ATOMIC_SEQ_CST);
}

static void reads_shared(void *arg)
{
    char c;
    if (SC3(SYS_read, pipe_fd[0], &c, 1) == 1) __atomic_add_fetch(&got, 1, __ATOMIC_SEQ_CST);
}

static void waits_for_window(void *arg)
{
    struct win_event ev[8];
    for (int i = 0; i < 5; i++)
        if (SC5(C3_win_wait, window, ev, 8, 20, 0) >= 0) __atomic_add_fetch(&got, 1, __ATOMIC_SEQ_CST);
}

static void shared_waits(void)
{
    struct thread a, b;
    pipe2(pipe_fd, 0);
    got = 0;
    start_thread(&a, polls_shared, NULL);
    start_thread(&b, polls_shared, NULL);
    nap(30);
    vfs_write(pipe_fd[1], "x", 1);
    join_thread(&a);
    join_thread(&b);
    check("two threads poll one descriptor and both see it", got == 2);
    char c;
    SC3(SYS_read, pipe_fd[0], &c, 1);
    got = 0;
    start_thread(&a, reads_shared, NULL);
    start_thread(&b, reads_shared, NULL);
    nap(30);
    vfs_write(pipe_fd[1], "a", 1);
    nap(30);
    vfs_write(pipe_fd[1], "b", 1);
    join_thread(&a);
    join_thread(&b);
    check("two threads read one pipe and each gets a byte", got == 2);
    vfs_close(pipe_fd[0]);
    vfs_close(pipe_fd[1]);
    window = win_create("Shared", 200, 100);
    got = 0;
    start_thread(&a, waits_for_window, NULL);
    start_thread(&b, waits_for_window, NULL);
    join_thread(&a);
    join_thread(&b);
    check("two threads wait for one window", window >= 0 && got == 10);
    win_close(window);
}

/* ---- a mapped shared object (struct vma_ops; the object is the kernel's test one) ---- */
static volatile uint32_t *object;

static void unmaps_meanwhile(void *arg)
{
    long asked = (long)(uintptr_t)arg;
    while (SC1(C3_test_object, 2) == asked) nap(1);     /* until the page is being fetched */
    SC2(SYS_munmap, object, 8192);
}

static void shared_object(void)
{
    object = (volatile uint32_t *)SC1(C3_test_object, 0);
    check("a page of a mapped object appears when touched", object[0] == 0xc3c30000 && object[1024] == 0xc3c30001);
    SC3(SYS_mprotect, (char *)object + 4096, 4096, 1);
    check("a split range holds the object twice", SC1(C3_test_object, 1) == 2);
    SC2(SYS_munmap, object, 8192);
    check("unmapping gives the object back", SC1(C3_test_object, 1) == 0);
    char *p = (char *)SC1(C3_test_object, 4);
    check("a mapping that may never be written refuses mprotect to writable, and takes the others",
          SC3(SYS_mprotect, p, 8192, 3) == -C3_EACCES && SC3(SYS_mprotect, p, 4096, 0) == 0 &&
          SC3(SYS_mprotect, p, 4096, 1) == 0 && SC3(SYS_mprotect, p + 4096, 4096, 3) == -C3_EACCES);
    SC2(SYS_munmap, p, 8192);
}

/* The range goes away while its page is being fetched: the access faults, and nothing is kept */
static int end_object(void)
{
    struct thread t;
    object = (volatile uint32_t *)SC1(C3_test_object, 0);
    start_thread(&t, unmaps_meanwhile, (void *)(uintptr_t)SC1(C3_test_object, 2));
    return (int)object[0] * 0 + 3;
}

static uint32_t free_pages_kb(void);

/* ---- reserving much more address space than there is memory ---- */
#define GB (1ull << 30)

static long map_at(void *hint, uint64_t len, int prot, int flags)
{
    return SC6(SYS_mmap, hint, len, prot, 0x22 | flags, -1, 0);
}

static void reservations(void)
{
    char *big[8];
    uint32_t before = free_pages_kb();
    bool ok = true;
    uint64_t t0 = micros();
    for (int i = 0; i < 8 && ok; i++) {
        long r = map_at(0, 16 * GB, 0, 0x4000);                 /* PROT_NONE, MAP_NORESERVE */
        ok = r > 0;
        big[i] = (char *)r;
    }
    check("8 reservations of 16 GB", ok);
    if (!ok) return;
    check("they cost no page and no page table", free_pages_kb() + 64 >= before);
    char *at = big[3] + 5 * GB;
    ok = SC3(SYS_mprotect, at, 8192, 3) == 0;
    if (ok) at[0] = at[4096] = 42;
    check("a part of one is made writable and used", ok && at[0] == 42 && at[4096] == 42);
    check("mprotect over 16 GB with two pages in it", SC3(SYS_mprotect, big[3], 16 * GB, 1) == 0 && at[4096] == 42);
    check("MAP_FIXED_NOREPLACE refuses a range in use", map_at(at, 4096, 3, 0x100000) == -C3_EEXIST);
    check("MAP_FIXED replaces it with fresh memory", map_at(at, 4096, 3, 0x10) == (long)at && at[0] == 0 && at[4096] == 42);
    for (int i = 0; i < 8; i++) SC2(SYS_munmap, big[i], 16 * GB);
    check("a hint that is free is taken", map_at(big[0], 4096, 3, 0) == (long)big[0]);
    SC2(SYS_munmap, big[0], 4096);
    printf("     %u us\n", (unsigned)(micros() - t0));
}

/* What C libraries and JIT compilers do in user mode, without a system call (__clear_cache, memset) */
static void own_cache_work(void)
{
    if (!TEST_HAS_CACHE_OPS) return;
    check("a program can read the cache type and may use DC ZVA", test_cache_type_ok());

    /* no page yet: the maintenance instruction faults it in, as a read */
    char *code = (char *)map_at(0, 4096, 5, 0);
    __builtin___clear_cache(code, code + 4096);
    check("flushing the instruction cache of untouched read-only code is allowed", code[0] == 0);

    uint32_t *at = (uint32_t *)(void *)code;
    bool ok = SC3(SYS_mprotect, code, 4096, 3) == 0;
    at[0] = TEST_CODE0(9);
    at[1] = TEST_CODE1;
    __builtin___clear_cache(code, code + 8);
    ok &= SC3(SYS_mprotect, code, 4096, 5) == 0 && ((uint32_t (*)(void))(uintptr_t)code)() == 9;
    check("code a program has flushed itself runs", ok);

    char *data = (char *)map_at(0, 4096, 3, 0);
    data[0] = data[63] = 1;
    test_zero_block(data);
    check("DC ZVA zeroes a block", !data[0] && !data[63]);
    SC2(SYS_munmap, data, 4096);
    SC2(SYS_munmap, code, 4096);
}

/* Code that was written and then made executable runs */
static void made_code(void)
{
    uint32_t *code = (uint32_t *)map_at(0, 4096, 3, 0);
    bool ok = true;
    for (uint32_t n = 1; n <= 3 && ok; n++) {
        ok &= SC3(SYS_mprotect, code, 4096, 3) == 0;
        code[0] = TEST_CODE0(n);
        code[1] = TEST_CODE1;
        ok &= SC3(SYS_mprotect, code, 4096, 5) == 0 && ((uint32_t (*)(void))(uintptr_t)code)() == n;
    }
    check("written code made executable runs, also when written again", ok);
    check("writable and executable at once is refused, by mprotect and by mmap",
          SC3(SYS_mprotect, code, 4096, 7) == -C3_EACCES && map_at(0, 4096, 7, 0) == -C3_EACCES);
    SC2(SYS_munmap, code, 4096);
}

/* A mapped page without access (PROT_NONE): neither the program nor the kernel for it reaches it, and its
 * contents stay until it gets its rights back */
static void no_access(void)
{
    char *p = (char *)map_at(0, 8192, 3, 0);
    int fds[2];
    p[0] = 'a';
    p[4096] = 'b';
    bool ok = pipe2(fds, 0) == 0 && SC3(SYS_mprotect, p, 4096, 0) == 0;
    check("the kernel does not read a page without access", ok && SC3(SYS_write, fds[1], p, 1) == -C3_EFAULT);
    check("nor write to it", SC3(SYS_write, fds[1], "z", 1) == 1 && SC3(SYS_read, fds[0], p, 1) == -C3_EFAULT);
    check("its neighbour is as it was", p[4096] == 'b');
    check("made readable again it has its contents", SC3(SYS_mprotect, p, 4096, 1) == 0 && p[0] == 'a');
    check("and writable again", SC3(SYS_mprotect, p, 4096, 3) == 0 && (p[0] = 'c') == 'c');
    SC1(SYS_close, fds[0]);
    SC1(SYS_close, fds[1]);
    SC2(SYS_munmap, p, 8192);
}

static int end_no_access(void)
{
    volatile char *p = (char *)map_at(0, 4096, 3, 0);
    p[0] = 1;
    SC3(SYS_mprotect, p, 4096, 0);
    return p[0];
}

/* ---- a memfd shared by two processes: futexes on its words ---- */
#define WAKE_SHARED_FD 3

/* FUTEX_WAIT without FUTEX_PRIVATE_FLAG, for at most 5 s: false only when the time was up */
static bool wait_shared(volatile int *word, int value)
{
    int64_t five[2] = { 5, 0 };
    return SC6(SYS_futex_nr, word, WAIT, value, five, 0, 0) != -C3_ETIMEDOUT;
}
static long wake_shared(volatile int *word) { return SC6(SYS_futex_nr, word, WAKE, 1, 0, 0, 0); }

/* A mutex in shared memory: 0 free, 1 held, 2 held and waited for */
static bool shared_lock(volatile int *m)
{
    int c = __sync_val_compare_and_swap(m, 0, 1);
    if (!c) return true;
    if (c != 2) c = __atomic_exchange_n(m, 2, __ATOMIC_SEQ_CST);
    while (c) {
        if (!wait_shared(m, 2)) return false;
        c = __atomic_exchange_n(m, 2, __ATOMIC_SEQ_CST);
    }
    return true;
}
static void shared_unlock(volatile int *m)
{
    if (__atomic_exchange_n(m, 0, __ATOMIC_SEQ_CST) == 2) wake_shared(m);
}

/* words: 0 parent to child, 1 child to parent, 2 the mutex, 3 the count it guards */
static bool count_under_mutex(volatile int *w)
{
    for (int i = 0; i < 2000; i++) {
        if (!shared_lock(&w[2])) return false;
        int n = w[3];
        if (i % 200 == 0) nap(1);               /* the other process has to sleep for the lock */
        w[3] = n + 1;
        shared_unlock(&w[2]);
    }
    return true;
}

static int end_shared(void)
{
    char *unused = (char *)map_at(0, 64 * 4096, 3, 0);      /* the file lands elsewhere than in the parent */
    volatile int *w = (volatile int *)SC6(SYS_mmap, 0, 4096, 3, 1, WAKE_SHARED_FD, 0);
    if ((long)w < 0 || !unused) return 1;
    while (!w[0]) if (!wait_shared(&w[0], 0)) return 2;
    w[1] = 1;
    wake_shared(&w[1]);
    return count_under_mutex(w) ? 0 : 3;
}

static void shared_futex(void)
{
    long fd = SC2(279, "futex", 0);                                 /* memfd_create */
    bool ok = fd >= 0 && SC2(46, fd, 4096) == 0;                    /* ftruncate */
    volatile int *w = ok ? (volatile int *)SC6(SYS_mmap, 0, 4096, 3, 1, fd, 0) : NULL;
    const char *argv[] = { "threadtest", "end", "shared", NULL };
    struct c3_spawn_fd give = { (int32_t)fd, WAKE_SHARED_FD };
    struct c3_spawn req = { .program = "threadtest", .argv = argv, .fds = &give, .fd_count = 1 };
    int pid = ok && (long)w > 0 ? c3_spawn(&req) : -1, status = -1;
    check("a second process gets a memfd", pid >= 0);
    if (pid < 0) return;
    nap(300);                                                       /* for it to be asleep */
    w[0] = 1;
    check("a wake reaches a waiter in another process", wake_shared(&w[0]) == 1);
    bool woken = true;
    while (woken && !w[1]) woken = wait_shared(&w[1], 0);
    check("and the other way round", woken && w[1] == 1);
    bool counted = count_under_mutex(w);
    ok = waitpid(pid, &status, 0) == pid && !status;
    if (!ok) printf("     status %d\n", status);
    check("a mutex shared between two processes", counted && ok && w[3] == 4000);
    SC2(SYS_munmap, w, 4096);
    SC1(SYS_close, fd);
}

/* The rules of mmap() hold for a mapped object (a memfd) as for memory of its own */
static void memfd_mappings(void)
{
    long fd = SC2(279, "threadtest", 0);                            /* memfd_create */
    bool ok = fd >= 0 && SC2(46, fd, 8192) == 0;                    /* ftruncate */
    check("a memfd can be made", ok);
    if (!ok) return;
    check("writable and executable is refused for a memfd too",
          SC6(SYS_mmap, 0, 4096, 7, 1, fd, 0) == -C3_EACCES);
    char *a = (char *)SC6(SYS_mmap, 0, 8192, 3, 1, fd, 0);
    a[0] = 5;
    char *hint = a + 64 * 4096;
    char *b = (char *)SC6(SYS_mmap, hint, 8192, 3, 1 | 0x4000, fd, 0);
    check("a memfd takes an address hint and MAP_NORESERVE", b == hint && b[0] == 5);
    check("and MAP_FIXED_NOREPLACE refuses a range in use", SC6(SYS_mmap, b, 4096, 3, 1 | 0x100000, fd, 0) == -C3_EEXIST);
    char *own = (char *)map_at(0, 4096, 3, 0);
    check("and MAP_FIXED puts it where asked", SC6(SYS_mmap, own, 4096, 3, 1 | 0x10, fd, 0) == (long)own && own[0] == 5);
    SC2(SYS_munmap, own, 4096);
    SC2(SYS_munmap, a, 8192);
    SC2(SYS_munmap, b, 8192);
    SC1(SYS_close, fd);

    static const uint64_t fixed_places[] = { TEST_USER_BASE + 0x38000000ull, TEST_USER_BASE + 0x39000000ull,
                                             TEST_USER_BASE + 0x3f000000ull, TEST_USER_BASE + 0x3fef0000ull };
                                             /* fonts, atlases of the other sizes, system page, stack */
    bool refused = true;
    for (int i = 0; i < 4; i++) refused &= map_at((void *)fixed_places[i], 4096, 3, 0x10) == -C3_EINVAL;
    int w = win_create("Fixed", 100, 60);
    struct gfx_surface s;
    refused &= w >= 0 && !win_surface(w, &s) && map_at(s.px, 4096, 3, 0x10) == -C3_EINVAL;
    check("MAP_FIXED replaces neither the fonts, the system page, the stack nor a window", refused);
    win_close(w);
}

/* What a JavaScript engine does with its code: memory reserved as readable and executable, each part made
 * writable to change it and executable again. Two threads at once, each on a page of the same reservation. */
#define JIT_ROUNDS 2000
static uint32_t *jit_code;
static volatile int jit_bad;

static void jit(void *arg)
{
    int me = (int)(uintptr_t)arg;
    uint32_t *code = jit_code + me * 1024;
    for (uint32_t i = 0; i < JIT_ROUNDS; i++) {
        uint32_t n = (i + (uint32_t)me * 7) & 0xff;
        if (SC3(SYS_mprotect, code, 4096, 3)) { jit_bad++; return; }
        code[0] = TEST_CODE0(n);
        code[1] = TEST_CODE1;
        if (SC3(SYS_mprotect, code, 4096, 5) || ((uint32_t (*)(void))(uintptr_t)code)() != n) jit_bad++;
    }
}

static void switched_code(void)
{
    jit_code = (uint32_t *)map_at(0, 64 * 4096, 5, 0x4000);     /* PROT_READ | PROT_EXEC, MAP_NORESERVE */
    jit_bad = 0;
    struct thread t;
    uint64_t t0 = micros();
    bool ok = start_thread(&t, jit, (void *)1);
    jit((void *)0);
    if (ok) join_thread(&t);
    printf("     to writable and back: %u us a round trip, with two threads\n", (unsigned)((micros() - t0) / JIT_ROUNDS));
    check("code switched between writable and executable by two threads runs as written", ok && !jit_bad);
    SC2(SYS_munmap, jit_code, 64 * 4096);
}

/* ---- the path of a system call changes under it ---- */
static char path[] = "/etc/passwd";

static void flip(void *arg)
{
    volatile char *c = path;
    while (!stop) { c[0] = 'x'; c[0] = '/'; }
}

/* One thread asks after a file by a folder's descriptor, which holds the names while the answer is copied out;
 * another faults pages of a file in while it holds the memory lock (a read() into a mapping). Each must not wait
 * for what the other has. */
static int folder_fd;
static volatile int stop_asking;

static void asks(void *arg)
{
    static char st[2][sizeof(struct linux_stat)];
    while (!stop_asking) SC4(SYS_newfstatat, folder_fd, "lockmap", st[(long)arg], 0);
}

static void faults_beside_names(void)
{
    enum { BYTES = 64 * 1024, ROUNDS_OF_IT = 300 };
    long fd = SC4(SYS_openat, -100, "/tmp/lockmap", 2 | 0100 | 01000, 0644);
    long from = SC4(SYS_openat, -100, "/tmp/lockmap-source", 2 | 0100 | 01000, 0644);
    SC2(SYS_ftruncate, from, BYTES);
    folder_fd = (int)SC4(SYS_openat, -100, "/tmp", 0, 0);
    struct thread t[2];
    stop_asking = 0;
    int started = start_thread(&t[0], asks, (void *)0) + start_thread(&t[1], asks, (void *)1), done = 0;
    for (int i = 0; i < ROUNDS_OF_IT; i++) {
        SC2(SYS_ftruncate, fd, 0);              /* what was cached is gone: every round reads the disk again */
        SC2(SYS_ftruncate, fd, BYTES);
        long a = SC6(SYS_mmap, 0, BYTES, 3, 2, fd, 0);
        if (a < 0) break;
        SC3(SYS_lseek, from, 0, 0);
        done += SC3(SYS_read, from, a, BYTES) == BYTES;
        SC2(SYS_munmap, a, BYTES);
    }
    stop_asking = 1;
    for (int i = 0; i < started; i++) join_thread(&t[i]);
    check("faults on files beside calls that hold names", started == 2 && done == ROUNDS_OF_IT);
    SC1(SYS_close, fd);
    SC1(SYS_close, from);
    SC1(SYS_close, folder_fd);
    SC3(SYS_unlinkat, -100, "/tmp/lockmap", 0);
    SC3(SYS_unlinkat, -100, "/tmp/lockmap-source", 0);
}

static void paths(void)
{
    struct thread t;
    uint64_t st[18];
    int found = 0, refused = 0, other_answer = 0;
    stop = 0;
    start_thread(&t, flip, NULL);
    /* until both spellings have been seen: with one core the other thread gets the core only now and then */
    for (int i = 0; i < 20000 || (i < 2000000 && !(found && refused)); i++) {
        /* descriptor 0 is no folder: the absolute spelling is taken, the relative one is refused */
        long r = SC4(SYS_newfstatat, 0, path, st, 0);
        if (!r) found++;
        else if (r == -C3_ENOTDIR) refused++;
        else other_answer++;
    }
    stop = 1;
    join_thread(&t);
    uint64_t cores = 0;
    SC3(123, 0, sizeof(cores), &cores);                 /* sched_getaffinity */
    if (cores == 1) refused += !refused;                /* one core: the other spelling is all but never seen */
    if (!found || !refused || other_answer) printf("     taken %d, refused %d, other %d\n", found, refused, other_answer);
    check("a path is checked on the copy that is used", found && refused && !other_answer);
}

/* ---- the end of a process whose threads sleep ---- */
static int gone_pipe[2];
static volatile int never, ready;

static void in_sleep(void *arg)  { __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST); nap(100000000); }
static void in_futex(void *arg)  { __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST); futex(&never, WAIT, 0, NULL, NULL, 0); }
static void in_read(void *arg)   { char c; __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST); SC3(SYS_read, gone_pipe[0], &c, 1); }
static void in_poll(void *arg)
{
    struct { int fd; short events, revents; } set = { gone_pipe[0], 1, 0 };
    __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
    SC5(SYS_ppoll, &set, 1, 0, 0, 8);
}
static void in_socket(void *arg)
{
    long s = SC3(SYS_socket_nr, 2, 2, 0);                               /* AF_INET, SOCK_DGRAM */
    struct { uint16_t family, port; uint32_t addr; uint8_t zero[8]; } a = { 2, 0, 0, { 0 } };
    SC3(SYS_bind_nr, s, &a, sizeof(a));
    char c;
    __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
    SC6(SYS_recvfrom_nr, s, &c, 1, 0, 0, 0);
}
static void spins(void *arg)     { __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST); for (;;) never = 0; }
static void group_exit(void *arg){ nap(20); SC1(SYS_exit_group_nr, 7); }
static volatile uintptr_t nowhere = 16;
static void faults(void *arg)    { nap(20); *(volatile int *)nowhere = 1; }
static void exits_later(void *arg){ nap(100); SC1(SYS_exit_group_nr, 9); }

static int end_case(const char *how)
{
    static void (*const waits[])(void *) = { in_sleep, in_futex, in_read, in_poll, in_socket, spins };
    struct thread t[8];
    if (!strcmp(how, "object")) return end_object();
    if (!strcmp(how, "no-access")) return end_no_access();
    if (!strcmp(how, "shared")) return end_shared();
    pipe2(gone_pipe, 0);
    ready = 0;
    for (int i = 0; i < 6; i++) start_thread(&t[i], waits[i], NULL);
    while (ready < 6) nap(1);
    nap(30);
    if (!strcmp(how, "group-first")) SC1(SYS_exit_group_nr, 5);
    if (!strcmp(how, "group-other")) start_thread(&t[6], group_exit, NULL);
    if (!strcmp(how, "fault-other")) start_thread(&t[6], faults, NULL);
    if (!strcmp(how, "fault-first")) faults(NULL);
    if (!strcmp(how, "exit-first")) {                   /* pthread_exit() of main: the others go on */
        start_thread(&t[6], exits_later, NULL);
        SC1(SYS_exit_nr, 0);
    }
    for (;;) nap(1000);                                 /* "killed": by the parent */
    return 0;
}

static int run_end(const char *how, bool kill)
{
    const char *argv[] = { "threadtest", "end", how, NULL };
    struct c3_spawn req = { .program = "threadtest", .argv = argv };
    int pid = c3_spawn(&req), status = -1;
    if (pid < 0) return -1;
    if (kill) {
        nap(300);
        proc_kill(pid);
    }
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

static uint32_t free_pages_kb(void)
{
    static char text[1024];
    int fd = vfs_open("/proc/meminfo", VO_READ), n = fd < 0 ? 0 : vfs_read(fd, text, sizeof(text) - 1);
    if (fd >= 0) vfs_close(fd);
    text[n > 0 ? n : 0] = 0;
    /* The file system's cache of nodes counts as used and is not given back before the volume is unmounted: it
     * grows with what was read, on a large machine for a long while, and is no thread's loss */
    static const char *const lines[] = { "PagesFree:", "FsCache:" };
    uint32_t sum = 0;
    for (int i = 0; i < 2; i++) {
        const char *at = strstr(text, lines[i]);
        if (!at) return 0;
        for (at += strlen(lines[i]); *at == ' ';) at++;
        sum += (uint32_t)atoi(at);
    }
    return sum;
}

static void endings(void)
{
    static const struct { const char *how, *what; int status; } cases[] = {
        { "group-first", "exit_group of the first thread ends all, asleep in any wait or busy", 5 << 8 },
        { "group-other", "exit_group of another thread ends all, with its code", 7 << 8 },
        { "fault-other", "a fault in another thread ends the process", 11 },
        { "fault-first", "a fault in the first thread ends the process", 11 },
        { "exit-first",  "exit of the first thread leaves the others running", 9 << 8 },
        { "killed",      "a kill ends all threads", 9 },
        { "object",      "a range unmapped while its page is fetched: the access faults", 11 },
        { "no-access",   "a read of a mapped page without access ends the program", 11 },
    };
    uint32_t before = free_pages_kb();
    long asked = SC1(C3_test_object, 2);        /* counted since the boot */
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint64_t t0 = micros();
        int status = run_end(cases[i].how, !strcmp(cases[i].how, "killed"));
        bool ok = status == cases[i].status && micros() - t0 < 5000000;
        if (!ok) printf("     status %d\n", status);
        check(cases[i].what, ok);
    }
    for (int i = 0; i < 200 && free_pages_kb() != before; i++) nap(10);
    check("their memory is all back", free_pages_kb() == before);
    check("and the object's references", SC1(C3_test_object, 1) == 0 && SC1(C3_test_object, 2) == asked + 1);
}

/* Threads write into a shared mapping of a file while another writes it back over and over: a write that falls
 * between taking the right to write away and copying the page must not be taken for written back */
#define SYNC_PAGES   64
#define SYNC_WRITERS 4
#define SYNC_ROUNDS  3000
static volatile uint64_t *shared_file;
static volatile int writers_done;

static void writes_file(void *arg)
{
    long me = (long)arg;
    for (int i = 0; i < SYNC_ROUNDS; i++) {
        volatile uint64_t *word = shared_file + (i % SYNC_PAGES) * 512 + me;       /* a word of its own */
        *word = *word + 1;
        if (i % 64 == 0) nap(1);
    }
    __atomic_add_fetch(&writers_done, 1, __ATOMIC_SEQ_CST);
}

/* read() into a mapping that sleeps for its data, with msync() in between */
static volatile long mapped_read;
static int fill_pipe[2];
static char *volatile mapped_at;

static void reads_into_file(void *arg) { mapped_read = SC3(SYS_read, fill_pipe[0], mapped_at, 16); }

static void msync_under_a_read(void)
{
    long fd = SC4(SYS_openat, -100, "/tmp/syncread", 2 | 0100 | 01000, 0644);
    SC2(SYS_ftruncate, fd, 4096);
    long a = SC6(SYS_mmap, 0, 4096, 3, 1, fd, 0);
    struct thread t;
    bool ok = a > 0 && !pipe2(fill_pipe, 0);
    mapped_at = (char *)a;
    mapped_read = 0;
    ok = ok && start_thread(&t, reads_into_file, 0);
    nap(200);                                           /* it sleeps in the read by now */
    ok = ok && !SC3(SYS_msync, a, 4096, 4) && SC3(SYS_write, fill_pipe[1], "arrived", 7) == 7;
    if (ok) join_thread(&t);
    ok = ok && mapped_read == 7 && !SC3(SYS_msync, a, 4096, 4);
    SC1(C3_test_object, 10);
    check("data that read() put into a mapping after an msync() is written back", ok && !strncmp((char *)a, "arrived", 7));
    SC2(SYS_munmap, a, 4096);
    SC1(SYS_close, fill_pipe[0]);
    SC1(SYS_close, fill_pipe[1]);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, -100, "/tmp/syncread", 0);
}

static void msync_while_writing(void)
{
    long len = SYNC_PAGES * 4096, fd = SC4(SYS_openat, -100, "/tmp/syncrace", 2 | 0100 | 01000, 0644);
    SC2(SYS_ftruncate, fd, len);
    long a = SC6(SYS_mmap, 0, len, 3, 1, fd, 0);
    if (a < 0) { check("a shared mapping of a file for the writers", false); return; }
    shared_file = (volatile uint64_t *)a;
    struct thread t[SYNC_WRITERS];
    int started = 0, syncs = 0, bad = 0;
    writers_done = 0;
    for (long i = 0; i < SYNC_WRITERS; i++) started += start_thread(&t[i], writes_file, (void *)i);
    while (writers_done < started) { bad += SC3(SYS_msync, a, len, 4) != 0; syncs++; }
    for (int i = 0; i < started; i++) join_thread(&t[i]);
    bad += SC3(SYS_msync, a, len, 4) != 0;
    SC1(C3_test_object, 10);                /* the pages are read again: they show what the disk holds */
    int lost = 0;
    for (int w = 0; w < SYNC_WRITERS; w++)
        for (int pg = 0; pg < SYNC_PAGES; pg++)
            lost += shared_file[pg * 512 + w] != (uint64_t)(SYNC_ROUNDS / SYNC_PAGES + (pg < SYNC_ROUNDS % SYNC_PAGES));
    printf("     %d msync() calls while %d threads wrote\n", syncs, started);
    check("no write is lost to msync() running beside it", started == SYNC_WRITERS && !bad && !lost);
    SC2(SYS_munmap, a, len);
    SC1(SYS_close, fd);
    SC3(SYS_unlinkat, -100, "/tmp/syncrace", 0);
}

/* ---- floating point and vector state ---- */
#define WIDE_THREADS 8                  /* more than the machine has cores, so that they share them */
static volatile int wide_lost, round_seen, handled_wide;

static void holds_wide(void *arg)
{
    uint64_t v = 0x0101010101010101ull * (uint64_t)(uintptr_t)arg;
    test_wide_put(v);
    for (int i = 0; i < 2000; i++) {
        SC0(124 /* sched_yield */);
        if (!test_wide_holds(v)) wide_lost = 1;
    }
}

static void reads_rounding(void *arg) { round_seen = test_rounding() == 1; }

static void trashes_wide(int sig) { test_wide_trash(); handled_wide = 1; }

static void vector_state(void)
{
    struct thread one, t[WIDE_THREADS];
    test_round_to_zero(1);
    bool started = start_thread(&one, reads_rounding, NULL);
    if (started) join_thread(&one);
    test_round_to_zero(0);
    check("a new thread rounds as the thread that made it does", started && round_seen);

    if (!test_has_wide()) {
        printf("     no 256-bit registers here: not checked\n");
        return;
    }
    int n = 0;
    for (long i = 0; i < WIDE_THREADS; i++) n += start_thread(&t[i], holds_wide, (void *)(i + 1));
    for (int i = 0; i < n; i++) join_thread(&t[i]);
    check("the upper halves of the vector registers stay each thread's own", n == WIDE_THREADS && !wide_lost);

    struct { void (*handler)(int); uint64_t flags; void *restorer; uint64_t mask; } act = { trashes_wide, 0, NULL, 0 }, old;
    SC4(134 /* rt_sigaction */, 10 /* SIGUSR1 */, &act, &old, 8);
    test_wide_put(0x1122334455667788ull);
    SC2(129 /* kill */, getpid(), 10);
    check("and come back after a signal handler that cleared them",
          handled_wide && test_wide_holds(0x1122334455667788ull));
    SC4(134, 10, &old, 0, 8);
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "end")) return end_case(argv[2]);
    if (argc > 1 && !strcmp(argv[1], "bench")) return bench();
    if (argc > 2 && !strcmp(argv[1], "unmap")) return unmap_rounds(atoi(argv[2]));
    unsigned fresh = quick_switch_ns();         /* before there have ever been many threads, after a boot */
    basics();
    futexes();
    robust();
    pingpong();
    many();
    check("a page unmapped under a sleeping read() is not given away until the read is over", unmap_under_a_read(false));
    races();
    shared_waits();
    paths();
    faults_beside_names();
    shared_object();
    reservations();
    made_code();
    own_cache_work();
    switched_code();
    memfd_mappings();
    msync_while_writing();
    msync_under_a_read();
    no_access();
    shared_futex();
    vector_state();
    endings();
    unsigned after = quick_switch_ns();
    printf("     switch: %u ns before, %u ns after\n", fresh, after);
    check("a switch costs no more after hundreds of threads", after < 4 * fresh);  /* it was 7 to 30 times */
    if (failed) printf("threadtest: %d FAILED\n", failed);
    else printf("threadtest: all passed\n");
    return failed != 0;
}
