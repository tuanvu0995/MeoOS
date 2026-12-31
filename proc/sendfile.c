/* sendfile() (Linux 71): copy from a file or a memfd to a descriptor without going through the program.
 *
 * The data passes through one kernel buffer. Both descriptors are looked up again for every piece, as a thread
 * holds one object at a time (proc_fd()), and nothing else is held while a write waits: a task that is ended
 * there leaves nothing behind. The position of the input moves by what was written, not by what was read. */
#include "proc.h"
#include "ksync.h"
#include "memfd.h"
#include "c3os_syscall.h"

#define PIECE       16384u
#define MOST_BYTES  (1u << 30)          /* of one call */

static int kfd_of(const struct pfd *f) { return (int)(intptr_t)f->obj - 1; }    /* proc/syscall.c */

static int64_t seek(const struct pfd *f, int64_t off, int whence)
{
    return memfd_is(f) ? memfd_seek(f->obj, off, whence) : vfs_seek(kfd_of(f), off, whence);
}

/* One piece from position `at` (or, with at < 0, the input's own, which is left where it was) */
static long read_piece(struct proc *p, int fd, int64_t *at, uint8_t *buf, size_t n)
{
    const struct pfd *f = proc_fd(p, fd);
    if (!f || (f->kind != PFD_FILE && !memfd_is(f))) return f ? -C3_EINVAL : -C3_EBADF;
    bool threads = !proc_alone();
    if (threads) rmutex_lock(&p->pos_lock);
    long r = -C3_EINVAL;
    int64_t old = seek(f, 0, VS_CUR);
    if (*at < 0) *at = old;
    if (old >= 0 && *at >= 0 && seek(f, *at, VS_SET) >= 0) r = f->ops->read(f->obj, buf, n);
    if (old >= 0) seek(f, old, VS_SET);
    if (threads) rmutex_unlock(&p->pos_lock);
    return r;
}

static long sys_sendfile(struct proc *p, const uint64_t *a)
{
    int out = (int)a[0], in = (int)a[1];
    int64_t at = -1, given = 0;
    uint64_t count = a[3] < MOST_BYTES ? a[3] : MOST_BYTES, done = 0;
    if (a[2]) {
        if (copy_from_user(p, &given, a[2], sizeof(given))) return -C3_EFAULT;
        if (given < 0) return -C3_EINVAL;
        at = given;
    }
    uint8_t *buf = kmalloc(PIECE);              /* the task's: freed with it */
    if (!buf) return -C3_ENOMEM;
    long r = 0;
    while (done < count) {
        r = read_piece(p, in, &at, buf, count - done < PIECE ? (size_t)(count - done) : PIECE);
        if (r <= 0) break;
        const struct pfd *f = proc_fd(p, out);
        if (!f || !f->ops || !f->ops->write) { r = -C3_EBADF; break; }
        long wrote = f->ops->write(f->obj, buf, (size_t)r);
        if (wrote < 0) { r = wrote; break; }
        done += (uint64_t)wrote;
        at += wrote;
        if (wrote < r) break;
    }
    kfree(buf);
    if (!done && r < 0) return r;
    if (a[2]) {                                 /* with an offset the input's position stays */
        if (copy_to_user(p, a[2], &at, sizeof(at))) return -C3_EFAULT;
    } else if (done) {
        const struct pfd *f = proc_fd(p, in);
        if (f) seek(f, at, VS_SET);
    }
    return (long)done;
}
SYSCALL(71, PERM_NONE, sys_sendfile);
