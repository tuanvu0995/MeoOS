/* Named pipes as the VFS sees them (fs/vfs.c): making one, what opening it gives, and what stays known of an open
 * one. The real VFS and SenFS driver run on disks in memory; the pipe that carries the bytes is not part of it. */
#include "vfs.h"
#include "fsdrv.h"
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include "test.h"

#define BLOCKS 8192u                        /* 32 MB */

static uint8_t disk[2][BLOCKS * 4096u];
static struct task self;                    /* at "/" */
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
static int flush(const struct blockdev *d) { (void)d; return 0; }
bool arch_has_crc32(void) { return false; }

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

/* open(2) of a pipe; the descriptor of anything else is closed again */
static int open_pipe(const char *path, int flags, struct vfs_fifo *key)
{
    int r = vfs_create_or_fifo(path, flags, 0600, key);
    if (r >= 0) CHECK(vfs_close(r) == 0);
    return r;
}

static void making(void)
{
    struct vstat st;
    struct vfs_fifo k;
    SECTION("making and opening");
    CHECK(vfs_mkfifo("/p", 0640) == 0);
    CHECK(vfs_mkfifo("/p", 0640) == VE_EXIST);
    CHECK(vfs_mkfifo("/none/p", 0640) == VE_NOENT);
    CHECK(vfs_mkfifo("/dev/p", 0640) == VE_ROFS);
    CHECK(vfs_stat("/p", &st) == 0 && st.type == VT_FIFO && st.mode == 0640 && st.size == 0);
    CHECK(vfs_open("/p", VO_READ) == VE_NOTSUP);                /* a caller that cannot open a pipe */
    CHECK(vfs_open("/p", VO_WRITE | VO_TRUNC) == VE_NOTSUP);
    CHECK(open_pipe("/p", VO_WRITE | VO_CREAT | VO_EXCL, &k) == VE_EXIST);
    CHECK(open_pipe("/new", VO_WRITE | VO_CREAT, &k) >= 0);     /* a missing file is made a plain one */
    CHECK(vfs_stat("/new", &st) == 0 && st.type == VT_FILE);

    int d = vfs_opendir("/");
    struct vdirent de;
    int seen = 0;
    while (vfs_readdir(d, &de) == 1)
        if (!strcmp(de.name, "p")) seen = de.type == VT_FIFO;
    CHECK(seen);
    CHECK(vfs_close(d) == 0);
}

static void permissions(void)
{
    struct vfs_fifo k;
    SECTION("permissions");
    self.uid = self.gid = 1000;
    CHECK(open_pipe("/p", VO_READ, &k) == VE_ACCES);            /* root's, 0640 */
    CHECK(vfs_mkfifo("/mine", 0600) == VE_ACCES);               /* no write permission in "/" */
    CHECK(vfs_mkfifo("/tmp/mine", 0600) == 0);
    CHECK(open_pipe("/tmp/mine", VO_READ | VO_WRITE, &k) == VFS_IS_FIFO);
    vfs_fifo_put(k.dev, k.ino);
    self.uid = self.gid = 0;
}

/* What fstat() of an open pipe says follows the file, also when it has no name left */
static void open_ones(void)
{
    struct vfs_fifo a, b, other;
    struct vstat st;
    uint64_t ino;
    SECTION("an open pipe");
    CHECK(vfs_mkfifo("/q", 0600) == 0);
    CHECK(open_pipe("/q", VO_READ, &a) == VFS_IS_FIFO);
    CHECK(open_pipe("/q", VO_WRITE, &b) == VFS_IS_FIFO);
    CHECK(a.dev == b.dev && a.ino == b.ino && a.ino);
    CHECK(vfs_stat_ino("/q", &st, &ino) == 0 && ino == a.ino);
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0 && st.type == VT_FIFO && st.mode == 0600 && st.nlink == 1);

    CHECK(vfs_chmod("/q", 0604) == 0 && vfs_set_owner("/q", 5, 6) == 0);
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0 && st.mode == 0604 && st.uid == 5 && st.gid == 6);
    CHECK(vfs_link("/q", "/q2") == 0);
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0 && st.nlink == 2);
    CHECK(vfs_rename("/q", "/q2") == 0);                        /* two names of one file: nothing happens */
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0 && st.nlink == 2);
    CHECK(vfs_remove("/q2") == 0);
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0 && st.nlink == 1);
    CHECK(vfs_mkfifo("/r", 0600) == 0);
    CHECK(vfs_rename("/r", "/q") == 0);                         /* replaces the open one */
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0 && st.nlink == 0 && st.mode == 0604 && st.type == VT_FIFO);
    CHECK(open_pipe("/q", VO_READ, &other) == VFS_IS_FIFO);
    CHECK(other.ino != a.ino);                                  /* never the key of the old one */

    vfs_fifo_put(a.dev, a.ino);
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == 0);               /* one open is left */
    vfs_fifo_put(b.dev, b.ino);
    CHECK(vfs_fifo_stat(a.dev, a.ino, &st) == VE_NOENT);
    vfs_fifo_put(other.dev, other.ino);
}

