/* memfd_create() (Linux 279): a file that exists only as pages of the pool, shared by whoever holds it. Read,
 * write, lseek, pread64, pwrite64, ftruncate, fallocate, fstat and the seals work on it; it can be given to a child
 * and sent over a local socket, and mapped shared (memfd_mmap), which is how processes share memory.
 *
 * A file may be as large as a file offset says (INT64_MAX). Pages are made when first written or asked for, so a
 * large size costs nothing until used. They are kept in a tree of pool pages that grows with what is touched: a
 * table holds PER_NODE pointers, the lowest ones to the file's pages, and the tree gets another level when a page
 * past its reach is made.
 *
 * Pages are charged to no process. What bounds a file: no page is made when the pool is down to its reserve
 * (proc_spare()); a file holds at most the creator's mem_max pool pages, tables included, if it has one; and a
 * restricted process makes no page in a file that holds RESTRICTED_PAGES.
 *
 * A mapping holds a reference on the file and one on each page it has touched. Its ref() and unref() run with the
 * memory lock of the process held, so nothing here takes that lock while holding its own.
 *
 * F_SEAL_WRITE is refused while the file is mapped anywhere (-EBUSY), read-only mappings included, as struct
 * vma_ops does not say how a range is mapped, and while a system call still holds one of its pages (a read() into
 * a mapping that was removed meanwhile). A mapping made after a write seal is MM_NOWRITE: it never becomes
 * writable.
 *
 * A restricted process reads, writes and maps a file it was given, but cannot change its size or add seals
 * (may_shape()). A player keeps no writable mapping and cannot make one (memfd_maps_writable(); a codec
 * reader keeps the ones it has). Another holder
 * may shrink a mapped file: a mapping keeps the pages it has, and a touch past the new end ends the process that touches.
 *
 * One lock for all of them. */
#include "proc.h"
#include "ksync.h"
#include "c3os_syscall.h"
#include "memfd.h"
#include "restrict.h"

#define NODE_BITS        9u                                     /* bits of a page index one table resolves */
#define PER_NODE         (1u << NODE_BITS)
#define RESTRICTED_PAGES ((256u << 20) / PAGE_SIZE)
_Static_assert(PER_NODE * sizeof(void *) == PAGE_SIZE, "a table is one page");

enum { E_ACCES = 13, E_FBIG = 27 };

#define L_MFD_CLOEXEC       1u
#define L_MFD_ALLOW_SEALING 2u
#define L_F_ADD_SEALS       1033
#define L_F_GET_SEALS       1034
#define L_SEAL_SEAL         0x01u
#define L_SEAL_SHRINK       0x02u
#define L_SEAL_GROW         0x04u
#define L_SEAL_WRITE        0x08u
#define L_SEAL_ALL          0x1fu                               /* FUTURE_WRITE is the fifth */
#define L_SEAL_FUTURE_WRITE 0x10u

struct memfd {
    uint64_t size, pos;
    uint32_t refs;
    uint32_t maps;                  /* of those, the ones of mappings */
    uint32_t pages, most_pages;     /* pool pages it has, tables included, and may have */
    uint32_t data;                  /* of `pages`, those that hold the file's bytes */
    uint32_t seals;
    unsigned height;                /* levels of tables: the tree reaches the pages below 1 << height * NODE_BITS */
    void   **root;                  /* NULL: no page exists */
};

static struct rmutex lock = RMUTEX_INIT;

static void enter(void) { task_nokill_enter(); rmutex_lock(&lock); }
static void leave(void) { rmutex_unlock(&lock); task_nokill_leave(); }

/* May p change what the file is: its size and its seals? A restricted process may not, as whoever gave it the
 * file relies on both. (A later rule for helpers, "files it made itself", belongs here.) */
static bool may_shape(const struct proc *p, const struct memfd *m)
{
    return !p || !p->restrict_level;
}

