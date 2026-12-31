/* The page cache of files, mapped or read (include/pagecache.h).
 *
 * A file is known by its inode number for as long as its file system is mounted. It has a handle of its own at
 * the driver, so that the inode stays while pages are cached or mapped, also after the file lost its name, and
 * a two level table of pages: a table of leaves on the kernel heap, and leaves of 64 pointers, 256 KB of the file
 * each, in pages of the pool, seven to a page.
 *
 * The cache has no size of its own: it takes what the pool has to spare and gives it back when the pool asks, a
 * page at a time (evict). A leaf goes with its last page. Only the files themselves, on the kernel heap, are bounded
 * by the heap's size (limits).
 *
 * Locking: the file system's lock, which the VFS lock includes, covers reading from the disk, adding pages, and
 * the list of files. So a page is read
 * once however many ask for it: the others wait for the lock and then find it. Looking a page up, and taking
 * pages away when memory is short, only mask interrupts, so a page that is there costs no lock that could be
 * held over a disk request.
 *
 * Write-back (fs/fsd_wb.h; off unless the setting fs.writeback is on): write() may leave its bytes in cached pages
 * that are marked dirty, each with one reference more, so that the pool does not take them. They leave through
 * write_run() alone: written to the driver, or discarded because the file or the volume is gone. A file with dirty
 * pages is never destroyed otherwise. Invariant: every byte that the cache knows of and the file system does not
 * (up to `csize`) lies in a dirty page, as a delayed write never leaves a gap behind the end of the file. All of it
 * runs under the file system's lock. */
#include "pagecache.h"
#include "kernel.h"
#include "vfs_locked.h"
#include "fsdrv.h"
#include "fsd_wb.h"
#include "hal.h"
#include "proc.h"
#include "page.h"
#include "mm.h"
#include "pathbuf.h"

#define LEAF      64u                           /* pages per leaf */
#define CLUSTER   16u                           /* pages read at a fault that follows on nothing */
#define AHEAD_MAX 32u                           /* and at most, when one follows on the last read: 128 KB, which is
                                                   one request of the disk driver */
#define AHEAD_SPARE_KB (16u << 10)              /* free pool under which nothing is read ahead */
#define FILE_MAX  (1ull << 32)                  /* bytes of a file that can be mapped */
#define UNTOLD_MAX 64                           /* unmapped files kept for a write-back error nobody has read */
#define BUCKETS   1024u                         /* files are found by number */
/* write-back */
#define WB_RUN        32u                       /* pages the flush hands to the driver at once: 128 KB */
#define WB_WRITE_MAX  (1u << 20)                /* a longer write() goes through */
#define WB_LIMIT_MAX  (64u << 20)               /* dirty bytes of all volumes: a 16th of the RAM, at most this */
#define WB_SHARE_MIN  (256u << 10)              /* a volume may always hold this much */
#define WB_FILES_MAX  2048u                     /* files with dirty pages */
#define WB_VOLUMES    (1 + VFS_VOLUMES_MAX)

/* The pages of 256 KB of a file, and the pool page that holds it together with its neighbours */
struct leaf {
    struct pgfile *file;
    uint32_t index;                 /* file->leaf[index] is this one */
    uint32_t used;                  /* pages in it */
    uint64_t dirty;                 /* one bit per page: newer than the file system (write-back) */
    void    *page[LEAF];
};
#define SLAB_LEAVES 7u
struct slab {
    struct slab *prev, *next;       /* among those with a place free */
    uint32_t taken;                 /* one bit per leaf */
    struct leaf leaf[SLAB_LEAVES];
};
_Static_assert(sizeof(struct slab) <= PAGE_SIZE, "a slab of leaves is one page");

struct pgfile {
    struct pgfile *next;
    struct pgfile *hnext;           /* in buckets[bucket], which stays when ino is cleared */
    uint16_t bucket;
    uint64_t ino;                   /* 0: its file system is gone */
    void    *h;                     /* the driver's handle, or the source's */
    const struct pgsource *src;     /* NULL: a file of the disk */
    struct leaf **leaf;             /* nleaf pointers to leaves, NULL where nothing is cached */
    uint32_t nleaf;
    uint32_t refs;                  /* mappings (vma ranges) */
    uint32_t shared;                /* of those, shared ones */
    uint32_t writers;               /* of those, ones that may be written */
    uint32_t execs;                 /* of those, executable ones: the file is not to be written meanwhile */
    uint64_t size;                  /* while writers: the file's size, to clear what a mapping put behind it */
    bool     unnamed;               /* the file lost its name: it goes with its last mapping */
    bool     stale;                 /* the pages may not be what the disk holds: left alone while there are writers */
    int      error;                 /* the last one of a write-back */
    uint32_t errors;                /* how many there were */
    bool     untold;                /* nobody has been told of the last one: the entry is kept */
    uint64_t ahead_at;              /* the page after the last read, and how many pages that read asked for */
    uint32_t ahead;
    uint32_t used;                  /* when the last mapping went */
    /* write-back; all but vol only mean something while ndirty is not 0 */
    uint32_t ndirty, runs;          /* dirty pages, and the runs of neighbours they form */
    uint32_t nodes;                 /* tree nodes reserved for them */
    uint32_t program;               /* the confined program that wrote last, 0: any other */
    uint8_t  vol;
    uint64_t since;                 /* the order in which files got their first dirty page: the lowest is oldest */
    uint64_t csize;                 /* the file's size */
    int64_t  mtime, ctime;
    char     path[];                /* as it was first mapped under, for /proc/self/maps */
};

static struct pgfile *files;
static struct pgfile *buckets[BUCKETS];
static struct slab *partial;                    /* slabs with a place free */
static uint32_t idle_max;                       /* limits() */
static size_t tables_max;

/* Files that nobody maps and that keep their pages are on the kernel heap, which does not grow and takes nothing
 * back: at most one per 8 KB of it (2048 with a 16 MB heap; an entry, its handle and a small table of leaves are some
 * 350 bytes), and their tables of leaves, 8 bytes per 256 KB up to the furthest page read, at most a sixteenth of it.
 * What they cache is not bounded here. */
static void limits(void)
{
    if (idle_max) return;
    size_t total, used, largest;
    uint32_t blocks;
    heap_stats(&total, &used, &largest, &blocks);
    size_t idle = total >> 13;
    idle_max = idle < 512 ? 512 : (uint32_t)idle;
    tables_max = total / 16;
}

static struct pgfile *find(uint64_t ino)
{
    struct pgfile *f = ino ? buckets[ino % BUCKETS] : NULL;
    while (f && f->ino != ino) f = f->hnext;
    return f;
}

static int read_at(const struct pgfile *f, uint64_t off, void *buf, uint32_t n)
{
    return f->src ? f->src->pread(f->h, off, buf, n) : fsd_pread(f->h, off, buf, n);
}
static uint32_t tick;
/* one read, then copied to single pages; VFS lock. Aligned for a disk that writes into it itself. */
static uint8_t bounce[AHEAD_MAX * PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));

/* The place of page i, or NULL if its leaf is not there. Interrupts masked. */
static void **slot_of(const struct pgfile *f, uint64_t i)
{
    uint64_t l = i / LEAF;
    return l < f->nleaf && f->leaf[l] ? &f->leaf[l]->page[i % LEAF] : NULL;
}

/* Is page i dirty? With the VFS lock: only its holder marks and cleans. */
static bool dirty(const struct pgfile *f, uint64_t i)
{
    if (!f->ndirty) return false;
    irq_state_t s = arch_irq_save();
    bool d = i / LEAF < f->nleaf && f->leaf[i / LEAF] && (f->leaf[i / LEAF]->dirty >> (i % LEAF) & 1);
    arch_irq_restore(s);
    return d;
}

