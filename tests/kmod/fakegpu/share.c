/* A GPU driver without a GPU whose buffers can be shared (GPU_FEATURE_PRIME), for the test of windows that show GPU
 * buffers (tools/gpu-window-test.py). Programs draw with the CPU; a submission does nothing but signal its fence
 * after a while, as having worked or not. */
#include "driver.h"
#include "gpu.h"
#include "kernel.h"
#include "ksync.h"
#include "page.h"
#include "pci.h"
#include "fakegpu.h"
#include "c3os_syscall.h"

enum { PAGES_MAX = 4096, WORK_MAX = 32 };
struct fake_bo {
    struct gpu_bo bo;
    void *page[];
};
static struct rmutex lock = RMUTEX_INIT;
static struct { struct gpu_fence *fence; uint64_t at; bool ok; } work[WORK_MAX];

static void device(void *arg)
{
    for (;;) {
        task_sleep(5);
        rmutex_lock(&lock);
        for (int i = 0; i < WORK_MAX; i++)
            if (work[i].fence && platform_time_us() >= work[i].at) {
                gpu_fence_signal(work[i].fence, work[i].ok);
                work[i].fence = NULL;
            }
        rmutex_unlock(&lock);
    }
}

static bool ready(void) { return true; }
static int open(struct gpu_file *f, void **priv) { *priv = NULL; return 0; }
static void close(void *priv) {}
static long get_cap(void *priv, uint64_t capability, uint64_t *value) { *value = 1; return 0; }

static void bo_free(struct gpu_bo *bo)
{
    struct fake_bo *b = (struct fake_bo *)bo;
    kprintf("[fakegpu] a buffer of %u pages is freed\n", (unsigned)(bo->size / PAGE_SIZE));
    for (uint64_t i = 0; i < bo->size / PAGE_SIZE; i++) if (b->page[i]) gpu_page_free(b->page[i]);
    kfree(b);
}

static void *bo_page(struct gpu_bo *bo, uint64_t off, enum gpu_cache *cache)
{
    *cache = GPU_CACHE_WB;
    return ((struct fake_bo *)bo)->page[off / PAGE_SIZE];
}

static long new_bo(struct gpu_file *f, struct fakegpu_new *a)
{
    if (!a->pages || a->pages > PAGES_MAX) return -C3_EINVAL;
    size_t size = sizeof(struct fake_bo) + a->pages * sizeof(void *);
    struct fake_bo *b = kmalloc_owner(size, OWNER_KERNEL);
    if (!b) return -C3_ENOMEM;
    memset(b, 0, size);
    b->bo.size = b->bo.map_size = (uint64_t)a->pages * PAGE_SIZE;
    int handle = -C3_ENOMEM;
    uint32_t i = 0;
    while (i < a->pages && (b->page[i] = gpu_page_alloc())) i++;
    if (i == a->pages) handle = gpu_bo_add(f, &b->bo);
    if (handle < 0) { bo_free(&b->bo); return handle; }
    a->handle = (uint32_t)handle;
    a->offset = (uint64_t)handle << 32;
    return 0;
}

static long submit(struct gpu_file *f, struct fakegpu_timed *a)
{
    struct gpu_fence *fence = gpu_fence_new(f);
    if (!fence) return -C3_EIO;
    uint32_t flags = GPU_HOLD_WRITE;
    long r = gpu_fence_signals(fence, a->syncobj, 0);
    if (!r) r = gpu_fence_hold(fence, &a->handle, &flags, 1);
    gpu_fence_publish(fence, !r);
    int i = 0;
    while (i < WORK_MAX && work[i].fence) i++;
    if (r || i == WORK_MAX) { gpu_fence_signal(fence, false); return r ? r : -C3_EBUSY; }
    work[i].at = platform_time_us() + a->ms * 1000ull;
    work[i].ok = !a->fails;
    work[i].fence = fence;
    return 0;
}

static long ioctl(struct gpu_file *f, void *priv, unsigned nr, void *arg, struct proc *p)
{
    rmutex_lock(&lock);
    long r = nr == 0x40 ? new_bo(f, arg) : nr == 0x45 ? submit(f, arg) : -C3_ENOTTY;
    rmutex_unlock(&lock);
    return r;
}

static struct gpu_driver driver = {
    .name = "fakegpu", .features = GPU_FEATURE_SYNCOBJ | GPU_FEATURE_PRIME, .ready = ready, .open = open,
    .close = close, .get_cap = get_cap, .ioctl = ioctl, .bo_free = bo_free, .bo_page = bo_page,
};

static bool start(void)
{
    driver.pci = pci_find(&(struct pci_match){ 0x1234, 0x11e8, PCI_ANY, PCI_ANY, PCI_ANY }, 0);
    return task_create("fakegpu", device, NULL, 8192, 3, NULL) >= 0 && gpu_register(&driver);
}
static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x11e8) };     /* QEMU's "edu" */
DRIVER(fakegpu, DRIVER_GPU, 50, start, devices);
