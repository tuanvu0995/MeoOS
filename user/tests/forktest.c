/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): fork(), clone() with SIGCHLD and nothing shared.
 *
 *   forktest                  all checks, one line each, then "forktest: all passed"
 *   forktest bomb [ms]        forks, and its children fork, until refused; some leave their children behind.
 *                             Says how many were made, and stays for ms. For tools/proc-test.py, installed as an app
 *   forktest starts [rounds]  the time of C3_spawn, vfork()+execve() and a first page touch (needs no fork())
 *   forktest cost [rounds MB] the time of fork()+exit+wait4 for a small parent and one with MB (64) written
 *
 * "restricted" and "exit" are what the checks and times start. A child of fork() has a copy of the memory: it may call
 * anything, but each check ends it with exit_group() so that nothing of the parent's state runs twice. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "c3os_syscall.h"
#include "abi.h"

#define THREAD_FLAGS  (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x100000 | 0x200000)
#define SIGCHLD_      17
#define VTIME_OMIT_   ((1 << 30) - 2)
#define CHILD_SETTID  0x01000000
#define CHILD_CLEARTID 0x00200000
enum { NR_close = 57, NR_pipe2 = 59, NR_read = 63, NR_write = 64, NR_exit_group = 94, NR_nanosleep = 101,
       NR_rt_sigaction = 134, NR_rt_sigprocmask = 135, NR_getpid = 172, NR_sysinfo = 179, NR_munmap = 215,
       NR_mmap = 222, NR_mprotect = 226, NR_memfd_create = 279, NR_ftruncate = 46, NR_clone = 220, NR_wait4 = 260,
       NR_openat = 56, NR_unlinkat = 35, NR_execve = 221, NR_fstat = 80 };
#define VFORK_FLAGS_  (0x100 | 0x4000 | SIGCHLD_)
#define PROT_RW       3
#define MAP_SHARED_   1
#define MAP_PRIVATE_  2
#define MAP_ANON_     0x20
#define SIGUSR1_      10
#define SIGUSR2_      12
#define SIG_IGN_      1
#define STACK_BYTES   8192
#define THREADS       4
#define PAGE          4096

struct action { uint64_t handler, flags, restorer, mask; };

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC2(NR_nanosleep, ts, 0);
}

static int wait_for(long pid)
{
    int status = -1;
    return SC4(NR_wait4, pid, &status, 0, 0) == pid ? status : -1;
}
#define EXITED(code) ((code) << 8)

/* clone(flags) with no stack of its own: the child goes on from here, on a copy of this stack. ctid is the
 * argument of CHILD_SETTID / CHILD_CLEARTID, which sits in a different place on each architecture. */
static long fork_with(long flags, volatile int *ctid)
{
    long a[5] = { flags, 0, 0, 0, 0 };
    a[ABI_CLONE_ARG_CTID] = (long)ctid;
    return SC5(NR_clone, a[0], a[1], a[2], a[3], a[4]);
}
static long fork_(void) { return fork_with(SIGCHLD_, NULL); }

static void child_exit(int code) { SC1(NR_exit_group, code); for (;;) {} }

static void *map(long len, int flags, int fd)
{
    long r = c3_syscall(NR_mmap, 0, len, PROT_RW, flags, fd, 0);
    return r < 0 && r > -4096 ? NULL : (void *)r;
}

static uint64_t free_ram(void)
{
    uint64_t info[14] = { 0 };          /* struct sysinfo: uptime, loads[3], totalram, freeram, ... mem_unit at 13 */
    SC1(NR_sysinfo, info);
    uint32_t unit = (uint32_t)(info[13] >> 32) ? (uint32_t)(info[13] >> 32) : 1;
    (void)unit;
    return info[5];
}

/* ---- checks ---- */
static int global = 1;