static bool present(const struct pgfile *f, uint64_t i)
{
    irq_state_t s = arch_irq_save();
    void **at = slot_of(f, i);
    bool there = at && *at;
    arch_irq_restore(s);
    return there;
}

void *pagecache_cached(struct pgfile *f, uint64_t off)
{
    irq_state_t s = arch_irq_save();
    void **at = slot_of(f, off >> PAGE_SHIFT);
    void *page = at ? *at : NULL;
    if (page && !page_ref(page)) page = NULL;
    if (page) page_used(page);
    arch_irq_restore(s);
    return page;
}

/* ---- leaves; the slab_ and leaf_ functions and evict() with interrupts masked ---- */
static void slab_link(struct slab *s)
{
    s->prev = NULL;
    s->next = partial;
    if (partial) partial->prev = s;
    partial = s;
}

static void slab_unlink(struct slab *s)
{
    if (s->prev) s->prev->next = s->next;
    else partial = s->next;
    if (s->next) s->next->prev = s->prev;
}

static struct leaf *leaf_take(void)
{
    struct slab *s = partial;
    if (!s) return NULL;
    unsigned k = 0;
    while (s->taken & (1u << k)) k++;
    s->taken |= 1u << k;
    if (s->taken == (1u << SLAB_LEAVES) - 1) slab_unlink(s);
    memset(&s->leaf[k], 0, sizeof(s->leaf[k]));
    return &s->leaf[k];
}

static struct slab *slab_of(const void *p) { return (struct slab *)((uintptr_t)p & ~(uintptr_t)(PAGE_SIZE - 1)); }

static void leaf_free(struct leaf *lf)
{
    struct slab *s = slab_of(lf);
    if (s->taken == (1u << SLAB_LEAVES) - 1) slab_link(s);
    s->taken &= ~(1u << (unsigned)(lf - s->leaf));
    if (!s->taken) {
        slab_unlink(s);
        page_cache_overhead(-1);
        page_free(s);
    }
}

/* Out of the cache the page that *slot points to; a mapping of the page keeps it. Also the pool's way to get its
 * pages back (page_set_reclaim). */
static void evict(void **slot)
{
    struct slab *s = slab_of(slot);
    struct leaf *lf = &s->leaf[(size_t)((uint8_t *)slot - (uint8_t *)s->leaf) / sizeof(struct leaf)];
    page_uncache(*slot);
    page_free(*slot);
    *slot = NULL;
    if (!--lf->used) {
        lf->file->leaf[lf->index] = NULL;
        leaf_free(lf);
    }
}

/* Forget the pages [first, end), but not the dirty ones: those only wb_discard() drops */
static void drop(struct pgfile *f, uint64_t first, uint64_t end)
{
    if (end > (uint64_t)f->nleaf * LEAF) end = (uint64_t)f->nleaf * LEAF;
    for (uint64_t i = first; i < end; ) {
        uint64_t next = (i / LEAF + 1) * LEAF;
        irq_state_t s = arch_irq_save();
        if (!f->leaf[i / LEAF]) i = next;
        for (; i < next && i < end; i++) if (present(f, i) && !dirty(f, i)) evict(slot_of(f, i));
        arch_irq_restore(s);
    }
}

/* Leaf l of f, made if needed; false: no memory. With the VFS lock. The pool may take it away again, with its last
 * page, as soon as it has one. */
static bool make_leaf(struct pgfile *f, uint64_t l)
{
    if (l >= f->nleaf) {
        uint32_t n = ((uint32_t)l + 8) & ~7u;
        struct leaf **t = kmalloc_owner(n * sizeof(*t), OWNER_KERNEL);
        if (!t) return false;
        memset(t, 0, n * sizeof(*t));
        irq_state_t s = arch_irq_save();    /* the page pool may be looking through the old table */
        if (f->nleaf) memcpy(t, f->leaf, f->nleaf * sizeof(*t));
        struct leaf **old = f->leaf;
        f->leaf = t;
        f->nleaf = n;
        arch_irq_restore(s);
        kfree(old);
    }
    if (f->leaf[l]) return true;
    irq_state_t s = arch_irq_save();
    struct leaf *lf = leaf_take();
    arch_irq_restore(s);
    if (!lf) {
        struct slab *slab = page_alloc(1);      /* zeroed */
        if (!slab) return false;
        s = arch_irq_save();
        slab_link(slab);
        page_cache_overhead(1);
        lf = leaf_take();
        arch_irq_restore(s);
    }
    lf->file = f;
    lf->index = (uint32_t)l;
    s = arch_irq_save();
    f->leaf[l] = lf;
    arch_irq_restore(s);
    return true;
}

/* The page, which the caller holds one reference of, becomes page i of the cache, which takes that reference;
 * false: no memory. *mine: also a reference for the caller. With the VFS lock. */
static bool store(struct pgfile *f, uint64_t i, void *page, bool mine)
{
    for (;;) {
        if (!make_leaf(f, i / LEAF)) return false;
        irq_state_t s = arch_irq_save();    /* referenced before the pool can take it back */
        void **at = slot_of(f, i);          /* NULL: the leaf went meanwhile, emptied by the pool */
        if (at) {
            *at = page;
            f->leaf[i / LEAF]->used++;
            page_set_cache(page, at);
            if (mine) page_ref(page);
        }
        arch_irq_restore(s);
        if (at) return true;
    }
}

/* Page i with a reference for the caller, read with its missing neighbours. need: 0 for a fault; else the pages from
 * i on that a read() asks for, so that scattered small reads do not read a cluster each. With the VFS lock. */
static void *fill(struct pgfile *f, uint64_t i, uint32_t need)
{
    void *found = pagecache_cached(f, i << PAGE_SHIFT);
    /* there, but with as many references as a page can count: refused, not read a second time over it */
    if (found || !f->h || present(f, i)) return found;     /* somebody else read it while this one waited */
    /* mapped pages cannot be taken back: a program that touches a large file must not empty the pool */
    if (!page_spare()) return NULL;

    /* A fault that goes on where the last read of this file ended reads twice as much as that one did, forward
     * only: a program that goes through a file, or through a stretch of a library, then asks the disk less often.
     * Any other fault reads the cluster around its page, as before, so scattered reads cost what they did. */
    uint32_t total_kb, free_kb;
    page_stats(&total_kb, &free_kb);
    /* a file read from its start is mostly read on */
    uint32_t least = !need ? CLUSTER : !i && need < CLUSTER ? CLUSTER : need;
    uint32_t want = i == f->ahead_at && f->ahead && free_kb > AHEAD_SPARE_KB ? f->ahead * 2 : least;
    if (need && want < need) want = need;
    if (want > AHEAD_MAX) want = AHEAD_MAX;

    uint64_t low = i & ~(uint64_t)(CLUSTER - 1), first = i, end = i + 1;
    if (need || want > CLUSTER) {
        while (end < i + want && !present(f, end)) end++;
    } else {
        while (first > low && !present(f, first - 1)) first--;
        while (end < low + CLUSTER && !present(f, end)) end++;
    }
    f->ahead = want;
    f->ahead_at = end;
    int got = read_at(f, first << PAGE_SHIFT, bounce, (uint32_t)(end - first) << PAGE_SHIFT);
    if (got < 0 && end - first > 1) {           /* a bad block elsewhere in the cluster must not take this page */
        first = i;
        end = i + 1;
        got = read_at(f, i << PAGE_SHIFT, bounce, PAGE_SIZE);
    }
    if (got <= (int)((i - first) << PAGE_SHIFT)) return NULL;          /* an error, or past the end of the file */

    static void *pages[AHEAD_MAX];              /* the VFS lock, as for bounce */
    unsigned n = ((unsigned)got + PAGE_SIZE - 1) / PAGE_SIZE;
    for (unsigned k = 0; k < n; k++) {
        pages[k] = page_alloc(1);               /* zeroed: what follows the end of the file stays zero */
        uint32_t len = (unsigned)got - k * PAGE_SIZE;
        if (pages[k]) memcpy(pages[k], bounce + (size_t)k * PAGE_SIZE, len < PAGE_SIZE ? len : PAGE_SIZE);
    }
    mm_sync_pages(pages, n);                    /* once here, not at every mapping of them */

    void *wanted = NULL;
    for (unsigned k = 0; k < n; k++) {
        if (!pages[k]) continue;
        if (!store(f, first + k, pages[k], first + k == i)) page_free(pages[k]);
        else if (first + k == i) wanted = pages[k];
    }
    return wanted;
}

