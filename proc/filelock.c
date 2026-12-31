/* flock() (Linux 32) and the record locks of fcntl(): F_GETLK, F_SETLK, F_SETLKW. The locks themselves are
 * fs/locks.c (include/flocks.h). */
#include "proc.h"
#include "c3os_syscall.h"
#include "flocks.h"

#define L_F_GETLK       5
#define L_F_SETLK       6
#define L_F_SETLKW      7
#define L_RDLCK         0
#define L_WRLCK         1
#define L_UNLCK         2
#define L_LOCK_SH       1
#define L_LOCK_EX       2
#define L_LOCK_NB       4
#define L_LOCK_UN       8

struct flock_abi { int16_t type, whence; int32_t pad; int64_t start, len; int32_t pid, pad2; };     /* Linux, arm64 */

static int kfd_of(const struct pfd *f) { return (int)(intptr_t)f->obj - 1; }    /* proc/syscall.c */

/* A number for this process and no later one with the same pid */
static uint64_t owner_of(const struct proc *p)
{
    const struct task *t = &tasks[p->pid];
    return (uint64_t)t->serial << 16 | (uint64_t)p->pid;
}

/* The bytes a struct flock names: 0, or -EINVAL */
static long range_of(int kfd, const struct flock_abi *l, struct lock_req *r)
{
    int64_t base = 0;
    if (l->whence == VS_CUR) base = vfs_seek(kfd, 0, VS_CUR);
    else if (l->whence == VS_END) {
        struct vstat st;
        if (vfs_fstat(kfd, &st)) return -C3_EINVAL;
        base = (int64_t)st.size;
    } else if (l->whence != VS_SET) return -C3_EINVAL;
    const int64_t most = INT64_MAX / 2;
    if (base < 0 || base > most || l->start > most || l->start < -most || l->len > most || l->len < -most) return -C3_EINVAL;
    int64_t start = base + l->start;
    if (l->len < 0) start += l->len;            /* a negative length: the bytes before */
    if (start < 0) return -C3_EINVAL;
    r->start = (uint64_t)start;
    r->end = !l->len ? LOCK_TO_END : (uint64_t)(start + (l->len < 0 ? -l->len : l->len)) - 1;
    return 0;
}

long filelock_fcntl(struct proc *p, int fd, const struct pfd *f, int cmd, uint64_t arg)
{
    struct flock_abi l;
    if (cmd != L_F_GETLK && cmd != L_F_SETLK && cmd != L_F_SETLKW) return -C3_EINVAL;
    if (f->kind != PFD_FILE) return -C3_EINVAL;
    int kfd = kfd_of(f);
    struct lock_req r = { .node = vfs_node(kfd), .kind = LOCK_RECORD, .owner = owner_of(p), .pid = p->pid };
    if (!r.node) return -C3_EINVAL;             /* not a file of the disk */
    if (copy_from_user(p, &l, arg, sizeof(l))) return -C3_EFAULT;
    if (l.type != L_RDLCK && l.type != L_WRLCK && l.type != L_UNLCK) return -C3_EINVAL;
    long e = range_of(kfd, &l, &r);
    if (e) return e;
    r.type = l.type == L_RDLCK ? LOCK_SHARED : l.type == L_WRLCK ? LOCK_EXCLUSIVE : LOCK_NONE;
    if (cmd == L_F_GETLK) {
        lock_test(&r);
        if (r.type == LOCK_NONE) l.type = L_UNLCK;
        else l = (struct flock_abi){ .type = r.type == LOCK_SHARED ? L_RDLCK : L_WRLCK, .whence = VS_SET,
                                     .start = (int64_t)r.start,
                                     .len = r.end == LOCK_TO_END ? 0 : (int64_t)(r.end - r.start + 1), .pid = r.pid };
        return copy_to_user(p, arg, &l, sizeof(l)) ? -C3_EFAULT : 0;
    }
    int access = (int)(f->flags & 3);           /* O_ACCMODE */
    if ((r.type == LOCK_SHARED && access == 1) || (r.type == LOCK_EXCLUSIVE && access == 0)) return -C3_EBADF;
    e = lock_set(&r, cmd == L_F_SETLKW);
    /* Another thread may have closed the descriptor meanwhile, and its locks went before this one was there */
    if (!e && r.type != LOCK_NONE && !(proc_fd_used(p, fd) && proc_slot(p, fd)->obj == f->obj)) {
        r.type = LOCK_NONE;
        lock_set(&r, false);
        return -C3_EBADF;
    }
    return e;
}

uint32_t filelock_node(const struct pfd *f) { return f->kind == PFD_FILE ? vfs_node(kfd_of(f)) : 0; }

/* One of p's descriptors of a file is gone: with it go p's record locks on the file, whichever one made them */
void filelock_closed(struct proc *p, uint32_t node) { lock_drop(LOCK_RECORD, owner_of(p), node); }

static long sys_flock(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    int op = (int)a[1];
    if (!f) return -C3_EBADF;
    if (f->kind != PFD_FILE) return -C3_EINVAL;
    int kfd = kfd_of(f), what = op & ~L_LOCK_NB;
    if (what != L_LOCK_SH && what != L_LOCK_EX && what != L_LOCK_UN) return -C3_EINVAL;
    struct lock_req r = { .node = vfs_node(kfd), .kind = LOCK_FILE, .owner = (uint64_t)kfd + 1, .pid = p->pid,
                          .type = what == L_LOCK_SH ? LOCK_SHARED : what == L_LOCK_EX ? LOCK_EXCLUSIVE : LOCK_NONE,
                          .start = 0, .end = LOCK_TO_END };
    if (!r.node) return -C3_EINVAL;
    return lock_set(&r, !(op & L_LOCK_NB));
}
SYSCALL(32, PERM_NONE, sys_flock);
