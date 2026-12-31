/* SYS_TTY_OPEN: the terminal behind a command as a descriptor, for a program whose input is a pipe or a file
 * and that still needs the keys, as a pager does. Reading gives what the shell hands on (include/shell.h). */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "pty.h"
#include "pty_syscall.h"
#include "shell.h"

static long console_read(void *obj, void *buf, size_t n)
{
    struct tty *t = obj;
    if (!n) return 0;
    return app_tty_under(t) ? app_console_read(t, buf, (int)n) : sh_console_read(t, buf, (int)n);
}

static long console_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    struct tty *t = obj;
    if (req != TIOCGWINSZ) return -C3_ENOTTY;
    int cols = 80, rows = 24;                       /* a terminal that cannot say (serial console) */
    struct tty *under = app_tty_under(t);
    tty_winsize(under ? under : sh_console(t), &cols, &rows);
    struct winsize ws = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
    return copy_to_user(p, arg, &ws, sizeof(ws)) ? -C3_EFAULT : 0;
}

static const struct fdops console_ops = { .read = console_read, .ioctl = console_ioctl };

static long sys_tty_open(struct proc *p, const uint64_t *a)
{
    struct tty *t = current_task->tty;
    if (!t || !(app_tty_under(t) ? app_console_open(t) : sh_console_open(t))) return -C3_ENOTTY;
    return proc_fd_install(p, &console_ops, t);
}
SYSCALL(SYS_TTY_OPEN, PERM_NONE, sys_tty_open);
