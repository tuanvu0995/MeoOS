/* A GPU driver without a GPU whose screen opens at once and counts page flips, for the test of the graphics package
 * on Software's Drivers tab (tools/graphics-package-test.py): the service gpudesktop gets as far as starting the
 * composer of the package. Nothing it is given to show appears anywhere. */
#include "display.h"
#include "driver.h"
#include "gpu.h"
#include "kernel.h"
#include "c3os_syscall.h"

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
static const struct display *screen_open(void) { return &screen; }
static bool flips(bool set, bool on, uint32_t *frames, uint32_t *lost)
{
    if (frames) *frames = (uint32_t)(millis() * 60 / 1000);         /* as a screen of 60 Hz */
    if (lost) *lost = 0;
    return true;
}
static const struct display_native native = { .open = screen_open, .flips = flips };

static bool start(void) { return gpu_register(&driver) && display_native_register(&native); }
static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x11e8) };     /* QEMU's "edu" */
DRIVER(fakegpu, DRIVER_GPU, 50, start, devices);
