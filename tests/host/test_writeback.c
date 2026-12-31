/* Write-back of the page cache (fs/pagecache.c) against a driver and a page pool that live in this file. The driver
 * side of the same interface is tests/host/test_fsd_wb.c. */
#include <stdlib.h>
#include "kernel.h"
#include "fsdrv.h"
#include "fsd_wb.h"
#include "pagecache.h"
#include "page.h"
#include "test.h"

/* ---- a page pool ---- */
#define POOL 2048
static uint8_t pool[POOL][PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
static unsigned refs[POOL];

static bool no_memory;          /* page_alloc() and page_spare() refuse */
static bool watch_zero;         /* a page that enters the cache must be filled already */
static struct pgfile *share_on_spare;  /* mapped shared while a copy of a page is being made */

static unsigned page_of(const void *p) { return (unsigned)(((const uint8_t *)p - pool[0]) / PAGE_SIZE); }
void *page_alloc(unsigned n)
{
    for (unsigned at = 0, i; !no_memory && at + n <= POOL; at++) {
        for (i = 0; i < n && !refs[at + i]; i++) {}
        if (i < n) continue;
        for (i = 0; i < n; i++) refs[at + i] = 1;
        memset(pool[at], 0, (size_t)n * PAGE_SIZE);
        return pool[at];
    }
    return NULL;
}
void *page_alloc_free(unsigned n) { return NULL; }
bool page_ref(void *p) { refs[page_of(p)]++; return true; }
void page_free(void *p) { CHECK(refs[page_of(p)] > 0); refs[page_of(p)]--; }
void page_free_n(void *p, unsigned n) { for (unsigned i = 0; i < n; i++) page_free((uint8_t *)p + (size_t)i * PAGE_SIZE); }
unsigned page_refs(const void *p) { return refs[page_of(p)]; }
bool page_spare(void)
{
    if (share_on_spare) pagecache_ref_shared(share_on_spare);
    share_on_spare = NULL;
    return !no_memory;
}
void page_stats(uint32_t *total_kb, uint32_t *free_kb) { *total_kb = *free_kb = POOL * 4; }
void page_set_cache(void *p, void **slot) { if (watch_zero) CHECK(*(const uint8_t *)p != 0); }
void page_uncache(void *p) {}
void page_used(void *p) {}
void page_set_reclaim(void (*evict)(void **slot)) {}
void page_cache_overhead(int pages) {}

/* ---- the kernel ---- */
static struct task me;
struct task *current_task = &me;
void *kmalloc_owner(size_t n, int owner) { return malloc(n); }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
void heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks) { *total = 16u << 20; *used = *largest_free = 0; *blocks = 0; }
uint64_t platform_ram_bytes(void) { return 256u << 20; }
void vfs_lock(void) {}
void vfs_unlock(void) {}
static struct pgfile *share_on_lock;    /* mapped shared by somebody who had the file system's lock first */
static int io_locked;
void vfs_lock_io(void)
{
    CHECK(!io_locked++);                /* not recursive */
    if (share_on_lock) pagecache_ref_shared(share_on_lock);
    share_on_lock = NULL;
}
void vfs_unlock_io(void) { CHECK(io_locked-- == 1); }
int vfs_path(int fd, char *out) { return VE_BADF; }
static void *mapped_handle;             /* what descriptor 0 is, for pagecache_open() */
void *vfsl_file(int fd, int *mode) { *mode = VO_READ; return mapped_handle; }

/* ---- a file system of a few files ---- */
#define FILE_BYTES (1u << 20)
struct file { uint8_t data[FILE_BYTES]; uint64_t size; int64_t mtime; bool linked; unsigned handles; };
struct handle { uint64_t ino, pos; };
static struct file disk[19];
static const struct fsd_wb_host *host;
static uint32_t blocks_held, nodes_held;
static int64_t clock_ns = 1000;
static int fail_next;                   /* the next delayed write fails with this */
static bool fail_keeps;                 /* and leaves the reservation */

