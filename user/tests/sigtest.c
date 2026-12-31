/* TEST PROGRAM (user/tests): signals through the Linux system calls, driven by tools/proc-test.py. Its children
 * are itself.
 *   sigtest             all checks
 * Children: "sigtest poke <pid>" sends SIGUSR1 to pid after a moment, "sigtest wait" sleeps, "sigtest hostile"
 * returns from a frame it has made up and must be ended. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "spin.h"
#include "c3sys.h"

enum { NR_read = 63, NR_write = 64, NR_close = 57, NR_ppoll = 73, NR_nanosleep = 101, NR_kill = 129, NR_tgkill = 131,
       NR_sigaltstack = 132, NR_rt_sigsuspend = 133, NR_rt_sigaction = 134, NR_rt_sigprocmask = 135,
       NR_rt_sigpending = 136, NR_rt_sigreturn = 139, NR_getpid = 172 };
enum { NR_pselect6 = 72, NR_socket = 198, NR_recvfrom = 207, NR_setsockopt = 208 };
enum { SIGINT_ = 2, SIGBUS_ = 7, SIGUSR1_ = 10, SIGSEGV_ = 11, SIGUSR2_ = 12, SIGPIPE_ = 13, SIGTERM_ = 15,
       SIGCHLD_ = 17 };
enum { NR_clone = 220, NR_gettid = 178, NR_sched_yield = 124, NR_wait4 = 260 };
enum { EPERM_ = 1, EINTR_ = 4, EINVAL_ = 22, EPIPE_ = 32 };
enum { BLOCK = 0, UNBLOCK = 1 };
#define SA_SIGINFO_ 4u
#define SA_ONSTACK_ 0x08000000u
#define SA_RESTART_ 0x10000000u
#define BIT(n)      (1ull << ((n) - 1))

#define SC(nr, a, b, c, d) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

struct action { void (*handler)(int, void *, void *); uint64_t flags, restorer, mask; };
struct stack { void *sp; int flags, pad; uint64_t size; };

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static volatile int got, last_sig, last_code, last_pid, on_alt;
static char alt[16384] __attribute__((aligned(16)));

static void note(int sig, void *info, void *context)
{
    const int32_t *i = info;
    char here;
    got++;
    last_sig = sig;
    last_code = i[2];
    last_pid = i[4];
    on_alt = &here >= alt && &here < alt + sizeof(alt);
    /* the handler may use the FP registers as it likes: the interrupted code gets its own back */
    test_fp_trash();
}

static volatile int handler_rounding;
static void sees_rounding(int sig, void *info, void *context)
{
    handler_rounding = test_rounding();
    test_round_to_zero(0);
}

/* A fault: go on behind the instruction that made it (the pc is in the machine context of the frame) */
static void skip(int sig, void *info, void *context)
{
    (void)info;
    got++;
    last_sig = sig;
    *uc_pc(context) += FAULT_STORE_BYTES;
}

static int set(int sig, void (*handler)(int, void *, void *), uint64_t flags)
{
    struct action a = { handler, flags | SA_SIGINFO_, 0, 0 };
    return (int)SC(NR_rt_sigaction, sig, &a, 0, 8);
}

static int mask(int how, uint64_t bits) { return (int)SC(NR_rt_sigprocmask, how, &bits, 0, 8); }

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC(NR_nanosleep, ts, 0, 0, 0);
}

