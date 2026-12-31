/* A GPU driver without a GPU, for the test of giving the GPU up (tools/gpu-lost-test.py): on request it faults while
 * its lock is held, work is open and buffers are mapped. A task of its own stands for the device: it goes on after
 * the fault and writes a counter into every page the driver ever gave to it. If a counter is not the one it wrote,
 * somebody else has got the page. One page is given back before the fault: that must be noticed, or the check is
 * blind. */
#include "driver.h"
#include "gpu.h"
#include "kernel.h"
#include "ksync.h"
#include "page.h"
#include "fakegpu.h"
#include "c3os_syscall.h"

enum { PAGES_MAX = 4096 };
struct fake_bo {
    struct gpu_bo bo;
    void *page[];
};
static struct rmutex lock = RMUTEX_INIT;
static uint64_t *seen[PAGES_MAX];           /* what the device writes to */
static uint32_t used;
static const uint64_t *volatile returned;   /* given back in time: only looked at */
#define RETURNED_MARK   0x66616b6567707531ull

static void device(void *arg)
{
    uint64_t count = 0;
    bool told = false;
    for (;;) {
        task_sleep(100);
        uint32_t n = __atomic_load_n(&used, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < n && !told; i++) {
            if (seen[i][1] && seen[i][0] != seen[i][1] - 1) {
                kprintf("[fakegpu] page %u belongs to somebody else now\n", (unsigned)i);
                told = true;
                break;
            }
            seen[i][0] = count;
            seen[i][1] = count + 1;
        }
        count++;
        if (returned && returned[0] != RETURNED_MARK) {
            kprintf("[fakegpu] the page given back has a new owner\n");
            returned = NULL;
        }
    }
}

static bool ready(void) { return true; }
static int open(struct gpu_file *f, void **priv) { *priv = NULL; return 0; }
static void close(void *priv) {}
static long get_cap(void *priv, uint64_t capability, uint64_t *value) { *value = 1; return 0; }

static void bo_free(struct gpu_bo *bo)
{
    /* the device never lets go of a page, so there is nothing to give back: this must not be reached in the test */
    kprintf("[fakegpu] a buffer is freed\n");
}

static volatile uintptr_t nowhere = 0x10;   /* volatile: the compiler must not know it */
static bool fault_in_page;
static void fault(void)
{
    kprintf("[fakegpu] this driver faults\n");
    *(volatile int *)nowhere = 1;
}

static void *bo_page(struct gpu_bo *bo, uint64_t off, enum gpu_cache *cache)
{
    if (fault_in_page && off) fault();      /* the first page is mapped already */
    *cache = GPU_CACHE_WB;
    return ((struct fake_bo *)bo)->page[off / PAGE_SIZE];
}

static long new_bo(struct gpu_file *f, struct fakegpu_new *a)
{
    if (!a->pages || a->pages > PAGES_MAX - used) return -C3_EINVAL;
    struct fake_bo *b = kmalloc_owner(sizeof(*b) + a->pages * sizeof(b->page[0]), OWNER_KERNEL);
    if (!b) return -C3_ENOMEM;
    memset(b, 0, sizeof(*b));
    for (uint32_t i = 0; i < a->pages; i++)
        if (!(b->page[i] = gpu_page_alloc())) return -C3_ENOMEM;       /* a test: what it got so far is lost */
    b->bo.size = b->bo.map_size = (uint64_t)a->pages * PAGE_SIZE;
    for (uint32_t i = 0; i < a->pages; i++) seen[used + i] = (uint64_t *)((uint8_t *)b->page[i] + FAKEGPU_DMA_AT);
    __atomic_store_n(&used, used + a->pages, __ATOMIC_RELEASE);
    int handle = gpu_bo_add(f, &b->bo);
    if (handle < 0) return handle;
    a->handle = (uint32_t)handle;
    a->offset = (uint64_t)handle << 32;
    return 0;
}

static long submit(struct gpu_file *f, struct fakegpu_submit *a)
{
    struct gpu_fence *fence = gpu_fence_new(f);
    if (!fence) return -C3_EIO;
    uint32_t flags = GPU_HOLD_WRITE;
    long r = a->syncobj ? gpu_fence_signals(fence, a->syncobj, 0) : 0;
    if (!r) r = gpu_fence_hold(fence, &a->handle, &flags, 1);
    gpu_fence_publish(fence, !r);
    if (r) gpu_fence_signal(fence, false);  /* else nobody ever signals it */
    return r;
}

static void give_one_back(void)
{
    void *page = gpu_page_alloc();
    if (!page) return;
    uint64_t *mark = (uint64_t *)((uint8_t *)page + FAKEGPU_DMA_AT);
    *mark = RETURNED_MARK;
    gpu_page_free(page);
    returned = mark;
}

static long ioctl(struct gpu_file *f, void *priv, unsigned nr, void *arg, struct proc *p)
{
    long r = 0;
    rmutex_lock(&lock);
    if (gpu_driver_is_lost()) r = -C3_EIO;
    else if (nr == 0x40) r = new_bo(f, arg);
    else if (nr == 0x41) r = submit(f, arg);
    else if (nr == 0x42) {
        give_one_back();
        task_sleep(1000);                   /* others wait for the lock meanwhile */
        fault();
    } else if (nr == 0x44) {
        give_one_back();
        fault_in_page = true;
    } else if (nr != 0x43) r = -C3_ENOTTY;
    rmutex_unlock(&lock);
    return r;
}

static const struct gpu_driver driver = {
    .name = "fakegpu", .features = GPU_FEATURE_SYNCOBJ, .ready = ready, .open = open, .close = close,
    .get_cap = get_cap, .ioctl = ioctl, .bo_free = bo_free, .bo_page = bo_page,
};

static bool start(void)
{
    return task_create("fakegpu", device, NULL, 8192, 3, NULL) >= 0 && gpu_register(&driver);
}
static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x11e8) };     /* QEMU's "edu" */
DRIVER(fakegpu, DRIVER_GPU, 50, start, devices);
