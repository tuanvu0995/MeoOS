/* A further volume (a USB drive) may be slow or hang; the system root must not wait for it longer than needed:
 * vfs_copy() holds the file system lock only shortly, the periodic commit lets go of it between volumes, and
 * shutting down writes the root out first. The real VFS (fs/vfs.c) and SenFS driver run on disks in memory. */
#include "vfs.h"
#include "fsdrv.h"
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include "test.h"

#define BLOCKS 8192u                        /* 32 MB */
#define BIG    (1u << 20)

static uint8_t disk[2][BLOCKS * 4096u], data[BIG];

static struct task self;                    /* root, at "/" */
struct task *test_task = &self;

/* What happened, in order: '0' and '1' a write or flush of that disk, 'U' the file system lock given up */
static char seen[4096];
static unsigned nseen;
static void note(char c) { if (nseen < sizeof(seen) - 1 && (!nseen || seen[nseen - 1] != c)) seen[nseen++] = c; }
static void forget(void) { memset(seen, 0, sizeof(seen)); nseen = 0; }

static int rd(const struct blockdev *d, uint64_t s, void *buf, uint32_t n)
{
    memcpy(buf, (const uint8_t *)d->ctx + s * 4096, n * 4096u);
    return 0;
}
static int wr(const struct blockdev *d, uint64_t s, const void *buf, uint32_t n)
{
    note(d->ctx == disk[0] ? '0' : '1');
    memcpy((uint8_t *)d->ctx + s * 4096, buf, n * 4096u);
    return 0;
}
static int flush(const struct blockdev *d) { note(d->ctx == disk[0] ? '0' : '1'); return 0; }

static const struct blockdev root = { .read = rd, .write = wr, .sync = flush, .ctx = disk[0],
                                      .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };
static const struct blockdev second = { .read = rd, .write = wr, .sync = flush, .ctx = disk[1],
                                        .sector_size = 4096, .max_count = 32, .sectors = BLOCKS };

bool arch_has_crc32(void) { return false; }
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

/* The mount task runs at once. The flush task is kept, and run for one period by one_period(). */
static jmp_buf task_end, period_end;
static void (*flush_entry)(void *);
static int sleeps;
static bool unmount_between;

void task_exit(void) { longjmp(task_end, 1); }
int task_create(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int prio, struct tty *tty)
{
    if (!strcmp(name, "fsflush")) flush_entry = entry;
    else if (!setjmp(task_end)) entry(arg);
    return 1;
}
void task_sleep(uint32_t ms) { if (sleeps++) longjmp(period_end, 1); }
struct task *sem_pass(sem_t *s)
{
    note('U');
    if (unmount_between) {                  /* a task that takes the lock between two volumes */
        unmount_between = false;
        CHECK(fsd_volume_unmount("/other") == 0);
    }
    return NULL;
}
static void one_period(void)
{
    sleeps = 0;
    forget();
    if (!setjmp(period_end)) flush_entry(NULL);
}

static int make(const char *path, uint32_t n)
{
    int fd = vfs_open(path, VO_READ | VO_WRITE | VO_CREAT | VO_TRUNC);
    CHECK(fd >= 0);
    CHECK(vfs_write(fd, data, n) == (int)n);
    return fd;
}

int main(void)
{
    self.cwd[0] = '/';
    memset(data, 'x', sizeof(data));
    CHECK(fsd_format(&second) == 0);     /* first: a format leaves the root volume of the driver unusable */
    vfs_init();
    vfs_mount_root();
    CHECK(vfs_mounted() && flush_entry);
    CHECK(vfs_mkdir("/other") == 0);
    CHECK(fsd_volume_mount(&second, "/other") == 0);

    SECTION("copies");
    int here = make("/big", BIG), there = make("/other/big", BIG);
    int out = make("/copy", 0), far = make("/other/copy", 0);
    /* from offset 1, so that the bytes are copied and not shared */
    CHECK(vfs_copy(here, 1, out, 0, BIG, false) == BIG - 1);
    CHECK(vfs_copy(here, 1, far, 0, BIG, false) == 256 << 10);
    CHECK(vfs_copy(there, 1, out, 0, BIG, false) == 256 << 10);
    CHECK(vfs_copy(there, 1, far, 0, BIG, false) == 256 << 10);
    CHECK(vfs_copy(there, 0, far, 0, 0, true) == BIG);        /* shared, no data moves: not cut */

    SECTION("periodic commit");
    CHECK(vfs_write(here, "r", 1) == 1 && vfs_write(there, "o", 1) == 1);
    one_period();
    const char *slow = strchr(seen, '1');
    CHECK(seen[0] == '0' && slow && slow[-1] == 'U' && !strchr(slow, '0'));
    CHECK(vfs_close(there) == 0 && vfs_close(far) == 0);
    unmount_between = true;              /* the volume goes while the lock is free */
    one_period();
    CHECK(!unmount_between);
    CHECK(fsd_stat("/other/big", &(struct fsd_info){ 0 }) == VE_NOENT);

    SECTION("shutdown");
    CHECK(fsd_volume_mount(&second, "/other") == 0);
    there = vfs_open("/other/big", VO_WRITE);
    CHECK(there >= 0 && vfs_write(there, "s", 1) == 1);
    CHECK(vfs_write(here, "s", 1) == 1);
    forget();
    vfs_shutdown();
    slow = strchr(seen, '1');
    CHECK(seen[0] == '0' && slow && !strchr(slow, '0'));

    return test_end("usb_stall");
}
