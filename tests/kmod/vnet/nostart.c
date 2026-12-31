/* Does not start its device */
#include "../variant.h"
static bool start(void) { kprintf("[vnet] this driver does not start\n"); return real_start == NULL; }
DRIVER(vnet, DRIVER_NET, 10, start, devices);
