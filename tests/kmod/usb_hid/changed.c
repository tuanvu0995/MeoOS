/* Works, and says that it is another one */
#include "../variant.h"
static bool start(void) { kprintf("[usb_hid] this is the changed driver\n"); return real_start(); }
DRIVER(usb_hid, DRIVER_USB, 10, start, devices);
