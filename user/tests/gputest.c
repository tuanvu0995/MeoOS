/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app.
 *
 * Does with /dev/gpu0 what Mesa's Venus driver does (docs/graphics/gpu-device.md), without Mesa, and tries what the
 * kernel must refuse. Needs a virtio-gpu with Venus; without one it says so and ends with 0.
 *   gputest          the whole test; "gputest: passed" or "gputest: N FAILED"
 *   gputest leak     makes a context, buffers, a mapping and submissions, and ends without giving anything back
 * Its children are itself (a system app only; else those checks are skipped): "gputest waiter" waits for the fences
 * of the buffer on fd 3 until it is killed, "gputest maker exit|keep" shares a buffer over the socket on fd 0 and
 * dies with its fence pending. */
#include "c3os.h"
#include "c3sys.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"
#include "sandbox.h"

/* The manifest: installed as a sandboxed app it asks for the GPU and nothing else */
__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct {
    uint32_t namesz, descsz, type;
    char name[8];
    struct sbx_manifest manifest;
} note = { 5, 16, SBX_NOTE_TYPE, SBX_NOTE_OWNER, { SBX_MANIFEST_VERSION, 16, SBX_BIT(SBX_GPU), 0, 0 } };

enum { NR_openat = 56, NR_close = 57, NR_dup = 23, NR_ioctl = 29, NR_ppoll = 73, NR_nanosleep = 101,
       NR_futex = 98, NR_munmap = 215, NR_mmap = 222, NR_madvise = 233,
       NR_clone = 220, NR_wait4 = 260 };
#define PROT_R      1
#define PROT_W      2
#define PROT_X      4
#define SHARED      1
#define PRIVATE     2
#define PAGE        4096
#define BLOB        16384
#define MANY        200
#define RW_NONBLOCK 02

static int failed;

static void check(bool ok, const char *what)
{
    if (!ok) failed++;
    printf("gputest %s: %s\n", ok ? "ok  " : "FAIL", what);
}

static long gpu_open(void) { return SC4(NR_openat, -100, "/dev/gpu0", RW_NONBLOCK, 0); }
static long ioc(long fd, uint32_t req, void *arg) { return SC3(NR_ioctl, fd, req, arg); }
static long map(long fd, size_t len, int prot, int flags, uint64_t off)
{
    return c3_syscall(NR_mmap, 0, (long)len, prot, flags, fd, (long)off);
}
static void unmap(long at, size_t len) { SC2(NR_munmap, at, len); }
static void nap(int ms)
{
    int64_t t[2] = { ms / 1000, (ms % 1000) * 1000000ll };
    SC2(NR_nanosleep, t, 0);
}

#define GPU_FEATURE_SYNCOBJ_TEST    1u      /* GPU_FEATURE_SYNCOBJ of include/gpu.h */
#define GPU_FEATURE_PRIME_TEST      2u      /* GPU_FEATURE_PRIME */

static int64_t seconds(void)
{
    int64_t t[2] = { 0, 0 };
    SC2(113 /* clock_gettime */, 1 /* CLOCK_MONOTONIC */, t);
    return t[0];
}

/* POLLIN within 5 s? */
static bool signalled(int fd)
{
    struct c3_pollfd p = { fd, 1, 0 };
    int64_t t[2] = { 5, 0 };
    return c3_syscall(NR_ppoll, (long)&p, 1, (long)t, 0, 8, 0) == 1 && (p.revents & 1);
}

static long context(long fd)
{
    struct drm_virtgpu_context_set_param params[3] = {
        { VIRTGPU_CONTEXT_PARAM_CAPSET_ID, VIRTGPU_CAPSET_VENUS },
        { VIRTGPU_CONTEXT_PARAM_NUM_RINGS, 64 },
        { VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK, 0 },
    };
    struct drm_virtgpu_context_init init = { 3, 0, (uintptr_t)params };
    return ioc(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init);
}

/* A blob: its handle (0 on failure; *error then has the errno) */
static uint32_t blob(long fd, uint32_t flags, uint64_t size, const uint32_t *cmd, uint32_t cmd_size, long *error)
{
    struct drm_virtgpu_resource_create_blob c = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D, .blob_flags = flags,
                                                  .size = size, .cmd = (uintptr_t)cmd, .cmd_size = cmd_size };
    long r = ioc(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &c);
    if (error) *error = r;
    return r ? 0 : c.bo_handle;
}

