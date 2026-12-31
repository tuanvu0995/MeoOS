/* USB Bluetooth adapters (Bluetooth Core Specification, volume 4, part B): HCI commands go out as class requests
 * on the control endpoint, events come in on an interrupt endpoint, ACL data goes over two bulk endpoints.
 * The voice endpoints are not used. Received data is read one packet at a time and put together here: an event
 * or ACL packet ends where its own header says, not where a USB transfer ends. */
#include "kernel.h"
#include "driver.h"
#include "bluetooth.h"
#include "bt_bcm.h"
#include "usb.h"

#define EVT_MAX     (2 + 255)
#define ACL_MAX     (4 + 1021)          /* the largest ACL packet of a basic-rate controller */
#define CMD_MAX     (3 + 255)
#define MPS_MAX     1024                /* bulk, SuperSpeed */
#define FAILURES_MAX 5
#define APPLE_VENDOR_ID 0x05ac

struct pipe {                           /* one IN endpoint and the packet being collected from it */
    uint8_t  ep, type, failures;
    bool     failed;
    uint16_t mps, len;
    uint8_t *buf;                       /* one transfer of up to mps bytes */
    uint8_t *packet;
    uint16_t cap;
};

static struct {
    struct usb_dev *dev;                /* NULL: no adapter. Changed and used under the USB lock only. */
    uint8_t  ifnum, out_ep;
    bool     listening;                 /* from the first packet sent: until then the adapter is left alone */
    struct pipe evt, acl;
    uint8_t *out;                       /* for what is being sent */
} bt;

static uint8_t evt_packet[EVT_MAX], acl_packet[ACL_MAX];
static struct bt_bcm bcm;

static struct hci_transport transport;

/* The length of the whole packet, 0 while its header is not there yet */
static unsigned packet_len(const struct pipe *p)
{
    if (p->type == HCI_PKT_EVENT) return p->len >= 2 ? 2u + p->packet[1] : 0;
    return p->len >= 4 ? 4u + (p->packet[2] | p->packet[3] << 8) : 0;
}

static void received(struct usb_dev *d, void *arg, int status, uint32_t bytes);

static void listen(struct pipe *p)
{
    if (usb_intr_start(bt.dev, p->ep, p->buf, p->mps, received, p) != USB_OK) p->failed = true;
}

/* USB lock held, possibly inside another transfer: queue only */
static void received(struct usb_dev *d, void *arg, int status, uint32_t bytes)
{
    struct pipe *p = arg;
    (void)d;
    if (status != USB_OK) {                             /* restarted by usb_bt_service() */
        p->failed = true;
        p->len = 0;
        return;
    }
    p->failures = 0;
    if (bytes > p->mps || bytes > (uint32_t)(p->cap - p->len)) {    /* not what a controller sends: start over */
        p->len = 0;
    } else {
        memcpy(p->packet + p->len, p->buf, bytes);
        p->len += (uint16_t)bytes;
        unsigned want = packet_len(p);
        if (want > p->cap || (want && p->len > want)) p->len = 0;
        else if (want && p->len == want) {
            bluetooth_rx(&transport, p->type, p->packet, want);
            p->len = 0;
        }
    }
    listen(p);
}

static int send(struct hci_transport *t, uint8_t type, const uint8_t *data, size_t len)
{
    (void)t;
    int r = -1;
    usb_lock();
    if (bt.dev && len <= (type == HCI_PKT_COMMAND ? CMD_MAX : ACL_MAX)) {
        if (!bt.listening) {
            bt.listening = true;
            listen(&bt.evt);
            listen(&bt.acl);
        }
        memcpy(bt.out, data, len);
        if (type == HCI_PKT_COMMAND)
            r = usb_control(bt.dev, 0x20, 0, 0, bt.ifnum, bt.out, (uint16_t)len) < 0 ? -1 : 0;
        else if (type == HCI_PKT_ACL) {
            int n = usb_bulk(bt.dev, bt.out_ep, bt.out, (uint32_t)len, 1000);
            if (n == USB_STALL) usb_clear_halt(bt.dev, bt.out_ep);
            r = n == (int)len ? 0 : -1;
        }
    }
    usb_unlock();
    return r;
}

static const struct hci_transport_ops ops = { .send = send };

static const struct driver_device devices[] = {
    DEVICE_USB_CLASS(0xE0, 1, 1), DEVICE_USB_VENDOR_CLASS(BT_BCM_VENDOR_ID, 0xFF, 1, 1),
    DEVICE_USB_VENDOR_CLASS(APPLE_VENDOR_ID, 0xFF, 1, 1),
};

