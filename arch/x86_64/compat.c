/* The calls that only x86-64 Linux has, which C libraries and programs of other toolchains still make. The
 * kernel's own calls are the newer forms (openat, dup3, ppoll, ...): most of these are those with other
 * arguments, and are passed on to them, so that restriction levels and permission checks are the same. Reached
 * only for a number that abi.h's table does not have (user.c). */
#include "kernel.h"
#include "proc.h"
#include "c3os_syscall.h"
#include "abi.h"
#include "arch.h"

#define AT_FDCWD            ((uint64_t)-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define F_GETFD             1
#define O_WRONLY_           1
#define O_CREAT_            0100
#define O_TRUNC_            01000
#define ARCH_SET_FS         0x1002
#define ARCH_GET_FS         0x1003

/* x86-64 numbers that have no row in abi.h */
enum { X_open = 2, X_stat = 4, X_lstat = 6, X_poll = 7, X_access = 21, X_pipe = 22, X_select = 23, X_dup2 = 33,
       X_fork = 57, X_vfork = 58, X_rename = 82, X_mkdir = 83, X_rmdir = 84, X_creat = 85, X_link = 86, X_unlink = 87, X_symlink = 88,
       X_readlink = 89, X_chmod = 90, X_chown = 92, X_lchown = 94, X_mknod = 133, X_arch_prctl = 158, X_time = 201,
       X_getpgrp = 111, X_epoll_create = 213, X_epoll_wait = 232,
       X_inotify_init = 253, X_eventfd = 284, X_utime = 132, X_utimes = 235 };

bool x86_legacy(struct proc *p, uint64_t number, const uint64_t *frame, uint64_t *nr, long *result);

/* The call of the kernel's own number with these arguments */
static long pass(struct proc *p, uint64_t *nr, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                 uint64_t a4, uint64_t a5)
{
    const uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };
    *nr = number;
    return syscall_call(p, number, a);
}

/* arch_prctl(): the thread pointer, which a C library sets for its first thread this way. GS is the kernel's
 * business (swapgs): not offered. */
static long thread_pointer(struct proc *p, int code, uint64_t address)
{
    struct uthread *u = uthread_current();
    if (code == ARCH_GET_FS) return copy_to_user(p, address, &u->tls, sizeof(u->tls)) ? -C3_EFAULT : 0;
    if (code != ARCH_SET_FS) return -C3_EINVAL;
    if (!user_tls_ok(address)) return -C3_EPERM;       /* WRMSR faults on an address that is none */
    irq_state_t f = arch_irq_save();
    u->tls = address;
    arch_set_tls(u);
    arch_irq_restore(f);
    return 0;
}

/* select(): pselect6() with a struct timeval and no signal mask. The time that is left is not written back. */
static long old_select(struct proc *p, const uint64_t *a, uint64_t utv)
{
    int64_t tv[2];
    if (utv && copy_from_user(p, tv, utv, sizeof(tv))) return -C3_EFAULT;
    if (utv && (tv[0] < 0 || tv[1] < 0)) return -C3_EINVAL;
    return proc_select(p, a, utv ? tv : NULL);
}

/* utime() (whole seconds) and utimes() (microseconds): utimensat() with older forms of the two times */
static long old_utime(struct proc *p, uint64_t upath, uint64_t utimes, bool microseconds)
{
    struct vfs_time t[2] = { { 0, VTIME_NOW }, { 0, VTIME_NOW } };
    if (utimes) {
        int64_t v[4];
        if (copy_from_user(p, v, utimes, (microseconds ? 4 : 2) * sizeof(v[0]))) return -C3_EFAULT;
        for (int i = 0; i < 2; i++) {
            int64_t sec = microseconds ? v[2 * i] : v[i], us = microseconds ? v[2 * i + 1] : 0;
            if (us < 0 || us >= 1000000) return -C3_EINVAL;
            t[i] = (struct vfs_time){ sec, (uint32_t)us * 1000 };
        }
    }
    return proc_utimens(p, (int)AT_FDCWD, upath, t[0], t[1], 0);
}

/* vfork() is clone() with fixed flags on the caller's stack. The child gets the caller's registers, so no
 * argument register is changed to say so. */
static long old_vfork(struct proc *p, uint64_t *nr, const uint64_t *frame)
{
    const uint64_t a[6] = { VFORK_FLAGS };
    *nr = SYS_clone;
    if ((p->restrict_level || p->deny) && !proc_restricted_allows(p, SYS_clone, a)) return -C3_EPERM;
    return proc_vfork(p, frame, 0);
}

/* fork() is clone(SIGCHLD), with the caller's registers as they are */
static long old_fork(struct proc *p, uint64_t *nr, const uint64_t *frame)
{
    const uint64_t a[6] = { 17 /* SIGCHLD */ };
    *nr = SYS_clone;
    if ((p->restrict_level || p->deny) && !proc_restricted_allows(p, SYS_clone, a)) return -C3_EPERM;
    return proc_fork(p, frame, 0, 0, 0);
}

