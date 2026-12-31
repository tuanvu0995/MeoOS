/* USB hubs (USB 2 and USB 3): descriptor, port power, port status, port reset. The tree itself (which
 * device sits on which port, enumeration, removal) is kept by usb.c, which treats a hub's ports like
 * root ports through the calls at the end of this file.
 *
 * When to look at the ports: a hub says "something changed" on its status change (interrupt) endpoint,
 * and only then are its ports asked, so an idle hub costs nothing. As a safety net the ports are also
 * asked every HUB_IDLE_SCANS scans (the usb task scans once a second), and on every scan if the
 * endpoint is missing or fails. Everything here runs with the USB lock held. */
#include "kernel.h"
#include "usb.h"

/* hub class requests (USB 2.0 11.24, USB 3.2 10.16) */
#define RT_HUB_IN       0xa0
#define RT_HUB_OUT      0x20
#define RT_PORT_IN      0xa3
#define RT_PORT_OUT     0x23
#define REQ_GET_STATUS  0
#define REQ_CLEAR_FEATURE 1
#define REQ_SET_FEATURE 3
#define REQ_GET_DESCRIPTOR 6
#define REQ_SET_HUB_DEPTH 12
#define F_PORT_RESET    4
#define F_PORT_POWER    8
#define ST_CONNECTION   (1u << 0)
#define ST_ENABLE       (1u << 1)
#define ST_RESET        (1u << 4)
#define ST_LOW_SPEED    (1u << 9)       /* USB 2 hubs only */
#define ST_HIGH_SPEED   (1u << 10)
#define CH_CONNECTION   (1u << 0)
#define CH_RESET        (1u << 4)

#define HUB_IDLE_SCANS   10

static volatile bool hub_event;

static bool usb3(const struct usb_dev *hub) { return hub->speed >= USB_SPEED_SUPER; }

/* Before the hub is configured: learn its port count (and TT think time), which go into its slot context */
int usb_hub_setup(struct usb_dev *hub)
{
    uint8_t *b = usb_buf_alloc(16);
    if (!b) return USB_ERR;
    int n = usb_control(hub, RT_HUB_IN, REQ_GET_DESCRIPTOR, usb3(hub) ? 0x2a00 : 0x2900, 0, b, usb3(hub) ? 12 : 8);
    if (n >= 7 && b[2]) {
        hub->hub_ports = b[2] > USB_HUB_PORTS ? USB_HUB_PORTS : b[2];
        hub->hub_ttt = (b[3] >> 5) & 3;
        hub->hub_power_ms = (uint16_t)(b[5] * 2 < 50 ? 50 : b[5] * 2);
    }
    usb_buf_release(hub, b);
    return hub->hub_ports ? USB_OK : USB_ERR;
}

/* After SET_CONFIGURATION: power the ports and wait until the power is good */
int usb_hub_start(struct usb_dev *hub)
{
    if (usb3(hub) && usb_control(hub, RT_HUB_OUT, REQ_SET_HUB_DEPTH, hub->depth, 0, NULL, 0) < 0) return USB_ERR;
    for (unsigned p = 1; p <= hub->hub_ports; p++)
        if (usb_control(hub, RT_PORT_OUT, REQ_SET_FEATURE, F_PORT_POWER, (uint16_t)p, NULL, 0) < 0) return USB_ERR;
    usb_msleep(hub->hub_power_ms);
    hub->hub_buf = usb_buf_alloc(8);
    hub->hub_changed = true;                    /* look at the ports once now */
    hub->hub_poll = !hub->hub_ep || !hub->hub_buf;
    return USB_OK;
}

void usb_hub_stop(struct usb_dev *hub)
{
    usb_buf_release(hub, hub->hub_buf);
    hub->hub_buf = NULL;
}

/* The status change endpoint answered: one bit per port, which is not needed (all ports are asked) */
static void changed(struct usb_dev *hub, void *arg, int status, uint32_t bytes)
{
    hub->hub_listening = false;
    if (status == USB_OK) hub->hub_changed = true;
    else hub->hub_poll = true;                  /* from now on its ports are asked on every scan */
    hub_event = true;
    usb_wake();
}

bool usb_hub_event(void) { bool e = hub_event; hub_event = false; return e; }

bool usb_hub_due(struct usb_dev *hub)
{
    if (!hub->hub_changed && !hub->hub_poll && ++hub->hub_idle < HUB_IDLE_SCANS) return false;
    hub->hub_changed = false;
    hub->hub_idle = 0;
    return true;
}

