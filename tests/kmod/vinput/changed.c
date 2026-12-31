/* Works, and says that it is another one */
#include "../variant.h"
static bool start(void) { kprintf("[vinput] this is the changed driver\n"); return real_start(); }
DRIVER(vinput, DRIVER_INPUT, 10, start, devices);
