/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): vfork() and execve() as posix_spawn() uses them.
 *
 *   vforktest                 all checks, one line each, then "vforktest: all passed"
 *
 * The other modes are what the checks start: "exit <n>", "report", "sleep", "signals", "from-thread",
 * "parent <delay>", "restricted", "epoll-before", "epoll <fd> <fd>", "pending", "pend-thread" and "robust <fd> <how>". A vfork() child runs on its parent's memory, so what it does before
 * execve() is raw system calls only. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "c3os_syscall.h"

#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define VFORK_FLAGS   (0x100 | 0x4000 | 17)       /* CLONE_VM | CLONE_VFORK | SIGCHLD */
#define THREAD_FLAGS  (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x100000 | 0x200000)
enum { NR_dup3 = 24, NR_fcntl = 25, NR_openat = 56, NR_close = 57, NR_pipe2 = 59, NR_read = 63, NR_write = 64,
       NR_exit = 93, NR_exit_group = 94, NR_nanosleep = 101, NR_kill = 129, NR_rt_sigaction = 134,
       NR_rt_sigprocmask = 135, NR_rt_sigpending = 136, NR_set_robust_list = 99, NR_tgkill = 131, NR_gettid = 178,
       NR_eventfd2 = 19, NR_epoll_create1 = 20, NR_epoll_ctl = 21, NR_epoll_pwait = 22, NR_ftruncate = 46,
       NR_mmap = 222, NR_memfd_create = 279, NR_getpid = 172, NR_sysinfo = 179, NR_clone = 220, NR_execve = 221, NR_wait4 = 260 };
#define AT_FDCWD_     (-100)
#define O_CLOEXEC_    02000000
#define SIGKILL_      9
#define SIGUSR1_      10
#define SIGUSR2_      12
#define SIG_IGN_      1
#define SELF          "/system/apps/vforktest"
#define NOT_PROGRAM   "/tmp/vforktest.data"
#define STACK_BYTES   8192
#define ROUNDS        200
#define THREADS       8
#define KILL_ROUNDS   60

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

/* clone(); in the child call fn(arg), then exit with what it returns. The child's id or -errno. */
static long clone_call(long flags, long (*fn)(void *), void *arg, void *stack_top, volatile int *tid)
{
    return test_clone(flags, stack_top, tid, tid, (void *)fn, arg);
}

/* vfork() on a stack of its own, as posix_spawn() does it */
static long vfork_call(long (*fn)(void *), void *arg, char *stack)
{
    return clone_call(VFORK_FLAGS, fn, arg, stack + STACK_BYTES, NULL);
}

static int wait_for(long pid)
{
    int status = -1;
    return SC4(NR_wait4, pid, &status, 0, 0) == pid ? status : -1;
}
#define EXITED(code) ((code) << 8)

/* ---- what a child does before execve() ---- */
struct spawn {
    const char *path;
    char *argv[6], *envp[4];
    int out;                    /* becomes descriptor 1, or -1 */
    int closing;                /* closed by an action, or -1 */
    int kill_self;              /* ends itself instead of execve() */
    long delay_ms;
    volatile long err;          /* why execve() failed: in the parent's memory */
};

static long spawn_child(void *arg)
{
    struct spawn *s = arg;
    if (s->delay_ms) nap(s->delay_ms);
    if (s->kill_self) SC2(NR_kill, SC0(NR_getpid), SIGKILL_);
    if (s->out >= 0) SC3(NR_dup3, s->out, 1, 0);
    if (s->closing >= 0) SC1(NR_close, s->closing);
    s->err = -SC3(NR_execve, s->path, s->argv, s->envp);
    return 127;
}

static long spawn(struct spawn *s, char *stack)
{
    s->err = 0;
    return vfork_call(spawn_child, s, stack);
}

static struct spawn to_run(const char *path, const char *mode, const char *value)
{
    struct spawn s = { .path = path, .argv = { "vforktest", (char *)mode, (char *)value }, .out = -1, .closing = -1 };
    return s;
}

static long pages_free_kb(void)
{
    uint64_t info[14];
    if (SC1(NR_sysinfo, info)) return -1;
    return (long)(info[5] / 1024);              /* freeram, with mem_unit 1 */
}

