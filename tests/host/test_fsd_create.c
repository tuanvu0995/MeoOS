/* A new file or folder has its owner and mode in every state that a power cut can leave. The SenFS driver of
 * the kernel (fs/senfs_drv.c) runs here on a disk in memory, with so little RAM that the library commits by
 * itself while entries are made; each flush of the disk is such a state, and is mounted and looked at. */
#include <stdlib.h>
#include "kernel.h"
#include "fsdrv.h"
#include "senfs.h"
#include "test.h"

#define BLOCKS  8192u                       /* 32 MB */
#define ENTRIES 400
#define UID     1000
#define GID     1001

static uint8_t disk[BLOCKS * 4096u], snap[BLOCKS * 4096u];

void *kmalloc_owner(size_t n, int owner) { return calloc(1, n); }
void  kfree(void *p) { free(p); }
size_t fsd_test_strlcpy(char *d, const char *s, size_t n) { return (size_t)snprintf(d, n, "%s", s); }
int   random_get(void *out, size_t n) { memset(out, 7, n); return 0; }
void *page_alloc(unsigned n) { return NULL; }           /* no pool: everything from the heap */
void  page_free(void *p) {}
void  page_free_n(void *p, unsigned n) {}
int   page_is_pool(const void *p) { return 0; }
static uint64_t clock_us = 1;
uint64_t time_now_us(void) { return clock_us; }
uint64_t platform_time_us(void) { return 1; }
uint64_t platform_ram_bytes(void) { return 16u << 20; }    /* the smallest cache */
void heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks) { *total = *used = *largest_free = 0; *blocks = 0; }
void  vfs_fs_failed(void) { printf("vfs_fs_failed\n"); exit(1); }

static int states, seen, wrong;

static int snap_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    memcpy(buf, snap + block * 4096, count * 4096u);
    return 0;
}
static int snap_write(void *ctx, uint64_t block, uint32_t count, const void *buf) { return SENFS_ERR_IO; }
static int snap_flush(void *ctx) { return 0; }
static uint64_t snap_size(void *ctx) { return BLOCKS; }
static void *lib_alloc(void *ctx, size_t n) { return malloc(n); }
static void lib_free(void *ctx, void *p) { free(p); }

/* Mount what the disk holds now, read-only, and check every entry of the root */
static void look(void)
{
    struct senfs_bdev b = { .read = snap_read, .write = snap_write, .flush = snap_flush,
                            .size = snap_size, .max_blocks = 32 };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_mount_opts o = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs *v;
    memcpy(snap, disk, sizeof(disk));
    if (senfs_mount(&b, &m, &o, &v)) return;            /* before mkfs is done */
    states++;
    struct senfs_dir_cursor cur = { 0 };
    struct senfs_dirent e;
    while (!senfs_readdir(v, SENFS_ROOT_INO, &cur, &e)) {
        struct senfs_attr a;
        if (senfs_getattr(v, e.ino, &a)) continue;
        seen++;
        bool dir = (a.mode & SENFS_S_IFMT) == SENFS_S_IFDIR;
        if (a.uid != UID || a.gid != GID || (a.mode & 07777) != (dir ? 0700u : 0600u)) wrong++;
    }
    senfs_unmount(v);
}

/* What the disk of the root volume answers to a write and to a flush: 0, or an error that a test sets */
static int write_fails, flush_fails, writes;

static int rd(const struct blockdev *d, uint64_t s, void *buf, uint32_t n) { memcpy(buf, disk + s * 4096, n * 4096u); return 0; }
static int wr(const struct blockdev *d, uint64_t s, const void *buf, uint32_t n)
{
    writes++;
    if (write_fails) return write_fails;
    memcpy(disk + s * 4096, buf, n * 4096u);
    return 0;
}
static int flushes;
static int sync_disk(const struct blockdev *d)
{
    if (flush_fails) return flush_fails;
    flushes++;
    look();
    return 0;
}

/* A second volume below the first: paths, numbers, what may not cross, and the unmount */
static uint8_t other[BLOCKS * 4096u];
static int rd2(const struct blockdev *d, uint64_t s, void *buf, uint32_t n) { memcpy(buf, other + s * 4096, n * 4096u); return 0; }
static int wr2(const struct blockdev *d, uint64_t s, const void *buf, uint32_t n) { memcpy(other + s * 4096, buf, n * 4096u); return 0; }
static int sync2(const struct blockdev *d) { return 0; }

