/* USB HID boot keyboard and mouse. Reports become input events in drivers/hidinput.c. They are used in boot
 * protocol, except a mouse that moves in more than 8 bits (usb_hid_mouse.h): that one is in report protocol.
 * The ring keeps room for releases; this driver's part is to send one for every key still down when a
 * device goes away or stops answering.
 * Apple's built-in keyboard and trackpad (usb_hid_apple.h) are taken further: the keyboard in report protocol for
 * its Fn key, the trackpad in its multitouch mode. If that fails they stay boot keyboard and mouse. */
#include "kernel.h"
#include "driver.h"
#include "hidinput.h"
#include "usb.h"
#include "usb_hid_mouse.h"
#include "usb_hid_apple.h"

#define MAX_HID 8

struct hid {
    struct usb_dev *dev;
    uint8_t  ep, kind;          /* kind: 1 keyboard, 2 mouse (as in struct vinput_event) */
    uint8_t  failures;
    uint16_t len;
    bool     failed;
    bool     given_up;          /* too many failures: not listened to until it is plugged in again */
    uint8_t *buf;
    uint8_t  last[8];           /* keyboard: the previous report (boot layout); mouse: [0] = buttons */
    struct usb_hid_mouse pointer;       /* map.n not 0: a mouse in report protocol */
    struct apple_kbd_layout layout;     /* nkeys not 0: an Apple keyboard in report protocol */
    struct apple_fn fn;
    bool     wellspring;        /* an Apple trackpad in multitouch mode */
    struct bcm5974_pad pad;
    struct trackpad_touch touch;        /* what was sent last */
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

/* What is attached and listened to (hidinput.h): by is 1 or -1 */
static void present(const struct hid *h, int by)
{
    if (h->kind == 1) hidinput_keyboards_change(by);
    if (h->layout.nkeys) hidinput_apple_keyboards_change(by);
    if (h->wellspring) hidinput_trackpads_change(by);
}

static uint16_t fn_map(void *arg, uint8_t usage, uint16_t key, bool down) { return apple_fn_key(arg, usage, key, down); }

static void keyboard(struct hid *h, const uint8_t *r)
{
    if (h->layout.nkeys) hidinput_keyboard_map(h->last, r, fn_map, &h->fn);
    else hidinput_keyboard(h->last, r);
}

static void apple_keyboard(struct hid *h, uint32_t n)
{
    uint8_t boot[8];
    bool fn;
    if (!apple_kbd_report(&h->layout, h->buf, n, boot, &fn)) return;
    h->fn.fn = fn;
    h->fn.fkeys = hidinput_fn_keys();
    keyboard(h, boot);
}

static void trackpad(struct hid *h, uint32_t n)
{
    struct bcm5974_finger f[BCM5974_PAD_FINGERS];
    struct trackpad_touch m;
    bool pressed;
    int fingers = bcm5974_fingers(h->buf, n, f, BCM5974_PAD_FINGERS, &pressed);
    if (fingers < 0) return;
    bcm5974_step(&h->pad, f, fingers, pressed, ticks, &m);
    hidinput_trackpad(&h->touch, &m);
}

static void mouse(struct hid *h, const uint8_t *r, uint32_t n)
{
    if (h->pointer.map.n) {
        struct bt_input in;
        if (usb_hid_mouse_report(&h->pointer, r, n, &in)) hidinput_mouse(&h->last[0], in.buttons, in.dx, in.dy, in.wheel);
        return;
    }
    hidinput_mouse(&h->last[0], r[0], (int8_t)r[1], (int8_t)r[2], n >= 4 ? (int8_t)r[3] : 0);
}

static void report(struct usb_dev *d, void *arg, int status, uint32_t bytes)
{
    struct hid *h = arg;
    if (status != USB_OK) { h->failed = true; return; }        /* restarted by usb_hid_service() */
    h->failures = 0;
    last_report = ticks;
    if (h->layout.nkeys) apple_keyboard(h, bytes);
    else if (h->wellspring) trackpad(h, bytes);
    else if (h->kind == 1 && bytes >= 8) keyboard(h, h->buf);
    else if (h->kind == 2 && (bytes >= 3 || h->pointer.map.n)) mouse(h, h->buf, bytes);
    if (usb_intr_start(d, h->ep, h->buf, h->len, report, h) != USB_OK) h->failed = true;
}

static const struct driver_device devices[] = {
    DEVICE_USB_CLASS(3, 1, 1), DEVICE_USB_CLASS(3, 1, 2),      /* boot keyboard, boot mouse */
    DEVICE_USB_PRODUCT(APPLE_VENDOR, 0x0272), DEVICE_USB_PRODUCT(APPLE_VENDOR, 0x0273), DEVICE_USB_PRODUCT(APPLE_VENDOR, 0x0274),
};

static bool usb_hid_match(const struct usb_iface *i)
{
    const struct driver_device have = { .bus = DEVICE_BUS_USB, .class = i->class, .subclass = i->subclass, .protocol = i->protocol };
    if (i->bt_proxy) return false;
    if (i->class == 3 && apple_wellspring9(i->vendor, i->product)) return true;    /* every HID interface of it */
    return device_matches(&devices[0], &have) || device_matches(&devices[1], &have);
}

/* Puts a mouse that needs it into report protocol. False: it stays a boot mouse. */
static bool mouse_report_protocol(struct usb_dev *d, const struct usb_iface *i, struct usb_hid_mouse *m)
{
    enum { DESC = 512 };
    uint8_t *b = usb_buf_alloc(DESC);
    if (!b) return false;
    int n = usb_control(d, 0x81, 0x06, 0x2200, i->num, b, DESC);       /* GET_DESCRIPTOR: report */
    bool yes = n > 0 && usb_hid_mouse_map(m, b, (size_t)n)
            && usb_control(d, 0x21, 0x0b, 1, i->num, NULL, 0) >= 0;    /* SET_PROTOCOL: report */
    if (!yes) memset(m, 0, sizeof(*m));
    usb_buf_release(d, b);
    return yes;
}

/* bcm5974_wellspring_mode(): the trackpad sends finger reports instead of boot mouse reports. NULL if it did. */
static const char *wellspring_on(struct usb_dev *d)
{
    uint8_t *b = usb_buf_alloc(BCM5974_MODE_LEN);
    if (!b) return "no memory";
    const char *why = NULL;
    int n = usb_control(d, 0xa1, 0x01, BCM5974_MODE_VALUE, BCM5974_MODE_INDEX, b, BCM5974_MODE_LEN);     /* GET_REPORT */
    if (n < BCM5974_MODE_LEN) why = "the mode could not be read";
    else {
        b[BCM5974_MODE_BYTE] = BCM5974_MODE_ON;
        if (usb_control(d, 0x21, 0x09, BCM5974_MODE_VALUE, BCM5974_MODE_INDEX, b, BCM5974_MODE_LEN) < 0) why = "the mode could not be set";  /* SET_REPORT */
    }
    usb_buf_release(d, b);
    return why;
}

/* The keyboard's report descriptor and report protocol. NULL if it is in report protocol now. */
static const char *apple_report_protocol(struct usb_dev *d, const struct usb_iface *i, struct apple_kbd_layout *l)
{
    enum { DESC = 512 };
    uint8_t *b = usb_buf_alloc(DESC);
    if (!b) return "no memory";
    const char *why = NULL;
    int n = usb_control(d, 0x81, 0x06, 0x2200, i->num, b, DESC);       /* GET_DESCRIPTOR: report */
    if (n <= 0) why = "no report descriptor";
    else if (!apple_kbd_layout(b, (unsigned)n, l)) why = "no keys in the report descriptor";
    else if (usb_control(d, 0x21, 0x0b, 1, i->num, NULL, 0) < 0) why = "SET_PROTOCOL refused";      /* report protocol */
    usb_buf_release(d, b);
    if (why) memset(l, 0, sizeof(*l));
    return why;
}

static void *usb_hid_attach(struct usb_dev *d, const struct usb_iface *i)
{
    const struct usb_ep_info *in = NULL, *pad = NULL;
    int slot = -1;
    bool apple = apple_wellspring9(i->vendor, i->product);
    for (unsigned k = 0; k < i->nep; k++) {
        if (i->ep[k].type == USB_EP_INTR && (i->ep[k].addr & 0x80) && !in) in = &i->ep[k];
        if (apple && i->ep[k].type == USB_EP_INTR && i->ep[k].addr == BCM5974_EP) pad = &i->ep[k];
    }
    if (apple && !pad && i->protocol != 1 && i->protocol != 2) {
        kprintf("[usb] port %s: Apple interface %u (protocol %u) not used\n", d->path, i->num, i->protocol);
        return NULL;
    }
    for (int k = 0; k < MAX_HID; k++) if (!hids[k] && slot < 0) slot = k;
    struct hid *h = in && slot >= 0 ? kmalloc_owner(sizeof(*h), OWNER_KERNEL) : NULL;
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    h->dev = d;
    h->ep = in->addr;
    h->kind = pad ? 2 : i->protocol;
    h->len = (uint16_t)(in->mps < 8 ? in->mps : 8);
    if (pad) {
        const char *why = wellspring_on(d);
        if (!why) {
            h->wellspring = true;
            h->ep = pad->addr;
            h->len = BCM5974_REPORT;
            kprintf("[bcm5974] wellspring mode on, %d fingers max\n", BCM5974_FINGERS);
        } else if (i->protocol == 2) kprintf("[bcm5974] %s: boot mouse\n", why);
        else { kprintf("[bcm5974] %s: trackpad not used\n", why); kfree(h); return NULL; }
    } else if (apple && h->kind == 1) {
        const char *why = apple_report_protocol(d, i, &h->layout);
        if (!why) {
            h->len = (uint16_t)(in->mps < 64 ? in->mps : 64);
            if (h->len < h->layout.bytes) h->len = h->layout.bytes;
            if (h->layout.fn_size) kprintf("[apple-kbd] report protocol, Fn at bit %u, report %u of %u bytes\n", h->layout.fn_bit, h->layout.id, h->layout.bytes);
            else kprintf("[apple-kbd] report protocol, no Fn key, report %u of %u bytes\n", h->layout.id, h->layout.bytes);
        } else kprintf("[apple-kbd] %s: boot protocol\n", why);
    } else if (h->kind == 2 && mouse_report_protocol(d, i, &h->pointer)) {
        h->len = (uint16_t)(in->mps < USB_HID_REPORT_MAX ? in->mps : USB_HID_REPORT_MAX);
        if (h->len < h->pointer.bytes) h->len = h->pointer.bytes;
    }
    h->buf = usb_buf_alloc(h->len < 8 ? 8 : h->len);
    if (!h->buf) { kfree(h); return NULL; }
    if (!h->wellspring && !h->layout.nkeys && !h->pointer.map.n) usb_control(d, 0x21, 0x0b, 0, i->num, NULL, 0);   /* SET_PROTOCOL: boot */
    if (h->kind == 1) usb_control(d, 0x21, 0x0a, 0, i->num, NULL, 0);   /* SET_IDLE: report only changes (may be refused) */
    if (usb_intr_start(d, h->ep, h->buf, h->len, report, h) != USB_OK) { usb_buf_release(d, h->buf); kfree(h); return NULL; }
    hids[slot] = h;
    last_report = ticks;
    present(h, 1);
    kprintf("[usb] port %s: %s%s\n", d->path, h->kind == 1 ? "keyboard" : "mouse", h->pointer.map.n ? " (report protocol)" : "");
    return h;
}

/* The device no longer reports: no key or button may stay down (the layer above would repeat it forever) */
static void release_all(struct hid *h)
{
    static const uint8_t none[8];
    if (h->kind == 1) keyboard(h, none);
    else if (h->wellspring) hidinput_trackpad(&h->touch, &(struct trackpad_touch){ 0 });
    else hidinput_mouse(&h->last[0], 0, 0, 0, 0);
}

static void usb_hid_detach(void *priv)
{
    struct hid *h = priv;
    for (int k = 0; k < MAX_HID; k++) if (hids[k] == h) hids[k] = NULL;
    release_all(h);
    if (!h->given_up) present(h, -1);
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
            present(h, -1);
            continue;
        }
        usb_clear_halt(h->dev, h->ep);
        if (usb_intr_start(h->dev, h->ep, h->buf, h->len, report, h) != USB_OK) h->failed = true;
    }
}

static const struct usb_class class = { "usb_hid", usb_hid_match, usb_hid_attach, usb_hid_detach, usb_hid_service, usb_hid_listening };

static bool usb_hid_start(void) { return usb_class_add(&class); }
DRIVER(usb_hid, DRIVER_USB, 10, usb_hid_start, devices);