void *pagecache_page(struct pgfile *f, uint64_t off)
{
    if (off >= FILE_MAX) return NULL;
    void *page = pagecache_cached(f, off);
    if (page) return page;
    vfs_lock_io();                          /* not vfs_lock(): the caller may hold its memory lock */
    page = fill(f, off >> PAGE_SHIFT, 0);
    vfs_unlock_io();
    return page;
}

/* ---- files ---- */
static void add_file(struct pgfile *f)
{
    limits();
    page_set_reclaim(evict);
    f->bucket = (uint16_t)(f->ino % BUCKETS);
    irq_state_t s = arch_irq_save();
    f->next = files;
    files = f;
    f->hnext = buckets[f->bucket];
    buckets[f->bucket] = f;
    arch_irq_restore(s);
}

static void wb_discard(struct pgfile *f, uint64_t first);

/* A file with dirty pages is destroyed only by those who have found that nobody can read it any more */
static void destroy(struct pgfile **link)
{
    struct pgfile *f = *link;
    wb_discard(f, 0);
    drop(f, 0, UINT64_MAX);
    irq_state_t s = arch_irq_save();
    *link = f->next;
    struct pgfile **h = &buckets[f->bucket];
    while (*h != f) h = &(*h)->hnext;
    *h = f->hnext;
    arch_irq_restore(s);
    for (uint32_t l = 0; l < f->nleaf; l++) {       /* one that got no page */
        s = arch_irq_save();
        if (f->leaf[l]) leaf_free(f->leaf[l]);
        arch_irq_restore(s);
    }
    kfree(f->leaf);
    if (f->h && !f->src) fsd_close(f->h);
    if (f->src && f->src->release) f->src->release(f->h);
    kfree(f);
}

/* The unmapped file that was unmapped the longest ago, of those with or without an untold error */
static struct pgfile **oldest_idle(bool untold)
{
    struct pgfile **oldest = NULL;
    for (struct pgfile **link = &files; *link; link = &(*link)->next)
        if (!(*link)->refs && !(*link)->ndirty && (*link)->untold == untold && (!oldest || (int32_t)((*link)->used - (*oldest)->used) < 0))
            oldest = link;
    return oldest;
}

/* No more unmapped files, or bytes of their tables, than limits() says, and UNTOLD_MAX of those that wait for somebody to ask about an error: the
 * ones unmapped the longest go */
static void limit_idle(void)
{
    int idle = 0, untold = 0;
    size_t tables = 0;
    for (const struct pgfile *f = files; f; f = f->next) {
        if (f->ndirty) continue;                /* not to be let go of */
        idle += !f->refs && !f->untold;
        untold += !f->refs && f->untold;
        if (!f->refs && !f->untold) tables += f->nleaf * sizeof(*f->leaf);
    }
    for (; idle > (int)idle_max || tables > tables_max; idle--) {
        struct pgfile **link = oldest_idle(false);
        tables -= (*link)->nleaf * sizeof(*(*link)->leaf);
        destroy(link);
    }
    for (; untold > UNTOLD_MAX; untold--) {
        struct pgfile **link = oldest_idle(true);
        kprintf("[fs] a write-back error that nobody has read is forgotten: %s\n", (*link)->path);
        destroy(link);
    }
}

void pagecache_unnamed(uint64_t ino)
{
    struct pgfile *f = find(ino);
    if (!f || !f->h || fsd_linked(f->h)) return;
    f->unnamed = true;
    if (f->refs || (f->ndirty && fsd_wb_other_handle(f->h))) return;    /* somebody can still read it */
    struct pgfile **link = &files;
    while (*link != f) link = &(*link)->next;
    destroy(link);
}

void pagecache_close_idle_under(const char *folder)
{
    size_t n = strlen(folder);
    for (struct pgfile **link = &files; *link; ) {
        const struct pgfile *f = *link;
        /* a file whose path is not known may be below it */
        if (!f->refs && !f->ndirty && (!f->path[0] || (!strncmp(f->path, folder, n) && f->path[n] == '/'))) destroy(link);
        else link = &(*link)->next;
    }
}

void pagecache_trim(void)
{
    for (struct pgfile **link = &files; *link; ) {
        struct pgfile *f = *link;
        if (!f->refs && (!f->h || f->unnamed) && !(f->ndirty && fsd_wb_other_handle(f->h))) destroy(link);
        else link = &f->next;
    }
    limit_idle();
}

uint64_t pagecache_identity(const struct pgfile *f, const char **path)
{
    *path = f->path;
    return f->ino;
}

static void reread(struct pgfile *f, uint64_t from, uint64_t to);
static int wb_write_file(struct pgfile *f);

int pagecache_open_source(const struct pgsource *src, void *h, uint64_t id, const char *path, struct pgfile **out)
{
    vfs_lock_io();
    struct pgfile *f = find(id);
    if (!f) {
        size_t len = strlen(path) + 1;
        f = kmalloc_owner(sizeof(*f) + len, OWNER_KERNEL);
        if (f) {
            memset(f, 0, sizeof(*f));
            memcpy(f->path, path, len);
            f->ino = id;
            f->src = src;
            f->h = h;
            add_file(f);
        }
    }
    if (f) {
        pagecache_ref(f);
        *out = f;
        limit_idle();
    }
    if (src->release && (!f || f->h != h)) src->release(h);    /* the cache has this file already, or no room */
    vfs_unlock_io();
    return f ? 0 : VE_NOMEM;
}

/* The entry of a file of the disk that is not in the cache yet; h: an open handle of it. With the VFS lock. */
static int new_file(void *h, uint64_t ino, const char *path, struct pgfile **out)
{
    size_t len = strlen(path) + 1;
    struct pgfile *f = kmalloc_owner(sizeof(*f) + len, OWNER_KERNEL);
    if (!f) return VE_NOMEM;
    memset(f, 0, sizeof(*f));
    memcpy(f->path, path, len);
    f->ino = ino;
    int r = fsd_map_open(&f->h, h);
    if (r) { kfree(f); return r; }
    f->unnamed = !fsd_linked(f->h);             /* removed while open, before it was ever cached */
    add_file(f);
    *out = f;
    return 0;
}