static int start(const char *mode, const char *arg)
{
    const char *argv[] = { "sigtest", mode, arg, NULL };
    struct c3_spawn req = { .program = "sigtest", .argv = argv };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

static int poke(int pid)
{
    char text[12];
    snprintf(text, sizeof(text), "%d", pid);
    return start("poke", text);
}

static void handlers(void)
{
    int pid = (int)SC(NR_getpid, 0, 0, 0, 0);
    struct action old = { 0 };
    CHECK("rt_sigaction keeps what it is given", set(SIGUSR1_, note, 0) == 0 &&
          SC(NR_rt_sigaction, SIGUSR1_, 0, &old, 8) == 0 && old.handler == note && (old.flags & SA_SIGINFO_));
    CHECK("SIGKILL cannot be handled", set(9, note, 0) == -EINVAL_);
    got = 0;
    uint64_t kept = 0x1234567890abcdefull, after = 0, reg = 0;
    long sent = test_kill_keeping(pid, SIGUSR1_, kept, &reg, &after);
    CHECK("a handler runs before kill returns", got == 1 && last_sig == SIGUSR1_ && sent == 0 && last_pid == pid);
    CHECK("registers and FP registers come back", reg == 77 && after == kept);

    set(SIGUSR1_, sees_rounding, 0);
    test_round_to_zero(1);
    SC(NR_kill, pid, SIGUSR1_, 0, 0);
    int back = test_rounding();
    test_round_to_zero(0);
    CHECK("a handler starts with the rounding mode Linux gives it, and the program's own comes back",
          handler_rounding == TEST_HANDLER_ROUNDING && back == 1);
    set(SIGUSR1_, note, 0);

    mask(BLOCK, BIT(SIGUSR1_));
    SC(NR_kill, pid, SIGUSR1_, 0, 0);
    SC(NR_kill, pid, SIGUSR1_, 0, 0);
    uint64_t pending = 0;
    CHECK("blocked: pending, not run", got == 1 && SC(NR_rt_sigpending, &pending, 8, 0, 0) == 0 && (pending & BIT(SIGUSR1_)));
    mask(UNBLOCK, BIT(SIGUSR1_));
    CHECK("unblocked: run once", got == 2);

    struct stack ss = { alt, 0, 0, sizeof(alt) };
    CHECK("sigaltstack", SC(NR_sigaltstack, &ss, 0, 0, 0) == 0);
    set(SIGUSR2_, note, SA_ONSTACK_);
    SC(NR_tgkill, pid, pid, SIGUSR2_, 0);
    CHECK("a handler on the alternate stack", got == 3 && on_alt && last_sig == SIGUSR2_ && last_code == -6);

    set(SIGSEGV_, skip, 0);
    got = 0;
    test_store_null();
    CHECK("a fault is handled, and the program goes on", got == 1 && last_sig == SIGSEGV_);
    set(SIGSEGV_, (void (*)(int, void *, void *))0, 0);
}

static void waits(void)
{
    int p[2];
    char c;
    int pid = (int)SC(NR_getpid, 0, 0, 0, 0);
    pipe2(p, 0);
    set(SIGUSR1_, note, 0);
    got = 0;
    int child = poke(pid);
    long r = SC(NR_read, p[0], &c, 1, 0);
    CHECK("a signal from another process ends a read with EINTR", r == -EINTR_ && got == 1 && last_pid == child);
    ended(child);

    struct c3_pollfd set_of = { p[0], C3_POLLIN, 0 };
    child = poke(pid);
    r = c3_syscall(NR_ppoll, (long)&set_of, 1, 0, 0, 8, 0);
    CHECK("and a ppoll", r == -EINTR_ && got == 2);
    ended(child);

    int64_t ts[2] = { 10, 0 }, rem[2] = { 0, 0 };
    child = poke(pid);
    r = SC(NR_nanosleep, ts, rem, 0, 0);
    CHECK("and a sleep, which says what is left", r == -EINTR_ && rem[0] > 0 && got == 3);
    ended(child);

    mask(BLOCK, BIT(SIGUSR1_));
    child = poke(pid);
    ended(child);
    uint64_t none = 0;
    CHECK("sigsuspend lets a blocked signal through", got == 3 && SC(NR_rt_sigsuspend, &none, 8, 0, 0) == -EINTR_ && got == 4);
    mask(UNBLOCK, BIT(SIGUSR1_));

    /* what Linux never makes again, also for a handler with SA_RESTART (make -j waits for its jobs this way) */
    set(SIGCHLD_, note, SA_RESTART_);
    mask(BLOCK, BIT(SIGCHLD_));
    got = 0;
    child = start("wait", "");
    uint64_t reading[1] = { 1ull << p[0] }, open_all = 0, with_mask[2] = { (uint64_t)&open_all, 8 };
    int64_t five[2] = { 5, 0 };
    r = c3_syscall(NR_pselect6, p[0] + 1, (long)reading, 0, 0, (long)five, (long)with_mask);
    CHECK("pselect is not started again after a SA_RESTART handler", r == -EINTR_ && got == 1);
    ended(child);
    mask(UNBLOCK, BIT(SIGCHLD_));
    set(SIGCHLD_, (void (*)(int, void *, void *))0, 0);     /* the next checks count their own signal alone */

    int sock = (int)SC(NR_socket, 2 /* AF_INET */, 2 /* SOCK_DGRAM */, 0, 0);
    set(SIGUSR1_, note, SA_RESTART_);
    got = 0;
    CHECK("a socket with a time limit",
          sock >= 0 && c3_syscall(NR_setsockopt, sock, 1 /* SOL_SOCKET */, 20 /* SO_RCVTIMEO */, (long)five, 16, 0) == 0);
    child = poke(pid);
    r = c3_syscall(NR_recvfrom, sock, (long)&c, 1, 0, 0, 0);
    CHECK("its receive is not started again either", r == -EINTR_ && got == 1);
    ended(child);
    vfs_close(sock);

    set(SIGCHLD_, note, SA_RESTART_);
    got = 0;
    child = start("wait", "");
    nap(500);
    CHECK("SIGCHLD when a child can be waited for", got >= 1 && last_sig == SIGCHLD_ && last_pid == child && ended(child) == 0);
    set(SIGCHLD_, (void (*)(int, void *, void *))0, 0);

    set(SIGPIPE_, note, 0);
    got = 0;
    vfs_close(p[0]);
    CHECK("SIGPIPE for a write nobody reads, when asked for", SC(NR_write, p[1], "x", 1, 0) == -EPIPE_ && got == 1);
    vfs_close(p[1]);
}

/* ---- a thread that only computes, sent 10000 signals by another ---- */
#define THREAD_FLAGS  (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x100000 | 0x200000)
#define SENDS         10000


static volatile int stop_spinning, handled, spinner_tid, sender_tid;
static char sender_stack[8192] __attribute__((aligned(16)));

static void count(int sig, void *info, void *context)
{
    (void)info; (void)context; (void)sig;
    handled++;
    test_fp_trash();
}

static void send_many(void *arg)
{
    int pid = (int)SC(NR_getpid, 0, 0, 0, 0);
    nap(50);
    for (int i = 0; i < SENDS; i++) {
        int before = handled;
        SC(NR_tgkill, pid, spinner_tid, SIGUSR1_, 0);
        for (int w = 0; w < 1000000 && handled == before; w++) SC(NR_sched_yield, 0, 0, 0, 0);
        if (handled == before) break;
    }
    stop_spinning = 1;
}

static void compute(void)
{
    set(SIGUSR1_, count, 0);
    spinner_tid = (int)SC(NR_gettid, 0, 0, 0, 0);
    handled = stop_spinning = 0;
    long sender = test_clone(THREAD_FLAGS, sender_stack + sizeof(sender_stack), &sender_tid, &sender_tid,
                             (void *)send_many, NULL);
    long lost = sender > 0 ? spin_check(&stop_spinning) : -1;
    if (lost || handled != SENDS) printf("     register %d, handled %d\n", (int)lost, handled);
    CHECK("10000 signals to a thread that only computes: each handled, no register changed", !lost && handled == SENDS);
}

/* ---- what a review found ---- */
enum { NR_exit = 93, NR_exit_group = 94, NR_futex = 98, NR_tkill = 130, NR_rt_sigtimedwait = 137, ESRCH_ = 3 };
#define FUTEX_WAIT_P  128
#define FUTEX_WAKE_P  129
#define SA_NODEFER_   0x40000000u

static int gettid_(void) { return (int)SC(NR_gettid, 0, 0, 0, 0); }

static long thread_on(char *stack, size_t size, volatile int *tid, void (*fn)(void *), void *arg)
{
    return test_clone(THREAD_FLAGS, stack + size, tid, tid, (void *)fn, arg);
}

/* The handler raises its own signal for ever: the alternate stack fills up */
static void again(int sig, void *info, void *context)
{
    (void)info; (void)context;
    SC(NR_tkill, gettid_(), sig, 0, 0);
}

static volatile uint64_t fault_addr, fault_pc;
static void where(int sig, void *info, void *context)
{
    (void)sig;
    fault_addr = ((uint64_t *)info)[2];
    fault_pc = *uc_pc(context);
    *uc_pc(context) += ILLEGAL_BYTES;
}

static volatile int orphan_told;
static void told(int sig, void *info, void *context) { (void)sig; (void)info; (void)context; orphan_told = 1; }
static char orphan_stack[8192] __attribute__((aligned(16)));
static volatile int orphan_tid;
static void orphan(void *arg)
{
    (void)arg;
    for (int i = 0; i < 1000 && !orphan_told; i++) nap(10);
    SC(NR_exit_group, orphan_told ? 3 : 4, 0, 0, 0);
}

static void reviewed(void)
{
    int pid = (int)SC(NR_getpid, 0, 0, 0, 0);
    int child = start("deep", "");
    CHECK("an alternate stack that overflows ends the process, and writes nothing below it", ended(child) == SIGSEGV_);

    set(4, where, 0);                                       /* SIGILL */
    fault_addr = fault_pc = 0;
    test_illegal();
    CHECK("si_addr of SIGILL is the instruction", fault_pc && fault_addr == fault_pc);

    CHECK("tgkill looks at the process", SC(NR_tgkill, pid + 1, pid, 0, 0) == -ESRCH_);

    child = start("headless", "");
    nap(300);
    SC(NR_kill, child, SIGUSR1_, 0, 0);
    CHECK("a signal for a process whose first thread has ended reaches another", ended(child) == 3 << 8);

    set(SIGUSR1_, note, SA_RESTART_);
    static volatile int word;
    int64_t ten[2] = { 10, 0 };
    int poker = poke(pid);
    long r = c3_syscall(NR_futex, (long)&word, FUTEX_WAIT_P, 0, (long)ten, 0, 0);
    CHECK("a futex wait with a relative timeout is not started again", r == -EINTR_);
    ended(poker);

    set(SIGUSR1_, note, 0);
    poker = poke(pid);
    r = c3_syscall(NR_futex, (long)&word, FUTEX_WAIT_P, 0, 0, 0, 0);
    CHECK("a signal ends a futex wait without a timeout", r == -EINTR_);
    ended(poker);

    mask(BLOCK, BIT(SIGUSR1_));
    uint64_t wanted = BIT(SIGUSR1_);
    poker = poke(pid);
    r = c3_syscall(NR_rt_sigtimedwait, (long)&wanted, 0, (long)ten, 8, 0, 0);
    CHECK("sigtimedwait is woken by what it waits for", r == SIGUSR1_);
    ended(poker);
    mask(UNBLOCK, BIT(SIGUSR1_));

    const char *argv[] = { "sigtest", "raise", NULL };
    struct c3_spawn req = { .program = "sigtest", .argv = argv, .flags = C3_SPAWN_NO_PERMS };
    child = c3_spawn(&req);
    CHECK("a process without permissions can raise a signal to itself, and signal nobody else", child > 0 && ended(child) == 5 << 8);
}

/* A SIGSEGV handler that changes the pc: execution goes on somewhere else, with the registers it had */
__attribute__((noinline, used)) static long landing(void) { return 42; }
static void elsewhere(int sig, void *info, void *context)
{
    (void)sig; (void)info;
    *uc_pc(context) = (uint64_t)(uintptr_t)landing;            /* returns to the faulting function's caller */
}
__attribute__((noinline)) static long fault_and_land(volatile long *nowhere)
{
    long v = *nowhere;
    return v + 1;
}

static void moved_pc(void)
{
    long *volatile nowhere = NULL;     /* the compiler must not see the NULL: it would make the load a trap */
    set(SIGSEGV_, elsewhere, 0);
    CHECK("a handler that changes the pc goes on there", fault_and_land(nowhere) == 42);
    set(SIGSEGV_, (void (*)(int, void *, void *))0, 0);
}

/* ---- a collector's stop and resume ----
 * SIGUSR1 to a thread: its handler reads the registers, says so, and waits in sigsuspend() for SIGUSR2. Eight
 * computing threads on two cores, all stopped and all resumed, 1000 times. */
#define WORKERS 8
#define STOPS   1000
#define MAGIC   0x5afe000000000000ull

static char worker_stack[WORKERS][16384] __attribute__((aligned(16)));
static volatile int worker_tid[WORKERS], workers_leave;
static volatile int stopped, resumed, seen_wrong;

static void count_up(volatile int *word)
{
    __atomic_add_fetch(word, 1, __ATOMIC_SEQ_CST);
    SC(NR_futex, word, FUTEX_WAKE_P, 1, 0);
}

static void wait_for_count(volatile int *word, int want)
{
    int now;
    while ((now = *word) < want) SC(NR_futex, word, FUTEX_WAIT_P, now, 0);
}

static void stop_here(int sig, void *info, void *context)
{
    (void)sig; (void)info;
    uint64_t x19 = uc_held(context, 0), x20 = uc_held(context, 1), sp = uc_sp(context);
    /* a worker holds its number in one register and its complement in another while it is in its loop */
    if ((x19 & ~0xffull) == MAGIC && (x20 != ~x19 || !sp)) seen_wrong = 1;
    count_up(&stopped);
    uint64_t all_but_resume = ~BIT(SIGUSR2_);
    SC(NR_rt_sigsuspend, &all_but_resume, 8, 0, 0);
    count_up(&resumed);
}
static void resume_here(int sig, void *info, void *context) { (void)sig; (void)info; (void)context; }

static void worker(void *arg)
{
    uint64_t mine = MAGIC | (uint64_t)(uintptr_t)arg;
    test_worker_loop(&workers_leave, mine);
}

static void collector(void)
{
    int pid = (int)SC(NR_getpid, 0, 0, 0, 0);
    struct action a = { stop_here, SA_SIGINFO_ | SA_RESTART_, 0, BIT(SIGUSR2_) };
    SC(NR_rt_sigaction, SIGUSR1_, &a, 0, 8);
    set(SIGUSR2_, resume_here, SA_RESTART_);
    int started = 0;
    for (int i = 0; i < WORKERS; i++)
        started += thread_on(worker_stack[i], sizeof(worker_stack[i]), &worker_tid[i], worker, (void *)(uintptr_t)i) > 0;
    nap(50);
    int ids[WORKERS];
    for (int i = 0; i < WORKERS; i++) ids[i] = worker_tid[i];
    int rounds = 0;
    for (int n = 1; started == WORKERS && n <= STOPS; n++) {
        for (int i = 0; i < WORKERS; i++) SC(NR_tgkill, pid, ids[i], SIGUSR1_, 0);
        wait_for_count(&stopped, n * WORKERS);
        for (int i = 0; i < WORKERS; i++) SC(NR_tgkill, pid, ids[i], SIGUSR2_, 0);
        wait_for_count(&resumed, n * WORKERS);
        rounds++;
    }
    workers_leave = 1;
    for (int i = 0; i < WORKERS; i++)
        for (int w = 0; w < 2000 && worker_tid[i]; w++) nap(5);
    CHECK("8 threads stopped and resumed 1000 times, their registers read each time", rounds == STOPS && !seen_wrong);
}

static void children(void)
{
    int child = start("wait", "long");
    CHECK("a child without a handler is ended by a signal", SC(NR_kill, child, SIGTERM_, 0, 0) == 0 && ended(child) == SIGTERM_);
    child = start("wait", "long");
    CHECK("and SIGKILL as 9", SC(NR_kill, child, 9, 0, 0) == 0 && ended(child) == 9);
    set(SIGUSR1_, note, 0);
    child = start("wait", "long");
    int poker = poke((int)SC(NR_getpid, 0, 0, 0, 0)), status = 0;
    CHECK("a signal interrupts wait4 for a child that still runs", SC(NR_wait4, child, &status, 0, 0) == -EINTR_);
    ended(poker);
    SC(NR_kill, child, 9, 0, 0);
    ended(child);
    child = start("hostile", "");
    CHECK("a made-up signal frame ends only its maker", ended(child) == 11);
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "poke")) {
        nap(100);
        return (int)SC(NR_kill, atoi(argv[2]), SIGUSR1_, 0, 0) != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "wait")) {
        nap(argc > 2 && argv[2][0] ? 10000 : 50);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "hostile")) {
        static uint64_t frame[800] __attribute__((aligned(16)));    /* sp and pc of the kernel */
        test_hostile_sigreturn(frame);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "deep")) {
        static char small[5120] __attribute__((aligned(16)));
        struct stack ss = { small, 0, 0, sizeof(small) };
        SC(NR_sigaltstack, &ss, 0, 0, 0);
        set(SIGUSR1_, again, SA_ONSTACK_ | SA_NODEFER_);
        SC(NR_tkill, gettid_(), SIGUSR1_, 0, 0);
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "headless")) {
        set(SIGUSR1_, told, 0);
        thread_on(orphan_stack, sizeof(orphan_stack), &orphan_tid, orphan, NULL);
        SC(NR_exit, 0, 0, 0, 0);                            /* the first thread only */
    }
    if (argc > 1 && !strcmp(argv[1], "raise")) {
        got = 0;
        set(SIGUSR1_, note, 0);
        SC(NR_tkill, gettid_(), SIGUSR1_, 0, 0);
        /* and nobody else: not its parent, not init */
        int refused = SC(NR_kill, SC(173, 0, 0, 0, 0), SIGUSR1_, 0, 0) == -EPERM_ && SC(NR_kill, 1, 9, 0, 0) == -EPERM_;
        return got == 1 && refused ? 5 : 6;
    }
    handlers();
    waits();
    compute();
    reviewed();
    moved_pc();
    collector();
    children();
    printf(bad ? "sigtest: %d failed\n" : "sigtest: all passed\n", bad);
    return bad;
}
