/* TEST PROGRAM (make TESTS=1, tests/cases/47_no_gpu.py): giving the GPU up with C3_drop_gpu (docs/graphics/gpu-device.md,
 * "Giving up the GPU"). No GPU is needed: without one a process that still has the right gets -ENODEV from open()
 * and one that gave it up -EACCES. What a held descriptor or mapping refuses is tried by gputest.
 *
 *   nogputest           all checks, one line each, then "nogputest: all passed"
 *   nogputest open      ends with what open() of /dev/gpu0 says: 1 allowed (or no device), 2 given up
 *   nogputest drop      gives the GPU up, ends with 0 when that worked and the device is then refused */
#include "c3os.h"
#include "clone_thread.h"
#include "c3sys.h"
#include "c3os_syscall.h"
#include "abi.h"

enum { NR_close = 57, NR_openat = 56, NR_nanosleep = 101, NR_exit = 93, NR_exit_group = 94, NR_execve = 221,
       NR_clone = 220, NR_wait4 = 260, NR_sched_yield = 124 };
#define SIGCHLD_      17
#define VFORK_FLAGS_  (0x100 | 0x4000 | SIGCHLD_)
#define EACCES_       (-13)
#define EBUSY_        (-16)

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

/* Is the device refused to this process? Anything else (a descriptor, or -ENODEV without a GPU) is not. */
static bool refused(void)
{
    long fd = SC4(NR_openat, -100, "/dev/gpu0", 2 /* O_RDWR */, 0);
    if (fd >= 0) SC1(NR_close, fd);
    return fd == EACCES_;
}

static long drop(void) { return SC0(C3_drop_gpu); }

static int ended(long pid)
{
    int status = -1;
    return pid > 0 && SC4(NR_wait4, pid, &status, 0, 0) == pid ? status >> 8 : -1;
}

/* C3_spawn of this program; what it ended with */
static int spawned(const char *self, const char *what, uint32_t flags)
{
    const char *argv[] = { "nogputest", what, NULL };
    struct c3_spawn q = { .program = self, .argv = argv, .flags = flags };
    return ended(SC2(C3_spawn, &q, sizeof(q)));
}

static long fork_(long flags) { return SC5(NR_clone, flags, 0, 0, 0, 0); }
static void child_exit(int code) { SC1(NR_exit_group, code); for (;;) {} }

static volatile int stop;
static void idle(void *arg)
{
    while (!stop) {
        int64_t ts[2] = { 0, 5000000 };
        SC2(NR_nanosleep, ts, 0);
    }
    SC1(NR_exit, 0);
}

static void at_once(void *arg) { SC1(NR_exit, 0); }

/* In a child: a thread that has just been joined does not count, however soon the call comes. The number of
 * children in which it did. */
#define JOINS 50
static int refused_after_join(void)
{
    static char stack[8192] __attribute__((aligned(16)));
    static volatile int tid;
    int bad = 0;
    for (int i = 0; i < JOINS; i++) {
        long pid = fork_(SIGCHLD_);
        if (pid == 0) {
            tid = 1;
            if (clone_call(THREAD_FLAGS, at_once, NULL, stack + sizeof(stack), &tid, &tid) <= 0) child_exit(2);
            while (tid) SC0(NR_sched_yield);
            child_exit(drop() != 0);
        }
        bad += ended(pid) != 0;
    }
    return bad;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "open")) return refused() ? 2 : 1;
    if (argc == 2 && !strcmp(argv[1], "drop")) return drop() || !refused() ? 1 : 0;
    const char *self = "nogputest";             /* C3_spawn takes the name, execve() the path */

    check("at first the device is not refused", !refused());
    check("and neither is it to a program it starts", spawned(self, "open", 0) == 1);

    long pid = fork_(SIGCHLD_);
    if (pid == 0) child_exit(drop() || !refused());
    check("a fork() child gives the GPU up", ended(pid) == 0);
    check("... for itself alone: its parent still has it", !refused());
    check("a helper with a rights mask may give it up too", spawned(self, "drop", C3_SPAWN_NO_NET) == 0);

    int bad = refused_after_join();
    if (bad) printf("  refused in %d of %d children\n", bad, JOINS);
    check("a thread that was just joined does not count", !bad);

    static char stack[8192] __attribute__((aligned(16)));
    static volatile int tid = 1;
    bool threaded = clone_call(THREAD_FLAGS, idle, NULL, stack + sizeof(stack), &tid, &tid) > 0;
    check("with a second thread the call is refused (-EBUSY)", threaded && drop() == EBUSY_);
    check("and then nothing is given up", !refused());
    stop = 1;
    while (tid) {                               /* CHILD_CLEARTID: 0 once the thread is gone */
        int64_t ts[2] = { 0, 5000000 };
        SC2(NR_nanosleep, ts, 0);
    }

    check("alone, the call succeeds", drop() == 0);
    check("asking again is no error", drop() == 0);
    check("the device is refused now, to a system program too (-EACCES)", refused());

    pid = fork_(SIGCHLD_);
    if (pid == 0) child_exit(refused() ? 2 : 1);
    check("a fork() child has given it up as well", ended(pid) == 2);
    pid = fork_(VFORK_FLAGS_);
    if (pid == 0) {
        const char *args[] = { "nogputest", "open", NULL }, *env[] = { NULL };
        SC3(NR_execve, "/system/apps/nogputest", args, env);
        child_exit(1);
    }
    check("so has a program loaded with vfork() and execve()", ended(pid) == 2);
    check("and one started with C3_spawn", spawned(self, "open", 0) == 2);

    printf(failed ? "nogputest: %d FAILED\n" : "nogputest: all passed\n", failed);
    return failed != 0;
}
