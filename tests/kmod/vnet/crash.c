/* Faults while it starts, in a task */
#include "../variant.h"
static bool start(void)
{
    volatile uintptr_t nowhere = real_start ? 0x10 : 0x20;     /* volatile: the compiler must not know it */
    kprintf("[vnet] this driver faults\n");
    *(volatile int *)nowhere = 1;
    return false;
}
DRIVER(vnet, DRIVER_NET, 10, start, devices);
