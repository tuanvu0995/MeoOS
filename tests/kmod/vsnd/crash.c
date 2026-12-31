/* Faults while it starts, in a task */
#include "../variant.h"
static bool start(void)
{
    volatile uintptr_t nowhere = real_start ? 0x10 : 0x20;     /* volatile: the compiler must not know it */
    kprintf("[vsnd] this driver faults\n");
    *(volatile int *)nowhere = 1;
    return false;
}
DRIVER(vsnd, DRIVER_SOUND, 10, start, devices);
