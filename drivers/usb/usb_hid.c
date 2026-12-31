/* USB HID boot-protocol keyboard and mouse. Reports become input events in drivers/hidinput.c.
 * The ring keeps room for releases; this driver's part is to send one for every key still down when a
 * device goes away or stops answering. */
#include "kernel.h"
#include "driver.h"
#include "hidinput.h"
#include "usb.h"

#define MAX_HID 8

struct hid {
    struct usb_dev *dev;
    uint8_t  ep, kind;          /* kind: 1 keyboard, 2 mouse (as in struct vinput_event) */
    uint8_t  len, failures;
    bool     failed;
    bool     given_up;          /* too many failures: not listened to until it is plugged in again */
    uint8_t *buf;
    uint8_t  last[8];           /* keyboard: the previous report; mouse: [0] = buttons */
};

static struct hid *hids[MAX_HID];

static uint32_t last_report;    /* ticks: the latest report of any of them, or the latest one attached */

/* True if a keyboard or mouse is listened to; *last: ticks of the latest report or attach */
static bool usb_hid_listening(uint32_t *last)
{
    *last = last_report;
    for (int k = 0; k < MAX_HID; k++)
        if (hids[k] && !hids[k]->given_up) return true;
    return false;
}

static void keyboard(struct hid *h, const uint8_t *r) { hidinput_keyboard(h->last, r); }

static void mouse(struct hid *h, const uint8_t *r, uint32_t n)
{
    hidinput_mouse(&h->last[0], r[0], (int8_t)r[1], (int8_t)r[2], n >= 4 ? (int8_t)r[3] : 0);
}

static void report(struct usb_dev *d, void *arg, int status, uint32_t bytes)
{
    struct hid *h = arg;
    if (status != USB_OK) { h->failed = true; return; }        /* restarted by usb_hid_service() */
    h->failures = 0;
    last_report = ticks;
    if (h->kind == 1 && bytes >= 8) keyboard(h, h->buf);
    else if (h->kind == 2 && bytes >= 3) mouse(h, h->buf, bytes);
    if (usb_intr_start(d, h->ep, h->buf, h->len, report, h) != USB_OK) h->failed = true;
}

static const struct driver_device devices[] = { DEVICE_USB_CLASS(3, 1, 1), DEVICE_USB_CLASS(3, 1, 2) };    /* boot keyboard, boot mouse */

static bool usb_hid_match(const struct usb_iface *i)
{
    const struct driver_device have = { .bus = DEVICE_BUS_USB, .class = i->class, .subclass = i->subclass, .protocol = i->protocol };
    return device_matches(&devices[0], &have) || device_matches(&devices[1], &have);
}

static void *usb_hid_attach(struct usb_dev *d, const struct usb_iface *i)
{
    const struct usb_ep_info *in = NULL;
    int slot = -1;
    for (unsigned k = 0; k < i->nep; k++)
        if (i->ep[k].type == USB_EP_INTR && (i->ep[k].addr & 0x80) && !in) in = &i->ep[k];
    for (int k = 0; k < MAX_HID; k++) if (!hids[k] && slot < 0) slot = k;
    struct hid *h = in && slot >= 0 ? kmalloc_owner(sizeof(*h), OWNER_KERNEL) : NULL;
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    h->dev = d;
    h->ep = in->addr;
    h->kind = i->protocol;
    h->len = (uint8_t)(in->mps < 8 ? in->mps : 8);
    h->buf = usb_buf_alloc(8);
    if (!h->buf) { kfree(h); return NULL; }
    usb_control(d, 0x21, 0x0b, 0, i->num, NULL, 0);             /* SET_PROTOCOL: boot */
    if (h->kind == 1) usb_control(d, 0x21, 0x0a, 0, i->num, NULL, 0);   /* SET_IDLE: report only changes (may be refused) */
    if (usb_intr_start(d, h->ep, h->buf, h->len, report, h) != USB_OK) { usb_buf_release(d, h->buf); kfree(h); return NULL; }
    hids[slot] = h;
    last_report = ticks;
    if (h->kind == 1) hidinput_keyboards_change(1);
    kprintf("[usb] port %s: %s\n", d->path, h->kind == 1 ? "keyboard" : "mouse");
    return h;
}

/* The device no longer reports: no key or button may stay down (the layer above would repeat it forever) */
static void release_all(struct hid *h)
{
    static const uint8_t none[8];
    if (h->kind == 1) keyboard(h, none);
    else mouse(h, none, 3);
}

static void usb_hid_detach(void *priv)
{
    struct hid *h = priv;
    for (int k = 0; k < MAX_HID; k++) if (hids[k] == h) hids[k] = NULL;
    release_all(h);
    if (h->kind == 1 && !h->given_up) hidinput_keyboards_change(-1);
    usb_buf_release(h->dev, h->buf);
    kfree(h);
}

/* usb task: an interrupt endpoint that reported an error is cleared and listened to again, a few times */
static void usb_hid_service(void)
{
    for (int k = 0; k < MAX_HID; k++) {
        struct hid *h = hids[k];
        if (!h || !h->failed || h->dev->gone) continue;
        h->failed = false;
        if (++h->failures > 5) {                /* given up: silent until it is plugged in again */
            kprintf("[usb] port %s: %s stopped answering\n", h->dev->path, h->kind == 1 ? "keyboard" : "mouse");
            release_all(h);
            h->given_up = true;
            if (h->kind == 1) hidinput_keyboards_change(-1);
            continue;
        }
        usb_clear_halt(h->dev, h->ep);
        if (usb_intr_start(h->dev, h->ep, h->buf, h->len, report, h) != USB_OK) h->failed = true;
    }
}

static const struct usb_class class = { "usb_hid", usb_hid_match, usb_hid_attach, usb_hid_detach, usb_hid_service, usb_hid_listening };

static bool usb_hid_start(void) { return usb_class_add(&class); }
DRIVER(usb_hid, DRIVER_USB, 10, usb_hid_start, devices);