int pagecache_open(int fd, bool write, struct pgfile **out)
{
    PATH_BUF(path);
    if (!path) return VE_NOMEM;
    if (vfs_path(fd, path)) path[0] = 0;        /* before the lock: it takes its own */
    vfs_lock();
    int mode = 0;
    void *h = vfsl_file(fd, &mode);
    uint64_t ino = h ? fsd_file_id(h) : 0;
    int r = !ino ? VE_NODEV : !(mode & VO_READ) || (write && !(mode & VO_WRITE)) ? VE_ACCES : 0;
    struct pgfile *f = r ? NULL : find(ino);
    /* kept from a read() or an earlier mapping under another name: start over, so that /proc/self/maps says the
     * name it is mapped under */
    if (f && !f->refs && !f->untold && !f->ndirty && strcmp(f->path, path)) {
        struct pgfile **link = &files;
        while (*link != f) link = &(*link)->next;
        destroy(link);
        f = NULL;
    }
    if (!r && !f) r = new_file(h, ino, path, &f);
    if (f && !r) wb_write_file(f);          /* shared mappings read the file in place: it has to hold everything */
    if (f && !r) {
        struct fsd_info info;
        if (f->stale && !f->writers) {
            f->stale = false;
            reread(f, 0, UINT64_MAX);
        }
        /* The size is read and the writer counted under one hold of the lock: from here on write() and truncation
         * keep the size up to date, which tells what of a page lies behind the end */
        if (write && !f->writers) {
            if (fsd_fstat(f->h, &info)) r = VE_IO;
            else f->size = info.size;
        }
        if (!r) {
            if (write) pagecache_ref_writer(f);
            else pagecache_ref(f);
            *out = f;
        }
        limit_idle();               /* not pagecache_trim(): a program opens hundreds of files in a row */
    }
    vfs_unlock();
    return r;
}

void pagecache_ref(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    f->refs++;
    arch_irq_restore(s);
}

void pagecache_unref(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    if (!--f->refs) f->used = ++tick;       /* kept for the next one; pagecache_trim() lets it go */
    arch_irq_restore(s);
}

void pagecache_ref_shared(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    f->refs++;
    f->shared++;
    arch_irq_restore(s);
}

void pagecache_unref_shared(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    f->shared--;
    arch_irq_restore(s);
    pagecache_unref(f);
}

#ifdef C3_TESTS
static int test_error;
void pagecache_test_fail(int error) { test_error = error; }
#endif

/* Cached pages of [from, to) read as zeros: a mapping may have put bytes behind the end of the file, which must
 * not show when the file grows over them. With the VFS lock. */
static void clear(struct pgfile *f, uint64_t from, uint64_t to)
{
    if (to > (uint64_t)f->nleaf * LEAF * PAGE_SIZE) to = (uint64_t)f->nleaf * LEAF * PAGE_SIZE;
    for (uint64_t at = from; at < to; ) {
        uint32_t in = (uint32_t)(at & (PAGE_SIZE - 1));
        uint64_t len = to - at < PAGE_SIZE - in ? to - at : PAGE_SIZE - in;
        uint8_t *page = pagecache_cached(f, at - in);
        if (page) {
            memset(page + in, 0, (size_t)len);
            page_free(page);
        }
        at += len;
    }
}

static void record_error(struct pgfile *f, int r, const char *what)
{
    if (!f->untold) kprintf("[fs] %s could not be written back (error %d)\n", what, r);
    irq_state_t s = arch_irq_save();
    f->error = r;
    f->errors++;
    f->untold = true;
    arch_irq_restore(s);
}

int pagecache_writeback(struct pgfile *f, uint64_t off, void *const *pages, unsigned n)
{
    vfs_lock_io();                          /* which also makes the read buffer ours */
    struct fsd_info info;
    int r = f->h ? fsd_fstat(f->h, &info) : VE_IO;
    if (!r && off < info.size) {
        uint64_t left = info.size - off, len = (uint64_t)n * PAGE_SIZE;
        if (len > left) len = left;
        for (uint64_t at = 0; at < len; at += PAGE_SIZE)
            memcpy(bounce + at, pages[at / PAGE_SIZE], len - at < PAGE_SIZE ? (size_t)(len - at) : PAGE_SIZE);
#ifdef C3_TESTS
        if (test_error) { r = test_error; test_error = 0; } else
#endif
        r = fsd_pwrite(f->h, off, bounce, (uint32_t)len);
    }
    if (r) record_error(f, r, "a mapped file");
    vfs_unlock_io();
    return r;
}

int pagecache_error(struct pgfile *f, uint32_t *seen)
{
    int r = 0;
    irq_state_t s = arch_irq_save();
    if (f->errors != *seen) {
        r = f->error;
        *seen = f->errors;
        f->untold = false;
    }
    arch_irq_restore(s);
    return r;
}

/* With interrupts masked */
static struct pgfile *of_ino(uint64_t ino)
{
    struct pgfile *f = files;
    while (f && (!ino || f->ino != ino)) f = f->next;
    return f;
}

int pagecache_error_of(uint64_t ino, uint32_t *seen)
{
    irq_state_t s = arch_irq_save();
    struct pgfile *f = of_ino(ino);
    int r = f ? pagecache_error(f, seen) : 0;
    arch_irq_restore(s);
    return r;
}

uint32_t pagecache_error_mark(struct pgfile *f) { return f->errors - f->untold; }

uint32_t pagecache_error_mark_of(uint64_t ino)
{
    irq_state_t s = arch_irq_save();
    struct pgfile *f = of_ino(ino);
    uint32_t mark = f ? pagecache_error_mark(f) : 0;
    arch_irq_restore(s);
    return mark;
}

void pagecache_ref_writer(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    f->writers++;
    arch_irq_restore(s);
    pagecache_ref_shared(f);
}

void pagecache_mark_exec(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    f->execs++;
    arch_irq_restore(s);
}

void pagecache_unref_exec(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    f->execs--;
    arch_irq_restore(s);
    pagecache_unref(f);
}

void pagecache_ref_exec(struct pgfile *f)
{
    pagecache_ref(f);
    pagecache_mark_exec(f);
}

bool pagecache_executing(uint64_t ino)
{
    irq_state_t s = arch_irq_save();
    struct pgfile *f = of_ino(ino);
    bool r = f && f->execs;
    arch_irq_restore(s);
    return r;
}

/* The last writer has written back what it changed: pages that reread() left alone must not stay for the next one.
 * With other shared mappings, which keep looking at the pages they have, that waits for the next open. Looked at and
 * done under the file system's lock, under which a new mapping is counted: otherwise one made meanwhile would keep a
 * page that is dropped here. A leaf at a time, and no further once somebody can write again. */
static void drop_stale(struct pgfile *f)
{
    if (!f->stale) return;          /* the usual case, without the lock; set again later, the next open looks */
    vfs_lock_io();                  /* not vfs_lock(): the caller may hold its memory lock */
    if (!f->stale || f->shared != 1) {
        vfs_unlock_io();
        return;
    }
    for (uint32_t l = 0; l < f->nleaf; l++) {
        irq_state_t s = arch_irq_save();
        for (unsigned i = 0; !f->writers && f->leaf[l] && i < LEAF; i++)
            if (f->leaf[l]->page[i] && !(f->leaf[l]->dirty >> i & 1)) evict(&f->leaf[l]->page[i]);
        arch_irq_restore(s);
    }
    f->stale = false;
    vfs_unlock_io();
}

void pagecache_unref_writer(struct pgfile *f)
{
    irq_state_t s = arch_irq_save();
    bool last = !--f->writers;
    arch_irq_restore(s);
    if (last) drop_stale(f);        /* before the reference goes: the file stays */
    pagecache_unref_shared(f);
}

/* ---- write-back ---- */
static bool wb_on[WB_VOLUMES];                  /* the driver delays writes there */
static uint32_t wb_pages[WB_VOLUMES];           /* dirty pages of each */
static uint32_t wb_total, wb_node_total, wb_files;
static uint64_t wb_seq;                         /* struct pgfile since */
static uint8_t *wb_buf;                         /* one run; not `bounce`: a run is written from inside driver calls
                                                   that the cache makes while it uses that */

static uint32_t wb_need(uint32_t runs, uint32_t pages) { return 3 * runs + pages / 256; }

