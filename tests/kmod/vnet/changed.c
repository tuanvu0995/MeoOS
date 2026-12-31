/* Works, and says that it is another one */
#include "../variant.h"
static bool start(void) { kprintf("[vnet] this is the changed driver\n"); return real_start(); }
DRIVER(vnet, DRIVER_NET, 10, start, devices);
