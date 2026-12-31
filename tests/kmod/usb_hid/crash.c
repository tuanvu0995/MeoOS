/* Starts, and faults when it gets a device: in the usb task, inside a kernel function it calls */
#include "../variant.h"
static void *bad_attach(struct usb_dev *d, const struct usb_iface *i)
{
    (void)d;
    volatile uintptr_t nowhere = 0x10;      /* volatile: the compiler must not know it */
    kprintf("[usb_hid] this driver faults\n");
    memset((void *)nowhere, 0, i->num + 64u);
    return NULL;
}
static struct usb_class bad;
static bool start(void)
{
    bad = class;
    bad.attach = bad_attach;
    return real_start && usb_class_add(&bad);
}
DRIVER(usb_hid, DRIVER_USB, 10, start, devices);