/* False: no such call. Else its result, and in nr the kernel's number that says how a signal restarts it. */
bool x86_legacy(struct proc *p, uint64_t number, const uint64_t *frame, uint64_t *nr, long *result)
{
    uint64_t a = frame[F_RDI], b = frame[F_RSI], c = frame[F_RDX];
    long r;
    switch (number) {
    case X_open:   r = pass(p, nr, SYS_openat, AT_FDCWD, a, b, c, 0, 0); break;
    case X_creat:  r = pass(p, nr, SYS_openat, AT_FDCWD, a, O_CREAT_ | O_WRONLY_ | O_TRUNC_, b, 0, 0); break;
    case X_stat:   r = pass(p, nr, SYS_newfstatat, AT_FDCWD, a, b, 0, 0, 0); break;
    case X_lstat:  r = pass(p, nr, SYS_newfstatat, AT_FDCWD, a, b, AT_SYMLINK_NOFOLLOW, 0, 0); break;
    case X_access: r = pass(p, nr, SYS_faccessat, AT_FDCWD, a, b, 0, 0, 0); break;
    case X_pipe:   r = pass(p, nr, SYS_pipe2, a, 0, 0, 0, 0, 0); break;
    case X_dup2:                                        /* onto itself: nothing happens, where dup3 refuses */
        if (a != b) r = pass(p, nr, SYS_dup3, a, b, 0, 0, 0, 0);
        else if ((r = pass(p, nr, SYS_fcntl, a, F_GETFD, 0, 0, 0, 0)) >= 0) r = (long)b;
        break;
    case X_link:   r = pass(p, nr, SYS_linkat, AT_FDCWD, a, AT_FDCWD, b, 0, 0); break;
    case X_symlink: r = pass(p, nr, SYS_symlinkat, a, AT_FDCWD, b, 0, 0, 0); break;
    case X_fork:   r = old_fork(p, nr, frame); break;
    case X_vfork:  r = old_vfork(p, nr, frame); break;
    case X_select: {
        const uint64_t sets[6] = { a, b, c, frame[F_R10] };
        *nr = SYS_pselect6;
        if ((p->restrict_level || p->deny) && !proc_restricted_allows(p, SYS_pselect6, sets)) r = -C3_EPERM;
        else r = old_select(p, sets, frame[F_R8]);
        break;
    }
    case X_rename: r = pass(p, nr, SYS_renameat, AT_FDCWD, a, AT_FDCWD, b, 0, 0); break;
    case X_mknod:  r = pass(p, nr, SYS_mknodat, AT_FDCWD, a, b, c, 0, 0); break;
    case X_mkdir:  r = pass(p, nr, SYS_mkdirat, AT_FDCWD, a, b, 0, 0, 0); break;
    case X_rmdir:  r = pass(p, nr, SYS_unlinkat, AT_FDCWD, a, AT_REMOVEDIR, 0, 0, 0); break;
    case X_unlink: r = pass(p, nr, SYS_unlinkat, AT_FDCWD, a, 0, 0, 0, 0); break;
    case X_readlink: r = pass(p, nr, SYS_readlinkat, AT_FDCWD, a, b, c, 0, 0); break;
    case X_chmod:  r = pass(p, nr, SYS_fchmodat, AT_FDCWD, a, b, 0, 0, 0); break;
    case X_chown:  r = pass(p, nr, SYS_fchownat, AT_FDCWD, a, b, c, 0, 0); break;
    case X_lchown: r = pass(p, nr, SYS_fchownat, AT_FDCWD, a, b, c, AT_SYMLINK_NOFOLLOW, 0); break;
    case X_utime:
    case X_utimes:
        *nr = SYS_utimensat;
        if ((p->restrict_level || p->deny) && !proc_restricted_allows(p, SYS_utimensat, (const uint64_t[6]){ AT_FDCWD, a })) r = -C3_EPERM;
        else r = old_utime(p, a, b, number == X_utimes);
        break;
    case X_getpgrp: r = pass(p, nr, 155 /* getpgid */, 0, 0, 0, 0, 0, 0); break;
    case X_eventfd: r = pass(p, nr, SYS_eventfd2, a, 0, 0, 0, 0, 0); break;
    case X_epoll_create: r = pass(p, nr, 20 /* epoll_create1 */, 0, 0, 0, 0, 0, 0); break;
    case X_epoll_wait: r = pass(p, nr, 22 /* epoll_pwait */, a, b, c, frame[F_R10], 0, 8); break;
    case X_inotify_init: r = pass(p, nr, 26 /* inotify_init1 */, 0, 0, 0, 0, 0, 0); break;
    case X_poll: {                                      /* milliseconds where ppoll() takes a structure */
        const uint64_t as_ppoll[6] = { a, b };
        *nr = SYS_ppoll;
        if ((p->restrict_level || p->deny) && !proc_restricted_allows(p, SYS_ppoll, as_ppoll)) r = -C3_EPERM;
        else r = proc_poll(p, a, b, (int)c);
        break;
    }
    case X_time: {
        int64_t now = (int64_t)(proc_clock_us(0) / 1000000);
        *nr = SYS_clock_gettime;
        r = a && copy_to_user(p, a, &now, sizeof(now)) ? -C3_EFAULT : now;
        break;
    }
    case X_arch_prctl:
        *nr = 0;
        r = thread_pointer(p, (int)a, b);
        break;
    default: return false;
    }
    *result = r;
    return true;
}
