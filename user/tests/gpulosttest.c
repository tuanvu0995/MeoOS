/* TEST PROGRAM (make TESTS=1, tools/gpu-lost-test.py): a GPU driver that faults while programs use it. Needs the
 * driver tests/kmod/fakegpu, whose device never finishes any work.
 *
 *   gpulosttest         all checks, one line each, then "gpulosttest: all passed"
 *   gpulosttest map     the same with a driver that faults inside mmap()
 *   gpulosttest fill    takes and writes a lot of memory, so that free pages find a new owner */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"
#include "abi.h"
#include "../../tests/kmod/fakegpu/fakegpu.h"

enum { NR_openat = 56, NR_close = 57, NR_ioctl = 29, NR_ppoll = 73, NR_nanosleep = 101, NR_exit_group = 94,
       NR_mmap = 222, NR_clone = 220, NR_wait4 = 260, NR_clock_gettime = 113 };
#define EIO_        (-5)
#define ENODEV_     (-19)
#define PAGE        4096
#define PAGES       64
#define FAULTED     139                     /* 128 + SIGSEGV: how a process ends in whose call the driver faulted */

static int failed;
static void check(const char *what, bool ok, long value)
{
    printf("  %s %s", ok ? "ok  " : "FAIL", what);
    if (!ok) printf(" (%ld)", value);
    printf("\n");
    failed += !ok;
}

static long open_(void) { return SC4(NR_openat, -100, "/dev/gpu0", 2 /* O_RDWR */, 0); }
static long ioc(long fd, uint32_t request, void *arg) { return SC3(NR_ioctl, fd, request, arg); }
static void pause_ms(int64_t ms)
{
    int64_t t[2] = { ms / 1000, ms % 1000 * 1000000 };
    SC2(NR_nanosleep, t, 0);
}
static int64_t now_ms(void)
{
    int64_t t[2] = { 0, 0 };
    SC2(NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, t);
    return t[0] * 1000 + t[1] / 1000000;
}
static bool ready_within(int fd, int64_t ms)
{
    struct c3_pollfd p = { fd, 1, 0 };
    int64_t t[2] = { ms / 1000, ms % 1000 * 1000000 };
    return c3_syscall(NR_ppoll, (long)&p, 1, (long)t, 0, 8, 0) == 1 && (p.revents & 1);
}
static void child_exit(int code) { SC1(NR_exit_group, code); for (;;) {} }
static int ended(long pid)
{
    int status = -1;
    if (pid <= 0 || SC4(NR_wait4, pid, &status, 0, 0) != pid) return -1;
    return status & 0x7f ? 128 + (status & 0x7f) : status >> 8 & 0xff;
}

struct use {
    long fd;
    struct fakegpu_new bo;
    struct fakegpu_submit work;
    volatile uint32_t *map;
    uint32_t syncobj;
    int fence;                              /* a sync file */
};
/* A file with a mapped buffer and work on it that never ends */
static bool use_gpu(struct use *u)
{
    memset(u, 0, sizeof(*u));
    u->fd = open_();
    u->bo.pages = PAGES;
    if (u->fd < 0 || ioc(u->fd, FAKEGPU_NEW, &u->bo)) return false;
    long at = c3_syscall(NR_mmap, 0, PAGES * PAGE, 3, 1 /* MAP_SHARED */, u->fd, (long)u->bo.offset);
    if (at < 0 && at > -4096) return false;
    u->map = (volatile uint32_t *)at;
    for (int i = 0; i < PAGES; i++) u->map[i * PAGE / 4] = 0x1000u + (uint32_t)i;
    struct drm_syncobj_create c = { 0, 0 };
    if (ioc(u->fd, DRM_IOCTL_SYNCOBJ_CREATE, &c)) return false;
    u->work.handle = u->bo.handle;
    u->work.syncobj = u->syncobj = c.handle;
    if (ioc(u->fd, FAKEGPU_SUBMIT, &u->work)) return false;
    struct drm_syncobj_handle h = { .handle = c.handle,
                                    .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1 };
    if (ioc(u->fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h)) return false;
    u->fence = h.fd;
    return true;
}
static bool intact(const struct use *u)
{
    for (int i = 0; i < PAGES; i++) if (u->map[i * PAGE / 4] != 0x1000u + (uint32_t)i) return false;
    return true;
}

