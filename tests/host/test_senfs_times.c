/* fsd_set_times() and fsd_fset_times() of the SenFS driver (fs/senfs_drv.c), on a disk in memory. What the disk
 * holds afterwards is read with the library itself, to the nanosecond, and checked. */
#include <stdlib.h>
#include "kernel.h"
#include "fsdrv.h"
#include "senfs.h"
#include "test.h"

#define BLOCKS  8192u                       /* 32 MB */
#define SECOND  1000000000ll
#define NEG     (-12345 * SECOND - 1)       /* before 1970 */
#define FAR     (4000000000ll * SECOND + 999999999)    /* after 2038 */

static uint8_t disk[BLOCKS * 4096u];
static uint64_t now_us = 1000;
static int flush_fails;

void *kmalloc_owner(size_t n, int owner) { return calloc(1, n); }
void  kfree(void *p) { free(p); }
size_t fsd_test_strlcpy(char *d, const char *s, size_t n) { return (size_t)snprintf(d, n, "%s", s); }
int   random_get(void *out, size_t n) { memset(out, 7, n); return 0; }
void *page_alloc(unsigned n) { return NULL; }           /* no pool: everything from the heap */
void  page_free(void *p) {}
void  page_free_n(void *p, unsigned n) {}
int   page_is_pool(const void *p) { return 0; }
uint64_t time_now_us(void) { return now_us; }
uint64_t platform_time_us(void) { return 1; }
uint64_t platform_ram_bytes(void) { return 16u << 20; }
void heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks) { *total = *used = *largest_free = 0; *blocks = 0; }
void  vfs_fs_failed(void) { exit(1); }

static int rd(const struct blockdev *d, uint64_t s, void *buf, uint32_t n) { memcpy(buf, disk + s * 4096, n * 4096u); return 0; }
static int wr(const struct blockdev *d, uint64_t s, const void *buf, uint32_t n) { memcpy(disk + s * 4096, buf, n * 4096u); return 0; }
static int sync_disk(const struct blockdev *d) { return flush_fails; }

static const struct blockdev root = { .read = rd, .write = wr, .sync = sync_disk,
                                      .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };
static const struct blockdev locked = { .read = rd, .write = wr, .sync = sync_disk, .flags = BLK_READONLY,
                                        .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };

/* ---- the same disk, seen by the library alone ---- */
static int lib_read(void *ctx, uint64_t block, uint32_t count, void *buf) { memcpy(buf, disk + block * 4096, count * 4096u); return 0; }
static int lib_write(void *ctx, uint64_t block, uint32_t count, const void *buf) { memcpy(disk + block * 4096, buf, count * 4096u); return 0; }
static int lib_flush(void *ctx) { return 0; }
static uint64_t lib_size(void *ctx) { return BLOCKS; }
static void *lib_alloc(void *ctx, size_t n) { return malloc(n); }
static void lib_free(void *ctx, void *p) { free(p); }

static struct senfs *lib_mount(uint32_t flags)
{
    static const struct senfs_bdev b = { .read = lib_read, .write = lib_write, .flush = lib_flush,
                                         .size = lib_size, .max_blocks = 32 };
    static const struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_mount_opts o = { .flags = flags };
    struct senfs *fs = NULL;
    CHECK(senfs_mount(&b, &m, &o, &fs) == 0);
    return fs;
}

static void report(void *ctx, const char *what, uint64_t a, uint64_t b) { printf("check: %s %llu %llu\n", what, (unsigned long long)a, (unsigned long long)b); }

static struct senfs_attr on_disk(const char *name)
{
    struct senfs *fs = lib_mount(SENFS_MOUNT_RDONLY);
    struct senfs_attr a = { 0 };
    uint64_t ino;
    CHECK(senfs_lookup(fs, SENFS_ROOT_INO, name, strlen(name), &ino) == 0);
    CHECK(senfs_getattr(fs, ino, &a) == 0);
    senfs_unmount(fs);
    return a;
}

/* A symbolic link and a FIFO, which the driver cannot make */
static void add_nodes(void)
{
    struct senfs *fs = lib_mount(0);
    struct senfs_attr link = { .mode = SENFS_S_IFLNK | 0777 }, fifo = { .mode = SENFS_S_IFIFO | 0600 };
    uint64_t ino;
    CHECK(senfs_tx_begin(fs) == 0);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "link", 4, &link, "f", 1, &ino) == 0);
    CHECK(senfs_create(fs, SENFS_ROOT_INO, "fifo", 4, &fifo, NULL, 0, &ino) == 0);
    CHECK(senfs_tx_commit(fs) == 0);
    senfs_unmount(fs);
}