/* A new page for data that the pool cannot take back, so never one of the last that are kept for programs */
static uint8_t *spare_page(void) { return page_spare() ? page_alloc(1) : NULL; }

/* The page that *at holds, which the caller has one reference of, is about to change. Who else holds it (a private
 * mapping, the display) keeps the old bytes: the cache goes on with a copy. Not for a file that is mapped shared.
 * A new shared mapping is counted under the file system's lock, which the caller holds; the second look below only
 * guards against one that is not.
 * Returns the page to change, with the caller's reference, or NULL without memory: then nothing has happened. */
static uint8_t *wb_own(struct pgfile *f, uint64_t i, uint8_t *page)
{
    unsigned mine = 2 + dirty(f, i);            /* the cache's and the caller's, and the dirty one */
    if (f->shared || page_refs(page) <= mine) return page;
    uint8_t *copy = spare_page();
    if (!copy) return NULL;
    memcpy(copy, page, PAGE_SIZE);
    irq_state_t s = arch_irq_save();
    /* asked again where no fault can come in between: a mapping that took the old page is counted by now */
    if (f->shared) {
        arch_irq_restore(s);
        page_free(copy);
        return page;
    }
    void **at = slot_of(f, i);                  /* still there: the page is held, so the pool left it */
    page_uncache(page);
    *at = copy;
    page_set_cache(copy, at);
    page_ref(copy);                             /* the caller's */
    if (mine == 3) { page_ref(copy); page_free(page); }
    arch_irq_restore(s);
    page_free(page);                            /* the cache's */
    page_free(page);                            /* the caller's */
    return copy;
}

/* Page i of f, which is in the cache, becomes dirty or clean */
static void wb_mark(struct pgfile *f, uint64_t i, bool to)
{
    if (dirty(f, i) == to) return;
    int joins = (i && dirty(f, i - 1)) + dirty(f, i + 1);
    irq_state_t s = arch_irq_save();
    struct leaf *lf = f->leaf[i / LEAF];
    void *page = lf->page[i % LEAF];
    lf->dirty ^= 1ull << (i % LEAF);
    arch_irq_restore(s);
    if (to) {
        page_ref(page);
        if (!f->ndirty++) { wb_files++; f->since = ++wb_seq; }
        f->runs = (uint32_t)((int)f->runs + 1 - joins);
        wb_pages[f->vol]++;
        wb_total++;
    } else {
        page_free(page);
        if (!--f->ndirty) wb_files--;
        f->runs = (uint32_t)((int)f->runs - 1 + joins);
        wb_pages[f->vol]--;
        wb_total--;
    }
}

/* The first dirty page at or after i; false: none */
static bool wb_next(const struct pgfile *f, uint64_t i, uint64_t *out)
{
    for (uint64_t end = (uint64_t)f->nleaf * LEAF; f->ndirty && i < end; ) {
        irq_state_t s = arch_irq_save();
        uint64_t bits = f->leaf[i / LEAF] ? f->leaf[i / LEAF]->dirty >> (i % LEAF) : 0;
        arch_irq_restore(s);
        if (bits) { *out = i + (unsigned)__builtin_ctzll(bits); return true; }
        i = (i / LEAF + 1) * LEAF;
    }
    return false;
}

/* What the reservation of f can give back now that it has fewer dirty pages or runs */
static uint32_t wb_spare_nodes(struct pgfile *f)
{
    uint32_t need = wb_need(f->runs, f->ndirty), spare = f->nodes > need ? f->nodes - need : 0;
    f->nodes -= spare;
    wb_node_total -= spare;
    return spare;
}

/* Drop the dirty pages of f from page `first` on: nobody is to read them again */
static void wb_discard(struct pgfile *f, uint64_t first)
{
    uint32_t blocks = 0;
    for (uint64_t i = first; wb_next(f, i, &i); i++, blocks++) wb_mark(f, i, false);
    if (!blocks) return;
    uint32_t nodes = wb_spare_nodes(f);
    if (f->h) fsd_wb_release(f->vol, blocks, nodes);
}

/* One run of f, at most WB_RUN pages from its lowest dirty one, to the driver. 0, or VE_*: the pages are still
 * dirty (*held) or, lost, have been dropped and the error noted on the file. */
static int wb_write_run(struct pgfile *f, bool *held)
{
    uint64_t first;
    *held = false;
    if (!wb_next(f, 0, &first)) return 0;
    uint32_t n = 0;
    for (; n < WB_RUN && dirty(f, first + n); n++) {
        irq_state_t s = arch_irq_save();
        const void *page = *slot_of(f, first + n);
        arch_irq_restore(s);
        memcpy(wb_buf + (size_t)n * PAGE_SIZE, page, PAGE_SIZE);   /* a dirty page stays */
    }
    uint64_t off = first << PAGE_SHIFT, len = (uint64_t)n * PAGE_SIZE;
    if (len > f->csize - off) len = f->csize - off;
    /* the nodes that go with these pages: what the file needs less without them */
    uint32_t runs = f->runs - !dirty(f, first + n), need = wb_need(runs, f->ndirty - n);
    uint32_t nodes = f->nodes > need ? f->nodes - need : 0;
#ifdef C3_TESTS
    int r;
    if (test_error) { r = test_error; test_error = 0; *held = true; }
    else r = fsd_wb_write(f->h, off, wb_buf, (uint32_t)len, n, nodes, f->mtime, f->ctime, held);
#else
    int r = fsd_wb_write(f->h, off, wb_buf, (uint32_t)len, n, nodes, f->mtime, f->ctime, held);
#endif
    if (r && *held) return r;
    for (uint32_t k = 0; k < n; k++) wb_mark(f, first + k, false);
    f->nodes -= nodes;
    wb_node_total -= nodes;
    if (r) {
        /* lost: read() must not answer with bytes that never reached the disk. Evicted, not read again: this runs
         * inside driver calls that use `bounce`. A mapping keeps the page it has. */
        drop(f, first, first + n);
        record_error(f, r, "a written file");
    }
    return r;
}

static int wb_write_file(struct pgfile *f)
{
    int result = 0;
    while (f->ndirty) {
        bool held;
        int r = wb_write_run(f, &held);
        if (r) result = r;
        if (r && held) break;
    }
    return result;
}

/* A file that lost its name and that only the cache holds: its data is nobody's */
static bool wb_forgotten(const struct pgfile *f) { return f->unnamed && !f->refs && !fsd_wb_other_handle(f->h); }

int pagecache_wb_volume(unsigned volume)
{
    int result = 0;
    for (struct pgfile *f = files; f; f = f->next) {
        if (!f->ndirty || f->vol != volume) continue;
        if (wb_forgotten(f)) { wb_discard(f, 0); continue; }
        int r = wb_write_file(f);
        if (r) result = r;
    }
    return result;
}

/* The file that has been dirty longest among those that became dirty after `after`; NULL: none */
static struct pgfile *wb_oldest(uint64_t after)
{
    struct pgfile *oldest = NULL;
    for (struct pgfile *f = files; f; f = f->next)
        if (f->ndirty && f->since > after && (!oldest || f->since < oldest->since)) oldest = f;
    return oldest;
}

uint32_t pagecache_wb_step(void)
{
    struct pgfile *f;
    for (uint64_t after = 0; (f = wb_oldest(after)); ) {
        after = f->since;
        if (wb_forgotten(f)) { wb_discard(f, 0); continue; }
        uint32_t before = f->ndirty;
        bool held;
        if (wb_write_run(f, &held) && held) continue;       /* tried again before the next commit */
        return before - f->ndirty;
    }
    return 0;
}

uint32_t pagecache_wb_dirty(void) { return wb_total; }

int pagecache_wb_file(uint64_t ino)
{
    struct pgfile *f = find(ino);
    return f ? wb_write_file(f) : 0;
}