static bool usb_bt_match(const struct usb_iface *i)
{
    /* wireless controller, RF controller, Bluetooth. Broadcom, and Apple on cards with a Broadcom chip, also
     * use the vendor's class for it: usb_bt_attach() takes that one from these two vendors only. */
    return (i->class == 0xE0 || i->class == 0xFF) && i->subclass == 1 && i->protocol == 1;
}

static void free_buffers(struct usb_dev *d)
{
    usb_buf_release(d, bt.evt.buf);
    usb_buf_release(d, bt.acl.buf);
    usb_buf_release(d, bt.out);
    bt.evt.buf = bt.acl.buf = bt.out = NULL;
}

static void *usb_bt_attach(struct usb_dev *d, const struct usb_iface *i)
{
    const struct usb_ep_info *intr = NULL, *in = NULL, *out = NULL;
    if (bt.dev || (i->class == 0xFF && d->vendor != BT_BCM_VENDOR_ID && d->vendor != APPLE_VENDOR_ID)) return NULL;
    for (unsigned k = 0; k < i->nep; k++) {
        const struct usb_ep_info *e = &i->ep[k];
        if (e->type == USB_EP_INTR && (e->addr & 0x80)) intr = e;
        else if (e->type == USB_EP_BULK && (e->addr & 0x80)) in = e;
        else if (e->type == USB_EP_BULK) out = e;
    }
    /* the second interface of an adapter (voice) has only isochronous endpoints */
    if (!intr || !in || !out || !(intr->mps & 0x7ff) || !(in->mps & 0x7ff) || (in->mps & 0x7ff) > MPS_MAX) return NULL;
    bt.listening = false;
    bt.ifnum = i->num;
    bt.out_ep = out->addr;
    bt.evt = (struct pipe){ .ep = intr->addr, .type = HCI_PKT_EVENT, .mps = intr->mps & 0x7ff,
                            .packet = evt_packet, .cap = EVT_MAX };
    bt.acl = (struct pipe){ .ep = in->addr, .type = HCI_PKT_ACL, .mps = in->mps & 0x7ff,
                            .packet = acl_packet, .cap = ACL_MAX };
    bt.evt.buf = usb_buf_alloc(bt.evt.mps);
    bt.acl.buf = usb_buf_alloc(bt.acl.mps);
    bt.out = usb_buf_alloc(ACL_MAX);
    if (!bt.evt.buf || !bt.acl.buf || !bt.out) { free_buffers(d); return NULL; }
    bcm = (struct bt_bcm){ 0 };     /* the patch's state: lib/bt/bcm.c takes it only for the adapters it knows */
    transport = (struct hci_transport){ .ops = &ops, .name = "usb", .vendor = d->vendor, .product = d->product,
                                        .vendor_data = &bcm };
    bt.dev = d;
    if (!bluetooth_add(&transport)) {
        bt.dev = NULL;
        free_buffers(d);
        return NULL;
    }
    return &bt;
}

/* The slot is already disabled: the waiting transfers will never complete */
static void usb_bt_detach(void *priv)
{
    (void)priv;
    bluetooth_remove(&transport);
    free_buffers(bt.dev);
    bt.dev = NULL;
}

/* usb task: an endpoint that reported an error is cleared and listened to again, a few times */
static void usb_bt_service(void)
{
    struct pipe *pipes[2] = { &bt.evt, &bt.acl };
    for (int k = 0; k < 2; k++) {
        struct pipe *p = pipes[k];
        if (!bt.dev || bt.dev->gone || !p->failed || p->failures > FAILURES_MAX) continue;
        p->failed = false;
        if (++p->failures > FAILURES_MAX) {
            kprintf("[usb] port %s: Bluetooth adapter stopped answering\n", bt.dev->path);
            p->failed = true;
            continue;
        }
        usb_clear_halt(bt.dev, p->ep);
        listen(p);
    }
}

/* An adapter is switched on: its events need the poll. It names no time of a report (usb.h). */
static bool usb_bt_listening(uint32_t *last) { (void)last; return bt.dev && bt.listening; }

static const struct usb_class class = { "usb_bt", usb_bt_match, usb_bt_attach, usb_bt_detach, usb_bt_service, usb_bt_listening };

static bool usb_bt_start(void) { return usb_class_add(&class); }
DRIVER(usb_bt, DRIVER_USB, 20, usb_bt_start, devices);
