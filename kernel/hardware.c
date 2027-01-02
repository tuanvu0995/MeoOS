/* The devices of this machine and who drives them: for choosing the driver modules, and /proc/hardware
 * (docs/drivers/gpu-driver-module.md). No serial numbers and no text from a device: the list is for finding a driver. */
#include "kernel.h"
#include "driver.h"
#include "kmod.h"
#include "pci.h"
#include "usb/usb.h"
#include "virtio.h"

static struct driver_device of_pci(const struct pci_dev *p)
{
    unsigned id = virtio_pci_id(p);
    if (id) return (struct driver_device){ .bus = DEVICE_BUS_VIRTIO, .device = (uint16_t)id };
    return (struct driver_device){ .bus = DEVICE_BUS_PCI, .vendor = p->vendor, .device = p->device, .class = p->class,
                                   .subclass = p->subclass, .protocol = p->prog_if };
}

/* Not USB: those devices come and go */
unsigned hardware_devices(struct driver_device *have, unsigned max)
{
    unsigned n = 0, id;
    for (unsigned i = 0; i < pci_count() && n < max; i++) have[n++] = of_pci(pci_get(i));
    for (unsigned slot = 0; n < max && virtio_slot_id(slot, &id); slot++)
        if (id) have[n++] = (struct driver_device){ .bus = DEVICE_BUS_VIRTIO, .device = (uint16_t)id };
    return n;
}

static int line(char *b, int max, const char *where, const struct driver_device *d, bool used)
{
    static const char *const bus[DEVICE_BUSES] = { "?", "pci", "usb", "virtio" };
    const char *state = "none", *name = driver_of(d, &state);
    if (!name && used) { name = "kernel"; state = "started"; }
    return ksnprintf(b, (size_t)max, "%s %s %04x:%04x %02x.%02x.%02x %s %s\n", bus[d->bus], where, d->vendor, d->device,
                     d->class, d->subclass, d->protocol, name ? name : "-", state);
}

int hardware_proc(char *b, int max)
{
    int n = 0;
    unsigned id;
    char where[16];
    if (max > 0) b[0] = 0;
    for (unsigned i = 0; i < pci_count() && n < max; i++) {
        const struct pci_dev *p = pci_get(i);
        struct driver_device d = of_pci(p);
        ksnprintf(where, sizeof(where), "%02x:%02x.%u", p->bus, PCI_DEV(p), PCI_FN(p));
        n += line(b + n, max - n, where, &d, pci_in_use(p));
    }
    for (unsigned slot = 0; n < max && virtio_slot_id(slot, &id); slot++) {
        if (!id) continue;
        struct driver_device d = { .bus = DEVICE_BUS_VIRTIO, .device = (uint16_t)id };
        ksnprintf(where, sizeof(where), "slot%u", slot);
        n += line(b + n, max - n, where, &d, false);
    }
    if (n < max) n += usb_hardware(b + n, max - n);
    return n;
}