static void basics(void)
{
    long pid = fork_();
    if (pid == 0) {
        global = 2;
        child_exit(global == 2 ? 7 : 1);
    }
    check("fork() starts a child that returns 0, the parent gets its id", pid > 0 && wait_for(pid) == EXITED(7));
    check("the child's writes stay its own", global == 1);

    int tid_parent = (int)SC0(NR_getpid);
    pid = fork_();
    if (pid == 0) child_exit((int)SC0(NR_getpid) != tid_parent && pid == 0 ? 0 : 1);
    check("the child has a pid of its own", pid > 0 && wait_for(pid) == EXITED(0));

    pid = fork_();
    if (pid == 0) {
        long grandchild = fork_();
        if (grandchild == 0) child_exit(5);
        child_exit(grandchild > 0 && wait_for(grandchild) == EXITED(5) ? 0 : 1);
    }
    check("a child may fork again", pid > 0 && wait_for(pid) == EXITED(0));

    static volatile int tid = -1;
    pid = fork_with(SIGCHLD_ | CHILD_SETTID | CHILD_CLEARTID, &tid);
    if (pid == 0) child_exit(tid == (int)SC0(NR_getpid) ? 0 : 1);
    check("CHILD_SETTID: the child finds its id written in its memory, the parent's copy is untouched",
          pid > 0 && wait_for(pid) == EXITED(0) && tid == -1);

    check("clone() kinds that share part of a process are refused", fork_with(SIGCHLD_ | 0x400, NULL) == -22 &&
          fork_with(SIGCHLD_ | 0x800, NULL) == -22 && fork_with(SIGCHLD_ | 0x100, NULL) == -22);
#ifdef __x86_64__
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(57l) : "rcx", "r11", "memory");      /* x86-64 fork() */
    if (r == 0) child_exit(9);
    check("x86-64 fork() (57) is clone(SIGCHLD)", r > 0 && wait_for(r) == EXITED(9));
#endif
}

/* Memory written by both sides after the fork: each sees only its own writes */
static void memory(void)
{
    const int pages = 64;
    uint8_t *anon = map(pages * PAGE, MAP_PRIVATE_ | MAP_ANON_, -1);
    uint8_t *heap = malloc(20000);
    static uint8_t data[3 * PAGE];
    if (!anon || !heap) { check("memory for the test", false); return; }
    for (int i = 0; i < pages; i++) anon[i * PAGE] = (uint8_t)i;
    memset(heap, 0x11, 20000);
    memset(data, 0x22, sizeof(data));
    uint8_t stack_bytes[2 * PAGE];
    memset(stack_bytes, 0x33, sizeof(stack_bytes));

    int go[2], done[2];
    SC2(NR_pipe2, go, 0);
    SC2(NR_pipe2, done, 0);
    long pid = fork_();
    if (pid == 0) {
        char c;
        SC3(NR_read, go[0], &c, 1);                         /* the parent has written by now */
        bool ok = true;
        for (int i = 0; i < pages; i++) ok &= anon[i * PAGE] == (uint8_t)i;
        ok &= heap[0] == 0x11 && heap[19999] == 0x11 && data[0] == 0x22 && data[3 * PAGE - 1] == 0x22;
        ok &= stack_bytes[0] == 0x33 && stack_bytes[2 * PAGE - 1] == 0x33;
        for (int i = 0; i < pages; i++) anon[i * PAGE] = 0xee;
        memset(heap, 0x99, 20000);
        memset(data, 0x98, sizeof(data));
        SC3(NR_write, done[1], "x", 1);
        child_exit(ok ? 0 : 1);
    }
    for (int i = 0; i < pages; i += 2) anon[i * PAGE] = 0xaa;  /* half of them: the other half stays shared */
    heap[0] = 0x44;
    data[0] = 0x55;
    stack_bytes[0] = 0x66;
    SC3(NR_write, go[1], "x", 1);
    char c;
    SC3(NR_read, done[0], &c, 1);
    bool mine = heap[0] == 0x44 && heap[1] == 0x11 && data[0] == 0x55 && data[1] == 0x22 && stack_bytes[0] == 0x66;
    for (int i = 0; i < pages; i++) mine &= anon[i * PAGE] == (i % 2 ? (uint8_t)i : 0xaa);
    check("after a fork both sides write: each reads only its own writes (stack, data, heap, mmap)",
          pid > 0 && wait_for(pid) == EXITED(0) && mine);
    for (int i = 0; i < pages; i++) anon[i * PAGE] = 1;      /* the last user writes in place */
    check("the parent may write the pages again once the child is gone", anon[PAGE] == 1);

    /* mprotect() in the child: read-only stays read-only, and writable again is still a copy */
    pid = fork_();
    if (pid == 0) {
        SC3(NR_mprotect, anon, PAGE, 1);
        SC3(NR_mprotect, anon, PAGE, 3);
        anon[0] = 0x77;
        child_exit(anon[0] == 0x77 ? 0 : 1);
    }
    check("mprotect() in the child does not let it write the parent's page", pid > 0 && wait_for(pid) == EXITED(0) &&
          anon[0] == 1);
    SC2(NR_munmap, anon, pages * PAGE);
    free(heap);
    for (int i = 0; i < 2; i++) { SC1(NR_close, go[i]); SC1(NR_close, done[i]); }
}