static long close_bo(long fd, uint32_t handle)
{
    struct drm_gem_close c = { handle, 0 };
    return ioc(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

static long map_bo(long fd, uint32_t handle, size_t len)
{
    struct drm_virtgpu_map m = { .handle = handle };
    long r = ioc(fd, DRM_IOCTL_VIRTGPU_MAP, &m);
    return r ? r : map(fd, len, PROT_R | PROT_W, SHARED, m.offset);
}

/* A sync file's descriptor, or a negative error */
static long submit(long fd, const uint32_t *cmd, uint32_t size, const uint32_t *bos, uint32_t nbos)
{
    struct drm_virtgpu_execbuffer e = { .flags = VIRTGPU_EXECBUF_FENCE_FD_OUT | VIRTGPU_EXECBUF_RING_IDX,
                                        .size = size, .command = (uintptr_t)cmd, .bo_handles = (uintptr_t)bos,
                                        .num_bo_handles = nbos, .fence_fd = -1 };
    long r = ioc(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &e);
    return r ? r : e.fence_fd;
}

static const uint32_t enumerate[] = { 137, 0, 1, 0 };     /* vkEnumerateInstanceVersion, no reply wanted */

static void queries(long fd)
{
    char name[32] = { 0 };
    struct drm_version v = { .name_len = sizeof(name) - 1, .name = (uintptr_t)name };
    check(!ioc(fd, DRM_IOCTL_VERSION, &v) && !strcmp(name, "virtio_gpu") && !v.major, "VERSION: virtio_gpu 0");
    struct drm_get_cap cap = { DRM_CAP_SYNCOBJ_TIMELINE, 7 };
    check(!ioc(fd, DRM_IOCTL_GET_CAP, &cap) && !cap.value, "GET_CAP: no timeline syncobjs");
    struct drm_meoos_device where = { .bustype = 7, .vendor = 7 };
    check(!ioc(fd, DRM_IOCTL_MEOOS_DEVICE, &where) && where.bustype == DRM_MEOOS_BUS_PLATFORM && !where.vendor,
          "MEOOS_DEVICE: not by its place on a bus");
    uint32_t magic[1] = { 0 };
    check(ioc(fd, GPU_IOW(0x11, magic), magic) == -13 && ioc(fd, GPU_IOWR(0xb2, magic), magic) == -13,
          "AUTH_MAGIC and MODE_CREATE_DUMB, as on a render node: -EACCES");
    int value = 0, all = 1;
    static const int wanted[] = { VIRTGPU_PARAM_3D_FEATURES, VIRTGPU_PARAM_CAPSET_QUERY_FIX,
                                  VIRTGPU_PARAM_RESOURCE_BLOB, VIRTGPU_PARAM_HOST_VISIBLE,
                                  VIRTGPU_PARAM_CONTEXT_INIT, VIRTGPU_PARAM_BLOB_ALIGNMENT };
    for (unsigned i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        struct drm_virtgpu_getparam g = { wanted[i], (uintptr_t)&value };
        value = 0;
        all &= !ioc(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &g) && value;
    }
    check(all, "GETPARAM: what Venus requires");
    uint32_t caps[40] = { 0 };
    struct drm_virtgpu_get_caps c = { VIRTGPU_CAPSET_VENUS, 0, (uintptr_t)caps, sizeof(caps), 0 };
    check(!ioc(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &c) && caps[0] == 1, "GET_CAPS: the Venus capability set");
}

/* What Venus does with shared memory: a blob, mapped, a command whose reply the host writes into it */
static void round_trip(long fd)
{
    uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
    struct drm_virtgpu_resource_info info = { .bo_handle = h };
    check(h && !ioc(fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) && info.res_handle && info.size == BLOB &&
          info.blob_mem == VIRTGPU_BLOB_MEM_HOST3D, "create a blob, RESOURCE_INFO");
    long at = map_bo(fd, h, BLOB);
    check(at > 0, "MAP and mmap");
    if (at <= 0) return;
    volatile uint32_t *p = (volatile uint32_t *)at;
    for (int i = 0; i < BLOB / 4; i++) p[i] = i * 2654435761u;
    int good = 1;
    for (int i = 0; i < BLOB / 4; i++) good &= p[i] == i * 2654435761u;
    check(good, "the mapping reads back what was written");
    long dropped = SC3(NR_madvise, at, BLOB, 4 /* MADV_DONTNEED */);
    check(dropped == -22 && p[BLOB / 4 - 1] == (BLOB / 4 - 1) * 2654435761u,
          "MADV_DONTNEED of a buffer is refused (-EINVAL) and it is still there");
    for (int i = 0; i < 8; i++) p[i] = 0;

    const uint32_t cmds[] = { 178, 0, 1, 0, info.res_handle, 0, 0, BLOB, 0,     /* vkSetReplyCommandStreamMESA */
                              137, 1, 1, 0 };                                   /* vkEnumerateInstanceVersion */
    long fence = submit(fd, cmds, sizeof(cmds), NULL, 0);
    check(fence >= 0 && signalled((int)fence), "EXECBUFFER, the sync file polls readable");
    check(p[0] == 137 && !p[1] && p[4] >> 22 == 1, "the host wrote the reply into the blob");
    long other = fence >= 0 ? SC1(NR_dup, fence) : -1;
    SC1(NR_close, fence);
    check(other >= 0 && signalled((int)other), "a duplicate of the sync file outlives it");
    SC1(NR_close, other);

    long empty = submit(fd, NULL, 0, NULL, 0);
    check(empty >= 0 && signalled((int)empty), "a submission without commands signals");
    SC1(NR_close, empty);

    check(!close_bo(fd, h), "GEM_CLOSE with the buffer still mapped");
    p[100] = 0x5a5a;
    check(p[100] == 0x5a5a, "the mapping stays until munmap");
    check(ioc(fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) < 0, "the handle is gone");
    unmap(at, BLOB);
}

static void before_create(long fd)
{
    long error = 0;
    uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, enumerate, sizeof(enumerate), &error);
    check(h && !close_bo(fd, h), "a blob with commands that run first");
}

static void many(long fd)
{
    static uint32_t h[MANY];
    static long at[MANY];
    int good = 1;
    for (int i = 0; i < MANY; i++) {
        h[i] = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
        at[i] = h[i] ? map_bo(fd, h[i], BLOB) : -1;
        if (at[i] > 0) *(volatile uint32_t *)at[i] = 0x1000u + i;
        good &= at[i] > 0;
    }
    check(good, "200 buffers alive and mapped at once");
    for (int i = 0; i < MANY; i++) good &= at[i] > 0 && *(volatile uint32_t *)at[i] == 0x1000u + i;
    check(good, "each still holds its own words");
    for (int i = 0; i < MANY; i++) {
        if (at[i] > 0) unmap(at[i], BLOB);
        if (h[i]) close_bo(fd, h[i]);
    }

    uint32_t big[4];
    long error = 0;
    for (int i = 0; i < 4; i++) big[i] = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, 64u << 20, NULL, 0, &error);
    check(big[0] && big[1] && big[2] && !big[3] && error == -12, "over 192 MB of buffers is -ENOMEM");
    long mb = big[2] ? map_bo(fd, big[2], 64u << 20) : -1;
    if (mb > 0) *(volatile uint32_t *)(mb + (64u << 20) - 4) = 1;
    check(mb > 0, "64 MB in one mapping, to its last word");
    if (mb > 0) unmap(mb, 64u << 20);
    for (int i = 0; i < 3; i++) if (big[i]) close_bo(fd, big[i]);
    uint32_t again = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, 64u << 20, NULL, 0, NULL);
    check(again && !close_bo(fd, again), "the memory is free again");
}