static struct file *file_of(const void *h) { return &disk[((const struct handle *)h)->ino]; }
static struct handle *open_file(uint64_t ino)
{
    struct handle *h = calloc(1, sizeof(*h));
    h->ino = ino;
    disk[ino].handles++;
    return h;
}
uint64_t fsd_file_id(void *h) { return ((struct handle *)h)->ino; }
int fsd_map_open(void **map, void *h) { *map = open_file(fsd_file_id(h)); return 0; }
int fsd_close(void *h) { file_of(h)->handles--; free(h); return 0; }
bool fsd_linked(void *h) { return file_of(h)->linked; }
uint32_t fsd_read_run(void) { return 0; }
int fsd_fstat(void *h, struct fsd_info *info)
{
    struct fsd_wb_attr a;
    memset(info, 0, sizeof(*info));
    info->ino = fsd_file_id(h);
    info->size = file_of(h)->size;
    if (host && host->cached(info->ino, &a)) info->size = a.size;
    return 0;
}
int fsd_seek(void *h, int64_t off, int whence, uint64_t *pos)
{
    struct handle *f = h;
    if (whence == VS_SET) f->pos = (uint64_t)off;
    *pos = f->pos;
    return 0;
}
int fsd_pread(void *h, uint64_t off, void *buf, uint32_t n)
{
    struct file *f = file_of(h);
    if (off >= f->size) return 0;
    if (n > f->size - off) n = (uint32_t)(f->size - off);
    memcpy(buf, f->data + off, n);
    return (int)n;
}
int fsd_pwrite(void *h, uint64_t off, const void *buf, uint32_t n)
{
    struct file *f = file_of(h);
    memcpy(f->data + off, buf, n);
    if (off + n > f->size) f->size = off + n;
    return 0;
}

unsigned fsd_wb_volume_of(void *h) { return 0; }
int fsd_wb_volume_at(const char *at) { return strcmp(at, "/") ? -1 : 0; }
bool fsd_wb_attach(unsigned volume, const struct fsd_wb_host *to) { if (volume) return false; host = to; return true; }
int fsd_wb_reserve(unsigned volume, uint32_t blocks, uint32_t nodes) { blocks_held += blocks; nodes_held += nodes; return 0; }
void fsd_wb_release(unsigned volume, uint32_t blocks, uint32_t nodes)
{
    CHECK(blocks <= blocks_held && nodes <= nodes_held);
    blocks_held -= blocks;
    nodes_held -= nodes;
}
int fsd_wb_write(void *map, uint64_t off, const void *buf, uint32_t len, uint32_t blocks, uint32_t nodes,
                 int64_t mtime, int64_t ctime, bool *held)
{
    *held = false;
    if (fail_next) {
        int r = fail_next;
        fail_next = 0;
        *held = fail_keeps;
        if (!fail_keeps) fsd_wb_release(0, blocks, nodes);
        return r;
    }
    fsd_wb_release(0, blocks, nodes);
    fsd_pwrite(map, off, buf, len);
    file_of(map)->mtime = mtime;
    return 0;
}
int64_t fsd_wb_now(void) { return ++clock_ns; }
bool fsd_wb_other_handle(void *map) { return file_of(map)->handles > 1; }
void fsd_wb_speed(unsigned volume, uint32_t *kb_per_s, uint32_t *flush_us) { *kb_per_s = 100000; *flush_us = 0; }

/* ---- the checks ---- */
static uint8_t data[64 << 10], back[64 << 10];