/* read() writes into pages the kernel finds itself: after a fork it copies them as a program's write would */
static volatile uint8_t *into;
static volatile int in_fd, got, reader_tid;

static long reader(void *arg)
{
    got = (int)SC3(NR_read, in_fd, into, 1);
    return 0;
}

static void kernel_writes(void)
{
    uint8_t *page = map(2 * PAGE, MAP_PRIVATE_ | MAP_ANON_, -1);
    int p[2], hold[2];
    if (!page || SC2(NR_pipe2, p, 0) || SC2(NR_pipe2, hold, 0)) { check("memory and pipes", false); return; }
    page[0] = 1;
    long pid = fork_();
    if (pid == 0) {
        char c;
        SC3(NR_read, hold[0], &c, 1);
        child_exit(page[0] == 1 ? 0 : 1);
    }
    SC3(NR_write, p[1], "\x02", 1);
    SC3(NR_read, p[0], page, 1);
    SC3(NR_write, hold[1], "x", 1);
    check("read() into a page shared with a child changes the parent's only", pid > 0 && wait_for(pid) == EXITED(0) &&
          page[0] == 2);

    /* a thread is asleep in read(), its page held by the kernel, while the process forks */
    into = page + PAGE;
    into[0] = 3;
    in_fd = p[0];
    char *stack = malloc(STACK_BYTES);
    bool started = stack && test_clone(THREAD_FLAGS, stack + STACK_BYTES, &reader_tid, &reader_tid, (void *)reader,
                                       NULL) > 0;
    nap(50);
    pid = started ? fork_() : -1;
    if (pid == 0) {
        char c;
        SC3(NR_read, hold[0], &c, 1);
        child_exit(into[0] == 3 ? 0 : 1);
    }
    SC3(NR_write, p[1], "\x04", 1);
    nap(50);
    SC3(NR_write, hold[1], "x", 1);
    check("a read() another thread sleeps in during the fork still arrives in the parent, not in the child",
          pid > 0 && wait_for(pid) == EXITED(0) && got == 1 && into[0] == 4);
    SC2(NR_munmap, page, 2 * PAGE);
    for (int i = 0; i < 2; i++) { SC1(NR_close, p[i]); SC1(NR_close, hold[i]); }
}

/* A shared mapping stays shared; a private mapping of a file stays private, also the pages the parent had
 * written (its own copies) */
