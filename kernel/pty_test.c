/* Test-only kernel code for tools/pty-test.py. This file is empty unless the kernel is built with
 * -DPTY_TEST, which the test does in a build directory of its own:
 *
 *     make BUILD=build-arm64/ptytest TESTS=1 OPT="-O2 -DPTY_TEST"
 *
 * It exists because two things cannot be seen from a program otherwise: every program in the system image
 * is a system app that never reaches the permission hook, so PTY_TEST_UNPRIV turns the caller into an
 * ordinary one (the sandbox, kernel/sandbox.c, then refuses it the "system" permission); and
 * PTY_TEST_TTYSIZE reads the size of the pty behind the caller's terminal for comparison with what
 * ioctl(0, TIOCGWINSZ) reports. */
#ifdef PTY_TEST
#include "pty.h"
#include "proc.h"
#include "c3os_syscall.h"
#include "pty_syscall.h"

static long sys_pty_test(struct proc *p, const uint64_t *a)
{
    int cols, rows;
    switch (a[0]) {
    case PTY_TEST_UNPRIV:
        p->is_system = false;
        p->manifest = NULL;                     /* it points into the system image: not for proc_destroy() to free */
        return 0;
    case PTY_TEST_TTYSIZE:
        /* A program started by a shell has a tty of its own in front of the shell's (kernel/app.c), which
         * tty_winsize() does not see through: ask on behalf of the shell that waits for it */
        for (struct task *t = current_task; t != &tasks[0]; t = &tasks[t->parent])
            if (tty_winsize(t->tty, &cols, &rows)) return (long)cols << 16 | rows;
        return -C3_ENOTTY;
    }
    return -C3_EINVAL;
}
SYSCALL(SYS_PTY_TEST, PERM_NONE, sys_pty_test);
#endif
