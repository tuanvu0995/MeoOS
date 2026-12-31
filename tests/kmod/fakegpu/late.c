/* A GPU driver without a GPU whose screen takes seconds to open, for the test of the start order
 * (tools/gpudesktop-order-test.py). Nothing it is given to show appears anywhere. */
#include "display.h"
#include "driver.h"
#include "gpu.h"
#include "kernel.h"
#include "c3os_syscall.h"

enum { OPEN_MS = 5000 };

static bool ready(void) { return true; }
static int open(struct gpu_file *f, void **priv) { *priv = NULL; return 0; }
static void close(void *priv) {}
static long get_cap(void *priv, uint64_t capability, uint64_t *value) { *value = 1; return 0; }
static long ioctl(struct gpu_file *f, void *priv, unsigned nr, void *arg, struct proc *p) { return -C3_ENOTTY; }
static void bo_free(struct gpu_bo *bo) {}
static void *bo_page(struct gpu_bo *bo, uint64_t off, enum gpu_cache *cache) { return NULL; }
static const struct gpu_driver driver = {
    .name = "fakegpu", .features = GPU_FEATURE_SYNCOBJ, .ready = ready, .open = open, .close = close,
    .get_cap = get_cap, .ioctl = ioctl, .bo_free = bo_free, .bo_page = bo_page,
};

static void present(const void *src, int src_pitch, const struct display_rect *rects, int n) {}
static struct display screen = {
    .name = "fakegpu", .mode = { .width = 800, .height = 600, .pitch = 3200, .format = DISPLAY_XRGB8888 },
    .present = present,
};
static const struct display *screen_open(void)
{
    kprintf("[fakegpu] the screen is being opened\n");
    task_sleep(OPEN_MS);
    kprintf("[fakegpu] the screen is open\n");
    return &screen;
}
static bool flips(bool set, bool on, uint32_t *frames, uint32_t *lost)
{
    if (frames) *frames = 0;
    if (lost) *lost = 0;
    return true;
}
static const struct display_native native = { .open = screen_open, .flips = flips };

static bool start(void) { return gpu_register(&driver) && display_native_register(&native); }
static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x11e8) };     /* QEMU's "edu" */
DRIVER(fakegpu, DRIVER_GPU, 50, start, devices);
