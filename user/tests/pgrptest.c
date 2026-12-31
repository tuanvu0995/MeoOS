/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): process groups and the terminal's Ctrl-C (proc/pgrp.c).
 *
 *   pgrptest            all checks, one line each, then "pgrptest: all passed"
 *   pgrptest fg         hands the terminal to a child's group and waits: type Ctrl-C. Says how the child ended
 *   pgrptest gone       hands the terminal to a child that then ends: type Ctrl-C. Goes on and takes it back
 *   pgrptest stuck      the same, but it does not ignore SIGINT as a shell does: Ctrl-C ends it
 *   pgrptest hold       holds as many numbers of ended group leaders as it can, says how many, and waits
 *   pgrptest script     stays in the foreground itself with a child: type Ctrl-C, which ends both
 *   pgrptest sleep      what those start: says the group it is in and sleeps
 */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

#define SC(nr, a, b, c, d) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
enum { NR_nanosleep = 101, NR_getpid = 172, NR_clone = 220, NR_exit_group = 94, NR_wait4 = 260, NR_rt_sigaction = 134 };
enum { ESRCH_ = 3, EPERM_ = 1, SIGINT_ = 2 };

static int failed;
static void check(const char *what, int ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC(NR_nanosleep, ts, 0, 0, 0);
}

static void ignore_sigint(void)
{
    uint64_t action[4] = { 1 /* SIG_IGN */ };
    SC(NR_rt_sigaction, SIGINT_, action, 0, 8);
}

static int me(void) { return (int)SC(NR_getpid, 0, 0, 0, 0); }

static int start(const char *mode, int group)
{
    const char *argv[] = { "pgrptest", mode, NULL };
    struct c3_spawn_fd fds[3] = { { 0, 0 }, { 1, 1 }, { 2, 2 } };
    struct c3_spawn req = { .program = "pgrptest", .argv = argv, .fds = fds, .fd_count = 3, .group = group };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

static void checks(void)
{
    int self = me();
    check("the program leads its group, which has the terminal", getpgid(0) == self && tcgetpgrp(0) == self);

    int plain = start("sleep", 0);
    check("a child is in its parent's group", getpgid(plain) == self);
    int lead = start("sleep", C3_SPAWN_NEW_GROUP);
    check("or leads one of its own from the start", getpgid(lead) == lead);
    int second = start("sleep", lead);
    check("or joins a child's", second > 0 && getpgid(second) == lead);
    check("but no stranger's", start("sleep", 1) == -EPERM_ && setpgid(plain, 1) == -EPERM_);
    check("nor is the group of a stranger told", getpgid(1) == -ESRCH_);
    check("setpgid() moves a child", setpgid(plain, lead) == 0 && getpgid(plain) == lead && setpgid(plain, 0) == 0 &&
          getpgid(plain) == plain);

    check("one signal reaches the whole group", killpg(lead, SIGINT_) == 0);
    check("and each says which ended it", ended(second) == SIGINT_);
    int third = start("sleep", lead);                   /* its leader has ended and was not waited for */
    check("a group can be joined while its leader waits to be collected", third > 0 && getpgid(third) == lead);
    check("the leader ended by the signal too", ended(lead) == SIGINT_);
    check("and while another member holds it", start("sleep", lead) > 0);
    killpg(lead, 9);
    while (waitpid(-1, NULL, 0) > 0 && getpgid(plain) != plain) { }
    killpg(plain, 9);
    while (waitpid(-1, NULL, 0) > 0) { }
    check("a group with nobody left is gone", start("sleep", lead) == -EPERM_ && killpg(lead, 0) == -ESRCH_);

    long child = SC(NR_clone, 17 /* SIGCHLD */, 0, 0, 0);
    if (child == 0) {
        int own = me(), good = getpgid(0) == self && setpgid(0, 0) == 0 && getpgid(0) == own;
        good = good && tcsetpgrp(0, own) == -EPERM_;    /* beside the foreground: it does not take the terminal */
        SC(NR_exit_group, good ? 0 : 1, 0, 0, 0);
    }
    check("fork() passes the group on; a child beside the foreground does not get the terminal by itself",
          ended((int)child) == 0);

    int held = start("sleep", C3_SPAWN_NEW_GROUP);
    check("the terminal goes to a child's group and comes back",
          tcsetpgrp(0, held) == 0 && tcgetpgrp(0) == held && tcsetpgrp(0, self) == 0 && tcgetpgrp(0) == self);
    check("not to a stranger's", tcsetpgrp(0, 1) == -EPERM_);
    proc_kill(held);
    ended(held);

    int app = app_launch("pgrptest sleep"), group = -1;
    for (int i = 0; i < 50 && group < 0; i++, nap(100)) group = getpgid(app);
    check("an app that is launched leads a group of its own", app > 0 && group == app);
    proc_kill(app);
}

/* Pairs of a leader that ends and a member that keeps its number, until no more can be started, then whatever is left */
static int hold(void)
{
    int n = 0, lead, member = 0;
    while ((lead = start("end", C3_SPAWN_NEW_GROUP)) > 0) {
        member = start("sleep", lead);
        ended(lead);
        if (member <= 0) break;
        n++;
    }
    while (start("sleep", 0) > 0) { }           /* a pair needs two slots: one may be left */
    printf("pgrptest: holding %d numbers\n", n);
    nap(15000);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "sleep")) { nap(20000); return 0; }
    if (!strcmp(mode, "end")) return 0;
    if (!strcmp(mode, "hold")) return hold();
    if (!strcmp(mode, "fg")) {
        ignore_sigint();
        int child = start("sleep", C3_SPAWN_NEW_GROUP);
        tcsetpgrp(0, child);
        printf("pgrptest: waiting\n");
        int status = ended(child);
        tcsetpgrp(0, getpgid(0));
        printf("pgrptest: child ended by %d, I go on\n", status);
        return 0;
    }
    if (!strcmp(mode, "gone") || !strcmp(mode, "stuck")) {
        if (!strcmp(mode, "gone")) ignore_sigint();
        int child = start("sleep", C3_SPAWN_NEW_GROUP);
        tcsetpgrp(0, child);
        proc_kill(child);
        ended(child);
        printf("pgrptest: waiting\n");
        nap(3000);
        int back = tcsetpgrp(0, getpgid(0));
        printf("pgrptest: terminal back %d, I go on\n", back);
        return 0;
    }
    if (!strcmp(mode, "script")) {
        int child = start("sleep", 0);
        printf("pgrptest: waiting\n");
        ended(child);
        printf("pgrptest: not reached\n");
        return 0;
    }
    checks();
    if (failed) printf("pgrptest: %d failed\n", failed);
    else printf("pgrptest: all passed\n");
    return failed ? 1 : 0;
}