/* Levels of the recursions below: at most 6, as a page index has 51 bits. */
static bool node_held(void *const *node, unsigned level)
{
    for (unsigned j = 0; j < PER_NODE; j++)
        if (node[j] && (level ? node_held(node[j], level - 1) : page_refs(node[j]) > 1)) return true;
    return false;
}

/* Is a page of the file held by someone besides the file? Asked when nothing maps it: then it is a system call
 * that went on with a buffer in a mapping that is gone, and may still write to it. No new hold can begin without
 * a mapping. Lock held. */
static bool held(const struct memfd *m)
{
    return m->root && node_held(m->root, m->height - 1);
}

/* The slot of page i in the table of a level (0: the tables of the file's pages) */
static unsigned slot_at(uint64_t i, unsigned level) { return (unsigned)(i >> (level * NODE_BITS)) % PER_NODE; }

static bool reaches(const struct memfd *m, uint64_t i) { return !(i >> (m->height * NODE_BITS)); }

/* A page for the file, a table or one of its bytes; NULL over its limit or without memory */
static void *new_page(struct memfd *m)
{
    void *page = m->pages < m->most_pages ? page_alloc(1) : NULL;
    if (page) m->pages++;
    return page;
}

/* The page at index i, made if asked for. Lock held. A table made on the way to a page that then cannot be had
 * stays for the next one. */
static uint8_t *page_of(struct memfd *m, uint64_t i, bool make)
{
    void *found = reaches(m, i) ? m->root : NULL;
    for (unsigned level = m->height; found && level--; ) found = ((void **)found)[slot_at(i, level)];
    if (found || !make) return found;
    const struct proc *p = proc_current();
    if ((p && p->restrict_level && m->pages >= RESTRICTED_PAGES) || !proc_spare(p)) return NULL;
    while (!m->height || !reaches(m, i)) {                  /* a level on top: what there is becomes its first part */
        if (m->root) {
            void **top = new_page(m);
            if (!top) return NULL;
            top[0] = m->root;
            m->root = top;
        }
        m->height++;
    }
    if (!m->root && !(m->root = new_page(m))) return NULL;
    void **node = m->root;
    for (unsigned level = m->height - 1; ; level--) {
        void **slot = &node[slot_at(i, level)];
        if (!*slot) {
            if (!(*slot = new_page(m))) return NULL;
            if (!level) m->data++;
        }
        if (!level) return *slot;
        node = *slot;
    }
}

/* Give back what lies from page index `from` on below a table whose first page index is `first`: the pages, and the
 * tables that then have nothing before `from` */
static void node_cut(struct memfd *m, void **node, unsigned level, uint64_t first, uint64_t from)
{
    uint64_t span = 1ull << (level * NODE_BITS);            /* pages one slot covers */
    for (unsigned j = 0; j < PER_NODE; j++) {
        uint64_t at = first + j * span;
        if (!node[j] || at + span <= from) continue;
        if (level) node_cut(m, node[j], level - 1, at, from);
        if (at >= from) {
            page_free(node[j]);
            node[j] = NULL;
            m->pages--;
            if (!level) m->data--;
        }
    }
}

/* Give back the pages from index `from` on. Lock held. */
static void cut(struct memfd *m, uint64_t from)
{
    if (!m->root) return;
    node_cut(m, m->root, m->height - 1, 0, from);
    if (!from) {
        page_free(m->root);
        m->root = NULL;
        m->height = 0;
        m->pages--;
    }
}

static bool memfd_ref(void *obj)
{
    struct memfd *m = obj;
    enter();
    bool ok = m->refs < UINT32_MAX;
    if (ok) m->refs++;
    leave();
    return ok;
}

static void memfd_unref(void *obj)
{
    struct memfd *m = obj;
    enter();
    bool last = !--m->refs;
    if (last) cut(m, 0);
    leave();
    if (last) kfree(m);
}

/* The page that holds byte `off`, made on first use, with a reference of its own for the caller; NULL past the
 * end or without memory */