void pagecache_wb_closed(uint64_t ino)
{
    struct pgfile *f = find(ino);
    if (!f || !f->ndirty || !wb_forgotten(f)) return;
    struct pgfile **link = &files;
    while (*link != f) link = &(*link)->next;
    destroy(link);
}

void pagecache_wb_touch(uint64_t ino)
{
    struct pgfile *f = find(ino);
    if (f && f->ndirty) f->ctime = fsd_wb_now();
}

/* ---- what the driver asks of the cache ---- */
static bool wb_cached(uint64_t ino, struct fsd_wb_attr *a)
{
    const struct pgfile *f = find(ino);
    if (!f || !f->ndirty) return false;
    *a = (struct fsd_wb_attr){ f->csize, f->mtime, f->ctime };
    return true;
}

static const struct fsd_wb_host wb_host = { pagecache_wb_volume, wb_cached };

#ifdef C3_TESTS
/* Do the counts, the reservations and the page references agree with the dirty bits? With the VFS lock. */
bool pagecache_wb_check(void)
{
    uint32_t total = 0, nodes = 0, count = 0, per_volume[WB_VOLUMES] = { 0 };
    bool ok = true;
    for (const struct pgfile *f = files; f; f = f->next) {
        uint32_t pages = 0, runs = 0;
        bool in = false;
        for (uint64_t i = 0; i < (uint64_t)f->nleaf * LEAF; i++) {
            bool d = false;
            unsigned refs = 0;
            irq_state_t s = arch_irq_save();
            const struct leaf *lf = f->leaf[i / LEAF];
            if (!lf || !lf->dirty) {                /* nothing in this leaf: on to the next */
                arch_irq_restore(s);
                in = false;
                i += LEAF - 1;
                continue;
            }
            if (lf->dirty >> (i % LEAF) & 1) {
                d = true;
                refs = lf->page[i % LEAF] ? page_refs(lf->page[i % LEAF]) : 0;
            }
            arch_irq_restore(s);
            if (d && refs < 2) ok = false;          /* the cache's and the dirty one */
            pages += d;
            runs += d && !in;
            in = d;
        }
        if (pages != f->ndirty) ok = false;
        if (!pages) continue;
        if (runs != f->runs || f->nodes != wb_need(runs, pages) || f->vol >= WB_VOLUMES) { ok = false; continue; }
        per_volume[f->vol] += pages;
        total += pages;
        nodes += f->nodes;
        count++;
    }
    for (unsigned i = 0; i < WB_VOLUMES; i++) ok = ok && per_volume[i] == wb_pages[i];
    ok = ok && total == wb_total && nodes == wb_node_total && count == wb_files;
    if (!ok) kprintf("[fs] write-back: the dirty pages and their counts disagree\n");
    return ok;
}
#endif

bool pagecache_wb_prepare(void)
{
    if (!wb_buf) wb_buf = page_alloc(WB_RUN);
    return wb_buf != NULL;
}

void pagecache_wb_set(bool on, const char *off)
{
    if (!fsd_wb_attach) return;                             /* this driver cannot */
#ifdef C3_TESTS
    pagecache_wb_check();
#endif
    if (on && !pagecache_wb_prepare()) return;
    bool skip[WB_VOLUMES] = { false };
    while (*off) {                                          /* mount points, ':' between them */
        char at[VPATH_MAX];
        size_t n = 0;
        for (; *off && *off != ':'; off++)
            if (n < sizeof(at) - 1) at[n++] = *off;
        at[n] = 0;
        if (*off) off++;
        int volume = fsd_wb_volume_at(at);
        if (volume >= 0 && volume < (int)WB_VOLUMES) skip[volume] = true;
    }
    for (unsigned i = 0; i < WB_VOLUMES; i++) {
        if (on && !skip[i]) wb_on[i] = fsd_wb_attach(i, &wb_host);  /* false: nothing there that can */
        else if (wb_on[i] && !pagecache_wb_volume(i) && !wb_pages[i]) {
            fsd_wb_attach(i, NULL);
            wb_on[i] = false;
        }
    }
}

void pagecache_wb_gone(unsigned volume)
{
    if (volume >= WB_VOLUMES) return;
    for (struct pgfile *f = files; f; f = f->next)
        if (f->ndirty && f->vol == volume) wb_discard(f, 0);
    wb_on[volume] = false;
}

/* ---- write() ---- */
/* The most dirty pages of all volumes together */
static uint32_t wb_limit(void)
{
    uint64_t bytes = platform_ram_bytes() / 16;
    return (uint32_t)((bytes < WB_LIMIT_MAX ? bytes : WB_LIMIT_MAX) / PAGE_SIZE);
}

/* Of one volume: what its device writes in about 100 ms, three quarters of the whole at most */
static uint32_t wb_share(unsigned volume)
{
    uint32_t kb_per_s, flush_us;
    fsd_wb_speed(volume, &kb_per_s, &flush_us);
    uint64_t bytes = (uint64_t)kb_per_s * 1024 / 10;
    if (bytes < WB_SHARE_MIN) bytes = WB_SHARE_MIN;
    uint64_t most = wb_limit() / 4ull * 3;
    return (uint32_t)(bytes / PAGE_SIZE < most ? bytes / PAGE_SIZE : most);
}

