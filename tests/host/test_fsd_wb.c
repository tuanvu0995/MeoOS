/* Delayed writes (fs/fsd_wb.h): the SenFS driver on disks in memory, with a small cache of one file per volume
 * standing in for the page cache. */
#include <stdlib.h>
#include "kernel.h"
#include "fsdrv.h"
#include "fsd_wb.h"
#include "test.h"


#define BLOCKS  8192u                       /* 32 MB */
#define PAGES   256
#define UID     1000
#define GID     1001

void *kmalloc_owner(size_t n, int owner) { return calloc(1, n); }
void  kfree(void *p) { free(p); }
size_t fsd_test_strlcpy(char *d, const char *s, size_t n) { return (size_t)snprintf(d, n, "%s", s); }
int   random_get(void *out, size_t n) { memset(out, 7, n); return 0; }
void *page_alloc(unsigned n) { return NULL; }           /* no pool: everything from the heap */
void  page_free(void *p) {}
void  page_free_n(void *p, unsigned n) {}
int   page_is_pool(const void *p) { return 0; }
uint64_t time_now_us(void) { return 1; }
uint64_t platform_time_us(void) { return 1; }
uint64_t platform_ram_bytes(void) { return 16u << 20; }    /* the smallest cache */
void heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks) { *total = *used = *largest_free = 0; *blocks = 0; }
void  vfs_fs_failed(void) { printf("vfs_fs_failed\n"); exit(1); }


/* ---- two disks ---- */
struct disk { uint8_t data[BLOCKS * 4096u]; unsigned flushes, fail_writes; bool gone; };
static struct disk disks[2];

static int rd(const struct blockdev *d, uint64_t s, void *buf, uint32_t n)
{
    struct disk *k = &disks[d->flags >> 16];
    if (k->gone) return BLK_ENODEV;
    memcpy(buf, k->data + s * 4096, n * 4096u);
    return 0;
}
static int wr(const struct blockdev *d, uint64_t s, const void *buf, uint32_t n)
{
    struct disk *k = &disks[d->flags >> 16];
    if (k->gone) return BLK_ENODEV;
    if (k->fail_writes) { k->fail_writes--; return -5; }                   /* a write the device refuses */
    memcpy(k->data + s * 4096, buf, n * 4096u);
    return 0;
}
static int flush(const struct blockdev *d)
{
    struct disk *k = &disks[d->flags >> 16];
    if (k->gone) return BLK_ENODEV;
    k->flushes++;
    return 0;
}
#define DISK(n) { .read = rd, .write = wr, .sync = flush, .sector_size = 4096, .max_count = 32, .sectors = BLOCKS, \
                  .flags = (n) << 16 }
static const struct blockdev root_dev = DISK(0), second_dev = DISK(1);

/* ---- the cache: one file a volume ---- */
static struct cached_file {
    void *file, *map;
    uint64_t ino, size;
    uint8_t data[PAGES * 4096];
    bool dirty[PAGES];
    unsigned outs, lost;                    /* write_out() calls; pages the driver could not keep */
} cache[2];

static int write_out(unsigned volume)
{
    struct cached_file *c = &cache[volume];
    int result = 0;

    c->outs++;
    for (int p = 0; p < PAGES; p++) {
        if (!c->dirty[p]) continue;
        uint64_t len = c->size - p * 4096ull < 4096 ? c->size - p * 4096ull : 4096;
        bool held;
        int r = fsd_wb_write(c->map, p * 4096ull, c->data + p * 4096, (uint32_t)len, 1, 3, 77000000000, 78000000000, &held);
        if (r) result = r;
        if (r && held) break;            /* as the page cache: the file waits for another try */
        if (r) c->lost++;
        c->dirty[p] = false;
    }
    return result;
}

static bool cached(uint64_t ino, struct fsd_wb_attr *a)
{
    for (int i = 0; i < 2; i++) {
        if (!cache[i].map || cache[i].ino != ino) continue;
        *a = (struct fsd_wb_attr){ cache[i].size, 77000000000, 78000000000 };
        return true;
    }
    return false;
}
static const struct fsd_wb_host host = { write_out, cached };
static const struct fsd_new as = { UID, GID, 0600 }, folder = { UID, GID, 0700 };

static void cache_open(unsigned volume, const char *path)
{
    struct cached_file *c = &cache[volume];
    memset(c, 0, sizeof(*c));
    CHECK(fsd_open(&c->file, path, VO_WRITE | VO_READ | VO_CREAT, &as) == 0);
    CHECK(fsd_map_open(&c->map, c->file) == 0);
    CHECK(fsd_wb_volume_of(c->map) == volume && fsd_wb_other_handle(c->map));
    c->ino = fsd_file_id(c->file);
}

