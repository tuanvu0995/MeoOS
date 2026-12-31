/* The same device as works.c; it faults while it starts, in a task */
#include "driver.h"
#include "kernel.h"

static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x11e8) };
static bool start(void)
{
    volatile uintptr_t nowhere = 0x10;                          /* volatile: the compiler must not know it */
    kprintf("[edu] this driver faults\n");
    *(volatile int *)nowhere = 1;
    return false;
}
DRIVER(edu, DRIVER_NET, 50, start, devices);