/* Which confined program writes, for its own limit; 0: a program of the system or of the user's choice */
static uint32_t wb_program(void)
{
    const struct proc *p = current_task->proc;
    if (!proc_confined(p)) return 0;
    uint32_t h = 2166136261u;
    for (const char *c = p->app_id; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    return h ? h : 1;
}

static uint32_t wb_pages_of(uint32_t program)
{
    uint32_t n = 0;
    for (const struct pgfile *f = files; f; f = f->next)
        if (f->ndirty && f->program == program) n += f->ndirty;
    return n;
}

/* The dirty pages [first, end) added to f: how many are new, and how many runs f has then */
static uint32_t wb_count(const struct pgfile *f, uint64_t first, uint64_t end, uint32_t *runs)
{
    uint32_t fresh = 0, met = 0;
    bool in = false;
    for (uint64_t i = first ? first - 1 : 0; i <= end; i++) {
        bool d = dirty(f, i);
        met += d && !in;
        in = d;
        fresh += !d && i >= first && i < end;
    }
    *runs = f->runs - met + 1;
    return fresh;
}

int pagecache_wb_write(void *h, const char *path, const void *buf, uint32_t n, bool append)
{
    static uint8_t *pages[WB_WRITE_MAX / PAGE_SIZE + 1];       /* the VFS lock */
    static bool aside[WB_WRITE_MAX / PAGE_SIZE + 1];            /* pages[k] is not in the cache yet */
    unsigned vol;
    if (!fsd_wb_attach || !n || n > WB_WRITE_MAX || (vol = fsd_wb_volume_of(h)) >= WB_VOLUMES || !wb_on[vol]) return -1;
    struct fsd_info info;
    uint64_t pos = 0;
    if (fsd_fstat(h, &info) || !info.ino) return -1;
    if (append) pos = info.size;
    else if (fsd_seek(h, 0, VS_CUR, &pos)) return -1;
    if (pos > info.size || pos + n > FILE_MAX || info.size > FILE_MAX) return -1;  /* a gap: see the top */
    struct pgfile *f = find(info.ino);
    bool added = !f;
    if (added && new_file(h, info.ino, path, &f)) return -1;
    if (!f->h || f->src || f->shared || f->stale) return -1;
    if (!f->ndirty) f->vol = (uint8_t)vol;

    uint64_t first = pos >> PAGE_SHIFT, end = (pos + n + PAGE_SIZE - 1) >> PAGE_SHIFT;
    uint32_t program = wb_program(), fresh, runs, need, more, limit = wb_limit();
    if (end - first > wb_share(vol) || end - first > limit / 4) return -1;  /* writing others out would not help */
    for (;;) {                                              /* make room, by writing out what waits */
        fresh = wb_count(f, first, end, &runs);
        need = wb_need(runs, f->ndirty + fresh);
        more = need > f->nodes ? need - f->nodes : 0;
        if (wb_pages[vol] + fresh <= wb_share(vol) && wb_total + fresh <= limit && wb_node_total + more <= limit / 4
            && (f->ndirty || wb_files < WB_FILES_MAX) && (!program || wb_pages_of(program) + fresh <= limit / 4)) break;
        if (!pagecache_wb_step()) return -1;
    }

    /* Every page first, so that the write is delayed as a whole or not at all. A page that the write makes is kept
     * aside and enters the cache filled: a fault maps what is there without the file system's lock. */
    pagecache_ref(f);
    uint32_t got = 0;
    for (uint64_t i = first; i < end; i++, got++) {
        uint64_t at = i << PAGE_SHIFT;
        uint8_t *page = pagecache_cached(f, at);
        aside[got] = false;
        if (!page) {
            /* part of the page stays as it is in the file: read it */
            bool part = (at < pos && at < info.size) || (pos + n < at + PAGE_SIZE && pos + n < info.size);
            if (part) page = fill(f, i, 1);
            else if (!present(f, i)) { page = spare_page(); aside[got] = true; }
        }
        if (page && !aside[got]) {
            uint8_t *own = wb_own(f, i, page);
            if (!own) page_free(page);
            page = own;
        }
        if (!page) break;
        pages[got] = page;
    }
    int done = -1;
    if (got == end - first && !fsd_wb_reserve(vol, fresh, more)) {
        const uint8_t *from = buf;
        uint32_t left = n, k = 0;
        for (; k < got; k++) {
            uint32_t in = k ? 0 : (uint32_t)(pos & (PAGE_SIZE - 1)), len = PAGE_SIZE - in < left ? PAGE_SIZE - in : left;
            if (aside[k]) {                                 /* the rest of it is zero: behind the end of the file */
                memcpy(pages[k] + in, from, len);
                mm_sync_code(pages[k]);
                if (!store(f, first + k, pages[k], true)) break;
                aside[k] = false;
            }
            from += len;
            left -= len;
        }
        if (k < got) fsd_wb_release(vol, fresh, more);      /* no memory for a leaf: write through */
        else {
            if (need < f->nodes) fsd_wb_release(vol, 0, f->nodes - need);      /* two runs became one */
            wb_node_total = wb_node_total - f->nodes + need;
            f->nodes = need;
            f->program = program;
            f->csize = pos + n > info.size ? pos + n : info.size;
            f->mtime = f->ctime = fsd_wb_now();
            from = buf;
            left = n;
            for (k = 0; k < got; k++) {
                uint32_t in = k ? 0 : (uint32_t)(pos & (PAGE_SIZE - 1)), len = PAGE_SIZE - in < left ? PAGE_SIZE - in : left;
                memcpy(pages[k] + in, from, len);
                mm_sync_code(pages[k]);
                wb_mark(f, first + k, true);
                from += len;
                left -= len;
            }
            uint64_t now;
            fsd_seek(h, (int64_t)(pos + n), VS_SET, &now);
            done = (int)n;
        }
    }
    for (uint32_t k = 0; k < got; k++) page_free(pages[k]);
    /* what was stored for a write that goes through after all must not stay: it may not reach the file */
    if (done < 0) drop(f, first, end);
    pagecache_unref(f);
    if (added) limit_idle();
    return done;
}

/* A write that went through, of [at, at + n), meets a file with dirty pages: those take the new bytes and stay
 * dirty. Of a file that is mapped shared the clean ones take them too, for the mapping and read() are served from
 * them; of any other file they are read again when asked for. Without memory for a copy the page is changed where
 * it is, for its other holders too: keeping its old bytes would later write them over the new ones. */
static void wb_through(struct pgfile *f, uint64_t at, const uint8_t *buf, uint32_t n)
{
    if (at + n > f->csize) f->csize = at + n;
    f->mtime = f->ctime = fsd_wb_now();
    while (n) {
        uint32_t in = (uint32_t)(at & (PAGE_SIZE - 1)), len = PAGE_SIZE - in < n ? PAGE_SIZE - in : n;
        uint64_t i = at >> PAGE_SHIFT;
        uint8_t *page = dirty(f, i) || f->shared ? pagecache_cached(f, at - in) : NULL;
        if (page) {
            uint8_t *own = wb_own(f, i, page);
            if (own) page = own;
            memcpy(page + in, buf, len);
            mm_sync_code(page);
            page_free(page);
        } else if (!f->shared) drop(f, i, i + 1);
        at += len; buf += len; n -= len;
    }
}

/* ---- changes ---- */
static struct pgfile *of_handle(void *h)
{
    if (!files) return NULL;
    return find(fsd_file_id(h));
}

/* The bytes [at, at + n) into the pages that are cached. The instruction caches follow, for a mapped program. */
static void update(struct pgfile *f, uint64_t at, const uint8_t *buf, uint32_t n)
{
    while (n) {
        uint32_t in = (uint32_t)(at & (PAGE_SIZE - 1)), len = PAGE_SIZE - in < n ? PAGE_SIZE - in : n;
        uint8_t *page = pagecache_cached(f, at - in);
        if (page) {
            memcpy(page + in, buf, len);
            mm_sync_code(page);
            page_free(page);
        }
        at += len; buf += len; n -= len;
    }
}

/* The disk does not hold what the cached pages [from, to) in bytes say, or nobody knows what it holds. Pages of
 * a file that is mapped shared are read again in place, as the mapping keeps looking at them; others are dropped
 * and read at the next fault. With the VFS lock. */
static void reread(struct pgfile *f, uint64_t from, uint64_t to)
{
    uint64_t first = from >> PAGE_SHIFT, end = (to >> PAGE_SHIFT) + ((to & (PAGE_SIZE - 1)) != 0);
    if (f->writers) {               /* its pages may be newer than anything on the disk */
        f->stale = true;
        return;
    }
    if (!f->shared) {
        drop(f, first, end);
        return;
    }
    if (end > (uint64_t)f->nleaf * LEAF) end = (uint64_t)f->nleaf * LEAF;
    for (uint64_t i = first; i < end; i++) {
        uint8_t *page = dirty(f, i) ? NULL : pagecache_cached(f, i << PAGE_SHIFT);
        if (!page) continue;                    /* a dirty page is newer than the disk */
        int got = fsd_pread(f->h, i << PAGE_SHIFT, bounce, PAGE_SIZE);
        if (got >= 0) {
            memcpy(page, bounce, (size_t)got);
            memset(page + got, 0, PAGE_SIZE - (size_t)got);
            mm_sync_code(page);
        } else {                    /* what it holds may be newer than the disk: no new mapping is to see it */
            irq_state_t s = arch_irq_save();
            void **at = slot_of(f, i);
            if (at && *at == (void *)page) evict(at);
            arch_irq_restore(s);
        }
        page_free(page);
    }
}

void pagecache_wrote(void *h, const void *buf, uint32_t len, int n)
{
    struct pgfile *f = of_handle(h);
    if (!f) return;
    uint64_t pos = 0;
    if (fsd_seek(h, 0, VS_CUR, &pos)) reread(f, 0, UINT64_MAX);
    /* a failed or short write: a part of the rest may have reached the file without being counted */
    else if (n < 0 || (uint32_t)n < len) {
        uint64_t start = pos - (n > 0 ? (unsigned)n : 0);
        /* first what counted goes into the dirty pages, which reread() leaves as they are */
        if (n > 0 && f->ndirty) wb_through(f, start, buf, (uint32_t)n);
        reread(f, start, start + len);
    } else if (f->ndirty) {
        uint64_t start = pos - (unsigned)n;
        if (f->shared && f->writers && start > f->size) clear(f, f->size, start);
        wb_through(f, start, buf, (uint32_t)n);
    } else if (f->shared) {
        uint64_t start = pos - (unsigned)n;
        if (f->writers && start > f->size) clear(f, f->size, start);    /* the gap that the file grew over */
        update(f, start, buf, (uint32_t)n);
    } else drop(f, (pos - (unsigned)n) >> PAGE_SHIFT, (pos + PAGE_SIZE - 1) >> PAGE_SHIFT);
    if (f->writers && n > 0 && pos > f->size) f->size = pos;
}

void pagecache_changed(void *h, uint64_t off, uint64_t len)
{
    struct pgfile *f = of_handle(h);
    struct fsd_info info;
    if (!f || !len) return;
    uint64_t end = len > UINT64_MAX - off ? UINT64_MAX : off + len;
    if (!f->shared) {
        drop(f, off >> PAGE_SHIFT, (end >> PAGE_SHIFT) + ((end & (PAGE_SIZE - 1)) != 0));
        return;
    }
    if (fsd_fstat(f->h, &info)) return;
    if (end > info.size) end = info.size;
    if (f->writers && off > f->size) clear(f, f->size, off);            /* the gap that the file grew over */
    if (end > (uint64_t)f->nleaf * LEAF * PAGE_SIZE) end = (uint64_t)f->nleaf * LEAF * PAGE_SIZE;
    for (uint64_t at = off; at < end; ) {
        uint32_t in = (uint32_t)(at & (PAGE_SIZE - 1));
        uint32_t n = end - at < PAGE_SIZE - in ? (uint32_t)(end - at) : PAGE_SIZE - in;
        uint8_t *page = pagecache_cached(f, at - in);
        if (page) {
            if (fsd_pread(f->h, at, bounce, n) == (int)n) {
                memcpy(page + in, bounce, n);
                mm_sync_code(page);
            }
            page_free(page);
        }
        at += n;
    }
    if (f->writers && info.size > f->size) f->size = info.size;
}

void pagecache_stale(uint64_t ino)
{
    for (struct pgfile *f = files; f; f = f->next)
        if (f->h && !f->src && (!ino || f->ino == ino)) reread(f, 0, UINT64_MAX);
}

#ifdef C3_TESTS
void pagecache_test_reread(void)
{
    vfs_lock_io();
    for (struct pgfile *f = files; f; f = f->next) {
        uint32_t writers = f->writers;
        f->writers = 0;
        if (f->h) reread(f, 0, UINT64_MAX);
        f->writers = writers;
    }
    vfs_unlock_io();
}
#endif

uint32_t pagecache_serve(void *h, const char *path, void *buf, uint32_t n)
{
    uint64_t ino = n ? fsd_file_id(h) : 0, pos = 0, end = 0;
    struct fsd_info info;
    if (!ino || fsd_seek(h, 0, VS_CUR, &pos) || fsd_fstat(h, &info) || pos >= info.size || pos >= FILE_MAX) return 0;
    uint64_t size = info.size < FILE_MAX ? info.size : FILE_MAX;
    if (n > size - pos) n = (uint32_t)(size - pos);
    if (n > INT32_MAX) n = INT32_MAX;
    struct pgfile *f = find(ino);
    bool added = !f;
    if (added && new_file(h, ino, path, &f)) return 0;
    if (!f->h) return 0;
    pagecache_ref(f);                           /* nothing below may let it go while it is filled */
    uint32_t had = f->nleaf;
    if (f->stale && !f->writers) {
        f->stale = false;
        reread(f, 0, UINT64_MAX);
    }
    uint32_t done = 0;
    while (done < n) {
        uint64_t at = pos + done;
        uint32_t in = (uint32_t)(at & (PAGE_SIZE - 1)), len = PAGE_SIZE - in < n - done ? PAGE_SIZE - in : n - done;
        uint8_t *page = pagecache_cached(f, at - in);
        if (!page) {
            uint64_t need = ((uint64_t)in + (n - done) + PAGE_SIZE - 1) / PAGE_SIZE;
            page = fill(f, at >> PAGE_SHIFT, need < AHEAD_MAX ? (uint32_t)need : AHEAD_MAX);
        }
        if (!page) break;                       /* the pool is full or the disk failed: the driver reads the rest */
        memcpy((uint8_t *)buf + done, page + in, len);
        page_free(page);
        done += len;
    }
    pagecache_unref(f);
    if (added || f->nleaf != had) limit_idle();
    if (done && fsd_seek(h, (int64_t)(pos + done), VS_SET, &end)) return 0;
    return done;
}

void pagecache_read(void *h, void *buf, int n)
{
    struct pgfile *f = of_handle(h);
    uint64_t pos = 0;
    if (!f || (!f->shared && !f->ndirty) || n <= 0 || fsd_seek(h, 0, VS_CUR, &pos)) return;
    uint8_t *to = buf;
    for (uint64_t at = pos - (unsigned)n; at < pos; ) {
        uint32_t in = (uint32_t)(at & (PAGE_SIZE - 1)), len = pos - at < PAGE_SIZE - in ? (uint32_t)(pos - at) : PAGE_SIZE - in;
        /* of a file that is not mapped shared only the dirty pages can differ from the disk */
        uint8_t *page = f->shared || dirty(f, at >> PAGE_SHIFT) ? pagecache_cached(f, at - in) : NULL;
        if (page) { memcpy(to, page + in, len); page_free(page); }
        at += len; to += len;
    }
}

void pagecache_resized(void *h, uint64_t size)
{
    struct pgfile *f = of_handle(h);
    if (!f) return;
    if (f->ndirty) {                        /* the driver has made the change: what lies behind it goes */
        uint64_t i = size >> PAGE_SHIFT;
        uint32_t in = (uint32_t)(size & (PAGE_SIZE - 1));
        uint8_t *page = in && size < f->csize && dirty(f, i) ? pagecache_cached(f, i << PAGE_SHIFT) : NULL;
        if (page) {                         /* without memory for a copy, in place: the old tail must not stay */
            uint8_t *own = wb_own(f, i, page);
            if (own) page = own;
            memset(page + in, 0, PAGE_SIZE - in);
            mm_sync_code(page);
            page_free(page);
        }
        f->csize = size;                    /* before the discard: the file may have none left after it */
        f->mtime = f->ctime = fsd_wb_now();
        wb_discard(f, (size + PAGE_SIZE - 1) >> PAGE_SHIFT);
    }
    if (!f->shared) {
        drop(f, size >> PAGE_SHIFT, UINT64_MAX);    /* the page that holds the new end too, unless dirty */
        return;
    }
    /* A shared mapping keeps looking at the pages it has, and has to see what is written there later: they stay
     * in the cache, cleared from the new end on, or from the old one if the file grew. */
    clear(f, f->writers && f->size < size ? f->size : size, UINT64_MAX);
    f->size = size;
}

void pagecache_unmounted(void)
{
    memset(wb_on, 0, sizeof(wb_on));
    for (struct pgfile *f = files; f; f = f->next) {
        if (f->src && !f->src->unmounted) continue;     /* not of the file system: it goes on */
        if (f->ndirty) record_error(f, VE_IO, "a written file");
        wb_discard(f, 0);
        drop(f, 0, UINT64_MAX);
        f->ino = 0;
        if (f->src) f->src->unmounted(f->h);
        else f->h = NULL;
    }
}
