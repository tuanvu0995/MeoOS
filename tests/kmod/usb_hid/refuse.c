/* Starts, and takes no device */
#include "../variant.h"
static void *bad_attach(struct usb_dev *d, const struct usb_iface *i)
{
    (void)d;
    (void)i;
    kprintf("[usb_hid] this driver takes no device\n");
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