/* Dirty every other page of the first `pages`, the last one in part; returns how many were granted */
static int cache_fill(unsigned volume, int pages)
{
    struct cached_file *c = &cache[volume];
    int granted = 0;

    for (int p = 0; p < pages; p += 2) {
        if (fsd_wb_reserve(volume, 1, 3)) break;
        memset(c->data + p * 4096, p + 1 + (int)volume, 4096);
        c->dirty[p] = true;
        c->size = p * 4096ull + 100;
        granted++;
    }
    return granted;
}

static int held_pages(unsigned volume)
{
    int n = 0;
    for (int p = 0; p < PAGES; p++) n += cache[volume].dirty[p];
    return n;
}

static void check_file(unsigned volume, const char *path, int granted)
{
    struct fsd_info info;
    static uint8_t back[100];
    void *f;

    CHECK(fsd_stat(path, &info) == 0 && info.size == cache[volume].size && info.mtime == 77);
    CHECK(fsd_open(&f, path, VO_READ, &as) == 0);
    for (int p = 0; p < granted * 2 - 1; p += 2) {
        uint64_t pos;
        CHECK(fsd_seek(f, p * 4096ll, VS_SET, &pos) == 0 && fsd_read(f, back, 100) == 100);
        CHECK(back[0] == (uint8_t)(p + 1 + (int)volume) && back[99] == back[0]);
    }
    CHECK(fsd_close(f) == 0);
}

/* Files made, renamed and removed below `dir`: on a small volume the library soon needs a commit */
static void names(const char *dir, int count)
{
    for (int i = 0; i < count; i++) {
        char a[80], b[80];
        void *f;
        snprintf(a, sizeof(a), "%s/a-rather-long-name-to-fill-the-tree-%04d", dir, i);
        snprintf(b, sizeof(b), "%s/b-%04d", dir, i);
        CHECK(fsd_open(&f, a, VO_WRITE | VO_CREAT, &as) == 0);
        CHECK(fsd_write(f, "x", 1) == 1);
        CHECK(fsd_close(f) == 0);
        CHECK(fsd_rename(a, b) == 0);
        if (i % 3 == 0) CHECK(fsd_remove(b) == 0);
    }
}

static void cache_close(unsigned volume)
{
    CHECK(fsd_close(cache[volume].map) == 0 && fsd_close(cache[volume].file) == 0);
    cache[volume].map = NULL;
}

static void one_volume(void)
{
    struct fsd_info info;
    uint64_t pos;

    SECTION("one volume");
    CHECK(fsd_format(&root_dev) == 0);
    cache_open(0, "/held");
    CHECK(fsd_wb_volume_at("/") == 0 && fsd_wb_volume_at("/none") == -1);
    CHECK(fsd_wb_attach(0, &host));
    int granted = cache_fill(0, PAGES);
    CHECK(granted == PAGES / 2);
    CHECK(fsd_fstat(cache[0].file, &info) == 0 && info.size == cache[0].size && info.mtime == 77);
    CHECK(fsd_seek(cache[0].file, 0, VS_END, &pos) == 0 && pos == cache[0].size);
    names("", 300);
    CHECK(cache[0].outs > 0);               /* a call needed a commit: without that this test proves less */
    CHECK(fsd_sync() == 0 && held_pages(0) == 0 && !cache[0].lost);
    cache_close(0);
    CHECK(fsd_unmount() == 0);
    CHECK(fsd_mount(&root_dev) == 0);

    /* a disk in memory is not worth holding writes back for */
    struct blockdev ram = root_dev;
    CHECK(fsd_unmount() == 0);
    ram.flags |= BLK_RAM;
    CHECK(fsd_mount(&ram) == 0 && !fsd_wb_attach(0, &host) && fsd_unmount() == 0);
    CHECK(fsd_mount(&root_dev) == 0);
    check_file(0, "/held", granted);
    CHECK(fsd_stat("/b-0001", &info) == 0 && info.size == 1);
    CHECK(fsd_stat("/b-0000", &info) == VE_NOENT);
    CHECK(fsd_unmount() == 0);
}

