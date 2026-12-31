/* Does not start its device */
#include "../variant.h"
static bool start(void) { kprintf("[vsnd] this driver does not start\n"); return real_start == NULL; }
DRIVER(vsnd, DRIVER_SOUND, 10, start, devices);