/* ---- the modes a check starts ---- */
/* Says on descriptor 1 what it was started with */
static int report(int argc, char **argv)
{
    int kept = argc > 3 ? atoi(argv[2]) : -1, closed = argc > 3 ? atoi(argv[3]) : -1;
    const char *value = getenv("VFORKTEST");
    printf("pid=%d env=%s kept=%d closed=%d", (int)SC0(NR_getpid), value ? value : "-",
           SC3(NR_fcntl, kept, 1, 0) >= 0, SC3(NR_fcntl, closed, 1, 0) < 0);
    return 0;
}

static int signal_state(void)
{
    struct action handled = { 1, 0, 0, 0 }, ignored = { 0, 0, 0, 0 };
    uint64_t mask = 0;
    SC4(NR_rt_sigaction, SIGUSR1_, 0, &handled, 8);
    SC4(NR_rt_sigaction, SIGUSR2_, 0, &ignored, 8);
    SC4(NR_rt_sigprocmask, 0, 0, &mask, 8);
    return handled.handler == 0 && ignored.handler == SIG_IGN_ && (mask & (1u << (SIGUSR1_ - 1))) ? 0 : 1;
}

static volatile int spinning;
static long spin(void *arg)
{
    while (spinning) SC0(124 /* sched_yield */);
    return 0;
}

static long exec_from_thread(void *arg)
{
    struct spawn *s = arg;
    s->err = -SC3(NR_execve, s->path, s->argv, s->envp);
    SC1(NR_exit_group, 1);
    return 1;
}

static volatile int tids[THREADS];
static char *stacks[THREADS];

static int start_threads(long (*fn)(void *), void *arg, int count)
{
    int started = 0;
    for (int i = 0; i < count; i++) {
        stacks[i] = malloc(STACK_BYTES);
        if (stacks[i] && clone_call(THREAD_FLAGS, fn, arg, stacks[i] + STACK_BYTES, &tids[i]) > 0) started++;
    }
    return started;
}

/* execve() from a further thread, while others run: the process keeps its pid and ends as the new program */
static int from_thread(const char *code)
{
    static struct spawn s;
    s = to_run(SELF, "exit", code);
    spinning = 1;
    start_threads(spin, NULL, THREADS - 1);
    stacks[THREADS - 1] = malloc(STACK_BYTES);
    clone_call(THREAD_FLAGS, exec_from_thread, &s, stacks[THREADS - 1] + STACK_BYTES, &tids[THREADS - 1]);
    for (;;) nap(1000);
    return 1;
}

/* A process that is killed by its parent while it sleeps in vfork(), or around it */
static int sleeping_parent(long delay)
{
    static char stack[STACK_BYTES];
    struct spawn s = to_run(SELF, "sleep", "50");
    s.delay_ms = delay;
    long pid = spawn(&s, stack);
    if (pid > 0) wait_for(pid);
    return 0;
}

/* A watched descriptor that execve() closes is out of the set: what takes its number is not watched */
static int epoll_after(int set, int number)
{
    int fd = (int)SC2(NR_eventfd2, 0, 0);
    uint64_t one = 1, events[4];
    if (fd != number || SC3(NR_write, fd, &one, 8) != 8) return 1;
    return SC6(NR_epoll_pwait, set, events, 2, 0, 0, 8) == 0 ? 0 : 2;
}

/* In a process of its own: a set is not copied to a vfork() child */
static int epoll_before(void)
{
    int set = (int)SC1(NR_epoll_create1, 0), fd = (int)SC2(NR_eventfd2, 0, O_CLOEXEC_);
    uint64_t event[2] = { 1 /* EPOLLIN */, 7 };
    if (set < 0 || fd < 0 || SC4(NR_epoll_ctl, set, 1 /* ADD */, fd, event)) return 3;
    static char a[8], b[8];
    snprintf(a, sizeof(a), "%d", set);
    snprintf(b, sizeof(b), "%d", fd);
    char *argv[] = { "vforktest", "epoll", a, b, NULL };
    SC3(NR_execve, SELF, argv, 0);
    return 4;
}

/* A further thread blocks a signal, sends it to itself and runs another program: it is still pending there */
static long pend_and_exec(void *arg)
{
    uint64_t block = 1u << (SIGUSR1_ - 1);
    SC4(NR_rt_sigprocmask, 0, &block, 0, 8);
    SC3(NR_tgkill, SC0(NR_getpid), SC0(NR_gettid), SIGUSR1_);
    return exec_from_thread(arg);
}

