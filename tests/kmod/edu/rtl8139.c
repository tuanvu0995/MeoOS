/* A stand-in driver for a network card the system image has none for: QEMU's RTL8139. It only shows that a driver
 * from the MeoOS repository was loaded for its device (tools/missing-driver-test.py); it moves no packets. */
#include "driver.h"
#include "kernel.h"
#include "pci.h"

enum { VENDOR = 0x10ec, DEVICE = 0x8139 };
static const struct driver_device devices[] = { DEVICE_PCI(VENDOR, DEVICE) };

static bool start(void)
{
    static const struct pci_match card = { VENDOR, DEVICE, PCI_ANY, PCI_ANY, PCI_ANY };
    if (!pci_find(&card, 0)) return false;
    kprintf("[rtl8139] this driver has the device\n");
    return true;
}
DRIVER(rtl8139, DRIVER_NET, 50, start, devices);