static void two_volumes(const struct blockdev *root)
{
    /* half the size of the root volume, so that the space figures tell which one answered */
    static const struct blockdev second = { .read = rd2, .write = wr2, .sync = sync2,
                                            .sector_size = 4096, .max_count = 32, .sectors = BLOCKS / 2 };
    const struct fsd_new as = { UID, GID, 0700 };
    struct fsd_info info, top;
    void *f, *g;
    uint32_t bs;
    uint64_t blocks, used;
    SECTION("two volumes");
    CHECK(fsd_volume_mount(&second, "/m") == VE_INVAL);             /* nothing on it yet */
    CHECK(fsd_unmount() == 0);
    CHECK(fsd_format(&second) == 0);
    CHECK(fsd_unmount() == 0);
    CHECK(fsd_mount(root) == 0);
    CHECK(fsd_mkdir("/m", &as) == 0);
    CHECK(fsd_volume_mount(&second, "/m") == 0);
    CHECK(fsd_open(&f, "/m/file", VO_READ | VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_write(f, "hello", 5) == 5);
    CHECK(fsd_open(&g, "/file", VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_file_id(f) != fsd_file_id(g));
    CHECK(fsd_clone(g, 0, f, 0, 4096) == VE_NOTSUP);
    CHECK(fsd_close(g) == 0);
    CHECK(fsd_stat("/m/file", &info) == 0 && info.size == 5);
    CHECK(fsd_stat("/mfile", &info) == VE_NOENT);                   /* a longer name is not below the mount */
    CHECK(fsd_stat("/m", &top) == 0 && top.dir);
    CHECK(fsd_rename("/m/file", "/file2") == VE_XDEV);
    CHECK(fsd_rename("/m", "/n") == VE_BUSY);
    CHECK(fsd_remove("/m") == VE_BUSY);
    uint64_t all, inside, taken;
    CHECK(fsd_statfs("/", &bs, &all, &taken) == 0 && all > BLOCKS / 2);
    CHECK(fsd_statfs("/m", &bs, &inside, &taken) == 0 && inside < BLOCKS / 2);
    CHECK(fsd_statfs("/m/file", &bs, &blocks, &used) == 0 && blocks == inside);
    CHECK(fsd_statfs("/mfile", &bs, &blocks, &used) == 0 && blocks == all);    /* not below the mount */
    CHECK(fsd_fstatfs(f, &bs, &blocks, &used) == 0 && blocks == inside);
    CHECK(fsd_remove("/m/file") == 0);
    CHECK(fsd_fstatfs(f, &bs, &blocks, &used) == 0 && blocks < BLOCKS / 2);   /* without a name, too */
    CHECK(fsd_close(f) == 0);
    CHECK(fsd_open(&f, "/m/file", VO_READ | VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_write(f, "hello", 5) == 5);
    CHECK(fsd_volume_unmount("/m") == VE_BUSY);                     /* a file of it is open */
    CHECK(fsd_close(f) == 0);
    CHECK(fsd_volume_unmount("/m") == 0);
    CHECK(fsd_stat("/m/file", &info) == VE_NOENT);
    CHECK(fsd_volume_mount(&second, "/m") == 0);
    CHECK(fsd_stat("/m/file", &info) == 0 && info.size == 5);        /* what was written is there */
    CHECK(fsd_volume_unmount("/m") == 0);
}

/* What statfs says: the space that is held back is neither used nor available */
static void space_figures(const struct blockdev *root)
{
    enum { CHUNK = 16, FILE_BLOCKS = 6400 };               /* 64 KB at a time, 25 MB */
    static uint8_t data[CHUNK * 4096];
    const struct fsd_new as = { UID, GID, 0600 };
    uint32_t bs;
    uint64_t blocks, used, empty_total, last;
    void *f;
    SECTION("space figures");
    CHECK(fsd_unmount() == 0);
    CHECK(fsd_format(root) == 0);
    CHECK(fsd_statfs("/", &bs, &blocks, &used) == 0 && bs == 4096);
    CHECK(used < 32);                                       /* the superblocks and a few tree nodes */
    CHECK(blocks > used && blocks < BLOCKS - 1024);         /* at least the deletion reserve is not counted */
    empty_total = blocks;
    last = used;
    memset(data, 'x', sizeof(data));
    CHECK(fsd_open(&f, "/big", VO_WRITE | VO_CREAT, &as) == 0);
    bool never_shrank = true, in_bounds = true;
    int n = sizeof(data);
    for (uint32_t done = 0; n == (int)sizeof(data); done += CHUNK) {       /* until there is no more room */
        if (done == FILE_BLOCKS) {
            CHECK(fsd_sync() == 0);
            CHECK(fsd_statfs("/", &bs, &blocks, &used) == 0);
            CHECK(used >= FILE_BLOCKS && used < FILE_BLOCKS + 64);
            CHECK(blocks >= empty_total && blocks < BLOCKS);
        }
        n = fsd_write(f, data, sizeof(data));
        CHECK(fsd_statfs("/", &bs, &blocks, &used) == 0);
        never_shrank = never_shrank && used >= last;
        in_bounds = in_bounds && used <= blocks && blocks < BLOCKS;
        last = used;
    }
    CHECK(never_shrank);
    CHECK(in_bounds);
    CHECK(used > FILE_BLOCKS && blocks - used < CHUNK);     /* full: next to nothing is shown as available */
    CHECK(fsd_close(f) == 0);
}

/* A volume that shut itself after a disk error has lost what was not committed. No call that promises
 * durability may then succeed: whether the handle wrote or not, now or later, whatever the disk's error was. */
static void shut_volume(const struct blockdev *root, int *fails, int error)
{
    const struct fsd_new as = { UID, GID, 0600 };
    struct fsd_info info;
    void *a, *b, *c;
    CHECK(fsd_format(root) == 0);
    CHECK(fsd_open(&a, "/a", VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_open(&b, "/b", VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_sync() == 0);
    CHECK(fsd_write(a, "lost", 4) == 4);
    CHECK(fsd_write(b, "lost", 4) == 4);
    *fails = error;
    CHECK(fsd_fsync(a) == VE_IO);                           /* the commit that shuts the volume */
    CHECK(fsd_failed());
    int before = writes;
    CHECK(fsd_fsync(b) == VE_IO);
    CHECK(fsd_fsync(a) == VE_IO);
    CHECK(fsd_open(&c, "/a", VO_READ, &as) == 0);           /* opened after the shut, nothing of its own to save */
    CHECK(fsd_fsync(c) == VE_IO);
    CHECK(fsd_sync() == VE_IO);
    CHECK(fsd_sync() == VE_IO);
    fsd_periodic(0);
    fsd_periodic(VFS_VOLUMES_MAX + 1);                     /* no such volume: ignored */
    CHECK(writes == before);                                /* nothing tries again */
    CHECK(fsd_close(a) == 0 && fsd_close(b) == 0 && fsd_close(c) == 0);     /* close promises nothing */
    CHECK(fsd_unmount() == VE_IO);
    *fails = 0;
    CHECK(fsd_mount(root) == 0);
    CHECK(fsd_stat("/a", &info) == 0 && info.size == 0);     /* what the errors were about */
    CHECK(fsd_unmount() == 0);
}

/* A volume that was read-only from the start has nothing to save */
static void read_only_volume(const struct blockdev *root)
{
    struct blockdev ro = *root;
    ro.flags |= BLK_READONLY;
    void *f;
    CHECK(fsd_mount(&ro) == 0);
    CHECK(fsd_open(&f, "/a", VO_READ, NULL) == 0);
    CHECK(fsd_fsync(f) == 0);
    CHECK(fsd_sync() == 0);
    CHECK(fsd_close(f) == 0);
    CHECK(fsd_unmount() == 0);
}

static void sync_errors(const struct blockdev *root)
{
    SECTION("a shut volume");
    CHECK(fsd_unmount() == 0);
    shut_volume(root, &write_fails, BLK_EIO);
    shut_volume(root, &flush_fails, BLK_EIO);
    shut_volume(root, &write_fails, BLK_ENODEV);            /* the disk is gone */
    read_only_volume(root);
}

/* The library's own checker on the committed state of the root volume */
static void volume_is_clean(void)
{
    struct senfs_bdev b = { .read = snap_read, .write = snap_write, .flush = snap_flush,
                            .size = snap_size, .max_blocks = 32 };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_mount_opts o = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs_check_result res;
    struct senfs *v;
    CHECK(fsd_sync() == 0);
    memcpy(snap, disk, sizeof(disk));
    CHECK(senfs_mount(&b, &m, &o, &v) == 0);
    CHECK(senfs_check(v, NULL, &res) == 0 && res.errors == 0);
    senfs_unmount(v);
}

/* A named pipe is a name with attributes: everything about names works on it, nothing reaches for data */
static void pipes(const struct blockdev *root)
{
    const struct fsd_new as = { UID, GID, 0640 };
    struct fsd_info info;
    char name[VNAME_MAX];
    void *f, *d;
    SECTION("named pipes");
    CHECK(fsd_unmount() == 0);
    CHECK(fsd_format(root) == 0);
    clock_us = 5000000;
    CHECK(fsd_mkfifo("/pipe", &as) == 0);
    CHECK(fsd_mkfifo("/pipe", &as) == VE_EXIST);
    CHECK(fsd_mkfifo("/", &as) == VE_EXIST);
    CHECK(fsd_mkfifo("/none/pipe", &as) == VE_NOENT);
    CHECK(fsd_stat("/pipe", &info) == 0);
    CHECK(info.fifo && !info.dir && !info.link && info.size == 0 && info.nlink == 1);
    CHECK(info.uid == UID && info.gid == GID && info.mode == 0640);
    CHECK(info.atime == 5 && info.mtime == 5 && info.ctime == 5);
    CHECK(fsd_opendir(&d, "/") == 0);
    CHECK(fsd_readdir(d, name, &info) == 1 && !strcmp(name, "pipe") && info.fifo);
    CHECK(fsd_closedir(d) == 0);
    volume_is_clean();

    /* no way to a handle, so none to read, write, truncate, map or clone it */
    const int how[] = { VO_READ, VO_WRITE, VO_READ | VO_WRITE, VO_WRITE | VO_TRUNC, VO_WRITE | VO_CREAT };
    for (unsigned i = 0; i < sizeof(how) / sizeof(how[0]); i++) CHECK(fsd_open(&f, "/pipe", how[i], &as) == VE_INVAL);
    CHECK(fsd_opendir(&d, "/pipe") == VE_NOTDIR);
    CHECK(fsd_readlink("/pipe", name, sizeof(name)) == VE_INVAL);
    CHECK(fsd_stat("/pipe/below", &info) == VE_NOTDIR);

    clock_us = 9000000;
    CHECK(fsd_setmeta("/pipe", 7, 8, 0600) == 0);                   /* chmod and chown */
    CHECK(fsd_stat("/pipe", &info) == 0 && info.fifo && info.uid == 7 && info.gid == 8 && info.mode == 0600);
    CHECK(info.mtime == 5 && info.ctime == 9);
    CHECK(fsd_link("/pipe", "/second") == 0);
    CHECK(fsd_stat("/second", &info) == 0 && info.fifo && info.nlink == 2);
    CHECK(fsd_rename("/second", "/third") == 0);
    CHECK(fsd_stat("/second", &info) == VE_NOENT);
    CHECK(fsd_open(&f, "/plain", VO_WRITE | VO_CREAT, &as) == 0);
    CHECK(fsd_close(f) == 0);
    CHECK(fsd_stat("/plain", &info) == 0 && !info.fifo);
    uint64_t plain = info.ino;
    CHECK(fsd_rename("/third", "/plain") == 0);                     /* a pipe takes a file's place */
    CHECK(fsd_stat("/plain", &info) == 0 && info.fifo && info.ino != plain);
    volume_is_clean();
    CHECK(fsd_remove("/plain") == 0);
    CHECK(fsd_stat("/pipe", &info) == 0);
    uint64_t gone = info.ino;
    CHECK(fsd_remove("/pipe") == 0);
    CHECK(fsd_stat("/pipe", &info) == VE_NOENT);
    CHECK(fsd_mkfifo("/pipe", &as) == 0);
    CHECK(fsd_stat("/pipe", &info) == 0 && info.ino > plain && info.ino > gone);   /* numbers only go up */
    volume_is_clean();
}

int main(void)
{
    static const struct blockdev dev = { .read = rd, .write = wr, .sync = sync_disk,
                                         .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };
    CHECK(fsd_format(&dev) == 0);
    int before = flushes;
    const struct fsd_new file = { UID, GID, 0600 }, folder = { UID, GID, 0700 };
    for (int i = 0; i < ENTRIES; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/a-rather-long-name-to-fill-the-tree-%04d", i);
        if (i & 1) CHECK(fsd_mkdir(path, &folder) == 0);
        else {
            void *f;
            CHECK(fsd_open(&f, path, VO_WRITE | VO_CREAT, &file) == 0);
            CHECK(fsd_close(f) == 0);
        }
    }
    CHECK(flushes > before);        /* the library did commit on its own: without that this test proves nothing */
    CHECK(fsd_sync() == 0);
    printf("fsd_create: %d states on disk, %d entries looked at, %d wrong\n", states, seen, wrong);
    CHECK(seen > ENTRIES);
    CHECK(wrong == 0);
    two_volumes(&dev);
    space_figures(&dev);
    sync_errors(&dev);
    pipes(&dev);
    return test_end("fsd_create");
}