static int pending_state(void)
{
    uint64_t pending = 0;
    SC2(NR_rt_sigpending, &pending, 8);
    return pending & (1u << (SIGUSR1_ - 1)) ? 0 : 1;
}

/* A robust mutex in shared memory, held by a thread that execve() ends (or that calls it) */
static struct { uint64_t next; int64_t offset; uint64_t pending; } robust_head;
static struct { uint64_t next; } robust_entry;
static volatile uint32_t *robust_word;
static volatile int robust_held;

static void robust_lock(void)
{
    robust_entry.next = (uint64_t)(uintptr_t)&robust_head;
    robust_head.next = (uint64_t)(uintptr_t)&robust_entry;
    robust_head.offset = (int64_t)((uintptr_t)robust_word - (uintptr_t)&robust_entry);
    SC2(NR_set_robust_list, &robust_head, sizeof(robust_head));
    *robust_word = (uint32_t)SC0(NR_gettid);
    robust_held = 1;
}

static long robust_holder(void *arg)
{
    robust_lock();
    for (;;) nap(1000);
    return 0;
}

static uint32_t *map_shared(int fd)
{
    long at = SC6(NR_mmap, 0, 4096, 3, 1 /* MAP_SHARED */, fd, 0);
    return at > 0 ? (uint32_t *)at : NULL;
}

/* how: the lock is held by the "caller" of execve() or by an "other" thread */
static int robust_exec(int fd, const char *how)
{
    static char *argv[] = { "vforktest", "exit", "0", NULL };
    if (!(robust_word = map_shared(fd))) return 1;
    if (!strcmp(how, "other")) {
        start_threads(robust_holder, NULL, 1);
        while (!robust_held) nap(1);
    } else robust_lock();
    SC3(NR_execve, SELF, argv, 0);
    return 1;
}

static bool left_by_the_dead(const char *how, char *stack)
{
    int fd = (int)SC2(NR_memfd_create, "robust", 0);
    if (fd < 0 || SC2(NR_ftruncate, fd, 4096)) return false;
    uint32_t *word = map_shared(fd);
    static char number[8];
    snprintf(number, sizeof(number), "%d", fd);
    struct spawn s = to_run(SELF, "robust", number);
    s.argv[3] = (char *)how;
    long pid = spawn(&s, stack);
    bool ok = word && wait_for(pid) == EXITED(0) && (*word & 0x40000000u);      /* FUTEX_OWNER_DIED */
    SC1(NR_close, fd);
    return ok;
}

static void left_behind(char *stack)
{
    struct spawn s = to_run(SELF, "epoll-before", NULL);
    long pid = spawn(&s, stack);
    check("an epoll set forgets what execve closes", wait_for(pid) == EXITED(0));
    s = to_run(SELF, "pend-thread", NULL);
    pid = spawn(&s, stack);
    check("a pending signal of the calling thread is kept", wait_for(pid) == EXITED(0));
    check("a robust mutex of the calling thread is left as by a dead owner", left_by_the_dead("caller", stack));
    check("a robust mutex of another thread too", left_by_the_dead("other", stack));
}

/* Started with no rights: neither call is allowed */
static int restricted(void)
{
    static char stack[STACK_BYTES];
    struct spawn s = to_run(SELF, "exit", "0");
    char *argv[] = { "vforktest", NULL };
    bool ok = vfork_call(spawn_child, &s, stack) == -1 && SC3(NR_execve, SELF, argv, 0) == -1;     /* -EPERM */
    return ok ? 0 : 1;
}

