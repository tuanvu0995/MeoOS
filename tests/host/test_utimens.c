/* vfs_utimens() and vfs_futimens(): who may set which time, and what the driver is told. The real VFS (fs/vfs.c)
 * and SenFS driver run here on a disk in memory; the driver's two time calls are replaced by the ones below. */
#include "vfs.h"
#include "fsnotify.h"
#include "fsdrv.h"
#include "senfs.h"
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include "test.h"

#define BLOCKS 8192u                        /* 32 MB */
#define NOW_US 1700000000000000ull

static uint8_t disk[1][BLOCKS * 4096u];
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
uint64_t time_now_us(void) { return NOW_US; }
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

/* ---- the driver's side: note what it was asked ---- */
static int calls, events, event_dir, answer;
static bool by_handle, has_a, has_m;
static int64_t got_a, got_m;

static int note(bool handle, const int64_t *a, const int64_t *m)
{
    calls++;
    by_handle = handle;
    has_a = a; has_m = m;
    got_a = a ? *a : 0; got_m = m ? *m : 0;
    return answer;
}
int fsd_set_times(const char *path, const int64_t *a, const int64_t *m) { (void)path; return note(false, a, m); }
int fsd_fset_times(void *file, const int64_t *a, const int64_t *m) { (void)file; return note(true, a, m); }
void fsn_event(const char *path, uint32_t mask, uint32_t cookie, bool dir)
{
    (void)path; (void)cookie;
    if (mask == FSN_ATTRIB) { events++; event_dir = dir; }
}

static const struct vfs_time NOW = { 0, VTIME_NOW }, OMIT = { 0, VTIME_OMIT }, T1 = { 5, 7 }, T2 = { 9, 999999999 };

static void as_user(uint16_t uid) { self.uid = self.gid = uid; }

int main(void)
{
    self.cwd[0] = '/';
    vfs_init();
    vfs_mount_root();
    CHECK(vfs_mounted());
    CHECK(vfs_mkdir("/d") == 0);
    int fd = vfs_create("/d/f", VO_WRITE | VO_CREAT, 0644);
    CHECK(fd >= 0);
    CHECK(vfs_close(vfs_create("/d/w", VO_WRITE | VO_CREAT, 0666)) == 0);
    CHECK(vfs_chmod("/d/w", 0666) == 0);
    fsn_watches = 1;
    events = 0;

    SECTION("values");
    CHECK(vfs_utimens("/d/f", T1, T2) == 0);
    CHECK(calls == 1 && !by_handle && got_a == 5000000007ll && got_m == 9999999999ll);
    CHECK(events == 1 && !event_dir);
    CHECK(vfs_utimens("/d/f", OMIT, NOW) == 0);
    CHECK(calls == 2 && !has_a && has_m && got_m == (int64_t)NOW_US * 1000);
    CHECK(vfs_utimens("/d/f", T1, OMIT) == 0);
    CHECK(calls == 3 && has_a && !has_m);
    CHECK(vfs_utimens("/d", (struct vfs_time){ INT64_MAX, 0 }, (struct vfs_time){ INT64_MIN, 0 }) == 0);
    CHECK(got_a > 0 && got_m < 0 && event_dir);
    CHECK(vfs_utimens("/", T1, T1) == 0);

    SECTION("nothing to do, bad arguments");
    calls = events = 0;
    CHECK(vfs_utimens("/no/such", OMIT, OMIT) == 0);
    CHECK(vfs_futimens(fd, OMIT, OMIT) == 0);
    CHECK(vfs_utimens("/d/f", (struct vfs_time){ 0, 1000000000u }, NOW) == VE_INVAL);
    CHECK(vfs_futimens(fd, NOW, (struct vfs_time){ 0, 1000000000u }) == VE_INVAL);
    CHECK(vfs_utimens("/d/none", NOW, NOW) == VE_NOENT);
    CHECK(vfs_utimens("/proc", NOW, NOW) == VE_ROFS);
    CHECK(vfs_futimens(999, NOW, NOW) == VE_BADF);
    CHECK(calls == 0 && events == 0);

    SECTION("another user");
    as_user(1000);
    CHECK(vfs_utimens("/d/f", NOW, NOW) == VE_ACCES);
    CHECK(vfs_utimens("/d/f", T1, T1) == VE_PERM);
    CHECK(vfs_utimens("/d/f", NOW, OMIT) == VE_PERM);
    CHECK(calls == 0);
    CHECK(vfs_utimens("/d/w", NOW, NOW) == 0 && calls == 1);
    CHECK(vfs_utimens("/d/w", T1, T1) == VE_PERM);
    CHECK(vfs_utimens("/d/w", OMIT, NOW) == VE_PERM && calls == 1);
    int w = vfs_open("/d/w", VO_WRITE);
    CHECK(w >= 0);
    CHECK(vfs_futimens(w, NOW, NOW) == 0 && calls == 2 && by_handle);
    CHECK(vfs_futimens(w, T1, T1) == VE_PERM && calls == 2);
    CHECK(vfs_close(w) == 0);

    SECTION("descriptors");
    as_user(0);
    calls = events = 0;
    CHECK(vfs_futimens(fd, T1, T2) == 0);
    CHECK(by_handle && got_a == 5000000007ll && got_m == 9999999999ll && events == 1);
    int ro = vfs_open("/d/f", VO_READ);
    CHECK(vfs_futimens(ro, NOW, NOW) == VE_ACCES);
    CHECK(vfs_close(ro) == 0);
    CHECK(vfs_share(fd) == 0);                  /* passed on: "now" only */
    CHECK(vfs_futimens(fd, T1, T1) == VE_ACCES);
    CHECK(vfs_futimens(fd, NOW, NOW) == 0);
    CHECK(vfs_remove("/d/f") == 0);             /* the name is gone, the file is not */
    calls = events = 0;
    CHECK(vfs_futimens(fd, NOW, NOW) == 0 && calls == 1 && by_handle && events == 0);

    SECTION("the driver's errors");
    events = 0;
    answer = VE_ROFS;
    CHECK(vfs_utimens("/d/w", NOW, NOW) == VE_ROFS);
    CHECK(vfs_futimens(fd, NOW, NOW) == VE_ROFS);
    CHECK(events == 0);
    CHECK(vfs_close(fd) == 0);
    CHECK(vfs_close(fd) == 0);

    return test_end("utimens");
}
