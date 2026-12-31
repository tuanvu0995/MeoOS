/* fchmod() (Linux 52), fchown() (55) and fstatfs() (44): what fchmodat(), fchownat() and statfs() do, for an open
 * descriptor. */
#include "proc.h"
#include "fdops.h"
#include "memfd.h"
#include "c3os_syscall.h"

#define DISK_MAGIC  0x0c305f5       /* as statfs() answers (proc/syscall.c) */
#define TMPFS_MAGIC 0x01021994      /* a memfd */

#define NO_TIMES    { 0, VTIME_OMIT }, { 0, VTIME_OMIT }

static int kfd_of(const struct pfd *f) { return (int)(intptr_t)f->obj - 1; }    /* proc/syscall.c */

static long sys_fchmod(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (memfd_is(f)) return 0;                  /* it has no name: nobody is let in or kept out by its mode */
    if (fifo_is(f)) return proc_fifo_change(p, f, &(struct vfs_attr){ (int)(a[1] & 07777), -1, -1, NO_TIMES });
    if (f->kind != PFD_FILE && f->kind != PFD_DIR) return -C3_EINVAL;
    if (f->flags & PFD_GIVEN) return -C3_EACCES;
    return vfs_fchmod(kfd_of(f), (uint16_t)(a[1] & 07777));
}
SYSCALL(52, PERM_NONE, sys_fchmod);

static long owner_id(uint64_t arg, int *id)
{
    uint32_t v = (uint32_t)arg;             /* uid_t is 32 bits: -1 is all of them set */
    if (v != ~0u && v > 65534) return -C3_EINVAL;
    *id = v == ~0u ? -1 : (int)v;
    return 0;
}

long proc_owner_ids(uint64_t uid_arg, uint64_t gid_arg, int *uid, int *gid)
{
    long r = owner_id(uid_arg, uid);
    return r ? r : owner_id(gid_arg, gid);
}

/* fchown() (Linux 55): who may is the rule of fchownat() */
static long sys_fchown(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (memfd_is(f)) return 0;                  /* no name, no owner */
    if (f->kind != PFD_FILE && !fifo_is(f)) return -C3_EINVAL;
    if (f->flags & PFD_GIVEN) return -C3_EACCES;
    int uid, gid;
    long r = proc_owner_ids(a[1], a[2], &uid, &gid);
    if (r) return r;
    if (fifo_is(f)) return proc_fifo_change(p, f, &(struct vfs_attr){ -1, uid, gid, NO_TIMES });
    return vfs_fset_owner(kfd_of(f), uid, gid);
}
SYSCALL(55, PERM_NONE, sys_fchown);

static long sys_fstatfs(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    uint32_t bs = PAGE_SIZE;
    uint64_t blocks = 0, used = 0;
    int64_t s[15] = { TMPFS_MAGIC };            /* Linux's struct statfs */
    if (!memfd_is(f)) {
        if (f->kind != PFD_FILE && f->kind != PFD_DIR) return -C3_EINVAL;
        int r = vfs_fstatfs(kfd_of(f), &bs, &blocks, &used);
        if (r) return r;
        s[0] = DISK_MAGIC;
    }
    s[1] = bs;
    s[2] = (int64_t)blocks;
    s[3] = s[4] = (int64_t)(blocks - used);
    s[8] = VNAME_MAX - 1;
    s[9] = bs;
    return copy_to_user(p, a[1], s, sizeof(s));
}
SYSCALL(44, PERM_NONE, sys_fstatfs);