static void mappings(void)
{
    int fd = (int)SC2(NR_memfd_create, "forktest", 0);
    if (fd < 0 || SC2(NR_ftruncate, fd, PAGE)) { check("a memfd", false); return; }
    volatile uint8_t *shared = map(PAGE, MAP_SHARED_, fd);
    static const char path[] = "/tmp/forktest.data";
    static char zeros[3 * PAGE];
    int file = (int)SC4(NR_openat, -100, path, 0102 /* O_CREAT | O_RDWR */, 0600);
    if (!shared || file < 0 || SC3(NR_write, file, zeros, sizeof(zeros)) != (long)sizeof(zeros)) {
        check("a shared mapping and a file", false);
        return;
    }
    volatile uint8_t *priv = map(3 * PAGE, MAP_PRIVATE_, file);
    int p[2];
    if (!priv || SC2(NR_pipe2, p, 0)) { check("a private mapping of the file", false); return; }
    shared[0] = 1;
    (void)priv[0];                              /* a page of the file */
    priv[PAGE] = 2;                             /* the parent's own copy */
    priv[2 * PAGE] = 3;                         /* another, which is read-only during the fork */
    SC3(NR_mprotect, (void *)(priv + 2 * PAGE), PAGE, 1);
    long pid = fork_();
    if (pid == 0) {
        bool ok = priv[PAGE] == 2 && priv[2 * PAGE] == 3;
        shared[0] = 42;
        priv[0] = 43;
        priv[PAGE] = 44;
        SC3(NR_mprotect, (void *)(priv + 2 * PAGE), PAGE, 3);
        SC3(NR_write, p[1], "\x05", 1);        /* the kernel writes that page */
        ok &= SC3(NR_read, p[0], (void *)(priv + 2 * PAGE), 1) == 1 && priv[2 * PAGE] == 5;
        child_exit(ok ? 0 : 1);
    }
    bool ended = pid > 0 && wait_for(pid) == EXITED(0);
    check("a shared mapping is shared with the child", ended && shared[0] == 42);
    check("private mappings of a file stay private, also copied and read-only pages",
          ended && priv[0] == 0 && priv[PAGE] == 2 && priv[2 * PAGE] == 3);
    SC2(NR_munmap, (void *)shared, PAGE);
    SC2(NR_munmap, (void *)priv, 3 * PAGE);
    SC1(NR_close, fd);
    SC1(NR_close, file);
    SC1(NR_close, p[0]);
    SC1(NR_close, p[1]);
    SC3(NR_unlinkat, -100, path, 0);
}

/* Descriptors, handlers and the mask are copied */
static void state(void)
{
    int p[2];
    SC2(NR_pipe2, p, 0);
    static struct linux_stat st;
    check("fstat() says a pipe is a FIFO", !SC2(NR_fstat, p[0], &st) && (st.mode & 0170000) == 0010000 &&
          !SC2(NR_fstat, p[1], &st) && (st.mode & 0170000) == 0010000);
    struct action handled = { 0x100000000ull, 0, 0, 0 }, ignored = { SIG_IGN_, 0, 0, 0 }, none = { 0 };
    uint64_t block = 1u << (SIGUSR2_ - 1);
    SC4(NR_rt_sigaction, SIGUSR1_, &handled, 0, 8);
    SC4(NR_rt_sigaction, SIGUSR2_, &ignored, 0, 8);
    SC4(NR_rt_sigprocmask, 0, &block, 0, 8);
    long pid = fork_();
    if (pid == 0) {
        struct action a1 = { 0 }, a2 = { 0 };
        uint64_t mask = 0;
        SC4(NR_rt_sigaction, SIGUSR1_, 0, &a1, 8);
        SC4(NR_rt_sigaction, SIGUSR2_, 0, &a2, 8);
        SC4(NR_rt_sigprocmask, 0, 0, &mask, 8);
        bool ok = a1.handler == handled.handler && a2.handler == SIG_IGN_ && (mask & block);
        SC1(NR_close, p[0]);
        SC3(NR_write, p[1], ok ? "y" : "n", 1);
        child_exit(0);
    }
    SC1(NR_close, p[1]);
    char c = 0;
    long n = SC3(NR_read, p[0], &c, 1);
    check("descriptors, handlers and the mask are the parent's", pid > 0 && wait_for(pid) == EXITED(0) && n == 1 &&
          c == 'y');
    SC1(NR_close, p[0]);
    SC4(NR_rt_sigprocmask, 1, &block, 0, 8);
    SC4(NR_rt_sigaction, SIGUSR1_, &none, 0, 8);
    SC4(NR_rt_sigaction, SIGUSR2_, &none, 0, 8);
}

