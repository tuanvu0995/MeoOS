/* TEST PROGRAM (make TESTS=1): what the calls cost that libdrm makes for every frame (docs/graphics/libdrm.md, "Speed").
 * Runs on a virtio-gpu with Venus and on the fake GPU of tests/kmod/fakegpu/share.c.
 *   gpubench [n]     n times each (default 20000); nanoseconds per call, also with many buffers open */
#include "c3os.h"
#include "c3sys.h"
#include "gpu_abi.h"
#include "../../tests/kmod/fakegpu/fakegpu.h"

enum { NR_openat = 56, NR_close = 57, NR_ioctl = 29, MANY = 200, ROUNDS = 5 };

static long gpu;
static bool venus;
static long ioc(uint32_t req, void *arg) { return SC3(NR_ioctl, gpu, req, arg); }

static int64_t now_ns(void)
{
    int64_t t[2] = { 0, 0 };
    SC2(113 /* clock_gettime */, 1 /* CLOCK_MONOTONIC */, t);
    return t[0] * 1000000000ll + t[1];
}

static uint32_t buffer(void)
{
    if (!venus) {
        struct fakegpu_new n = { .pages = 1 };
        return ioc(FAKEGPU_NEW, &n) ? 0 : n.handle;
    }
    struct drm_virtgpu_resource_create_blob c = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D,
                                                  .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE, .size = 16384 };
    return ioc(DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &c) ? 0 : c.bo_handle;
}

static uint32_t last;               /* the newest buffer */
static int last_fd = -1;
static uint32_t sync[4];            /* signalled syncobjs */

static bool get_cap(void)
{
    struct drm_get_cap c = { .capability = DRM_CAP_PRIME };
    return !ioc(DRM_IOCTL_GET_CAP, &c);
}

static bool export_close(void)
{
    struct drm_prime_handle h = { .handle = last, .flags = DRM_CLOEXEC };
    return !ioc(DRM_IOCTL_PRIME_HANDLE_TO_FD, &h) && !SC1(NR_close, h.fd);
}

static bool import(void)
{
    struct drm_prime_handle h = { .fd = last_fd };
    return !ioc(DRM_IOCTL_PRIME_FD_TO_HANDLE, &h) && h.handle == last;
}

static bool sync_make(void)
{
    struct drm_syncobj_create c = { 0, DRM_SYNCOBJ_CREATE_SIGNALED };
    struct drm_syncobj_destroy d = { 0, 0 };
    if (ioc(DRM_IOCTL_SYNCOBJ_CREATE, &c)) return false;
    d.handle = c.handle;
    return !ioc(DRM_IOCTL_SYNCOBJ_DESTROY, &d);
}

static bool sync_wait(uint32_t count)
{
    struct drm_syncobj_wait w = { .handles = (uintptr_t)sync, .count_handles = count,
                                  .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL };
    return !ioc(DRM_IOCTL_SYNCOBJ_WAIT, &w);
}
static bool sync_wait_1(void) { return sync_wait(1); }
static bool sync_wait_4(void) { return sync_wait(4); }

static bool sync_query(void)
{
    uint64_t point = 0;
    struct drm_syncobj_timeline_array q = { (uintptr_t)sync, (uintptr_t)&point, 1, 0 };
    return !ioc(DRM_IOCTL_SYNCOBJ_QUERY, &q);
}

static bool sync_file(void)
{
    struct drm_syncobj_handle h = { .handle = sync[0], .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE };
    return !ioc(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h) && !SC1(NR_close, h.fd);
}

static bool failed;

/* The best of some rounds: what else runs only makes a round slower */
static void measure(const char *what, int n, bool (*call)(void))
{
    int64_t best = INT64_MAX;
    for (int round = 0; round < ROUNDS; round++) {
        int64_t from = now_ns();
        for (int i = 0; i < n; i++)
            if (!call()) { printf("gpubench: FAIL %s\n", what); failed = true; return; }
        int64_t took = now_ns() - from;
        if (took < best) best = took;
    }
    printf("gpubench: %-28s %6ld ns\n", what, (long)(best / n));
}

static bool newest(void)
{
    if (last_fd >= 0) SC1(NR_close, last_fd);
    last = buffer();
    struct drm_prime_handle h = { .handle = last, .flags = DRM_CLOEXEC, .fd = -1 };
    if (!last || ioc(DRM_IOCTL_PRIME_HANDLE_TO_FD, &h)) return false;
    last_fd = h.fd;
    return true;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 20000;
    gpu = SC4(NR_openat, -100, "/dev/gpu0", 02, 0);
    if (gpu < 0) { printf("gpubench: cannot open /dev/gpu0: %ld\n", gpu); return 1; }
    char name[32] = { 0 };
    struct drm_version v = { .name_len = sizeof(name) - 1, .name = (uintptr_t)name };
    ioc(DRM_IOCTL_VERSION, &v);
    venus = !strcmp(name, "virtio_gpu");
    if (venus) {
        struct drm_virtgpu_context_set_param p = { VIRTGPU_CONTEXT_PARAM_CAPSET_ID, VIRTGPU_CAPSET_VENUS };
        struct drm_virtgpu_context_init init = { 1, 0, (uintptr_t)&p };
        struct drm_test_features syncobjs = { 1 | 2 };      /* GPU_FEATURE_SYNCOBJ and _PRIME: Venus has no syncobjs */
        if (ioc(DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init) || ioc(DRM_IOCTL_TEST_FEATURES, &syncobjs)) return 1;
    }
    for (int i = 0; i < 4; i++) {
        struct drm_syncobj_create c = { 0, DRM_SYNCOBJ_CREATE_SIGNALED };
        if (ioc(DRM_IOCTL_SYNCOBJ_CREATE, &c)) return 1;
        sync[i] = c.handle;
    }
    if (n < 1 || !newest()) { puts("gpubench: no buffer"); return 1; }
    measure("GET_CAP", n, get_cap);
    measure("export and close", n, export_close);
    measure("import", n, import);
    measure("syncobj create, destroy", n, sync_make);
    measure("wait for 1 signalled", n, sync_wait_1);
    measure("wait for 4 signalled", n, sync_wait_4);
    measure("query 1", n, sync_query);
    measure("sync file and close", n, sync_file);
    for (int i = 0; i < MANY; i++) {
        struct drm_syncobj_create c = { 0, 0 };
        if (!buffer() || ioc(DRM_IOCTL_SYNCOBJ_CREATE, &c)) { puts("gpubench: FAIL many buffers"); return 1; }
    }
    if (!newest()) return 1;
    measure("import, 200 buffers", n, import);
    measure("create, destroy, 200 syncobjs", n, sync_make);
    puts(failed ? "gpubench: FAILED" : "gpubench: done");
    return failed;
}