static void flood(long fd)
{
    int good = 1;
    long last[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    for (int i = 0; i < 200; i++) {
        if (last[i % 8] >= 0) SC1(NR_close, last[i % 8]);
        last[i % 8] = submit(fd, enumerate, sizeof(enumerate), NULL, 0);
        good &= last[i % 8] >= 0;
    }
    for (int i = 0; i < 8; i++) {
        good &= last[i] >= 0 && signalled((int)last[i]);
        SC1(NR_close, last[i]);
    }
    check(good, "200 submissions without waiting, more than may be pending");
}

/* A submission that names a buffer keeps it, whatever happens to the handle meanwhile */
static void held(long fd)
{
    uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL), none = 999;
    long fence = submit(fd, enumerate, sizeof(enumerate), &h, 1);
    long closed = close_bo(fd, h);
    check(h && fence >= 0 && !closed && signalled((int)fence), "submit naming a buffer, close it at once");
    SC1(NR_close, fence);
    check(submit(fd, enumerate, sizeof(enumerate), &none, 1) == -22, "naming a handle that is not there: -EINVAL");
}

static void refusals(long fd)
{
    long error = 0;
    static uint32_t big[2048];
    check(context(fd) == -17, "a second CONTEXT_INIT: -EEXIST");
    check(submit(fd, big, 8192, NULL, 0) == -22, "too many command bytes: -EINVAL");
    check(submit(fd, big, 3, NULL, 0) == -22, "a size that is no multiple of 4: -EINVAL");
    check(submit(fd, (const uint32_t *)16, 16, NULL, 0) == -14, "commands at a bad address: -EFAULT");
    check(!blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, 100, NULL, 0, &error) && error == -22, "an unaligned size");
    check(!blob(fd, 0x40, BLOB, NULL, 0, &error) && error == -22, "an unknown blob flag");
    check(close_bo(fd, 0) == -22 && close_bo(fd, 5000) == -22, "GEM_CLOSE of no handle");
    uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
    struct drm_virtgpu_map m = { .handle = h };
    ioc(fd, DRM_IOCTL_VIRTGPU_MAP, &m);
    check(map(fd, BLOB, PROT_R | PROT_X, SHARED, m.offset) == -13, "an executable mapping: -EACCES");
    check(map(fd, BLOB, PROT_R, PRIVATE, m.offset) == -22, "a private mapping: -EINVAL");
    check(map(fd, BLOB + PAGE, PROT_R, SHARED, m.offset) == -22, "a mapping past the end: -EINVAL");
    check(map(fd, BLOB, PROT_R, SHARED, 7ull << 32) == -22, "a mapping of no buffer: -EINVAL");
    close_bo(fd, h);
    int x = 0;
    check(ioc(fd, GPU_IOWR(0x48, int), &x) == -25, "an ioctl that is not there: -ENOTTY");
}

/* ---- syncobjs: no driver here offers them, so the file is given them by the test call (test builds) ---- */

static uint32_t sync_new(long fd, uint32_t flags)
{
    struct drm_syncobj_create c = { .flags = flags };
    return ioc(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c) ? 0 : c.handle;
}

