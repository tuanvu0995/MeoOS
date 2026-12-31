/* mmap() of files. A mapping is a range whose pages are the page cache's (fs/pagecache.c), mapped read-only as
 * they are touched. In a private one the first write to a page gives the process its own copy (proc/umem.c),
 * which no longer follows the file. A shared one is the file: it follows write(), and what is written into it
 * is written back to the file by msync(), and before its pages go (proc/umem.c). The descriptor may be closed
 * afterwards, and the file removed or replaced: the range holds the cached file. */
#include "proc.h"
#include "pagecache.h"
#include "../fs/vfs_locked.h"

#define L_PROT_READ   1u
#define L_PROT_WRITE  2u
#define L_PROT_EXEC   4u
#define L_MAP_SHARED  0x01u
#define L_MAP_PRIVATE 0x02u
#define L_MAP_TYPE    0x03u
#define OFF_MAX       (1ull << 32)          /* bytes of a file that can be mapped */

static void *file_page(void *obj, uint64_t off)   { return pagecache_page(obj, off); }
static void *file_cached(void *obj, uint64_t off) { return pagecache_cached(obj, off); }
static void file_ref(void *obj)                   { pagecache_ref(obj); }
static void file_unref(void *obj)                 { pagecache_unref(obj); }
static void shared_ref(void *obj)                 { pagecache_ref_shared(obj); }
static void shared_unref(void *obj)               { pagecache_unref_shared(obj); }

static const struct vma_ops private_ops = { .page = file_page, .ref = file_ref, .unref = file_unref,
                                            .cached = file_cached, .cow = true };
static void exec_ref(void *obj)                   { pagecache_ref_exec(obj); }
static void exec_unref(void *obj)                 { pagecache_unref_exec(obj); }
static const struct vma_ops exec_ops = { .page = file_page, .ref = exec_ref, .unref = exec_unref,
                                         .cached = file_cached, .cow = true };     /* private and executable */
static const struct vma_ops shared_ops = { .page = file_page, .ref = shared_ref, .unref = shared_unref,
                                           .cached = file_cached };
static int file_writeback(void *obj, uint64_t off, void *const *pages, unsigned n) { return pagecache_writeback(obj, off, pages, n); }
static int file_error(void *obj, uint32_t *seen) { return pagecache_error(obj, seen); }
static void writer_ref(void *obj)                { pagecache_ref_writer(obj); }
static void writer_unref(void *obj)              { pagecache_unref_writer(obj); }
static uint64_t file_ino(void *obj)
{
    const char *path;
    return pagecache_identity(obj, &path);
}
static const struct vma_ops written_ops = { .page = file_page, .ref = writer_ref, .unref = writer_unref,
                                            .cached = file_cached, .writeback = file_writeback,
                                            .error = file_error, .file = file_ino };

struct pgfile *vma_file(const struct vma *v)
{
    return v->ops == &private_ops || v->ops == &exec_ops || v->ops == &shared_ops || v->ops == &written_ops ? v->obj : NULL;
}

bool vma_add_file(struct proc *p, uint64_t start, uint64_t end, int prot, struct pgfile *file, uint64_t off)
{
    if (!vma_add_object(p, start, end, prot, prot & MM_X ? &exec_ops : &private_ops, file, off)) return false;
    if (prot & MM_X) pagecache_mark_exec(file);
    return true;
}

long filemap_mmap(struct proc *p, const uint64_t *a, uint64_t len, int kfd, bool may_write)
{
    uint64_t prot = a[2], flags = a[3], off = a[5];
    bool shared = (flags & L_MAP_TYPE) == L_MAP_SHARED;
    if (!shared && (flags & L_MAP_TYPE) != L_MAP_PRIVATE) return -C3_EINVAL;
    bool wants = shared && (prot & L_PROT_WRITE);
    if (wants && !may_write) return -C3_EACCES;
    if ((off & (PAGE_SIZE - 1)) || off >= OFF_MAX || len > OFF_MAX - off) return -C3_EINVAL;
    int mapped = prot & (L_PROT_READ | L_PROT_WRITE | L_PROT_EXEC) ? MM_R : 0;
    if (prot & L_PROT_WRITE) mapped |= MM_W;
    if (prot & L_PROT_EXEC) mapped |= MM_X;
    if ((prot & L_PROT_EXEC) && (prot & L_PROT_WRITE)) return -C3_EACCES;     /* a file's pages never are both */
    if (p->code & CODE_PACKAGE) {
        struct vstat st;
        if (vfs_fstat(kfd, &st)) return -C3_EACCES;
        bool trusted = code_trusted_file(&st) && vfs_code_file(kfd);
        if ((prot & L_PROT_EXEC) && !trusted) return -C3_EACCES;
        if (!trusted || (prot & L_PROT_WRITE)) mapped |= MM_NOEXEC;
    }

    task_nokill_enter();                        /* the reference is nobody's until the range has it */
    if (shared && may_write) pmem_set_written(p->mem);  /* the lock below is taken from here on */
    struct pgfile *file;
    /* a shared mapping of a descriptor that may write can be given the right later, by mprotect() (as on Linux) */
    bool written = shared && may_write;
    long r = pagecache_open(kfd, written, &file);
    if (r == VE_ACCES && written && !wants) {           /* not open for writing: read it only */
        written = false;
        r = pagecache_open(kfd, false, &file);
    }
    /* A shared mapping that only reads is counted as one before the range can have a page, and under the file
     * system's lock: write() and truncation look at the count under it and drop the pages of a file that nobody
     * maps shared. Counted beside them, the mapping could keep a page that the cache drops and never see a later
     * write. (A writer's reference has been counted this way by pagecache_open().) */
    if (!r && shared && !written) {
        vfs_lock_io();                          /* without the memory lock: it comes before this one */
        pagecache_ref_shared(file);
        vfs_unlock_io();
        pagecache_unref(file);                  /* the reference of pagecache_open() */
    }
    if (shared && !written) mapped |= MM_NOWRITE;       /* mprotect() answers -EACCES */
    const struct vma_ops *ops = written ? &written_ops : shared ? &shared_ops : mapped & MM_X ? &exec_ops : &private_ops;
    if (!r) {
        bool locked = proc_mm_lock(p);
        long at = proc_mmap_place(p, a[0], len, flags);
        if (at < 0) r = at;
        else {
            if (vma_add_object(p, (uint64_t)at, (uint64_t)at + len, mapped, ops, file, off)) r = at;
            else r = -C3_ENOMEM;
            if (r >= 0 && ops == &exec_ops) pagecache_mark_exec(file);
        }
        if (r >= 0 && written) vma_find(p, (uint64_t)r)->seen = pagecache_error_mark(file);
        proc_mm_unlock(p, locked);
        if (r < 0) {
            if (written) pagecache_unref_writer(file);
            else if (shared) pagecache_unref_shared(file);
            else pagecache_unref(file);
        }
    }
    task_nokill_leave();
    return r;
}