/* ---- checks ---- */
static void basics(char *stack)
{
    struct spawn s = to_run(SELF, "exit", "7");
    long pid = spawn(&s, stack);
    check("a child is started and waited for", pid > 0 && !s.err && wait_for(pid) == EXITED(7));

    s = to_run("/no/such/file", "exit", "0");
    pid = spawn(&s, stack);
    check("execve of a missing file fails in the child, the parent sees why",
          pid > 0 && s.err == 2 && wait_for(pid) == EXITED(127));

    int f = vfs_open(NOT_PROGRAM, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (f >= 0) { vfs_write(f, "text", 4); vfs_close(f); }
    s = to_run(NOT_PROGRAM, "exit", "0");
    pid = spawn(&s, stack);
    check("a file without the x bit is refused", s.err == 13 && wait_for(pid) == EXITED(127));
    vfs_chmod(NOT_PROGRAM, 0755);
    pid = spawn(&s, stack);
    check("a file that is no program is refused", s.err == 8 && wait_for(pid) == EXITED(127));
    vfs_remove(NOT_PROGRAM);

    static char big[140];
    static char *many[302];
    memset(big, 'a', sizeof(big) - 1);
    for (int i = 0; i < 300; i++) many[i] = big;
    char *argv[] = { "vforktest", "exit", "0", NULL };
    long r = SC3(NR_execve, SELF, argv, many);
    check("too large an environment is E2BIG, and the caller goes on", r == -7);

    check("other kinds of clone are refused",
          clone_call(VFORK_FLAGS & ~0x100, spawn_child, &s, stack + STACK_BYTES, NULL) == -22 &&
          clone_call(17 | 0x100, spawn_child, &s, stack + STACK_BYTES, NULL) == -22);
}

static void actions(char *stack)
{
    int out[2], extra[2];
    char text[96] = { 0 }, kept[8], closed[8];
    if (SC2(NR_pipe2, out, O_CLOEXEC_) || SC2(NR_pipe2, extra, 0)) { check("pipes", false); return; }
    snprintf(kept, sizeof(kept), "%d", extra[0]);
    snprintf(closed, sizeof(closed), "%d", out[0]);
    struct spawn s = to_run(SELF, "report", kept);
    s.argv[3] = closed;
    s.envp[0] = "VFORKTEST=yes";
    s.out = out[1];
    s.closing = extra[1];
    long pid = spawn(&s, stack);
    SC1(NR_close, out[1]);
    long n = 0, got;
    while ((got = SC3(NR_read, out[0], text + n, sizeof(text) - 1 - n)) > 0) n += got;
    char want[96];
    snprintf(want, sizeof(want), "pid=%d env=yes kept=1 closed=1", (int)pid);
    check("file actions, environment, close-on-exec, the same pid",
          wait_for(pid) == EXITED(0) && !strcmp(text, want));
    check("the child's descriptors were a copy", SC3(NR_fcntl, extra[1], 1, 0) >= 0);
    SC1(NR_close, out[0]);
    SC1(NR_close, extra[0]);
    SC1(NR_close, extra[1]);
}

static void signals(char *stack)
{
    struct action handled = { 0x100000000ull, 0, 0, 0 }, ignored = { SIG_IGN_, 0, 0, 0 }, after = { 0 };
    uint64_t block = 1u << (SIGUSR1_ - 1);
    SC4(NR_rt_sigaction, SIGUSR1_, &handled, 0, 8);
    SC4(NR_rt_sigaction, SIGUSR2_, &ignored, 0, 8);
    SC4(NR_rt_sigprocmask, 0, &block, 0, 8);
    struct spawn s = to_run(SELF, "signals", NULL);
    long pid = spawn(&s, stack);
    check("handlers go back to the default, ignored signals and the mask stay", wait_for(pid) == EXITED(0));
    SC4(NR_rt_sigaction, SIGUSR1_, 0, &after, 8);
    check("the parent's handlers are its own", after.handler == handled.handler);
    SC4(NR_rt_sigprocmask, 1, &block, 0, 8);
    handled.handler = 0;
    SC4(NR_rt_sigaction, SIGUSR1_, &handled, 0, 8);
    SC4(NR_rt_sigaction, SIGUSR2_, &handled, 0, 8);
}

static bool rounds(char *stack, int count)
{
    struct spawn s = to_run(SELF, "exit", "3"), bad = to_run("/no/such/file", "exit", "0");
    for (int i = 0; i < count; i++) {
        struct spawn *use = i % 4 == 3 ? &bad : &s;
        long pid = spawn(use, stack);
        if (pid <= 0 || wait_for(pid) != EXITED(use == &s ? 3 : 127)) return false;
    }
    return true;
}

static volatile int threads_failed;
static long rounds_thread(void *arg)
{
    if (!rounds(arg, ROUNDS / THREADS)) threads_failed = 1;
    return 0;
}

static void with_threads(char *stack)
{
    spinning = 1;
    int n = start_threads(spin, NULL, THREADS - 1);
    check("200 rounds from a process with 8 threads", n == THREADS - 1 && rounds(stack, ROUNDS));
    spinning = 0;
    for (int i = 0; i < THREADS - 1; i++) while (tids[i]) nap(1);

    /* the stacks they start programs on: the C library is not thread-safe, so they are made here */
    static char *child_stacks[THREADS];
    int started = 0;
    threads_failed = 0;
    for (int i = 0; i < THREADS; i++) {
        if (!stacks[i]) stacks[i] = malloc(STACK_BYTES);
        child_stacks[i] = malloc(STACK_BYTES);
        if (stacks[i] && child_stacks[i] &&
            clone_call(THREAD_FLAGS, rounds_thread, child_stacks[i], stacks[i] + STACK_BYTES, &tids[i]) > 0) started++;
    }
    for (int i = 0; i < THREADS; i++) while (tids[i]) nap(1);
    check("8 threads that start programs at the same time", started == THREADS && !threads_failed);

    struct spawn s = to_run(SELF, "from-thread", "9");
    long pid = spawn(&s, stack);
    check("execve from a further thread keeps the pid and ends the others", wait_for(pid) == EXITED(9));
}

static void kills(char *stack)
{
    struct spawn s = to_run(SELF, "exit", "0");
    s.kill_self = 1;
    long pid = spawn(&s, stack);
    check("a child that is killed before execve wakes its parent", wait_for(pid) == SIGKILL_);

    s = to_run(SELF, "sleep", "5000");
    pid = spawn(&s, stack);
    SC2(NR_kill, pid, SIGKILL_);
    check("a child is killed after execve", wait_for(pid) == SIGKILL_);

    bool ok = true;
    for (int i = 0; i < KILL_ROUNDS && ok; i++) {
        char delay[8];
        snprintf(delay, sizeof(delay), "%d", i % 7);
        s = to_run(SELF, "parent", delay);
        pid = spawn(&s, stack);
        nap(i % 13);
        SC2(NR_kill, pid, SIGKILL_);
        int status = wait_for(pid);
        ok = pid > 0 && (status == SIGKILL_ || status == EXITED(0));
    }
    check("a parent is killed at every stage", ok);

    static struct c3_spawn req;
    static char *argv[] = { "vforktest", "restricted", NULL };
    req = (struct c3_spawn){ .program = "vforktest", .argv = (const char *const *)argv, .flags = C3_SPAWN_NO_PERMS };
    int child = c3_spawn(&req);
    check("a restricted process may call neither", child > 0 && wait_for(child) == EXITED(0));
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "exit")) return atoi(argv[2]);
    if (!strcmp(mode, "report")) return report(argc, argv);
    if (!strcmp(mode, "sleep")) { nap(atoi(argv[2])); return 0; }
    if (!strcmp(mode, "signals")) return signal_state();
    if (!strcmp(mode, "from-thread")) return from_thread(argv[2]);
    if (!strcmp(mode, "parent")) return sleeping_parent(atoi(argv[2]));
    if (!strcmp(mode, "restricted")) return restricted();
    if (!strcmp(mode, "epoll-before")) return epoll_before();
    if (!strcmp(mode, "epoll")) return epoll_after(atoi(argv[2]), atoi(argv[3]));
    if (!strcmp(mode, "pending")) return pending_state();
    if (!strcmp(mode, "pend-thread")) {
        static struct spawn s;
        s = to_run(SELF, "pending", NULL);
        start_threads(pend_and_exec, &s, 1);
        for (;;) nap(1000);
    }
    if (!strcmp(mode, "robust")) return robust_exec(atoi(argv[2]), argv[3]);

    char *stack = malloc(STACK_BYTES);
    if (!stack) return 1;
    basics(stack);
    actions(stack);
    signals(stack);
    left_behind(stack);
    check("200 rounds", rounds(stack, ROUNDS));
    long before = pages_free_kb();
    rounds(stack, ROUNDS);
    nap(200);
    long after = pages_free_kb();
    check("starting programs leaves no memory behind", before > 0 && before - after < 256);
    with_threads(stack);
    kills(stack);
    nap(1000);
    if (failed) printf("vforktest: %d failed\n", failed);
    else printf("vforktest: all passed\n");
    return failed != 0;
}