/* A wait that does not sleep: 0, or -ETIME (-62) where it would have to */
static long sync_poll(long fd, uint32_t handle, uint64_t point, uint32_t flags)
{
    struct drm_syncobj_timeline_wait w = { .handles = (uintptr_t)&handle, .points = (uintptr_t)&point,
                                           .count_handles = 1, .flags = flags };
    return ioc(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
}

static long sync_signal(long fd, uint32_t handle, uint64_t point)
{
    struct drm_syncobj_timeline_array a = { (uintptr_t)&handle, (uintptr_t)&point, 1, 0 };
    return ioc(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a);
}

static uint64_t sync_value(long fd, uint32_t handle)
{
    uint64_t point = ~0ull;
    struct drm_syncobj_timeline_array a = { (uintptr_t)&handle, (uintptr_t)&point, 1, 0 };
    return ioc(fd, DRM_IOCTL_SYNCOBJ_QUERY, &a) ? ~0ull : point;
}

static long sync_gone(long fd, uint32_t handle)
{
    struct drm_syncobj_destroy d = { handle, 0 };
    return ioc(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
}

static void syncobjs(long fd)
{
    check(!sync_new(fd, 0), "no syncobjs on virtio-gpu");
    struct drm_test_features on = { GPU_FEATURE_SYNCOBJ_TEST };
    check(!ioc(fd, DRM_IOCTL_TEST_FEATURES, &on), "give this file syncobjs");

    uint32_t binary = sync_new(fd, 0), set = sync_new(fd, DRM_SYNCOBJ_CREATE_SIGNALED), line = sync_new(fd, 0);
    check(binary && set && line, "create, also signalled");
    check(sync_poll(fd, set, 0, 0) == 0, "a signalled one is waited for at once");
    check(sync_poll(fd, binary, 0, 0) == -22, "waiting for nothing submitted: -EINVAL");
    check(sync_poll(fd, binary, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == -62, "wait for submit: -ETIME");

    check(!sync_signal(fd, line, 5) && sync_value(fd, line) == 5, "timeline signal and query");
    check(sync_poll(fd, line, 3, 0) == 0 && sync_poll(fd, line, 5, 0) == 0, "points up to it have signalled");
    check(sync_poll(fd, line, 6, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == -62, "the next has not");

    struct drm_syncobj_transfer t = { .src_handle = line, .dst_handle = binary, .src_point = 5 };
    check(!ioc(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &t) && sync_poll(fd, binary, 0, 0) == 0, "transfer to a binary one");
    struct drm_syncobj_array a = { (uintptr_t)&binary, 1, 0 };
    check(!ioc(fd, DRM_IOCTL_SYNCOBJ_RESET, &a) && sync_poll(fd, binary, 0, 0) == -22, "reset");

    /* a real fence through a sync file, merged with another */
    long one = submit(fd, enumerate, sizeof(enumerate), NULL, 0), two = submit(fd, enumerate, sizeof(enumerate), NULL, 0);
    struct sync_merge_data m = { .fd2 = (int32_t)two };
    check(one >= 0 && two >= 0, "two submissions");
    long merged = ioc(one, SYNC_IOC_MERGE, &m);
    check(!merged && signalled(m.fence), "SYNC_IOC_MERGE: the merged sync file signals");
    struct drm_syncobj_handle h = { .handle = binary, .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
                                    .fd = m.fence };
    check(!ioc(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h), "import a sync file");
    struct drm_syncobj_wait w = { .handles = (uintptr_t)&binary, .count_handles = 1,
                                  .timeout_nsec = (seconds() + 5) * 1000000000ll };
    check(!ioc(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w), "wait for it, absolute timeout");
    struct drm_syncobj_handle x = { .handle = binary, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE };
    check(!ioc(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &x) && signalled(x.fd), "export it again");
    SC1(NR_close, x.fd);

    struct drm_syncobj_handle share = { .handle = line };
    check(!ioc(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &share), "a descriptor of the syncobj");
    long other = gpu_open();
    struct drm_test_features on2 = { GPU_FEATURE_SYNCOBJ_TEST };
    struct drm_syncobj_handle in = { .fd = share.fd };
    check(other >= 0 && !ioc(other, DRM_IOCTL_TEST_FEATURES, &on2) &&
          !ioc(other, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &in) && sync_value(other, in.handle) == 5,
          "imported into another file, the same points");
    SC1(NR_close, share.fd);
    SC1(NR_close, other);
    nap(300);                                   /* its place is free again before files() counts */

    check(!sync_gone(fd, binary) && !sync_gone(fd, set) && !sync_gone(fd, line) && sync_gone(fd, line) == -22,
          "destroy, and only once");
    SC1(NR_close, m.fence);
    SC1(NR_close, one);
    SC1(NR_close, two);
}

/* ---- buffers as descriptors: given to the file by the test call, like syncobjs ---- */
static void prime(long fd)
{
    struct drm_test_features on = { GPU_FEATURE_PRIME_TEST }, on2 = on;
    long other = gpu_open();
    check(other >= 0 && !ioc(fd, DRM_IOCTL_TEST_FEATURES, &on) && !ioc(other, DRM_IOCTL_TEST_FEATURES, &on2) &&
          !context(other), "give two files PRIME");
    struct drm_prime_handle none = { .handle = 0xFFFF };
    check(ioc(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &none) == -2, "no descriptor of a buffer that is none");

    uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
    long at = map_bo(fd, h, BLOB);
    struct drm_prime_handle out = { .handle = h, .flags = DRM_CLOEXEC | DRM_RDWR }, ro = { .handle = h };
    check(at > 0 && !ioc(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &out) && !ioc(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ro),
          "export a buffer");
    if (at <= 0) return;
    *(volatile uint32_t *)at = 0x1234abcd;
    check(SC3(SYS_lseek, out.fd, 0, 2) == BLOB && SC3(SYS_lseek, out.fd, 0, 0) == 0,
          "a descriptor tells its buffer's size to lseek");
    check(SC3(SYS_lseek, out.fd, 4096, 0) == -C3_EINVAL && SC3(SYS_lseek, out.fd, -1, 2) == -C3_EINVAL &&
          SC3(SYS_lseek, out.fd, 0, 1) == -C3_EINVAL, "and refuses every other seek");

    struct drm_prime_handle self = { .fd = out.fd }, a = { .fd = out.fd }, b = { .fd = ro.fd };
    check(!ioc(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &self) && self.handle == h, "imported where it is from: its handle");
    check(!ioc(other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &a) && !ioc(other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &b) &&
          a.handle == b.handle, "imported twice into another file: one handle");

    long bare = gpu_open();
    struct drm_test_features on4 = { GPU_FEATURE_PRIME_TEST };
    struct drm_prime_handle early = { .fd = out.fd };
    check(bare >= 0 && !ioc(bare, DRM_IOCTL_TEST_FEATURES, &on4) && !ioc(bare, DRM_IOCTL_PRIME_FD_TO_HANDLE, &early) &&
          early.handle, "imported into a file without a context, as GBM does");
    check(!context(bare) && !close_bo(bare, early.handle), "which then makes one");
    SC1(NR_close, bare);
    nap(300);                                   /* its place is free again before they are counted below */

    long seen = map(out.fd, BLOB, PROT_R | PROT_W, SHARED, 0);
    check(seen > 0 && *(volatile uint32_t *)seen == 0x1234abcd, "the descriptor maps the same memory");
    check(map(ro.fd, BLOB, PROT_R | PROT_W, SHARED, 0) == -13, "read-only export, writable mapping: -EACCES");
    check(map(out.fd, BLOB + PAGE, PROT_R, SHARED, 0) == -22, "past the end: -EINVAL");

    /* every name of the buffer goes but one mapping */
    unmap(at, BLOB);
    check(!close_bo(fd, h) && !close_bo(other, a.handle), "both handles closed");
    SC1(NR_close, out.fd);
    SC1(NR_close, ro.fd);
    nap(100);
    check(seen > 0 && *(volatile uint32_t *)seen == 0x1234abcd, "the mapping keeps the buffer");
    if (seen > 0) unmap(seen, BLOB);

    /* an imported buffer does not keep the place of the file that made it */
    long maker = gpu_open();
    struct drm_test_features on3 = on;
    check(maker >= 0 && !ioc(maker, DRM_IOCTL_TEST_FEATURES, &on3) && !context(maker), "a file that will close");
    struct drm_prime_handle give = { .handle = blob(maker, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL),
                                     .flags = DRM_RDWR };
    check(give.handle && !ioc(maker, DRM_IOCTL_PRIME_HANDLE_TO_FD, &give), "its buffer, exported");
    struct drm_prime_handle take = { .fd = give.fd };
    check(!ioc(other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &take), "imported");
    SC1(NR_close, give.fd);
    SC1(NR_close, maker);
    nap(300);
    long more[16];
    int n = 0;
    while (n < 16 && (more[n] = gpu_open()) >= 0) n++;
    check(n == 14, "its place is free: only the two files still open are taken");
    while (n) SC1(NR_close, more[--n]);
    long kept = map_bo(other, take.handle, BLOB);
    check(kept > 0, "the buffer lives on in the importer");
    if (kept > 0) unmap(kept, BLOB);
    SC1(NR_close, other);
    nap(300);
}

/* ---- implicit synchronisation: the fences on a shared buffer, with submissions that signal when told ---- */

/* A submission on one buffer, used as GPU_HOLD_* 'flags' say */
static long test_fence(long fd, uint32_t handle, uint32_t flags, bool wait, struct drm_test_fence *out)
{
    *out = (struct drm_test_fence){ .handles = (uintptr_t)&handle, .flags = (uintptr_t)&flags, .count = 1,
                                    .mode = wait ? GPU_TEST_WAIT : 0, .fd = -1 };
    return ioc(fd, DRM_IOCTL_TEST_FENCE, out);
}

static long test_signal(long fd, uint32_t slot)
{
    struct drm_test_signal s = { slot, 0 };
    return ioc(fd, DRM_IOCTL_TEST_SIGNAL, &s);
}

/* Readable now, without waiting? */
static bool ready(long fd)
{
    struct c3_pollfd p = { (int)fd, 1, 0 };
    int64_t t[2] = { 0, 0 };
    return c3_syscall(NR_ppoll, (long)&p, 1, (long)t, 0, 8, 0) == 1 && (p.revents & 1);
}

static long export_fences(long buffer, uint32_t flags)
{
    struct dma_buf_sync_file a = { flags, -1 };
    long r = ioc(buffer, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &a);
    return r ? r : a.fd;
}

/* Before (or with _END after) the processor uses the buffer */
static long cpu_access(long buffer, uint64_t flags)
{
    struct dma_buf_sync s = { flags };
    return ioc(buffer, DMA_BUF_IOCTL_SYNC, &s);
}

static long import_fences(long buffer, uint32_t flags, long sync)
{
    struct dma_buf_sync_file a = { flags, (int32_t)sync };
    return ioc(buffer, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &a);
}

#define HOLD_WRITE  1u                      /* GPU_HOLD_WRITE of include/gpu.h */
#define HOLD_ASYNC  2u                      /* GPU_HOLD_ASYNC */

static void implicit(void)
{
    struct drm_test_features on = { GPU_FEATURE_PRIME_TEST }, on2 = on;
    long f = gpu_open(), g = gpu_open();
    check(f >= 0 && g >= 0 && !ioc(f, DRM_IOCTL_TEST_FEATURES, &on) && !ioc(g, DRM_IOCTL_TEST_FEATURES, &on2) &&
          !context(f) && !context(g), "two files that share a buffer");
    struct drm_prime_handle out = { .handle = blob(f, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL),
                                    .flags = DRM_CLOEXEC | DRM_RDWR };
    check(out.handle && !ioc(f, DRM_IOCTL_PRIME_HANDLE_TO_FD, &out), "export it");
    struct drm_prime_handle in = { .fd = out.fd };
    check(!ioc(g, DRM_IOCTL_PRIME_FD_TO_HANDLE, &in), "import it");
    long buf = out.fd;

    long none = export_fences(buf, DMA_BUF_SYNC_RW);
    check(none >= 0 && ready(none), "a buffer nobody uses: a signalled sync file");
    SC1(NR_close, none);
    check(export_fences(buf, 0) == -22 && export_fences(buf, 4) == -22, "export without or with other flags: -EINVAL");
    check(import_fences(buf, DMA_BUF_SYNC_WRITE, f) == -22 && import_fences(buf, DMA_BUF_SYNC_WRITE, 999) == -22,
          "import of what is no sync file: -EINVAL");
    int x = 0;
    check(ioc(buf, GPU_IOWR(0x48, int), &x) == -25, "another ioctl of the buffer: -ENOTTY");

    struct drm_test_fence w, r, r2, w2, as;
    check(!test_fence(f, out.handle, HOLD_WRITE, false, &w) && !w.deps, "a first write waits for nothing");
    long to_read = export_fences(buf, DMA_BUF_SYNC_READ), to_write = export_fences(buf, DMA_BUF_SYNC_WRITE);
    check(to_read >= 0 && to_write >= 0 && !ready(to_read) && !ready(to_write), "both exports wait for the write");
    check(!test_fence(g, in.handle, 0, false, &r) && r.deps == 1, "a read in the other file waits for it");
    check(!test_fence(g, in.handle, 0, false, &r2) && r2.deps == 1, "a second read does not wait for the first");
    check(!test_fence(f, out.handle, HOLD_WRITE, false, &w2) && w2.deps == 3, "a write waits for all three");
    check(!test_signal(f, w.slot) && ready(to_read) && ready(to_write), "the first write signals its exports");
    check(cpu_access(buf, 0) == -22 && cpu_access(buf, 8 | DMA_BUF_SYNC_READ) == -22 &&
          !cpu_access(buf, DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END), "DMA_BUF_IOCTL_SYNC: its flags, and the end of an access");
    check(!test_signal(g, r.slot) && !test_signal(g, r2.slot) && !test_signal(f, w2.slot), "the others signal");
    check(!cpu_access(buf, DMA_BUF_SYNC_RW), "and the processor may write");
    SC1(NR_close, to_read);
    SC1(NR_close, to_write);
    SC1(NR_close, w.fd);
    SC1(NR_close, r.fd);
    SC1(NR_close, r2.fd);
    SC1(NR_close, w2.fd);

    /* GPU_HOLD_ASYNC waits for nobody, and does not hide what came before it */
    check(!test_fence(g, in.handle, 0, false, &r) && !r.deps, "what has signalled is not waited for");
    check(!test_fence(f, out.handle, HOLD_WRITE | HOLD_ASYNC, false, &as) && !as.deps, "an async write waits for none");
    check(!test_fence(f, out.handle, HOLD_WRITE, false, &w) && w.deps == 2, "the next write waits for both");
    check(!test_signal(f, as.slot) && !test_signal(f, w.slot), "signal the writes");
    check(!test_fence(f, out.handle, HOLD_WRITE, false, &w2) && w2.deps == 1, "the older read is still waited for");
    check(!test_signal(f, w2.slot) && !test_signal(g, r.slot), "signal the rest");
    SC1(NR_close, r.fd);
    SC1(NR_close, as.fd);
    SC1(NR_close, w.fd);
    SC1(NR_close, w2.fd);

    /* a fence put on the buffer by hand: here one of a submission that does not use it */
    uint32_t own = blob(f, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
    check(!test_fence(f, own, HOLD_WRITE, false, &w) && !import_fences(buf, DMA_BUF_SYNC_READ, w.fd),
          "import a sync file as a read");
    to_read = export_fences(buf, DMA_BUF_SYNC_READ);
    to_write = export_fences(buf, DMA_BUF_SYNC_WRITE);
    check(ready(to_read) && !ready(to_write), "only a writer waits for it");
    SC1(NR_close, to_read);
    SC1(NR_close, to_write);
    check(!import_fences(buf, DMA_BUF_SYNC_WRITE, w.fd), "import it again as a write");
    to_read = export_fences(buf, DMA_BUF_SYNC_READ);
    check(!ready(to_read), "now a reader waits too");
    check(!test_fence(g, in.handle, 0, true, &r) && r.deps == 1 && r.waited == -62,
          "a wait for a fence that does not signal ends with -ETIME");
    check(!test_signal(f, w.slot) && ready(to_read) && !test_signal(g, r.slot), "signal it");
    SC1(NR_close, to_read);
    SC1(NR_close, w.fd);
    SC1(NR_close, r.fd);

    /* what goes away with its fences unsignalled */
    check(!test_fence(g, in.handle, HOLD_WRITE, false, &w), "a write, then its file and every handle are closed");
    SC1(NR_close, g);
    nap(300);                               /* its handle goes with it */
    check(ready(w.fd), "closing the file signalled it");
    SC1(NR_close, w.fd);
    check(!test_fence(f, own, HOLD_WRITE, false, &w) && !import_fences(buf, DMA_BUF_SYNC_WRITE, w.fd),
          "an unsignalled fence on a buffer");
    check(!close_bo(f, out.handle), "close the handle");
    SC1(NR_close, buf);                     /* the buffer goes while the fence is pending */
    check(!test_signal(f, w.slot), "which signals after the buffer is gone");
    SC1(NR_close, w.fd);
    SC1(NR_close, f);
    nap(300);                               /* its place is free again before files() counts */
}

/* ---- the same between processes ---- */

enum { NR_read = 63, NR_write = 64, NR_socketpair = 199, NR_sendmsg = 211, NR_recvmsg = 212 };
#define SC(nr, a, b, c, d)  c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define BUFFER_FD   3                       /* where a waiter has the buffer */
#define MAGIC       0x6d616b65u             /* what a maker writes into its buffer */
#define ROUNDS      24                      /* waiters killed */
#define KILLED      9                       /* waitpid()'s status of a process that proc_kill() ended */

struct fd_message { uint64_t len; int32_t level, type, fd, pad; };      /* one SCM_RIGHTS descriptor */
struct part { void *base; uint64_t len; };
struct message { void *name; uint32_t namelen; struct part *iov; uint64_t iovlen;
                 void *control; uint64_t controllen; int32_t flags; };

/* 'value', with descriptor 'fd' */
static bool send_fd(int sock, uint32_t value, int fd)
{
    struct part v = { &value, sizeof(value) };
    struct fd_message r = { 20, 1 /* SOL_SOCKET */, 1 /* SCM_RIGHTS */, fd, 0 };
    struct message h = { .iov = &v, .iovlen = 1, .control = &r, .controllen = 20 };
    return SC(NR_sendmsg, sock, &h, 0, 0) == sizeof(value);
}

static int receive_fd(int sock, uint32_t *value)
{
    struct part v = { value, sizeof(*value) };
    struct fd_message r = { 0 };
    struct message h = { .iov = &v, .iovlen = 1, .control = &r, .controllen = 20 };
    return SC(NR_recvmsg, sock, &h, 0, 0) == sizeof(*value) && h.controllen ? r.fd : -1;
}

/* A file with PRIME, or -1. A file just closed may still hold its place for a moment. */
static long shared_file(void)
{
    struct drm_test_features on = { GPU_FEATURE_PRIME_TEST };
    long f = gpu_open();
    for (int i = 0; i < 100 && f == -24; i++) { nap(20); f = gpu_open(); }
    return f >= 0 && !ioc(f, DRM_IOCTL_TEST_FEATURES, &on) && !context(f) ? f : -1;
}

static long import_buffer(long f, int fd)
{
    struct drm_prime_handle in = { .fd = fd };
    return ioc(f, DRM_IOCTL_PRIME_FD_TO_HANDLE, &in) ? 0 : in.handle;
}

/* Child: use the buffer and wait for who writes it, until killed */
static int waiter(void)
{
    long f = shared_file();
    uint32_t h = f < 0 ? 0 : (uint32_t)import_buffer(f, BUFFER_FD);
    struct drm_test_fence w;
    if (!h || test_fence(f, h, HOLD_WRITE, true, &w)) return 2;
    return 3;                               /* not killed in ten seconds */
}

/* Child: a buffer with its own unsignalled write, sent to the parent; then die without giving anything back,
 * by itself a moment after the parent says so ("exit"), or when the parent kills it ("keep") */
static int maker(bool keep)
{
    long f = shared_file();
    struct drm_prime_handle out = { .handle = f < 0 ? 0 : blob(f, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL),
                                    .flags = DRM_RDWR };
    long at = out.handle ? map_bo(f, out.handle, BLOB) : -1;
    if (at <= 0 || ioc(f, DRM_IOCTL_PRIME_HANDLE_TO_FD, &out)) return 2;
    *(volatile uint32_t *)at = MAGIC;
    uint32_t handle = out.handle, flags = HOLD_WRITE;
    struct drm_test_fence w = { .handles = (uintptr_t)&handle, .flags = (uintptr_t)&flags, .count = 1,
                                .mode = keep ? GPU_TEST_KEEP : 0, .fd = -1 };
    if (ioc(f, DRM_IOCTL_TEST_FENCE, &w) || !send_fd(0, w.slot, out.fd)) return 3;
    char go = 0;
    if (SC(NR_read, 0, &go, 1, 0) != 1) return 4;
    nap(500);                               /* the parent is waiting by now */
    return 0;
}

static int child(const char *mode, const char *what, int fd, int at)
{
    const char *argv[] = { "gputest", mode, what, NULL };
    struct c3_spawn_fd fds[1] = { { fd, at } };
    struct c3_spawn req = { .program = "gputest", .argv = argv, .fds = fds, .fd_count = 1 };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

/* How many unsignalled fences a write of the buffer would wait for now; -1: cannot tell */
static int users(long f, uint32_t handle)
{
    struct drm_test_fence probe;
    if (test_fence(f, handle, HOLD_WRITE, false, &probe)) return -1;
    test_signal(f, probe.slot);
    SC1(NR_close, probe.fd);
    return (int)probe.deps;
}

static bool users_become(long f, uint32_t handle, int n)
{
    for (int i = 0; i < 250; i++, nap(20))
        if (users(f, handle) == n) return true;
    return false;
}

static int free_places(void)
{
    long fd[8];
    int n = 0;
    while (n < 8 && (fd[n] = gpu_open()) >= 0) n++;
    for (int i = 0; i < n; i++) SC1(NR_close, fd[i]);
    nap(300);
    return n;
}

static long kernel_used_kb(void)
{
    char text[1024] = { 0 };
    long f = SC4(NR_openat, -100, "/proc/meminfo", 0, 0);
    if (f < 0) return -1;
    long n = SC(NR_read, f, text, sizeof(text) - 1, 0);
    SC1(NR_close, f);
    const char *at = n > 0 ? strstr(text, "KernelUsed:") : NULL;
    if (!at) return -1;
    long kb = 0;
    for (at += 11; *at == ' '; at++) {}
    while (*at >= '0' && *at <= '9') kb = kb * 10 + (*at++ - '0');
    return kb;
}

/* A process killed while it waits for a buffer's fence, again and again */
static void killed_waiters(void)
{
    long f = shared_file();
    struct drm_prime_handle out = { .handle = f < 0 ? 0 : blob(f, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL),
                                    .flags = DRM_CLOEXEC | DRM_RDWR };
    struct drm_test_fence w;
    check(out.handle && !ioc(f, DRM_IOCTL_PRIME_HANDLE_TO_FD, &out) &&
          !test_fence(f, out.handle, HOLD_WRITE, false, &w), "a shared buffer with a write that stays pending");
    int places = free_places();
    int first = child("waiter", "", (int)out.fd, BUFFER_FD);
    if (first == -1) {                      /* -EPERM */
        puts("gputest: not a system app: the checks with other processes are skipped");
        test_signal(f, w.slot);
        SC1(NR_close, w.fd);
        SC1(NR_close, out.fd);
        SC1(NR_close, f);
        nap(300);
        return;
    }
    bool arrived = users_become(f, out.handle, 2);
    proc_kill(first);
    check(first > 0 && arrived && ended(first) == KILLED && users_become(f, out.handle, 1),
          "a waiter is killed: its fence goes with it");

    long before = kernel_used_kb();
    int good = 1;
    for (int i = 0; i < ROUNDS; i++) {
        int pid = child("waiter", "", (int)out.fd, BUFFER_FD);
        good &= pid > 0;
        if (pid <= 0) break;
        if (i % 2) good &= users_become(f, out.handle, 2);      /* killed in the wait */
        else nap(i);                                            /* killed on the way there, or in it */
        proc_kill(pid);
        good &= ended(pid) == KILLED && users_become(f, out.handle, 1);
    }
    check(good, "24 waiters killed, before and during the wait: none hangs");
    nap(300);
    long after = kernel_used_kb();
    printf("gputest: kernel heap %ld kB before the rounds, %ld kB after\n", before, after);
    check(before > 0 && after - before < 64, "no kernel memory is left behind");
    check(free_places() == places, "nor a file's place");
    check(!test_signal(f, w.slot) && signalled((int)w.fd), "the write signals");
    SC1(NR_close, w.fd);
    check(users(f, out.handle) == 0 && !test_fence(f, out.handle, HOLD_WRITE, true, &w) && !w.deps && !w.waited &&
          !test_signal(f, w.slot), "the buffer is as usable as before");
    SC1(NR_close, w.fd);
    SC1(NR_close, out.fd);
    SC1(NR_close, f);
    nap(300);
}

/* A buffer of another process, which dies while its fence is pending and this one still holds the buffer */
static void dead_maker(bool keep)
{
    int s[2] = { -1, -1 };
    long f = shared_file();
    int pid = f < 0 || SC(NR_socketpair, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, s) ? -1
              : child("maker", keep ? "keep" : "exit", s[1], 0);
    if (pid == -1) {                        /* said by killed_waiters() */
        if (f >= 0) SC1(NR_close, f);
        if (s[0] >= 0) { SC1(NR_close, s[0]); SC1(NR_close, s[1]); }
        nap(300);
        return;
    }
    SC1(NR_close, s[1]);                    /* a maker that fails ends the receive */
    uint32_t slot = 0;
    int buf = receive_fd(s[0], &slot);
    uint32_t h = buf < 0 ? 0 : (uint32_t)import_buffer(f, buf);
    check(pid > 0 && h, keep ? "a buffer from a process that will be killed" : "a buffer from a process that will exit");
    if (!h) {
        proc_kill(pid);
        ended(pid);
        return;
    }
    long pending = export_fences(buf, DMA_BUF_SYNC_READ);
    check(pending >= 0 && !ready(pending) && users(f, h) == 1, "its write is pending: this process waits for it");
    struct drm_test_fence r;
    if (keep) {
        proc_kill(pid);
        check(ended(pid) == KILLED && !ready(pending) && users(f, h) == 1, "killed: the fence is still pending");
        check(!test_fence(f, h, 0, false, &r) && r.deps == 1 && !test_signal(f, r.slot), "a read still waits for it");
        SC1(NR_close, r.fd);
        check(!test_signal(f, slot) && signalled((int)pending), "it signals after its process has gone");
    } else {
        int64_t from = seconds();
        check(SC(NR_write, s[0], "g", 1, 0) == 1 && !test_fence(f, h, 0, true, &r) && r.deps == 1 && !r.waited &&
              seconds() - from < 8, "a read sleeps until the maker's death signals it");
        check(!ended(pid) && signalled((int)pending), "the maker has gone");
        test_signal(f, r.slot);
        SC1(NR_close, r.fd);
    }
    long at = map_bo(f, h, BLOB);
    check(at > 0 && *(volatile uint32_t *)at == MAGIC && users(f, h) == 0,
          "the buffer is this process's still, with what the maker wrote");
    if (at > 0) unmap(at, BLOB);
    SC1(NR_close, pending);
    SC1(NR_close, buf);
    SC1(NR_close, s[0]);
    SC1(NR_close, f);
    nap(300);
}

/* A buffer's caching is chosen once, and the kernel does not touch one that is not write back */
static void caching(long fd)
{
    struct drm_test_features on = { GPU_FEATURE_PRIME_TEST | GPU_FEATURE_TEST_CACHE };
    long f = gpu_open();
    check(f >= 0 && !ioc(f, DRM_IOCTL_TEST_FEATURES, &on) && !context(f), "a file that chooses caching");

    uint32_t h = blob(f, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
    struct drm_test_cache wc = { h, 1 }, uc = { h, 2 };
    check(h && !ioc(f, DRM_IOCTL_TEST_SET_CACHE, &wc) && !ioc(f, DRM_IOCTL_TEST_SET_CACHE, &wc) &&
          ioc(f, DRM_IOCTL_TEST_SET_CACHE, &uc) == -22, "write combining is chosen once");
    long at = map_bo(f, h, BLOB);
    if (at > 0) *(volatile uint32_t *)at = 7;
    check(at > 0 && *(volatile uint32_t *)at == 7, "a write combining mapping works");
    check(at > 0 && ioc(fd, DRM_IOCTL_GEM_CLOSE, (void *)at) == -14, "as a system call's buffer: -EFAULT");
    check(at > 0 && SC4(NR_futex, at, 128 /* FUTEX_WAIT_PRIVATE */, 0, 0) == -14, "as a futex word: -EFAULT");
    if (at > 0) unmap(at, BLOB);
    check(!close_bo(f, h), "close it");

    struct drm_prime_handle out = { .handle = blob(f, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL),
                                    .flags = DRM_CLOEXEC | DRM_RDWR };
    check(out.handle && !ioc(f, DRM_IOCTL_PRIME_HANDLE_TO_FD, &out), "export an unchosen buffer");
    long seen = map(out.fd, BLOB, PROT_R | PROT_W, SHARED, 0);
    struct drm_test_cache late = { out.handle, 1 }, wb = { out.handle, 0 };
    check(seen > 0 && ioc(f, DRM_IOCTL_TEST_SET_CACHE, &late) == -22 && !ioc(f, DRM_IOCTL_TEST_SET_CACHE, &wb),
          "its first mapping, through the descriptor, chose write back");
    if (seen > 0) unmap(seen, BLOB);
    SC1(NR_close, out.fd);
    SC1(NR_close, f);
    nap(300);                               /* its place is free again before files() counts */
}

static void files(void)
{
    long fd[17];
    int n = 0;
    while (n < 17 && (fd[n] = gpu_open()) >= 0) n++;
    check(n == 15 && fd[n] == -24, "the seventeenth open file of one process is -EMFILE");
    for (int i = 0; i < n; i++) SC1(NR_close, fd[i]);
    nap(300);
    long again = gpu_open();
    check(again >= 0 && !context(again), "closed files give their places back");
    SC1(NR_close, again);
}

/* Last: the process has no way back to the device afterwards (docs/graphics/gpu-device.md, "Giving up the GPU") */
static void giving_up(void)
{
    long fd = gpu_open();
    check(fd >= 0 && !context(fd), "one more file for giving the GPU up");
    check(SC0(C3_drop_gpu) == -16, "with the device open it is refused: -EBUSY");
    long child = SC(NR_clone, 17 /* SIGCHLD */, 0, 0, 0);
    if (!child) {                           /* it has the descriptor and cannot use it: still one to close */
        long refused = SC0(C3_drop_gpu);
        SC1(NR_close, fd);
        SC1(94 /* exit_group */, refused != -16 || SC0(C3_drop_gpu));
    }
    int status = -1;
    check(child > 0 && SC(NR_wait4, child, &status, 0, 0) == child && !status,
          "a child closes an inherited descriptor first");
    int s[2] = { -1, -1 };
    long sent = gpu_open();                 /* a file on its way to the process itself, in a socket */
    check(sent >= 0 && !context(sent) && !SC(NR_socketpair, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, s) &&
          send_fd(s[0], 0, (int)sent), "a file is sent over a socket");
    SC1(NR_close, sent);
    uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, BLOB, NULL, 0, NULL);
    long at = map_bo(fd, h, BLOB), fence = submit(fd, enumerate, sizeof(enumerate), &h, 1);
    SC1(NR_close, fd);
    check(at > 0 && fence >= 0 && SC0(C3_drop_gpu) == -16, "so with a fence and a mapping left: -EBUSY");
    SC1(NR_close, fence);
    check(SC0(C3_drop_gpu) == -16, "and with the mapping alone: -EBUSY");
    unmap(at, BLOB);
    check(!SC0(C3_drop_gpu), "with nothing of the GPU left it is given up");
    check(gpu_open() == -13, "and the device cannot be opened again: -EACCES");
    uint32_t value = 0;
    int back = receive_fd(s[1], &value);
    struct drm_virtgpu_map map = { .handle = 1 };
    check(back >= 0 && ioc(back, DRM_IOCTL_VIRTGPU_MAP, &map) == -13, "the file that arrives is refused: -EACCES");
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "waiter")) return waiter();
    if (argc > 2 && !strcmp(argv[1], "maker")) return maker(!strcmp(argv[2], "keep"));
    long fd = gpu_open();
    if (fd == -19) { puts("gputest: no GPU"); return 0; }
    if (fd < 0) { printf("gputest: cannot open /dev/gpu0: %ld\n", fd); return 1; }
    if (argc > 1 && !strcmp(argv[1], "leak")) {
        context(fd);
        for (int i = 0; i < 20; i++) {
            uint32_t h = blob(fd, VIRTGPU_BLOB_FLAG_USE_MAPPABLE, 1u << 20, NULL, 0, NULL);
            if (!h || map_bo(fd, h, 1u << 20) <= 0) return 1;
            if (submit(fd, enumerate, sizeof(enumerate), &h, 1) < 0) return 1;
        }
        puts("gputest: leaving 20 MB mapped");
        return 0;
    }
    queries(fd);
    check(!context(fd), "CONTEXT_INIT for Venus");
    round_trip(fd);
    before_create(fd);
    many(fd);
    flood(fd);
    held(fd);
    refusals(fd);
    syncobjs(fd);
    prime(fd);
    implicit();
    killed_waiters();
    dead_maker(false);
    dead_maker(true);
    caching(fd);
    files();                                /* with the one of 'fd' */
    SC1(NR_close, fd);
    giving_up();
    if (failed) printf("gputest: %d FAILED\n", failed);
    else puts("gputest: passed");
    return failed != 0;
}
