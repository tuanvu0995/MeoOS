/* statx() (Linux 291): what fstat() and newfstatat() tell, in the newer layout, with paths as there. */
#include "proc.h"
#include "memfd.h"
#include "c3os_syscall.h"

#define L_AT_FDCWD      (-100)
#define L_AT_EMPTY_PATH 0x1000u
#define L_STATX_BASIC   0x07ffu     /* type, mode, nlink, uid, gid, atime, mtime, ctime, ino, size, blocks */

struct time_abi { int64_t sec; uint32_t nsec; int32_t pad; };
struct statx_abi {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint32_t nlink, uid, gid;
    uint16_t mode, pad0;
    uint64_t ino, size, blocks, attributes_mask;
    struct time_abi atime, btime, ctime, mtime;
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t spare[14];
};
_Static_assert(sizeof(struct statx_abi) == 256, "Linux's struct statx");

static long look(struct proc *p, int dirfd, uint64_t upath, uint32_t flags, struct vstat *st, uint64_t *ino,
                 uint64_t *blocks)
{
    char first = 0;
    if (copy_from_user(p, &first, upath, 1)) return -C3_EFAULT;
    if (!first) {                               /* the descriptor itself */
        if (!(flags & L_AT_EMPTY_PATH)) return -C3_ENOENT;
        const struct pfd *f = proc_fd(p, dirfd);
        if (!f) return -C3_EBADF;
        if (memfd_is(f)) {
            memfd_stat(f->obj, st);
            *blocks = memfd_blocks(f->obj);
        }
        else if (f->kind == PFD_PASS) return proc_passed_stat(f, st, ino);
        else if (pipe_is(f)) { st->type = VT_FIFO; st->mode = 0600; }
        else if (fifo_is(f)) return fifo_stat(f, st, ino);
        else if (f->kind == PFD_FILE || f->kind == PFD_DIR) return vfs_fstat_ino((int)(intptr_t)f->obj - 1, st, ino);
        else { st->type = VT_DEV; st->mode = 0620; }
        return 0;
    }
    return user_stat_at(p, dirfd, upath, !(flags & 0x100), st, ino);
}

static long sys_statx(struct proc *p, const uint64_t *a)
{
    struct vstat st;
    uint64_t ino = 0, blocks = UINT64_MAX;              /* left so: what the size makes */
    memset(&st, 0, sizeof(st));
    long r = look(p, (int)a[0], a[1], (uint32_t)a[2], &st, &ino, &blocks);
    if (r) return r;
    struct statx_abi x;
    memset(&x, 0, sizeof(x));
    x.mask = L_STATX_BASIC;
    x.blksize = PAGE_SIZE;
    x.nlink = st.nlink ? st.nlink : 1;
    x.uid = st.uid;
    x.gid = st.gid;
    x.mode = (uint16_t)(st.mode | (st.type == VT_DIR ? 0040000u : st.type == VT_DEV ? 0020000u :
                                   st.type == VT_LINK ? 0120000u : st.type == VT_FIFO ? 0010000u : st.type == VT_SOCK ? 0140000u : 0100000u));
    x.ino = ino ? ino : 1;
    x.size = st.size;
    if (st.type == VT_DEV) {
        uint32_t number = vfs_device_number(ino);
        x.rdev_major = number >> 8;
        x.rdev_minor = number & 0xff;
    }
    x.blocks = blocks != UINT64_MAX ? blocks : (st.size + 511) / 512;
    x.atime = (struct time_abi){ st.atime, (uint32_t)st.atime_ns, 0 };
    x.mtime = (struct time_abi){ st.mtime, (uint32_t)st.mtime_ns, 0 };
    x.ctime = (struct time_abi){ st.ctime, (uint32_t)st.ctime_ns, 0 };
    vfs_names_release();                /* the path has been used, and user memory comes next */
    return copy_to_user(p, a[4], &x, sizeof(x));
}
SYSCALL(291, PERM_NONE, sys_statx);