static int fill(void)
{
    enum { STEP = 16 << 20 };
    int n = 0;
    for (; n < 60; n++) {                   /* up to 960 MB */
        long at = c3_syscall(NR_mmap, 0, STEP, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, -1, 0);
        if (at < 0 && at > -4096) break;
        for (long o = 0; o < STEP; o += 8) *(volatile uint64_t *)(at + o) = 0xa5a5a5a5a5a5a5a5ull;
    }
    printf("gpulosttest: %d MB written\n", n * 16);
    return n ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "fill")) return fill();
    bool in_map = argc == 2 && !strcmp(argv[1], "map");
    static struct use mine, theirs;
    check("a buffer, a mapping and open work", use_gpu(&mine), mine.fd);
    if (failed) return 1;
    check("the work does not end by itself", !ready_within(mine.fence, 300), 0);

    enum { POLLS, WAITS, LOCKED, FAULTS, DIES, CHILDREN };
    static const char *const what[CHILDREN] = {
        "a program that polls a fence is woken", "a program that waits for a syncobj is woken",
        "a program that waits for the driver's lock gets EIO", "the program in whose call the driver faults is ended",
        "a program that ends while its work is open is gone" };
    long child[CHILDREN];
    int64_t from = now_ms();
    for (int i = 0; i < CHILDREN; i++) {
        child[i] = c3_syscall(NR_clone, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
        if (child[i]) continue;
        if (!use_gpu(&theirs)) child_exit(2);
        struct fakegpu_none none = { 0 };
        if (i == POLLS) child_exit(ready_within(theirs.fence, 20000) ? 0 : 1);
        if (i == WAITS) {
            struct drm_syncobj_wait w = { .handles = (uintptr_t)&theirs.syncobj, .count_handles = 1,
                                          .timeout_nsec = (now_ms() + 20000) * 1000000 };
            long r = ioc(theirs.fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
            child_exit(r == 0 || r == EIO_ ? 0 : 1);
        }
        pause_ms(1000);                     /* the others wait by now */
        if (i == FAULTS && in_map) {
            ioc(theirs.fd, FAKEGPU_FAULT_MAP, &none);
            c3_syscall(NR_mmap, 0, PAGES * PAGE, 3, 1, theirs.fd, (long)theirs.bo.offset);
            child_exit(3);
        }
        if (i == FAULTS) child_exit(ioc(theirs.fd, FAKEGPU_FAULT, &none) ? 3 : 4);
        pause_ms(500);                      /* the lock is held */
        if (i == LOCKED) child_exit(ioc(theirs.fd, FAKEGPU_LOCK, &none) == EIO_ ? 0 : 1);
        child_exit(0);
    }
    for (int i = 0; i < CHILDREN; i++) {
        int code = ended(child[i]);
        check(what[i], i == FAULTS ? code == FAULTED : code == 0, code);
    }
    int64_t took = now_ms() - from;
    check("all of that within 10 s", took < 10000, (long)took);

    check("this program's fence has signalled", ready_within(mine.fence, 1000), 0);
    struct fakegpu_new more = { .pages = 1 };
    long r = ioc(mine.fd, FAKEGPU_NEW, &more);
    check("a call to the driver gives EIO", r == EIO_, r);
    struct fakegpu_submit work = { .handle = mine.bo.handle };
    r = ioc(mine.fd, FAKEGPU_SUBMIT, &work);
    check("new work gives EIO", r == EIO_, r);
    r = c3_syscall(NR_mmap, 0, PAGE, 3, 1, mine.fd, (long)mine.bo.offset);
    check("mapping a buffer gives EIO", r == EIO_, r);
    r = open_();
    check("the device cannot be opened any more (ENODEV)", r == ENODEV_, r);
    check("what was mapped stays readable and unchanged", intact(&mine), 0);
    printf(failed ? "gpulosttest: %d failed\n" : "gpulosttest: all passed\n", failed);
    return failed != 0;
}