/* The name of an open pipe, and what fchmod(), fchown() and futimens() do when it has none */
static void names_and_changes(void)
{
    const struct vfs_time keep = { 0, VTIME_OMIT };
    struct vfs_fifo k;
    struct vstat st;
    char at[VPATH_MAX];
    SECTION("its name, and changes without one");
    CHECK(vfs_mkdir("/tmp/d") == 0 && vfs_mkfifo("/tmp/d/n", 0600) == 0);
    CHECK(open_pipe("/tmp/d/n", VO_READ, &k) == VFS_IS_FIFO);
    CHECK(vfs_fifo_path(k.dev, k.ino, at) == 0 && !strcmp(at, "/tmp/d/n"));
    CHECK(vfs_rename("/tmp/d", "/tmp/e") == 0);                 /* the folder it is in */
    CHECK(vfs_fifo_path(k.dev, k.ino, at) == 0 && !strcmp(at, "/tmp/e/n"));
    CHECK(vfs_utimens(at, (struct vfs_time){ 11, 0 }, (struct vfs_time){ 12, 0 }) == 0);
    CHECK(vfs_fifo_stat(k.dev, k.ino, &st) == 0 && st.atime == 11 && st.mtime == 12);
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ 0640, -1, -1, keep, keep }) == VE_NOENT);     /* by its name */

    CHECK(vfs_mkfifo("/tmp/other", 0600) == 0 && vfs_rename("/tmp/other", "/tmp/e/n") == 0);
    CHECK(vfs_fifo_path(k.dev, k.ino, at) == VE_NOENT);         /* replaced: that name is another file's */
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ 0640, -1, -1, keep, keep }) == 0);
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ -1, 1000, 1000, keep, keep }) == 0);
    CHECK(vfs_fifo_stat(k.dev, k.ino, &st) == 0 && st.mode == 0640 && st.uid == 1000 && st.gid == 1000 && st.mtime == 12);
    self.uid = self.gid = 1001;                                 /* somebody else */
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ 0666, -1, -1, keep, keep }) == VE_ACCES);
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ -1, -1, -1, { 1, 0 }, { 1, 0 } }) == VE_PERM);
    self.uid = self.gid = 1000;                                 /* its owner */
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ -1, 0, -1, keep, keep }) == VE_ACCES);
    CHECK(vfs_fifo_change(k.dev, k.ino, &(struct vfs_attr){ -1, -1, -1, keep, { 77, 0 } }) == 0);
    self.uid = self.gid = 0;
    CHECK(vfs_fifo_stat(k.dev, k.ino, &st) == 0 && st.uid == 1000 && st.atime == 11 && st.mtime == 77);
    CHECK(vfs_stat("/tmp/e/n", &st) == 0 && st.mode == 0600 && st.uid == 0);
    vfs_fifo_put(k.dev, k.ino);
}

/* The path from a folder descriptor holds the names lock: a call that goes on to wait for a pipe must not */
static void names_are_free(void)
{
    struct vfs_fifo k;
    SECTION("no lock is held for the wait");
    vfs_names_hold();
    CHECK(open_pipe("/p", VO_READ, &k) == VFS_IS_FIFO);
    CHECK(!vfs_names_held());
    vfs_fifo_put(k.dev, k.ino);
}

/* vfs_unmount_volume() goes through all tasks; vfsstub/stubs.c has room for them without knowing their size */
_Static_assert(sizeof(struct task) * MAX_TASKS <= sizeof(long) << 17, "tasks[] in vfsstub/stubs.c is too small");

static void volumes(void)
{
    struct vfs_fifo k;
    char at[VPATH_MAX], path[VPATH_MAX + 4];
    SECTION("another volume");
    CHECK(vfs_mount_volume(&second, "usb", at) == 0);
    snprintf(path, sizeof(path), "%s/p", at);
    CHECK(vfs_mkfifo(path, 0600) == 0);
    CHECK(open_pipe(path, VO_READ, &k) == VFS_IS_FIFO);
    CHECK(vfs_unmount_volume(at) == VE_BUSY);                   /* the driver holds nothing open */
    vfs_fifo_put(k.dev, k.ino);
    CHECK(vfs_unmount_volume(at) == 0);
}

int main(void)
{
    self.cwd[0] = '/';
    CHECK(fsd_format(&second) == 0 && fsd_unmount() == 0);     /* first: a format mounts what it made as the root volume */
    vfs_init();
    vfs_mount_root();
    CHECK(vfs_mounted());

    making();
    permissions();
    open_ones();
    names_and_changes();
    names_are_free();
    volumes();
    return test_end("fifo");
}
