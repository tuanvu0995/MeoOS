/* Works, and says that it is another one */
#include "../variant.h"
static bool start(void) { kprintf("[e1000e] this is the changed driver\n"); return real_start(); }
DRIVER(e1000e, DRIVER_NET, 20, start, devices);
