/* The Intel GPU driver as the system starts it (include/driver.h): one driver of up to three parts, which the build
 * chooses. With MODULES=1 all of it is the module intel_gpu (docs/drivers/gpu-driver-module.md). What may touch which chip is
 * decided in the parts, not here and not by the list of devices. */
#include "kernel.h"
#include "driver.h"
#include "gpu.h"
#include "pci.h"
#include "shell.h"
#include "igd.h"
#include "intel_gpu.h"

#ifdef C3_MODULE
extern const struct cmd kmod_apps_start[], kmod_apps_end[];     /* tools/kmod.ld */
#endif

static bool start(void)
{
#if defined(IGD_DUMP) && IGD_DUMP
    /* The dump looks at any graphics device; it declines the screen and starts nothing here */
    static const struct display_native dump = { .open = intel_igd_open };
    display_native_register(&dump);
    return false;                                               /* it drives no GPU: virtio-gpu may still start */
#else
    bool any = false;
    const struct pci_dev *d = pci_at(0, 2, 0);
    if (!d || d->class != 0x03 || !igd_match(d->vendor, d->device)) return false;
#ifdef CONFIG_IGD_RENDER
    any |= intel_render_init();
#endif
#ifdef CONFIG_IGD
    any |= display_native_register(&intel_igd_display);         /* it starts when the display server asks */
#endif
#if defined(CONFIG_IGD_AUDIO) && defined(CONFIG_AUDIO)
    any |= igd_audio_register(&intel_audio_ops);
#endif
#ifdef C3_MODULE
    if (any && &kmod_apps_start[0] != &kmod_apps_end[0] && !commands_register(kmod_apps_start, kmod_apps_end))
        kprintf("[intel_gpu] no room for its commands\n");
#endif
    return any;
#endif
}

static const struct driver_device devices[] = {
#define ID(device) DEVICE_PCI(IGD_PCI_VENDOR, device),
    IGD_DEVICE_IDS(ID)
#undef ID
};
DRIVER(intel_gpu, DRIVER_GPU, 50, start, devices);
