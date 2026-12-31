/* A second driver for the device of works.c: with both installed only one is loaded (kernel/driver_match.c) */
#include "driver.h"
#include "kernel.h"

static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x11e8) };

static bool start(void)
{
    kprintf("[second] this driver has the device\n");
    return true;
}
DRIVER(second, DRIVER_NET, 50, start, devices);