void usb_hub_listen(struct usb_dev *hub)
{
    if (hub->hub_poll || hub->hub_listening || hub->gone) return;
    hub->hub_listening = true;
    if (usb_intr_start(hub, hub->hub_ep, hub->hub_buf, (hub->hub_ports + 8u) / 8, changed, NULL) != USB_OK) {
        hub->hub_listening = false;
        hub->hub_poll = true;
    }
}

/* Port status and change words; the change bits that are set are acknowledged. False if the hub does not answer. */
static bool port_status(struct usb_dev *hub, unsigned port, uint32_t *status, uint32_t *change)
{
    /* change bit -> the feature that clears it. USB 2: connection, enable, suspend, over-current, reset.
     * USB 3: connection, over-current, reset, warm reset, link state, config error. */
    static const uint8_t f2[8] = { 16, 17, 18, 19, 20 }, f3[8] = { 16, 0, 0, 19, 20, 29, 25, 26 };
    uint8_t *b = usb_buf_alloc(4);
    bool ok = b && usb_control(hub, RT_PORT_IN, REQ_GET_STATUS, 0, (uint16_t)port, b, 4) == 4;
    if (ok) {
        *status = b[0] | (uint32_t)b[1] << 8;
        *change = b[2] | (uint32_t)b[3] << 8;
        for (unsigned i = 0; i < 8; i++) {
            unsigned f = (usb3(hub) ? f3 : f2)[i];
            if (f && (*change >> i & 1)) usb_control(hub, RT_PORT_OUT, REQ_CLEAR_FEATURE, (uint16_t)f, (uint16_t)port, NULL, 0);
        }
    }
    usb_buf_release(hub, b);
    return ok;
}

/* Like xhci_port_connected(). A hub that does not answer reports "nothing changed": if it is gone, the
 * port it was plugged into says so and usb.c removes everything behind it. */
bool usb_hub_port_connected(struct usb_dev *hub, unsigned port, bool *changed)
{
    uint32_t st, ch;
    *changed = false;
    if (!port_status(hub, port, &st, &ch)) return hub->child[port] != NULL;
    *changed = (ch & CH_CONNECTION) != 0;
    return (st & ST_CONNECTION) != 0;
}

/* Has the device left this port? Only asked after the hub reported a change that the scan has not looked at
 * yet; its report buffer is free until then. The change bits are left for the scan. */
bool usb_hub_port_lost(struct usb_dev *hub, unsigned port)
{
    if (!hub->hub_changed || hub->hub_listening || !hub->hub_buf || hub->gone) return false;
    uint8_t *b = hub->hub_buf;
    if (usb_control(hub, RT_PORT_IN, REQ_GET_STATUS, 0, (uint16_t)port, b, 4) != 4) return false;
    return !(b[0] & ST_CONNECTION) || (b[2] & CH_CONNECTION);
}

/* Like xhci_port_reset(): reset/enable the port, return the device's speed (USB_SPEED_*) or 0 */
int usb_hub_port_reset(struct usb_dev *hub, unsigned port)
{
    uint32_t st, ch;
    if (!port_status(hub, port, &st, &ch) || !(st & ST_CONNECTION)) return 0;
    /* a USB 3 port trains its link and enables itself; a USB 2 port needs a reset to get enabled */
    if (!(usb3(hub) && (st & ST_ENABLE))) {
        if (usb_control(hub, RT_PORT_OUT, REQ_SET_FEATURE, F_PORT_RESET, (uint16_t)port, NULL, 0) < 0) return 0;
        bool done = false;
        for (int t = 0; t < 50 && !done; t++) {
            usb_pause(10); 
            if (!port_status(hub, port, &st, &ch)) return 0;
            done = (ch & CH_RESET) || ((st & ST_ENABLE) && !(st & ST_RESET));
        }
        if (!done) return 0;
        usb_pause(10);                          /* reset recovery time */
        if (!port_status(hub, port, &st, &ch)) return 0;
    }
    if (!(st & ST_ENABLE)) return 0;
    if (usb3(hub)) return USB_SPEED_SUPER;
    return st & ST_LOW_SPEED ? USB_SPEED_LOW : st & ST_HIGH_SPEED ? USB_SPEED_HIGH : USB_SPEED_FULL;
}