/* ---- many forks, with threads writing meanwhile ---- */
static volatile int spinning;
static volatile uint64_t counters[THREADS * 64];
static volatile int tids[THREADS];

static long writer(void *arg)
{
    volatile uint64_t *c = arg;
    while (spinning) (*c)++;
    return 0;
}

static void many(void)
{
    uint64_t before = free_ram();
    bool ok = true;
    for (int i = 0; i < 300 && ok; i++) {
        long pid = fork_();
        if (pid == 0) child_exit(i & 63);
        ok = pid > 0 && wait_for(pid) == EXITED(i & 63);
    }
    check("300 forks one after another", ok);

    spinning = 1;
    int started = 0;
    for (int i = 0; i < THREADS; i++) {
        char *stack = malloc(STACK_BYTES);
        if (stack && test_clone(THREAD_FLAGS, stack + STACK_BYTES, &tids[i], &tids[i], (void *)writer,
                                (void *)&counters[i * 64]) > 0) started++;
    }
    ok = started == THREADS;
    for (int i = 0; i < 200 && ok; i++) {
        long pid = fork_();
        if (pid == 0) {
            uint64_t seen = counters[0];        /* only the calling thread came along: nobody counts here */
            nap(1);
            child_exit(counters[0] == seen ? 0 : 1);
        }
        int status = pid > 0 ? wait_for(pid) : 0;
        ok = pid > 0 && status == EXITED(0);
        if (!ok) printf("  fork %d of 200: pid %ld, status %d\n", i, pid, status);
    }
    uint64_t c0 = counters[0];
    nap(20);
    check("200 forks while 4 threads write: the child has the calling thread only", ok && counters[0] != c0);
    spinning = 0;
    nap(50);

    long pids[12];
    int n = 0;
    for (int i = 0; i < 12; i++) {
        pids[i] = fork_();
        if (pids[i] == 0) { nap(20 + i); child_exit(0); }
        n += pids[i] > 0;
    }
    ok = n >= 12;
    for (int i = 0; i < 12; i++) if (pids[i] > 0) ok &= wait_for(pids[i]) == EXITED(0);
    check("12 children at once end in any order", ok);
    nap(200);                                   /* the reaper gives the last pages back */
    uint64_t after = free_ram();
    check("the memory comes back (free RAM within 1 MB of before)", after + (1 << 20) >= before);
    printf("  free RAM before %llu KB, after %llu KB\n", (unsigned long long)(before >> 10),
           (unsigned long long)(after >> 10));
}

/* Started with no rights: no fork either */
static int restricted(void)
{
    long r = fork_();
    if (r == 0) child_exit(3);
    return r == -1 ? 0 : 1;                                 /* -EPERM */
}

static uint64_t now_us(void)
{
    int64_t ts[2] = { 0 };
    SC2(113 /* clock_gettime */, 1, ts);
    return (uint64_t)ts[0] * 1000000 + (uint64_t)ts[1] / 1000;
}

/* ---- times ---- */
#define SELF "/system/apps/forktest"

static long exec_self(void *arg)
{
    char *argv[] = { "forktest", "exit", NULL };
    SC3(NR_execve, SELF, argv, 0);
    return 127;
}

/* How starting a program and a first touch of memory cost: what fork() must not make slower. Uses no fork(), so
 * it also runs on a kernel without it. */