static struct handle *fresh(uint64_t ino, uint64_t size)
{
    memset(&disk[ino], 0, sizeof(disk[ino]));
    memset(disk[ino].data, 'o', size);
    disk[ino].size = size;
    disk[ino].linked = true;
    return open_file(ino);
}
static int put(struct handle *h, uint64_t at, uint32_t n, char c)
{
    h->pos = at;
    memset(data, c, n);
    return pagecache_wb_write(h, "/f", data, n, false);
}
/* The bytes [at, at + n) as read() sees them are all c */
static bool reads(struct handle *h, uint64_t at, uint32_t n, char c)
{
    h->pos = at;
    if (pagecache_serve(h, "/f", back, n) != n) return false;
    for (uint32_t i = 0; i < n; i++)
        if (back[i] != (uint8_t)c) return false;
    return true;
}
/* A page that somebody else holds, found by its first byte: as a private mapping would hold it */
static uint8_t *hold(char c)
{
    for (unsigned i = 0; i < POOL; i++)
        if (refs[i] && pool[i][0] == c) { refs[i]++; return pool[i]; }
    CHECK(!"no page to hold");
    return NULL;
}
/* What vfs_write() does when the cache does not take a write: n of len bytes of c at `at` reach the file */
static void through(struct handle *h, uint64_t at, uint32_t len, int n, char c)
{
    memset(data, c, len);
    if (n > 0) fsd_pwrite(h, at, data, (uint32_t)n);
    h->pos = at + (n > 0 ? (unsigned)n : 0);
    pagecache_wrote(h, data, len, n);
}
static void done(struct handle *h)
{
    uint64_t ino = h->ino;
    fsd_close(h);
    pagecache_wb_closed(ino);
}

static unsigned pages_taken(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < POOL; i++) n += refs[i] != 0;
    return n;
}

