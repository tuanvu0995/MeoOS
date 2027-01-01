/* The Intel Gen8 (Broadwell) display driver as the system starts it (include/driver.h): the module intel_gen8,
 * built only with MODULES=1 and IGD=1 (soc/qemu-pc/soc.mk). It is the display core (igd.c, igd_c3os.c) with the
 * Gen8 table (igd_gen8.c) and none of the Gen12 code; the intel_gpu module is the same core with the Gen12 table.
 * modules_init() loads the one whose list holds the machine's GPU, so a machine carries one generation's code. */
#include "kernel.h"
#include "driver.h"
#include "gpu.h"
#include "pci.h"
#include "shell.h"
#include "igd.h"
#include "igd_gen8_regs.h"
#include "intel_gpu.h"

#if !defined(C3_MODULE) || !defined(CONFIG_IGD)
#error "intel_gen8 is a module of the display part (MODULES=1 IGD=1)"
#endif

extern const struct cmd kmod_apps_start[], kmod_apps_end[];     /* tools/kmod.ld */

static bool start(void)
{
    const struct pci_dev *d = pci_at(0, 2, 0);
    if (!d || d->class != 0x03 || !igd8_match(d->vendor, d->device)) return false;
    if (!display_native_register(&intel_igd_display)) return false;     /* it starts when the display server asks */
    if (&kmod_apps_start[0] != &kmod_apps_end[0] && !commands_register(kmod_apps_start, kmod_apps_end))
        kprintf("[intel_gen8] no room for its commands\n");
    return true;
}

static const struct driver_device devices[] = {
#define ID(device) DEVICE_PCI(IGD_PCI_VENDOR, device),
    IGD8_DEVICE_IDS(ID)
#undef ID
};
DRIVER(intel_gen8, DRIVER_GPU, 50, start, devices);
