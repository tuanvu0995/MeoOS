/* The USB Bluetooth class driver (drivers/usb/usb_bt.c) against a fake USB core: which interfaces it takes,
 * packets split over several transfers, sending, a stalled endpoint and unplugging. */
#include <stdlib.h>
#include "test.h"
#include "kernel.h"
#include "bluetooth.h"
#include "driver.h"
#include "usb.h"

static struct { usb_done_fn done; void *arg, *data; uint32_t len; } waiting[32];
static struct { int count; uint8_t type; size_t len; uint8_t data[1100]; } got;
static struct hci_transport *added;
static int buffers, halts, controls, bulks, locked, bulk_result;

void kprintf(const char *fmt, ...) { (void)fmt; }
void usb_lock(void) { locked++; }
void usb_unlock(void) { locked--; }
void *usb_buf_alloc(size_t size) { buffers++; return calloc(1, size); }
void usb_buf_release(struct usb_dev *d, void *p) { (void)d; if (p) { buffers--; free(p); } }
int usb_clear_halt(struct usb_dev *d, uint8_t ep) { (void)d; (void)ep; halts++; return USB_OK; }

int usb_control(struct usb_dev *d, uint8_t reqtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    (void)d; (void)value; (void)index; (void)data;
    CHECK(reqtype == 0x20 && req == 0);
    controls++;
    return len;
}

int usb_bulk(struct usb_dev *d, uint8_t ep, void *data, uint32_t len, uint32_t timeout_ms)
{
    (void)d; (void)data; (void)timeout_ms;
    CHECK(ep == 0x02);
    bulks++;
    return bulk_result ? bulk_result : (int)len;
}

int usb_intr_start(struct usb_dev *d, uint8_t ep, void *data, uint32_t len, usb_done_fn done, void *arg)
{
    (void)d;
    int i = ep & 15;
    CHECK(!waiting[i].done);
    waiting[i].done = done;
    waiting[i].arg = arg;
    waiting[i].data = data;
    waiting[i].len = len;
    return USB_OK;
}

/* the driver registers itself as the core's class driver: the test calls it through that, as usb.c does */
static const struct usb_class *cls;
extern const struct driver module_driver;      /* DRIVER() in a build with C3_MODULE */
bool usb_class_add(const struct usb_class *c) { cls = c; return true; }
static bool listening(void) { uint32_t last = 0; return cls->listening(&last); }

bool bluetooth_add(struct hci_transport *t) { if (added) return false; added = t; return true; }
void bluetooth_remove(struct hci_transport *t) { if (added == t) added = NULL; }

void bluetooth_rx(struct hci_transport *t, uint8_t type, const uint8_t *data, size_t len)
{
    CHECK(t == added);
    got.count++;
    got.type = type;
    got.len = len;
    memcpy(got.data, data, len);
}

/* the device sends n bytes on an IN endpoint */
static void transfer(struct usb_dev *d, uint8_t ep, const uint8_t *data, uint32_t n, int status)
{
    int i = ep & 15;
    usb_done_fn done = waiting[i].done;
    CHECK(done && n <= waiting[i].len);
    if (!done || n > waiting[i].len) return;
    waiting[i].done = NULL;
    if (n) memcpy(waiting[i].data, data, n);
    done(d, waiting[i].arg, status, n);
}

static const struct usb_iface iface = {
    .class = 0xE0, .subclass = 1, .protocol = 1, .nep = 3,
    .ep = { { .addr = 0x81, .type = USB_EP_INTR, .mps = 16 },
            { .addr = 0x82, .type = USB_EP_BULK, .mps = 64 },
            { .addr = 0x02, .type = USB_EP_BULK, .mps = 64 } },
};

