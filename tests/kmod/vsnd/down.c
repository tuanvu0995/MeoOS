/* Brings the system down: it faults as if in an interrupt handler, which the kernel does not survive */
#include "../variant.h"
static bool start(void)
{
    volatile uintptr_t nowhere = real_start ? 0x10 : 0x20;
    kprintf("[vsnd] this driver brings the system down\n");
    arch_irq_save();
    this_cpu()->in_irq++;
    *(volatile int *)nowhere = 1;
    return false;
}
DRIVER(vsnd, DRIVER_SOUND, 10, start, devices);