static void *memfd_page(void *obj, uint64_t off)
{
    struct memfd *m = obj;
    void *page = NULL;
    enter();
    if (off < m->size) {
        page = page_of(m, off / PAGE_SIZE, true);
        if (page && !page_ref(page)) page = NULL;
    }
    leave();
    return page;
}

/* Copy n bytes at *pos and move it on; a write also grows the file. Lock held. */
static long io(struct memfd *m, uint64_t *pos, void *buf, size_t n, bool write)
{
    if (!write) n = *pos >= m->size ? 0 : m->size - *pos < n ? (size_t)(m->size - *pos) : n;
    else {
        if (m->seals & (L_SEAL_WRITE | L_SEAL_FUTURE_WRITE)) return -C3_EPERM;
        if (n > (uint64_t)INT64_MAX - *pos) return -E_FBIG;
        if (*pos + n > m->size && (m->seals & L_SEAL_GROW)) return -C3_EPERM;
    }
    size_t done = 0;
    while (done < n) {
        uint64_t at = *pos + done;
        size_t off = (size_t)(at % PAGE_SIZE), part = PAGE_SIZE - off < n - done ? PAGE_SIZE - off : n - done;
        uint8_t *page = page_of(m, at / PAGE_SIZE, write);
        if (write) {
            if (!page) break;
            memcpy(page + off, (uint8_t *)buf + done, part);
        } else if (page) memcpy((uint8_t *)buf + done, page + off, part);
        else memset((uint8_t *)buf + done, 0, part);
        done += part;
    }
    *pos += done;
    if (write && *pos > m->size && done) m->size = *pos;
    return write && n && !done ? -C3_ENOSPC : (long)done;
}

/* A write by p: a restricted process may not make the file longer. Lock held. */
static long write_at(struct memfd *m, const struct proc *p, uint64_t *pos, const void *buf, size_t n)
{
    if (!may_shape(p, m) && (*pos > m->size || n > m->size - *pos)) return -C3_EPERM;
    return io(m, pos, (void *)(uintptr_t)buf, n, true);
}

static long mf_read(void *obj, void *buf, size_t n)
{
    struct memfd *m = obj;
    enter();
    long r = io(m, &m->pos, buf, n, false);
    leave();
    return r;
}

static long mf_write(void *obj, const void *buf, size_t n)
{
    struct memfd *m = obj;
    const struct proc *p = proc_current();
    enter();
    long r = write_at(m, p, &m->pos, buf, n);
    leave();
    return r;
}

/* pread64() and pwrite64(): the file's position, which every holder shares, is not touched */
static long mf_pread(void *obj, void *buf, size_t n, uint64_t off)
{
    enter();
    long r = io(obj, &off, buf, n, false);
    leave();
    return r;
}

static long mf_pwrite(void *obj, const void *buf, size_t n, uint64_t off)
{
    const struct proc *p = proc_current();
    enter();
    long r = write_at(obj, p, &off, buf, n);
    leave();
    return r;
}

/* read() goes on filling the caller's buffer page by page */
static bool mf_more(void *obj)
{
    const struct memfd *m = obj;
    return m->pos < m->size;
}

/* A mapping's reference, counted apart: a write seal asks whether there is any. The count cannot overflow in
 * practice (a process has at most PROC_VMAS ranges) */
static void vma_ref(void *obj)
{
    struct memfd *m = obj;
    enter();
    m->refs++;
    m->maps++;
    leave();
}

static void vma_unref(void *obj)
{
    struct memfd *m = obj;
    enter();
    m->maps--;
    leave();
    memfd_unref(m);
}

static const struct vma_ops memfd_vma_ops = { .page = memfd_page, .ref = vma_ref, .unref = vma_unref };

static const struct fdops memfd_ops = { .read = mf_read, .write = mf_write, .close = memfd_unref, .ref = memfd_ref,
                                        .more = mf_more, .pread = mf_pread, .pwrite = mf_pwrite };