static void start_cost(int rounds)
{
    static struct c3_spawn req;
    static char *args[] = { "forktest", "exit", NULL };
    req = (struct c3_spawn){ .program = "forktest", .argv = (const char *const *)args };
    uint64_t t = now_us();
    for (int i = 0; i < rounds; i++) {
        int child = c3_spawn(&req);
        if (child <= 0 || wait_for(child) != EXITED(0)) { printf("forktest cost: spawn failed\n"); return; }
    }
    printf("forktest cost: C3_spawn, %d rounds: %llu us each\n", rounds,
           (unsigned long long)((now_us() - t) / (uint64_t)rounds));

    static char stack[16384] __attribute__((aligned(16)));
    t = now_us();
    for (int i = 0; i < rounds; i++) {
        long pid = test_clone(VFORK_FLAGS_, stack + sizeof(stack), NULL, NULL, (void *)exec_self, NULL);
        if (pid <= 0 || wait_for(pid) != EXITED(0)) { printf("forktest cost: vfork failed\n"); return; }
    }
    printf("forktest cost: vfork+execve, %d rounds: %llu us each\n", rounds,
           (unsigned long long)((now_us() - t) / (uint64_t)rounds));

    const long bytes = 32 << 20;
    t = now_us();
    for (int i = 0; i < 4; i++) {
        uint8_t *m = map(bytes, MAP_PRIVATE_ | MAP_ANON_, -1);
        if (!m) { printf("forktest cost: no memory\n"); return; }
        for (long at = 0; at < bytes; at += PAGE) m[at] = 1;
        SC2(NR_munmap, m, bytes);
    }
    printf("forktest cost: first touch of a page: %llu ns\n",
           (unsigned long long)((now_us() - t) * 1000 / (uint64_t)(4 * bytes / PAGE)));
}

/* fork()+exit+wait4 of a small parent and of one with `mb` MB written, and what copying all of it costs */
static void fork_cost(int rounds, long mb)
{
    for (int big = 0; big < 2; big++) {
        uint8_t *m = NULL;
        const long bytes = mb << 20;
        if (big) {
            m = map(bytes, MAP_PRIVATE_ | MAP_ANON_, -1);
            if (!m) { printf("forktest cost: no %ld MB\n", mb); return; }
            for (long i = 0; i < bytes; i += PAGE) m[i] = 1;
        }
        const int n = big ? (rounds > 50 ? 50 : rounds) : rounds;
        uint64_t t = now_us();
        for (int i = 0; i < n; i++) {
            long pid = fork_();
            if (pid == 0) child_exit(0);
            if (pid < 0) { printf("forktest cost: fork failed %ld\n", pid); return; }
            wait_for(pid);
        }
        printf("forktest cost: fork+exit, %ld MB written, %d rounds: %llu us each\n", big ? mb : 0, n,
               (unsigned long long)((now_us() - t) / (uint64_t)n));
        if (big) {
            t = now_us();
            long pid = fork_();
            if (pid == 0) {
                for (long i = 0; i < bytes; i += PAGE) m[i] = 2;      /* every page copied */
                child_exit(0);
            }
            if (pid < 0 || wait_for(pid) != EXITED(0)) printf("forktest cost: the writing child failed\n");
            else printf("forktest cost: fork, child writes all %ld MB: %llu us\n", mb, (unsigned long long)(now_us() - t));
            SC2(NR_munmap, m, bytes);
        }
    }
}

/* Every process that is made says so with a byte in the pipe, then forks as long as it may. Every third one
 * ends at once and is never waited for: its entry stays with its parent. */
static int bomb(long ms)
{
    int p[2];
    if (pipe2(p, 04000 /* O_NONBLOCK */)) return 1;
    bool first = true;
    for (int n = 0;; ) {
        long pid = fork_();
        if (pid < 0) break;
        if (pid == 0) {
            SC3(NR_write, p[1], "x", 1);
            if (n % 3 == 2) child_exit(0);
            first = false;
            n = 0;
        } else n++;
    }
    nap(ms);                                        /* its children end with it */
    if (!first) child_exit(0);                      /* one process says it */
    int made = 0;
    for (char c; SC3(NR_read, p[0], &c, 1) == 1; ) made++;
    printf("bomb: %d processes made\n", made);
    return 0;
}

