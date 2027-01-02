/* The pty as seen by processes: the master end is a file descriptor (see docs/system/pty-design.md).
 *
 *   fd = syscall(SYS_PTY_OPEN)                          a new pty ("system" permission)
 *   syscall(SYS_PTY_READ, fd, buf, n, timeout_ms)       output of the session, with a timeout
 *   read(fd, buf, n)                                    the same, waiting for ever; 0 = the session ended
 *   write(fd, buf, n)                                   keys for the session; never waits: returns what fit
 *                                                       into the key buffer, -EAGAIN when nothing did
 *   ioctl(fd, TIOCGWINSZ / TIOCSWINSZ, &ws)             Linux numbers and struct winsize
 *   ioctl(fd, PTY_IOC_SPAWN, line)                      start the session; returns its pid ("system" permission)
 *   ioctl(fd, PTY_IOC_SPAWN_IN, dir)                    an interactive shell that starts in that folder
 *   close(fd)                                           hang up (also done when the process ends)
 *
 * User memory is reached only through copy_to_user / copy_from_user / strncpy_from_user, or arrives as
 * kernel addresses from the read/write path of the process layer. A bad pointer gives -EFAULT and takes
 * nothing out of the pty; a buffer that is good only at its start gets what fits into the good part.
 *
 * What passes through here is what the user types and sees. The two temporary copies in this file (the
 * bounce buffer of SYS_PTY_READ and the command line of a spawn) are wiped before their functions return.
 * The start folder of a spawn is not typed text and lives in a path buffer. */
#include "pty.h"
#include "poll.h"
#include "proc.h"
#include "pathbuf.h"
#include "c3os_syscall.h"
#include "pty_syscall.h"
#include "monocypher.h"                     /* crypto_wipe(): a clear that the compiler does not remove */

/* obj of a master fd: the pty handle + 1 (so that it is never NULL) */
static int handle_of(void *obj) { return (int)(intptr_t)obj - 1; }

static long master_read(void *obj, void *buf, size_t n)
{
    if (!n) return 0;
    for (;;) {
        int r = pty_read(handle_of(obj), buf, n > 0x10000 ? 0x10000 : (int)n, 1000);
        if (r) return r < 0 ? 0 : r;            /* the end of the session reads as end of file */
    }
}

/* Never waits: a terminal that waited here while the session waits for it to read would hang both */
static long master_write(void *obj, const void *buf, size_t n)
{
    if (!n) return 0;
    int r = pty_write(handle_of(obj), buf, n > 0x10000 ? 0x10000 : (int)n);
    return r < 0 ? -C3_EBADF : r ? r : -C3_EAGAIN;
}

/* Start the session. The command line may hold what the user typed: it is wiped on every way out. */
static long master_spawn(int h, uint64_t arg, struct proc *p)
{
    char line[128];
    long r = 0;
    line[0] = 0;
    if (arg) r = strncpy_from_user(p, line, arg, sizeof(line));
    if (r >= 0) {
        r = pty_spawn(h, line);
        if (r < 0) r = -C3_EAGAIN;              /* a session is running already, or no task is free */
    }
    crypto_wipe(line, sizeof(line));
    return r;
}

/* Start an interactive shell in the caller's folder. The path goes through the checks of an open for reading
 * (the sandbox rules of the caller, links followed), so it shows nobody a folder it may not see; entering it is
 * then the shell's own cd, with the rights of the user. A folder that is refused, missing or too long is not an
 * error: the shell starts in home. */
static long master_spawn_in(int h, uint64_t arg, struct proc *p)
{
    PATH_BUF(dir);
    if (!dir) return -C3_ENOMEM;
    long r = arg ? user_path(p, arg, dir, PERM_ACC_READ, 0) : -C3_ENOENT;
    if (r == -C3_EFAULT || r == -C3_ENOMEM) return r;
    r = pty_spawn_in(h, r ? NULL : dir);
    return r < 0 ? -C3_EAGAIN : r;
}