int main(void)
{
    const struct fsd_new as = { 0, 0, 0644 };
    const int64_t a = 5 * SECOND + 7, m = 9 * SECOND + 999999999, neg = NEG, far = FAR;
    struct senfs_attr f, before;
    void *h;

    CHECK(fsd_format(&root) == 0);
    CHECK(fsd_unmount() == 0);
    CHECK(fsd_mount(&root) == 0);
    CHECK(fsd_open(&h, "/f", VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_close(h) == 0);
    CHECK(fsd_mkdir("/d", &as) == 0);
    CHECK(fsd_unmount() == 0);
    add_nodes();

    SECTION("by path: files, folders, links, FIFOs");
    CHECK(fsd_mount(&root) == 0);
    now_us = 2000;
    const char *paths[] = { "/f", "/d", "/link", "/fifo" };
    for (int i = 0; i < 4; i++) CHECK(fsd_set_times(paths[i], &a, &m) == 0);
    CHECK(fsd_unmount() == 0);
    for (int i = 0; i < 4; i++) {
        f = on_disk(paths[i] + 1);
        CHECK(f.atime == a && f.mtime == m && f.ctime == 2000000);
    }
    CHECK(on_disk("link").size == 1);

    SECTION("one time, none, far from 1970");
    CHECK(fsd_mount(&root) == 0);
    now_us = 3000;
    CHECK(fsd_set_times("/f", &neg, NULL) == 0);
    CHECK(fsd_set_times("/d", NULL, &far) == 0);
    CHECK(fsd_set_times("/link", &far, &neg) == 0);
    now_us = 4000;
    CHECK(fsd_set_times("/fifo", NULL, NULL) == 0);
    CHECK(fsd_set_times("/none", NULL, NULL) == 0);
    CHECK(fsd_set_times("/none", &a, &m) == VE_NOENT);
    CHECK(fsd_unmount() == 0);
    f = on_disk("f");
    CHECK(f.atime == NEG && f.mtime == m && f.ctime == 3000000);
    f = on_disk("d");
    CHECK(f.atime == a && f.mtime == FAR && f.ctime == 3000000);
    f = on_disk("link");
    CHECK(f.atime == FAR && f.mtime == NEG);
    f = on_disk("fifo");
    CHECK(f.atime == a && f.mtime == m && f.ctime == 2000000);

    SECTION("data not yet on the disk does not move a time that was set");
    CHECK(fsd_mount(&root) == 0);
    now_us = 5000;
    CHECK(fsd_open(&h, "/f", VO_WRITE, &as) == 0);
    CHECK(fsd_write(h, "data", 4) == 4);
    CHECK(fsd_set_times("/f", NULL, &a) == 0);
    now_us = 6000;
    CHECK(fsd_close(h) == 0);
    CHECK(fsd_sync() == 0);
    CHECK(fsd_unmount() == 0);
    f = on_disk("f");
    CHECK(f.size == 4 && f.mtime == a && f.ctime == 5000000);

    SECTION("by handle; a later write; a file without a name");
    CHECK(fsd_mount(&root) == 0);
    CHECK(fsd_open(&h, "/f", VO_WRITE, &as) == 0);
    CHECK(fsd_fset_times(h, &far, &neg) == 0);
    CHECK(fsd_fset_times(h, NULL, NULL) == 0);
    CHECK(fsd_sync() == 0);
    f = on_disk("f");
    CHECK(f.atime == FAR && f.mtime == NEG);
    now_us = 7000;
    CHECK(fsd_write(h, "more", 4) == 4);
    CHECK(fsd_sync() == 0);
    f = on_disk("f");
    CHECK(f.atime == FAR && f.mtime == 7000000);
    CHECK(fsd_remove("/f") == 0);
    CHECK(fsd_fset_times(h, &a, &m) == 0);
    struct fsd_info info;
    CHECK(fsd_fstat(h, &info) == 0 && info.atime == 5 && info.mtime == 9);
    CHECK(fsd_close(h) == 0);
    CHECK(fsd_unmount() == 0);

    SECTION("the volume is clean");
    struct senfs *fs = lib_mount(0);
    struct senfs_check_opts o = { .report = report };
    struct senfs_check_result res;
    CHECK(senfs_check(fs, &o, &res) == 0 && res.errors == 0);
    senfs_unmount(fs);

    SECTION("read-only and shut volumes");
    before = on_disk("d");
    CHECK(fsd_mount(&locked) == 0);
    CHECK(fsd_set_times("/d", &a, &m) == VE_ROFS);
    CHECK(fsd_set_times("/d", NULL, NULL) == 0);
    fsd_unmount();
    f = on_disk("d");
    CHECK(f.atime == before.atime && f.mtime == before.mtime && f.ctime == before.ctime);
    CHECK(fsd_mount(&root) == 0);
    CHECK(fsd_open(&h, "/g", VO_WRITE | VO_CREAT, &as) == 0);
    flush_fails = -5;
    CHECK(fsd_sync() != 0);
    CHECK(fsd_set_times("/d", &a, &m) == VE_IO);
    CHECK(fsd_fset_times(h, &a, &m) == VE_IO);
    fsd_close(h);
    fsd_unmount();

    return test_end("senfs_times");
}