int main(void)
{
    /* the buffer is taken at mount: switching write-back on later takes no page */
    CHECK(pagecache_wb_prepare() && pages_taken() == 32);
    pagecache_wb_set(true, "");
    CHECK(pages_taken() == 32);
    CHECK(host != NULL);

    /* kept in memory, seen by everybody, written out later */
    struct handle *h = fresh(1, 0);
    CHECK(put(h, 0, 10000, 'a') == 10000 && h->pos == 10000);
    CHECK(disk[1].size == 0 && pagecache_wb_dirty() == 3 && blocks_held == 3 && nodes_held == 3);
    struct fsd_info info;
    fsd_fstat(h, &info);
    CHECK(info.size == 10000);
    CHECK(reads(h, 0, 10000, 'a'));
    CHECK(put(h, 20000, 10, 'x') == -1);                        /* a gap behind the end */
    CHECK(pagecache_wb_volume(0) == 0);
    CHECK(disk[1].size == 10000 && disk[1].data[9999] == 'a' && disk[1].mtime && !pagecache_wb_dirty());
    CHECK(!blocks_held && !nodes_held);
    done(h);

    /* a part of a block that is not cached is read first; two runs that meet give nodes back */
    h = fresh(2, 16384);
    CHECK(put(h, 100, 10, 'b') == 10 && reads(h, 0, 100, 'o') && reads(h, 110, 3000, 'o'));
    CHECK(put(h, 8192, 4096, 'c') == 4096 && blocks_held == 2 && nodes_held == 6);
    CHECK(put(h, 4096, 4096, 'd') == 4096 && blocks_held == 3 && nodes_held == 3);
    CHECK(disk[2].data[100] == 'o');
    CHECK(pagecache_wb_step() == 3 && disk[2].data[100] == 'b' && disk[2].data[4096] == 'd' && disk[2].data[12288] == 'o');
    CHECK(!blocks_held && !nodes_held);
    done(h);

    /* a page that somebody else holds keeps its old bytes */
    h = fresh(3, 4096);
    CHECK(reads(h, 0, 4096, 'o'));
    void *src_held = NULL;
    CHECK(put(h, 0, 4096, 'e') == 4096);
    CHECK(pagecache_wb_file(3) == 0);
    for (unsigned i = 0; i < POOL; i++) if (refs[i] && pool[i][0] == 'e') { src_held = pool[i]; page_ref(src_held); }
    CHECK(put(h, 0, 4096, 'g') == 4096);
    CHECK(((uint8_t *)src_held)[0] == 'e' && reads(h, 0, 4096, 'g'));
    page_free(src_held);

    /* truncation: what lies behind the new end is gone, also from the page that holds it */
    CHECK(put(h, 4096, 8192, 'h') == 8192);
    disk[3].size = 100;                                         /* what the driver does */
    pagecache_resized(h, 100);
    CHECK(pagecache_wb_dirty() == 1 && blocks_held == 1 && nodes_held == 3);
    CHECK(reads(h, 0, 100, 'g'));
    CHECK(pagecache_wb_volume(0) == 0 && disk[3].size == 100 && !blocks_held && !nodes_held);
    done(h);

    /* a file that loses its name while nobody else has it open: nothing is written */
    h = fresh(4, 0);
    CHECK(put(h, 0, 4096, 'i') == 4096);
    disk[4].linked = false;
    pagecache_unnamed(4);
    CHECK(pagecache_wb_dirty() == 1);                           /* still open */
    done(h);
    CHECK(!pagecache_wb_dirty() && !blocks_held && !nodes_held && disk[4].size == 0 && !disk[4].handles);

    /* a failure that passes keeps the pages; one that does not drops them, and it is told once */
    h = fresh(5, 0);
    CHECK(put(h, 0, 4096, 'j') == 4096);
    uint32_t seen = 0;
    fail_next = VE_NOMEM; fail_keeps = true;
    CHECK(pagecache_wb_volume(0) == VE_NOMEM && pagecache_wb_dirty() == 1 && blocks_held == 1);
    CHECK(pagecache_error_of(5, &seen) == 0);
    fail_next = VE_IO; fail_keeps = false;
    CHECK(pagecache_wb_volume(0) == VE_IO && !pagecache_wb_dirty() && !blocks_held && !nodes_held);
    CHECK(pagecache_error_of(5, &seen) == VE_IO && pagecache_error_of(5, &seen) == 0);
    done(h);

    /* switched off: written out, and write() goes through again */
    h = fresh(6, 0);
    CHECK(put(h, 0, 5000, 'k') == 5000);
    pagecache_wb_set(false, "");
    CHECK(disk[6].size == 5000 && !pagecache_wb_dirty() && host == NULL);
    CHECK(put(h, 0, 10, 'l') == -1);
    done(h);

    pagecache_wb_set(true, "");

    /* a short or failed write that meets dirty pages: what counted is in them */
    h = fresh(7, 0);
    CHECK(put(h, 0, 4096, 'a') == 4096);
    through(h, 0, 20, 10, 'n');
    through(h, 100, 20, VE_IO, 'm');
    CHECK(reads(h, 0, 10, 'n') && reads(h, 10, 4086, 'a') && pagecache_wb_check());
    CHECK(pagecache_wb_volume(0) == 0 && disk[7].data[0] == 'n' && disk[7].data[10] == 'a' && disk[7].data[100] == 'a');
    done(h);

    /* a new page is filled before it can be found */
    h = fresh(8, 0);
    watch_zero = true;
    CHECK(put(h, 0, 8192, 'p') == 8192);
    watch_zero = false;
    CHECK(pagecache_wb_volume(0) == 0);
    done(h);

    /* without memory: a new write goes through, one that went through still lands in a held dirty page */
    h = fresh(9, 0);
    CHECK(put(h, 0, 4096, 'q') == 4096);
    uint8_t *kept = hold('q');
    no_memory = true;
    CHECK(put(h, 4096, 4096, 'r') == -1 && pagecache_wb_dirty() == 1);
    through(h, 0, 10, 10, 's');
    CHECK(pagecache_wb_volume(0) == 0 && disk[9].data[0] == 's' && disk[9].data[10] == 'q');
    no_memory = false;
    page_free(kept);
    done(h);

    /* truncated without memory: the old tail must not come back when the file grows again */
    h = fresh(10, 0);
    CHECK(put(h, 0, 4096, 't') == 4096);
    kept = hold('t');
    no_memory = true;
    disk[10].size = 100;
    pagecache_resized(h, 100);
    disk[10].size = 200;
    pagecache_resized(h, 200);
    no_memory = false;
    CHECK(reads(h, 100, 100, 0) && pagecache_wb_check());
    CHECK(pagecache_wb_volume(0) == 0 && disk[10].size == 200 && disk[10].data[99] == 't' && !disk[10].data[150]);
    page_free(kept);
    done(h);

    /* pages lost at write-out are not read back from the cache */
    h = fresh(11, 4096);
    CHECK(put(h, 0, 4096, 'u') == 4096);
    fail_next = VE_IO; fail_keeps = false;
    CHECK(pagecache_wb_volume(0) == VE_IO && reads(h, 0, 4096, 'o') && pagecache_wb_check());
    done(h);

    /* the file dirty longest goes first */
    h = fresh(12, 0);
    struct handle *later = fresh(13, 0);
    CHECK(put(h, 0, 4096, 'v') == 4096 && put(later, 0, 4096, 'w') == 4096);
    CHECK(pagecache_wb_step() == 1 && disk[12].size == 4096 && disk[13].size == 0);
    CHECK(pagecache_wb_step() == 1 && disk[13].size == 4096);
    done(h);
    done(later);

    /* mapped shared (read only) while the copy for another holder is made: no exchange, the mapping's page changes */
    h = fresh(15, 4096);
    mapped_handle = h;
    struct pgfile *f;
    CHECK(pagecache_open(0, false, &f) == 0);
    CHECK(put(h, 0, 4096, 'y') == 4096);
    uint8_t *mapped = hold('y');
    share_on_spare = f;
    CHECK(put(h, 0, 4096, 'z') == 4096 && !share_on_spare && mapped[0] == 'z' && reads(h, 0, 4096, 'z'));
    uint8_t *page = pagecache_cached(f, 0);
    CHECK(page == mapped && pagecache_wb_check());
    page_free(page);
    page_free(mapped);
    pagecache_unref_shared(f);
    mapped_handle = NULL;
    done(h);

    /* mapped shared with a dirty page: a write that goes through also lands in a clean cached page */
    h = fresh(16, 8192);
    mapped_handle = h;
    CHECK(pagecache_open(0, false, &f) == 0);
    CHECK(put(h, 0, 8192, 'a') == 8192 && pagecache_wb_volume(0) == 0);
    CHECK(put(h, 0, 4096, 'b') == 4096 && pagecache_wb_dirty() == 1);
    pagecache_ref_shared(f);
    mapped = pagecache_cached(f, 4096);
    through(h, 4096, 10, 10, 'c');
    CHECK(mapped && mapped[0] == 'c' && mapped[10] == 'a' && reads(h, 4096, 10, 'c'));
    CHECK(pagecache_wb_dirty() == 1 && pagecache_wb_check());
    if (mapped) page_free(mapped);
    pagecache_unref_shared(f);
    mapped_handle = NULL;
    CHECK(pagecache_wb_volume(0) == 0);
    done(h);

    /* the last writer goes while the pages are stale: they are dropped, but not once another shared mapping has been
     * counted, which the lock is waited for to see */
    for (int raced = 0; raced < 2; raced++) {
        h = fresh(raced ? 18 : 17, 4096);
        mapped_handle = h;
        CHECK(pagecache_open(0, false, &f) == 0);
        pagecache_ref_writer(f);
        mapped = pagecache_page(f, 0);
        CHECK(mapped != NULL);
        page_free(mapped);                  /* the cache keeps its own reference */
        pagecache_stale(fsd_file_id(h));    /* left alone: there is a writer */
        share_on_lock = raced ? f : NULL;
        pagecache_unref_writer(f);
        CHECK(!share_on_lock && !io_locked);
        page = pagecache_cached(f, 0);
        CHECK(raced ? page == mapped : page == NULL);
        if (page) page_free(page);
        if (raced) pagecache_unref_shared(f);
        pagecache_unref(f);
        mapped_handle = NULL;
        done(h);
    }

    /* a volume named in the off list writes out and writes through */
    h = fresh(14, 0);
    CHECK(put(h, 0, 10, 'x') == 10);
    pagecache_wb_set(true, "/volumes/none:/");
    CHECK(disk[14].size == 10 && host == NULL && put(h, 0, 10, 'y') == -1);
    done(h);
    CHECK(pagecache_wb_check() && !blocks_held && !nodes_held);

    return test_end("test_writeback");
}