bool memfd_is(const struct pfd *f) { return f->ops == &memfd_ops; }

long memfd_truncate(const struct proc *p, void *obj, uint64_t size)
{
    struct memfd *m = obj;
    long r = 0;
    if (!may_shape(p, m)) return -C3_EPERM;
    if (size > INT64_MAX) return -C3_EINVAL;                        /* a negative length */
    enter();
    if ((size < m->size && (m->seals & L_SEAL_SHRINK)) || (size > m->size && (m->seals & L_SEAL_GROW))) r = -C3_EPERM;
    else {
        if (size < m->size) {
            cut(m, (size + PAGE_SIZE - 1) / PAGE_SIZE);
            uint8_t *tail = size % PAGE_SIZE ? page_of(m, size / PAGE_SIZE, false) : NULL;
            if (tail) memset(tail + size % PAGE_SIZE, 0, PAGE_SIZE - size % PAGE_SIZE);
        }
        m->size = size;
    }
    leave();
    return r;
}

long memfd_allocate(const struct proc *p, void *obj, uint64_t end)
{
    struct memfd *m = obj;
    long r = 0;
    enter();
    if (end > m->size) {
        if (!may_shape(p, m) || (m->seals & L_SEAL_GROW)) r = -C3_EPERM;
        else m->size = end;
    }
    leave();
    return r;
}

long memfd_seek(void *obj, int64_t off, int whence)
{
    struct memfd *m = obj;
    enter();
    int64_t base = whence == VS_SET ? 0 : whence == VS_CUR ? (int64_t)m->pos : (int64_t)m->size;
    long r = -C3_EINVAL;
    if (off >= -base && off <= INT64_MAX - base) r = (long)(m->pos = (uint64_t)(base + off));
    leave();
    return r;
}

void memfd_stat(void *obj, struct vstat *st)
{
    const struct memfd *m = obj;
    st->type = VT_FILE;
    st->mode = 0777;
    st->size = m->size;
}

uint64_t memfd_blocks(void *obj)
{
    struct memfd *m = obj;
    enter();
    uint64_t blocks = (uint64_t)m->data * (PAGE_SIZE / 512);
    leave();
    return blocks;
}

long memfd_fcntl(const struct proc *p, void *obj, int cmd, uint64_t arg)
{
    struct memfd *m = obj;
    long r = 0;
    if (cmd != L_F_ADD_SEALS && cmd != L_F_GET_SEALS) return -C3_EINVAL;
    enter();
    if (cmd == L_F_GET_SEALS) r = m->seals;
    else if (!may_shape(p, m)) r = -C3_EPERM;
    else if (arg & ~(uint64_t)L_SEAL_ALL) r = -C3_EINVAL;
    else if (m->seals & L_SEAL_SEAL) r = -C3_EPERM;
    else if ((arg & L_SEAL_WRITE) && (m->maps || held(m))) r = -C3_EBUSY;
    else m->seals |= (uint32_t)arg;
    leave();
    return r;
}

#define L_PROT_READ   1u
#define L_PROT_WRITE  2u
#define L_PROT_EXEC   4u
#define L_MAP_SHARED  0x01u
#define L_MAP_TYPE    0x03u

