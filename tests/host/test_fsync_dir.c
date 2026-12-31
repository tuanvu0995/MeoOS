/* fsync() of a folder puts the names in it on stable storage: "write a new file, fsync it, rename it over the old
 * one, fsync the folder" survives a power cut. The real VFS (fs/vfs.c) and SenFS driver run here on disks in
 * memory; after a call returns, the disk is mounted as a power cut would leave it and looked at. */
#include "vfs.h"
#include "fsdrv.h"
#include "senfs.h"
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include "test.h"

#define BLOCKS 8192u                        /* 32 MB */

static uint8_t disk[2][BLOCKS * 4096u], snap[BLOCKS * 4096u];
static bool flush_fails;

static struct task self;                    /* root, at "/" */
struct task *test_task = &self;

static int rd(const struct blockdev *d, uint64_t s, void *buf, uint32_t n)
{
    memcpy(buf, (const uint8_t *)d->ctx + s * 4096, n * 4096u);
    return 0;
}
static int wr(const struct blockdev *d, uint64_t s, const void *buf, uint32_t n)
{
    memcpy((uint8_t *)d->ctx + s * 4096, buf, n * 4096u);
    return 0;
}
bool arch_has_crc32(void) { return false; }
static int flush(const struct blockdev *d) { (void)d; return flush_fails ? -5 : 0; }

static const struct blockdev root = { .read = rd, .write = wr, .sync = flush, .ctx = disk[0],
                                      .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };
static const struct blockdev second = { .read = rd, .write = wr, .sync = flush, .ctx = disk[1],
                                        .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };

void *kmalloc(size_t n) { return calloc(1, n); }
void *kmalloc_owner(size_t n, int owner) { (void)owner; return calloc(1, n); }
void  kfree(void *p) { free(p); }
char *path_buf_get(void) { return malloc(VPATH_MAX); }
void  path_buf_put(char *p) { free(p); }
void  kprintf(const char *fmt, ...) { (void)fmt; }
int   ksnprintf(char *out, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(out, n, fmt, ap);
    va_end(ap);
    return r;
}
int      random_get(void *out, size_t n) { memset(out, 7, n); return 0; }
uint64_t time_now_us(void) { return 1; }
uint64_t platform_time_us(void) { return 1; }
uint64_t platform_ram_bytes(void) { return 16u << 20; }
const struct blockdev *platform_rootdev(void) { return &root; }
int      disk_is_blank(const struct blockdev *d) { (void)d; return 1; }

/* The VFS mounts in a task of its own: run it here. The other task, the periodic commit, never runs. */
static jmp_buf task_end;
void task_exit(void) { longjmp(task_end, 1); }
int task_create(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int prio, struct tty *tty)
{
    if (!strcmp(name, "mount") && !setjmp(task_end)) entry(arg);
    return 1;
}

/* ---- the disk after a power cut: the last commit, mounted read-only ---- */
static int cut_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    memcpy(buf, snap + block * 4096, count * 4096u);
    return 0;
}
static int cut_write(void *ctx, uint64_t block, uint32_t count, const void *buf) { return SENFS_ERR_IO; }
static int cut_flush(void *ctx) { return 0; }
static uint64_t cut_size(void *ctx) { return BLOCKS; }
static void *lib_alloc(void *ctx, size_t n) { return malloc(n); }
static void lib_free(void *ctx, void *p) { free(p); }

/* The first byte of dir/name after a cut now, or 0 if that name is not there. dir NULL: the volume's root. */
static char after_cut(int volume, const char *dir, const char *name)
{
    struct senfs_bdev b = { .read = cut_read, .write = cut_write, .flush = cut_flush,
                            .size = cut_size, .max_blocks = 32 };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_mount_opts o = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs *v;
    char c = 0;
    size_t got = 0;
    uint64_t ino = SENFS_ROOT_INO, at = SENFS_ROOT_INO;
    memcpy(snap, disk[volume], sizeof(snap));
    if (senfs_mount(&b, &m, &o, &v)) return 0;
    if ((!dir || !senfs_lookup(v, at, dir, strlen(dir), &at)) && !senfs_lookup(v, at, name, strlen(name), &ino))
        senfs_read(v, ino, 0, &c, 1, &got);
    senfs_unmount(v);
    return got ? c : 0;
}

static void put(const char *path, char content)
{
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    CHECK(fd >= 0);
    CHECK(vfs_write(fd, &content, 1) == 1);
    CHECK(vfs_fsync(fd) == 0);
    CHECK(vfs_close(fd) == 0);
}

static int sync_folder(const char *path)
{
    int fd = vfs_opendir(path);
    CHECK(fd >= 0);
    int r = vfs_fsync(fd);
    CHECK(vfs_close(fd) == 0);
    return r;
}

/* Replace dir/file by a new one; only the folder's fsync() may put the rename on the disk */
static void replace(int volume, const char *folder, const char *dir)
{
    char old[64], new[64];
    snprintf(old, sizeof(old), "%s/file", folder);
    snprintf(new, sizeof(new), "%s/file.new", folder);
    put(old, 'A');
    put(new, 'B');
    CHECK(vfs_rename(new, old) == 0);
    CHECK(after_cut(volume, dir, "file") == 'A');       /* not committed yet: else this proves nothing */
    CHECK(sync_folder(folder) == 0);
    CHECK(after_cut(volume, dir, "file") == 'B');
    CHECK(after_cut(volume, dir, "file.new") == 0);
}

int main(void)
{
    self.cwd[0] = '/';
    CHECK(fsd_format(&second) == 0 && fsd_unmount() == 0);     /* first: a format mounts what it made as the root volume */
    vfs_init();
    vfs_mount_root();
    CHECK(vfs_mounted());

    CHECK(vfs_mkdir("/d") == 0);
    replace(0, "/d", "d");

    CHECK(vfs_mkdir("/other") == 0);
    CHECK(fsd_volume_mount(&second, "/other") == 0);
    replace(1, "/other", NULL);

    /* a folder of a list, with nothing of the disk behind it */
    CHECK(sync_folder("/dev") == 0);

    /* a flush that fails is told */
    put("/d/g", 'C');
    CHECK(vfs_rename("/d/g", "/d/h") == 0);
    flush_fails = true;
    CHECK(sync_folder("/d") != 0);

    return test_end("fsync_dir");
}