static void two_volumes(void)
{
    struct fsd_info info;

    SECTION("two volumes");
    CHECK(fsd_format(&second_dev) == 0 && fsd_unmount() == 0);
    CHECK(fsd_format(&root_dev) == 0);
    CHECK(fsd_mkdir("/m", &folder) == 0);
    CHECK(fsd_volume_mount(&second_dev, "/m") == 0);
    CHECK(fsd_wb_volume_at("/m") == 1);
    cache_open(0, "/held");
    cache_open(1, "/m/held");
    CHECK(fsd_wb_attach(0, &host) && fsd_wb_attach(1, &host));
    CHECK(fsd_sync() == 0);
    int on_root = cache_fill(0, 64), on_second = cache_fill(1, 64);
    CHECK(on_root == 32 && on_second == 32);

    /* AGAIN on the second volume writes out and commits that one, and leaves the root alone */
    unsigned flushes = disks[0].flushes, second = disks[1].flushes, roots = cache[0].outs, others = cache[1].outs;
    names("/m", 700);                        /* a further volume commits at 16 dirty nodes */
    CHECK(cache[1].outs > others && disks[1].flushes > second);
    CHECK(cache[0].outs == roots && disks[0].flushes == flushes && held_pages(0) == on_root);
    CHECK(fsd_stat("/held", &info) == 0 && info.size == cache[0].size);

    CHECK(fsd_sync() == 0 && held_pages(0) == 0 && held_pages(1) == 0);
    cache_close(1);
    CHECK(fsd_volume_unmount("/m") == 0);
    CHECK(fsd_volume_mount(&second_dev, "/m") == 0);
    check_file(1, "/m/held", on_second);

    /* The second disk vanishes with pages held for it */
    SECTION("a volume that vanishes");
    cache_open(1, "/m/held");
    CHECK(fsd_wb_attach(1, &host));
    CHECK(cache_fill(1, 32) == 16);
    cache_fill(0, 32);
    disks[1].gone = true;
    unsigned outs = cache[0].outs;
    CHECK(fsd_sync() != 0);                 /* reported, and the root is still committed */
    CHECK(held_pages(1) == 0 && cache[1].lost == 16);
    CHECK(cache[0].outs == outs + 1 && held_pages(0) == 0 && !cache[0].lost);
    CHECK(fsd_wb_reserve(1, 1, 3) == VE_NOSPC);
    CHECK(fsd_write(cache[1].file, "x", 1) < 0);
    CHECK(fsd_write(cache[0].file, "x", 1) == 1);
    CHECK(cache_fill(0, 8) == 4);
    CHECK(fsd_sync() != 0 && held_pages(0) == 0);
    cache_close(1);
    CHECK(fsd_volume_unmount("/m") != 0);   /* detached, and the failure told */
    CHECK(fsd_wb_volume_at("/m") == -1);
    CHECK(fsd_sync() == 0);
    cache_close(0);
    CHECK(fsd_unmount() == 0);
}

/* A device that refuses writes: tried again, and after the third time in a row the volume is shut */
static void write_errors(void)
{
    struct fsd_info info;

    SECTION("write errors");
    CHECK(fsd_format(&root_dev) == 0);
    cache_open(0, "/held");
    CHECK(fsd_wb_attach(0, &host));
    CHECK(fsd_sync() == 0);
    CHECK(cache_fill(0, 16) == 8);
    disks[0].fail_writes = 2;
    unsigned flushes = disks[0].flushes;
    CHECK(fsd_sync() != 0 && held_pages(0) == 8 && !cache[0].lost && disks[0].flushes == flushes);
    CHECK(fsd_sync() != 0 && held_pages(0) == 8 && !fsd_failed());
    CHECK(fsd_sync() == 0 && !held_pages(0) && disks[0].flushes > flushes);     /* the device is well again */
    CHECK(fsd_stat("/held", &info) == 0 && info.size == cache[0].size);

    uint64_t committed = cache[0].size;
    CHECK(cache_fill(0, 32) == 16);
    disks[0].fail_writes = ~0u;
    CHECK(fsd_sync() != 0 && fsd_sync() != 0 && held_pages(0) == 16 && !fsd_failed());
    CHECK(fsd_sync() != 0 && !held_pages(0) && cache[0].lost == 16 && fsd_failed());
    disks[0].fail_writes = 0;
    CHECK(fsd_sync() != 0);                 /* it stays shut */
    CHECK(fsd_wb_reserve(0, 1, 3) == VE_NOSPC && fsd_write(cache[0].file, "x", 1) < 0);
    CHECK(fsd_mkdir("/no", &folder) != 0);
    cache[0].size = committed;
    CHECK(fsd_stat("/held", &info) == 0 && info.size == committed);     /* the last commit */
    cache_close(0);
    CHECK(fsd_unmount() != 0);
    CHECK(fsd_mount(&root_dev) == 0 && !fsd_failed());
    CHECK(fsd_stat("/held", &info) == 0 && info.size == committed);
    CHECK(fsd_mkdir("/yes", &folder) == 0 && fsd_unmount() == 0);
}

int main(void)
{
    one_volume();
    two_volumes();
    write_errors();
    return test_end("fsd_wb");
}