int main(void)
{
    static struct usb_dev dev = { .vendor = 0x1234, .product = 0x0001 };

    SECTION("registers as a class driver");
    CHECK(module_driver.kind == DRIVER_USB && module_driver.start() && cls && !strcmp(cls->name, "usb_bt"));
    if (!cls) return test_end("usb_bt_test");

    SECTION("which interfaces");
    struct usb_iface other = iface;
    CHECK(cls->match(&iface));
    other.class = 0xFF;
    other.vendor = 0x1234;
    CHECK(!cls->match(&other));                                     /* vendor class: Broadcom and Apple only */
    other.vendor = 0x0a5c;
    CHECK(cls->match(&other));
    other = iface;
    other.nep = 1;                                                  /* e.g. the voice interface */
    CHECK(!cls->attach(&dev, &other));
    CHECK(buffers == 0 && !added);

    SECTION("an Apple card: vendor class, a Broadcom chip that can take a patch");
    struct usb_dev apple = { .vendor = 0x05ac, .product = 0x828f };
    other = iface;
    other.class = 0xFF;
    other.vendor = 0x05ac;
    CHECK(cls->match(&other));
    void *card = cls->attach(&apple, &other);
    CHECK(card && added && added->vendor == 0x05ac && added->product == 0x828f && added->vendor_data);
    if (card) cls->detach(card);
    CHECK(!added && buffers == 0);

    SECTION("a MacBook's controller (05ac:8290): HCI in the standard class, beside its HID proxy");
    CHECK(usb_is_bt_hci(0xE0, 1, 1, 0x05ac) && usb_is_bt_hci(0xE0, 1, 1, 0x8087));
    CHECK(usb_is_bt_hci(0xFF, 1, 1, 0x05ac) && !usb_is_bt_hci(0xFF, 1, 1, 0x8087));
    CHECK(!usb_is_bt_hci(3, 1, 1, 0x05ac) && !usb_is_bt_hci(3, 1, 2, 0x05ac));     /* its keyboard and mouse */
    CHECK(!usb_is_bt_hci(0xE0, 1, 2, 0x05ac));                      /* not a Bluetooth one (UWB) */

    void *priv = cls->attach(&dev, &iface);
    CHECK(priv && added && !listening() && added->vendor == 0x1234);
    CHECK(!cls->attach(&dev, &iface));                            /* one adapter */

    SECTION("left alone until something is sent");
    uint8_t reset[3] = { 0x03, 0x0C, 0 };
    CHECK(!waiting[1].done && !waiting[2].done && controls == 0);
    CHECK(added->ops->send(added, HCI_PKT_COMMAND, reset, 3) == 0);
    CHECK(waiting[1].done && waiting[2].done && listening());

    SECTION("an event in several transfers");
    uint8_t ev[40] = { 0x3E, 38 };
    for (int i = 2; i < 40; i++) ev[i] = (uint8_t)i;
    transfer(&dev, 0x81, ev, 16, USB_OK);
    transfer(&dev, 0x81, ev + 16, 16, USB_OK);
    CHECK(got.count == 0);
    transfer(&dev, 0x81, ev + 32, 8, USB_OK);
    CHECK(got.count == 1 && got.type == HCI_PKT_EVENT && got.len == 40 && !memcmp(got.data, ev, 40));

    SECTION("data, and a length that cannot be");
    uint8_t acl[64] = { 0x40, 0x20, 5, 0, 1, 2, 3, 4, 5 };
    transfer(&dev, 0x82, acl, 9, USB_OK);
    CHECK(got.count == 2 && got.type == HCI_PKT_ACL && got.len == 9);
    acl[2] = 0xFF;
    acl[3] = 0xFF;
    transfer(&dev, 0x82, acl, 64, USB_OK);                          /* dropped */
    acl[2] = 5;
    acl[3] = 0;
    transfer(&dev, 0x82, acl, 9, USB_OK);
    CHECK(got.count == 3 && got.len == 9);

    SECTION("sending");
    uint8_t cmd[3] = { 0x03, 0x0C, 0 };
    CHECK(added->ops->send(added, HCI_PKT_COMMAND, cmd, 3) == 0 && controls == 2);
    CHECK(added->ops->send(added, HCI_PKT_ACL, acl, 9) == 0 && bulks == 1);
    static uint8_t big[2000];
    CHECK(added->ops->send(added, HCI_PKT_ACL, big, sizeof big) == -1 && bulks == 1);
    bulk_result = USB_STALL;
    CHECK(added->ops->send(added, HCI_PKT_ACL, acl, 9) == -1 && halts == 1);
    bulk_result = 0;
    CHECK(locked == 0);

    SECTION("a stalled endpoint, then one that keeps failing");
    transfer(&dev, 0x81, NULL, 0, USB_STALL);
    CHECK(!waiting[1].done);
    cls->service();
    CHECK(halts == 2 && waiting[1].done);
    for (int i = 0; i < 20; i++) {
        if (waiting[2].done) transfer(&dev, 0x82, NULL, 0, USB_ERR);
        cls->service();
    }
    CHECK(!waiting[2].done && halts == 2 + 5);

    SECTION("unplugged");
    struct hci_transport *t = added;
    cls->detach(priv);
    CHECK(!added && !listening() && buffers == 0);
    CHECK(t->ops->send(t, HCI_PKT_COMMAND, cmd, 3) == -1);
    return test_end("usb_bt_test");
}
