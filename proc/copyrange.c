/* copy_file_range() (Linux 285) and the FICLONE ioctl: copy between files of the disk without going through the
 * program. Where both places fall on blocks, the two files share them until one is written. */
#include "proc.h"
#include "memfd.h"
#include "c3os_syscall.h"

#define O_ACCESS_MODE 3
#define L_O_WRONLY    1
#define L_O_APPEND    02000
#define MOST_BYTES    (1u << 30)

static int kfd_of(const struct pfd *f) { return (int)(intptr_t)f->obj - 1; }    /* proc/syscall.c */

/* The disk is what gets copied: what shared mappings of either file hold and have not written goes there first.
 * With no lock of the VFS held. */
void proc_writeback_file(int kfd)
{
    struct vstat st;
    uint64_t ino = 0;
    if (!vfs_fstat_ino(kfd, &st, &ino) && ino) proc_writeback_all(ino);
}

long proc_clone_file(struct proc *p, int out_kfd, int in_fd)
{
    task_nokill_enter();                /* the hold on the destination is nobody's but this call's */
    long r = vfs_hold(out_kfd);         /* proc_fd() below lets go of the descriptor that the ioctl came in on */
    if (!r) {
        const struct pfd *in = proc_fd(p, in_fd);
        if (!in) r = -C3_EBADF;
        else if (in->kind != PFD_FILE) r = -C3_EINVAL;
        else if ((in->flags & O_ACCESS_MODE) == L_O_WRONLY) r = -C3_EBADF;
        else {
            proc_writeback_file(kfd_of(in));
            proc_writeback_file(out_kfd);
            int64_t n = vfs_copy(kfd_of(in), 0, out_kfd, 0, 0, true);
            r = n < 0 ? (long)n : 0;
        }
        vfs_close(out_kfd);
    }
    task_nokill_leave();
    return r;
}

/* The place to start at: what the pointer holds, else the descriptor's position */
static long start_of(struct proc *p, uint64_t upos, int kfd, int64_t *at)
{
    if (!upos) *at = vfs_seek(kfd, 0, VS_CUR);
    else if (copy_from_user(p, at, upos, sizeof(*at))) return -C3_EFAULT;
    return *at < 0 ? -C3_EINVAL : 0;
}

static long sys_copy_file_range(struct proc *p, const uint64_t *a)
{
    int fd_in = (int)a[0], fd_out = (int)a[2];
    uint64_t len = a[4] < MOST_BYTES ? a[4] : MOST_BYTES;
    if (a[5]) return -C3_EINVAL;
    const struct pfd *f = proc_fd(p, fd_in);
    if (!f) return -C3_EBADF;
    if (f->kind != PFD_FILE) return -C3_EINVAL;
    if ((f->flags & O_ACCESS_MODE) == L_O_WRONLY) return -C3_EBADF;

    bool in_turn = !proc_alone();                       /* threads: the positions move once */
    task_nokill_enter();
    if (in_turn) rmutex_lock(&p->pos_lock);
    int in = kfd_of(f);
    long r = vfs_hold(in);                              /* the next proc_fd() lets go of it */
    if (!r) {
        f = proc_fd(p, fd_out);
        if (!f) r = -C3_EBADF;
        else if (f->kind != PFD_FILE) r = -C3_EINVAL;
        else if (!(f->flags & O_ACCESS_MODE) || (f->flags & L_O_APPEND)) r = -C3_EBADF;
        else {
            int out = kfd_of(f);
            int64_t at_in = 0, at_out = 0;
            r = start_of(p, a[1], in, &at_in);
            if (!r) r = start_of(p, a[3], out, &at_out);
            if (!r && len) {
                proc_writeback_file(in);
                proc_writeback_file(out);
                int64_t n = vfs_copy(in, (uint64_t)at_in, out, (uint64_t)at_out, len, false);
                r = (long)n;
                if (n > 0) {
                    at_in += n;
                    at_out += n;
                    if (!a[1]) vfs_seek(in, at_in, VS_SET);
                    else if (copy_to_user(p, a[1], &at_in, sizeof(at_in))) r = -C3_EFAULT;
                    if (!a[3]) vfs_seek(out, at_out, VS_SET);
                    else if (copy_to_user(p, a[3], &at_out, sizeof(at_out))) r = -C3_EFAULT;
                }
            }
        }
        vfs_close(in);
    }
    if (in_turn) rmutex_unlock(&p->pos_lock);
    task_nokill_leave();
    return r;
}
SYSCALL(285, PERM_NONE, sys_copy_file_range);
