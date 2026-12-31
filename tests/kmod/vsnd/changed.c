/* Works, and says that it is another one */
#include "../variant.h"
static bool start(void) { kprintf("[vsnd] this is the changed driver\n"); return real_start(); }
DRIVER(vsnd, DRIVER_SOUND, 10, start, devices);