long memfd_mmap(struct proc *p, const uint64_t *a, uint64_t len)
{
    uint64_t prot = a[2], flags = a[3], off = a[5];
    struct pfd *f = proc_fd(p, (int)a[4]);
    if (!f) return -C3_EBADF;
    if (!memfd_is(f)) return -C3_ENOSYS;
    struct memfd *m = f->obj;
    if ((flags & L_MAP_TYPE) != L_MAP_SHARED) return -C3_EINVAL;
    if ((off & (PAGE_SIZE - 1)) || off > INT64_MAX || len > INT64_MAX - off) return -C3_EINVAL;
    /* never executable: one holder could write through its mapping what another one runs */
    if (prot & L_PROT_EXEC) return -E_ACCES;
    int mapped = prot & (L_PROT_READ | L_PROT_WRITE) ? MM_R | (prot & L_PROT_WRITE ? MM_W : 0) : 0;
    task_nokill_enter();                                /* the reference is nobody's until the range has it */
    long r = -C3_ENOMEM;
    enter();                                            /* the seal is looked at and the mapping counted at once */
    bool nowrite = m->seals & (L_SEAL_WRITE | L_SEAL_FUTURE_WRITE);
    bool sealed = (prot & L_PROT_WRITE) && nowrite;
    bool counted = !sealed && m->refs < UINT32_MAX;
    if (counted) { m->refs++; m->maps++; }
    leave();
    if (sealed) r = -C3_EPERM;
    if (counted) {
        if (nowrite) mapped |= MM_NOWRITE;              /* mprotect() is refused for good (-EACCES) */
        bool locked = proc_mm_lock(p);
        long at = proc_mmap_place(p, a[0], len, flags);
        if (at < 0) r = at;
        else if (vma_add_object(p, (uint64_t)at, (uint64_t)at + len, mapped, &memfd_vma_ops, m, off)) r = at;
        proc_mm_unlock(p, locked);
        if (r < 0) vma_unref(m);
    }
    task_nokill_leave();
    return r;
}

long memfd_protect_check(const struct proc *p, uint64_t start, uint64_t end, uint64_t prot)
{
    if (!(prot & (L_PROT_WRITE | L_PROT_EXEC))) return 0;
    for (int i = 0; i < p->mem->nvmas; i++) {
        const struct vma *v = &p->mem->vmas[i];
        if (v->ops != &memfd_vma_ops || v->start >= end || v->end <= start) continue;
        if (prot & L_PROT_EXEC) return -E_ACCES;
        if (p->restrict_level == PROC_PLAYER) return -C3_EPERM;
    }
    return 0;
}

bool memfd_maps_writable(struct proc *p, bool keep_memfd)
{
    bool found = false, locked = proc_mm_lock(p);
    for (int i = 0; i < p->mem->nvmas && !found; i++)
        found = (!keep_memfd && p->mem->vmas[i].ops == &memfd_vma_ops && (p->mem->vmas[i].prot & MM_W)) ||
                (p->mem->vmas[i].ops && p->mem->vmas[i].ops->writeback);    /* a file that can be written so */
    proc_mm_unlock(p, locked);
    return found;
}

static long sys_memfd_create(struct proc *p, const uint64_t *a)
{
    char name[250];                             /* Linux's limit; the name is not kept */
    uint32_t flags = (uint32_t)a[1];
    if (a[1] & ~(uint64_t)(L_MFD_CLOEXEC | L_MFD_ALLOW_SEALING)) return -C3_EINVAL;
    long r = strncpy_from_user(p, name, a[0], sizeof(name));
    if (r < 0) return r;
    task_nokill_enter();                        /* nobody's until it is in the table */
    long fd = -C3_ENOMEM;
    struct memfd *m = kmalloc_owner(sizeof(*m), OWNER_KERNEL);
    if (m) {
        memset(m, 0, sizeof(*m));
        m->refs = 1;
        m->most_pages = p->mem->mem_max && p->mem->mem_max < UINT32_MAX ? (uint32_t)p->mem->mem_max : UINT32_MAX;
        if (!(flags & L_MFD_ALLOW_SEALING)) m->seals = L_SEAL_SEAL;
        fd = proc_fd_install(p, &memfd_ops, m);
        if (fd < 0) kfree(m);
        else proc_slot(p, fd)->flags = 2u | (flags & L_MFD_CLOEXEC ? PFD_CLOEXEC : 0);    /* O_RDWR */
    }
    task_nokill_leave();
    return fd;
}
SYSCALL(279, PERM_NONE, sys_memfd_create);