static long master_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    int h = handle_of(obj), cols, rows, r;
    struct winsize ws;
    switch (req) {
    case TIOCGWINSZ:
        if (pty_get_winsize(h, &cols, &rows)) return -C3_EBADF;
        ws = (struct winsize){ (uint16_t)rows, (uint16_t)cols, 0, 0 };
        return copy_to_user(p, arg, &ws, sizeof(ws)) ? -C3_EFAULT : 0;
    case TIOCSWINSZ:
        if (copy_from_user(p, &ws, arg, sizeof(ws))) return -C3_EFAULT;
        return pty_set_winsize(h, ws.ws_col, ws.ws_row) ? -C3_EINVAL : 0;
    case PTY_IOC_SPAWN:
    case PTY_IOC_SPAWN_IN:
        /* Checked on the caller itself, not on how it got the fd: a master fd may have been inherited or
         * handed over by a process that was allowed to open it */
        if (!p->is_system && (r = perm_check(p, PERM_SYSTEM)) < 0) return r;
        pty_developer(h, p->is_system && !p->restrict_level && !p->deny);
        return req == PTY_IOC_SPAWN ? master_spawn(h, arg, p) : master_spawn_in(h, arg, p);
    default:
        return -C3_ENOTTY;
    }
}

static void master_close(void *obj) { pty_close(handle_of(obj)); }

static unsigned master_poll(void *obj) { return pty_poll(handle_of(obj)); }

static const struct fdops master_ops = { .read = master_read, .write = master_write, .ioctl = master_ioctl,
                                         .close = master_close, .poll = master_poll };

/* A shell runs outside the sandbox with the user's full rights, so handing out ptys is a "system" right */
static long sys_pty_open(struct proc *p, const uint64_t *a)
{
    int h = pty_open();
    if (h < 0) return -C3_ENOMEM;
    int fd = proc_fd_install(p, &master_ops, (void *)(intptr_t)(h + 1));
    if (fd < 0) pty_close(h);
    return fd;
}
SYSCALL(SYS_PTY_OPEN, PERM_SYSTEM, sys_pty_open);

static long sys_pty_read(struct proc *p, const uint64_t *a)
{
    struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f || f->ops != &master_ops) return -C3_EBADF;
    char buf[1024];
    uint64_t uaddr = a[1], left = a[2];
    uint32_t timeout = (uint32_t)a[3];
    long total = 0, err = 0;
    size_t used = 0;                            /* how much of buf has held output */
    while (left) {
        /* Look at the destination before taking bytes out of the pty, so a bad pointer loses no output:
         * a piece is at most 1 KB, so it lies in this page and perhaps the start of the next one */
        size_t want = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
        size_t in_page = PAGE_SIZE - (size_t)(uaddr & (PAGE_SIZE - 1));
        if (!user_page(p, uaddr, true)) { err = -C3_EFAULT; break; }
        if (want > in_page && !user_page(p, uaddr + in_page, true)) want = in_page;
        int r = pty_read(handle_of(f->obj), buf, (int)want, timeout);
        if (r <= 0) {                           /* nothing more now, or the session ended: then what was
                                                   read so far, and 0 the next time */
            if (r == 0 && !total) err = -C3_EAGAIN;
            break;
        }
        if ((size_t)r > used) used = (size_t)r;
        if (copy_to_user(p, uaddr, buf, (size_t)r)) { total = 0; err = -C3_EFAULT; break; }
        uaddr += (uint64_t)r; left -= (uint64_t)r; total += r;
        timeout = 0;                            /* only the first byte is waited for */
    }
    crypto_wipe(buf, used);                     /* the one way out: output of the session does not stay on
                                                   the kernel stack */
    return total ? total : err;
}
SYSCALL(SYS_PTY_READ, PERM_NONE, sys_pty_read);