/* fchdir(): to a folder held open, and only to a folder */
static void folders(void)
{
    char at[64] = "";
    long dir = c3_syscall(NR_openat, -100, (long)"/tmp", 0, 0, 0, 0);
    bool moved = dir >= 0 && !SC1(49 /* chdir */, "/") && !SC1(50 /* fchdir */, dir) &&
                 SC2(17 /* getcwd */, at, sizeof(at)) > 0 && !strcmp(at, "/tmp");
    check("fchdir() goes to the folder a descriptor has open", moved);
    int p[2];
    check("fchdir() of what is no folder", !pipe2(p, 0) && SC1(50, p[0]) == -20 && SC1(50, 999) == -9);
    vfs_close(p[0]);
    vfs_close(p[1]);
    SC1(NR_close, dir);
}

/* utimensat(): by path and by descriptor; stat() has whole seconds */
static int64_t stamp(const char *path, int word)           /* 9: access time, 11: modification time */
{
    static uint64_t st[24];
    return c3_syscall(79 /* newfstatat */, -100, (long)path, (long)st, 0, 0, 0) ? -1 : (int64_t)st[word];
}

#ifdef __x86_64__
/* A call that only x86-64 Linux has: c3_syscall() translates numbers, and this one has none to translate to */
static long x86_call2(long nr, const void *a, const void *b)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
}
#endif

static void times(void)
{
    const char *path = "/tmp/forktest.times";
    int64_t set[4] = { 1000000, 0, 2000000, 500 }, omit[4] = { 0, VTIME_OMIT_, 3000000, 0 }, bad[4] = { 0, 1000000000 };
    long fd = c3_syscall(NR_openat, -100, (long)path, 0101 /* O_CREAT | O_WRONLY */, 0644, 0, 0);
    check("utimensat() sets both times of a path",
          fd >= 0 && !SC4(88, -100, path, set, 0) && stamp(path, 9) == 1000000 && stamp(path, 11) == 2000000);
    check("and leaves the one that is to be left",
          !SC4(88, -100, path, omit, 0) && stamp(path, 9) == 1000000 && stamp(path, 11) == 3000000);
    check("by a descriptor, and to now", !SC4(88, fd, 0, set, 0) && stamp(path, 11) == 2000000 &&
          !SC4(88, fd, 0, 0, 0) && stamp(path, 11) > 3000000);
    check("a time that is none, and a file that is none",
          SC4(88, -100, path, bad, 0) == -22 && SC4(88, -100, "/tmp/forktest.none", set, 0) == -2);
#ifdef __x86_64__
    int64_t tv[4] = { 4000000, 0, 5000000, 1 }, sec[2] = { 6000000, 7000000 };
    check("x86-64 utimes() and utime()",
          !x86_call2(235, path, tv) && stamp(path, 11) == 5000000 && !x86_call2(132, path, sec) && stamp(path, 11) == 7000000);
#endif
    SC1(NR_close, fd);
    SC3(NR_unlinkat, -100, path, 0);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "restricted")) return restricted();
    if (!strcmp(mode, "exit")) return 0;
    if (!strcmp(mode, "bomb")) return bomb(argc > 2 ? atoi(argv[2]) : 8000);
    if (!strcmp(mode, "starts")) { start_cost(argc > 2 ? atoi(argv[2]) : 1000); return 0; }
    if (!strcmp(mode, "cost")) { fork_cost(argc > 2 ? atoi(argv[2]) : 200, argc > 3 ? atoi(argv[3]) : 64); return 0; }
    basics();
    memory();
    kernel_writes();
    mappings();
    state();
    many();
    folders();
    times();

    static struct c3_spawn req;
    static char *args[] = { "forktest", "restricted", NULL };
    req = (struct c3_spawn){ .program = "forktest", .argv = (const char *const *)args, .flags = C3_SPAWN_NO_PERMS };
    int child = c3_spawn(&req);
    check("a restricted process may not fork", child > 0 && wait_for(child) == EXITED(0));

    if (failed) printf("forktest: %d failed\n", failed);
    else printf("forktest: all passed\n");
    return failed ? 1 : 0;
}
