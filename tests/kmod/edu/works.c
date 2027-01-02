/* A driver for a device the system image has none for: QEMU's "edu" (docs/drivers/driver-modules.md, "Additional drivers").
 * It stands alone, so its name is unknown to the kernel it is loaded into. */
#include "arch.h"
#include "driver.h"
#include "kernel.h"
#include "pci.h"

enum { VENDOR = 0x1234, DEVICE = 0x11e8, REG_ECHO = 0x04 };      /* REG_ECHO gives back the complement of what is written */
static const struct driver_device devices[] = { DEVICE_PCI(VENDOR, DEVICE) };

static bool start(void)
{
    static const struct pci_match edu = { VENDOR, DEVICE, PCI_ANY, PCI_ANY, PCI_ANY };
    const struct pci_dev *d = pci_find(&edu, 0);
    if (!d) return false;
    pci_enable_memory(d);
    uint64_t regs = (uint64_t)(uintptr_t)pci_map_bar(d, 0, IO_UNCACHED, NULL);
    if (!regs) return false;
    mmio_write32(regs + REG_ECHO, 0x12345678);
    bool answers = mmio_read32(regs + REG_ECHO) == ~0x12345678u;
    kprintf("[edu] the device %s\n", answers ? "answers" : "does not answer");
    return answers;
}
DRIVER(edu, DRIVER_NET, 50, start, devices);
