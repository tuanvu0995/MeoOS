/* USB Ethernet adapters of the CDC Ethernet class (ECM 1.2): Ethernet frames, without CRC, one per bulk
 * transfer in each direction; the adapter's MAC address is a string descriptor; link changes come as
 * notifications on an interrupt endpoint of the communication interface. See docs/drivers/usb.md.
 *
 * The network side runs in the "usb-ecm" task: the USB lock is never held while the network stack's lock is
 * taken, so frames that arrive (under the USB lock) are copied into a ring that the task hands to netdev_rx(),
 * and the task also registers and removes the device. One adapter at a time. */
#include "kernel.h"
#include "driver.h"
#include "netdev.h"
#include "usb.h"
#include "usb_cdc_ecm.h"

#define RX_BUF          2048            /* one bulk IN transfer: a whole frame, a multiple of every packet size */
#define TX_BUF          (NETDEV_FRAME_MAX + 1)
#define NT_BUF          64              /* a notification: 8 bytes of header and up to 8 of data */
#define RX_N            8               /* received frames waiting for the task */
#define FAILURES_MAX    5
#define FILTER          0x0E            /* SET_ETHERNET_PACKET_FILTER: directed, broadcast, all multicast */

struct pipe {
    uint8_t  ep, failures;
    bool     failed;
    uint16_t len;
    uint8_t *buf;
};

static struct {
    /* under the USB lock */
    struct usb_dev *dev;                /* NULL: no adapter */
    uint8_t  out_ep;
    uint16_t out_mps;
    struct pipe rx, nt;                 /* bulk IN; interrupt IN (nt.ep 0: the adapter has none) */
    uint8_t *tx;
    uint8_t  mac[6];
    uint16_t mtu;
    bool     link;
    unsigned gen;                       /* changes with each adapter that comes and goes */
    uint8_t *frame[RX_N];
    uint16_t frame_len[RX_N];
    unsigned head, tail;
    /* the task's */
    sem_t    wake;
    bool     task;
    struct netdev net;
    bool     registered;
    unsigned registered_gen;
} ecm;

static void wake_task(void) { if (ecm.wake.count < 1) sem_post(&ecm.wake); }

static void done(struct usb_dev *d, void *arg, int status, uint32_t bytes);

static void listen(struct pipe *p)
{
    if (p->ep && usb_intr_start(ecm.dev, p->ep, p->buf, p->len, done, p) != USB_OK) p->failed = true;
}

/* USB lock held, possibly inside another transfer: no transfer is started here but the next listen */
static void done(struct usb_dev *d, void *arg, int status, uint32_t bytes)
{
    struct pipe *p = arg;
    (void)d;
    if (status != USB_OK) { p->failed = true; return; }         /* restarted by ecm_service() */
    p->failures = 0;
    if (p == &ecm.rx) {
        if (bytes >= 14 && bytes <= NETDEV_FRAME_MAX && ecm.head - ecm.tail < RX_N) {
            unsigned k = ecm.head % RX_N;
            memcpy(ecm.frame[k], p->buf, bytes);
            ecm.frame_len[k] = (uint16_t)bytes;
            ecm.head++;
            wake_task();
        }
    } else if (bytes >= 8 && p->buf[0] == 0xA1 && p->buf[1] == 0x00) {     /* NETWORK_CONNECTION */
        ecm.link = (p->buf[2] | p->buf[3]) != 0;
        wake_task();
    }
    listen(p);
}

/* From the tcpip task */
static int ecm_send(struct netdev *n, const void *frame, size_t len)
{
    (void)n;
    int r = -1;
    usb_lock();
    if (ecm.dev && !ecm.dev->gone && len <= NETDEV_FRAME_MAX) {
        memcpy(ecm.tx, frame, len);
        /* a frame that fills its last packet would need a zero-length packet to end it: one more byte instead,
         * which the adapter drops as padding (ECM 1.2, section 3.3.1) */
        uint32_t size = (uint32_t)len + (len % ecm.out_mps == 0);
        if (size > len) ecm.tx[len] = 0;
        int got = usb_bulk(ecm.dev, ecm.out_ep, ecm.tx, size, 500);
        if (got == USB_STALL) usb_clear_halt(ecm.dev, ecm.out_ep);
        r = got == (int)size ? 0 : -1;
    }
    usb_unlock();
    return r;
}

static const struct netdev_ops ops = { .send = ecm_send };

/* Registers the adapter that is there, removes the one that left, hands over the frames */
static void ecm_task(void *arg)
{
    (void)arg;
    for (;;) {
        sem_wait_timeout(&ecm.wake, 1000);
        usb_lock();
        bool present = ecm.dev != NULL, link = ecm.link;
        unsigned gen = ecm.gen;
        uint8_t mac[6];
        memcpy(mac, ecm.mac, sizeof(mac));
        uint16_t mtu = ecm.mtu;
        usb_unlock();
        if (ecm.registered && (!present || ecm.registered_gen != gen)) {
            netdev_unregister(&ecm.net);
            ecm.registered = false;
        }
        if (present && !ecm.registered) {
            ecm.net = (struct netdev){ .driver = "usb-ecm", .type = NET_TYPE_ETHERNET, .mtu = mtu, .link = link,
                                       .ops = &ops };
            memcpy(ecm.net.mac, mac, sizeof(mac));
            if (netdev_register(&ecm.net) != 0) continue;       /* tried again at the next wake */
            ecm.registered = true;
            ecm.registered_gen = gen;
        }
        if (!ecm.registered) continue;
        if (ecm.net.link != link) netdev_set_link(&ecm.net, link);
        for (;;) {
            usb_lock();
            bool more = ecm.gen == gen && ecm.tail != ecm.head;
            unsigned k = ecm.tail % RX_N;
            usb_unlock();
            if (!more) break;
            netdev_rx(&ecm.net, ecm.frame[k], ecm.frame_len[k]);     /* the slot is not reused before tail moves */
            usb_lock();
            if (ecm.gen == gen) ecm.tail++;
            usb_unlock();
        }
    }
}

static const struct driver_device devices[] = { DEVICE_USB_CLASS(0x02, 0x06, 0x00) };

static bool ecm_match(const struct usb_iface *i) { return i->class == 0x02 && i->subclass == 0x06 && i->protocol == 0x00; }

static void free_buffers(struct usb_dev *d)
{
    usb_buf_release(d, ecm.rx.buf);
    usb_buf_release(d, ecm.nt.buf);
    usb_buf_release(d, ecm.tx);
    ecm.rx.buf = ecm.nt.buf = ecm.tx = NULL;
}

/* The address, from the string descriptor in the device's first language */
static bool read_mac(struct usb_dev *d, uint8_t index, uint8_t *buf)
{
    int r = usb_control(d, 0x80, 6, USB_DT_STRING << 8, 0, buf, 255);
    uint16_t lang = r >= 4 ? (uint16_t)(buf[2] | buf[3] << 8) : 0x0409;
    r = usb_control(d, 0x80, 6, (uint16_t)(USB_DT_STRING << 8 | index), lang, buf, 255);
    return r > 0 && ecm_mac_parse(buf, (unsigned)r, ecm.mac);
}

static void *ecm_attach(struct usb_dev *d, const struct usb_iface *i)
{
    struct ecm_desc desc;
    if (ecm.dev) return NULL;
    if (!i->cfg || !ecm_desc_parse(i->cfg, i->cfg_len, i->num, &desc)) {
        kprintf("[usb] port %s: CDC Ethernet interface without a usable data interface\n", d->path);
        return NULL;
    }
    const struct usb_ep_info *nt = NULL;
    for (unsigned k = 0; k < i->nep; k++)
        if (i->ep[k].type == USB_EP_INTR && (i->ep[k].addr & 0x80) && (i->ep[k].mps & 0x7ff)) nt = &i->ep[k];
    for (unsigned k = 0; k < RX_N; k++)                 /* kept for the next adapter */
        if (!ecm.frame[k] && !(ecm.frame[k] = kmalloc_owner(NETDEV_FRAME_MAX, OWNER_KERNEL))) return NULL;
    if (!ecm.task) {
        sem_init(&ecm.wake, 0);
        if (task_create("usb-ecm", ecm_task, NULL, 4096, 3, NULL) < 0) return NULL;
        ecm.task = true;
    }
    ecm.rx = (struct pipe){ .ep = desc.in.addr, .len = RX_BUF, .buf = usb_buf_alloc(RX_BUF) };
    ecm.nt = (struct pipe){ .ep = nt ? nt->addr : 0, .len = NT_BUF, .buf = usb_buf_alloc(NT_BUF) };
    ecm.tx = usb_buf_alloc(TX_BUF);
    if (!ecm.rx.buf || !ecm.nt.buf || !ecm.tx) { free_buffers(d); return NULL; }
    const char *step = "MAC address";
    struct usb_ep_info eps[2] = { desc.in, desc.out };
    if (!read_mac(d, desc.mac_string, ecm.rx.buf)) goto fail;
    step = "data interface";
    if (usb_set_interface(d, desc.data_if, desc.data_alt, eps, 2) != USB_OK) goto fail;
    usb_control(d, 0x21, 0x43, FILTER, i->num, NULL, 0);           /* optional: an adapter may refuse it */
    ecm.dev = d;
    ecm.out_ep = desc.out.addr;
    ecm.out_mps = desc.out.mps & 0x7ff;
    ecm.mtu = desc.max_segment > 14 && desc.max_segment < NETDEV_FRAME_MAX ? desc.max_segment - 14 : 1500;
    ecm.link = true;                    /* until a notification says otherwise: some adapters never send one */
    ecm.gen++;
    ecm.tail = ecm.head;
    listen(&ecm.rx);
    listen(&ecm.nt);
    wake_task();
    kprintf("[usb] port %s: Ethernet adapter %02x:%02x:%02x:%02x:%02x:%02x\n", d->path,
            ecm.mac[0], ecm.mac[1], ecm.mac[2], ecm.mac[3], ecm.mac[4], ecm.mac[5]);
    return &ecm;
fail:
    kprintf("[usb] port %s: Ethernet adapter not used: %s\n", d->path, step);
    free_buffers(d);
    return NULL;
}

/* The slot is already disabled: the waiting transfers will never complete */
static void ecm_detach(void *priv)
{
    (void)priv;
    free_buffers(ecm.dev);
    ecm.dev = NULL;
    ecm.gen++;
    wake_task();
}

/* usb task: an endpoint that reported an error is cleared and listened to again, a few times */
static void ecm_service(void)
{
    struct pipe *pipes[2] = { &ecm.rx, &ecm.nt };
    for (int k = 0; k < 2; k++) {
        struct pipe *p = pipes[k];
        if (!ecm.dev || ecm.dev->gone || !p->failed || p->failures > FAILURES_MAX) continue;
        p->failed = false;
        if (++p->failures > FAILURES_MAX) {
            kprintf("[usb] port %s: Ethernet adapter stopped answering\n", ecm.dev->path);
            p->failed = true;
            continue;
        }
        usb_clear_halt(ecm.dev, p->ep);
        listen(p);
    }
}

/* Frames can arrive at any time: a controller without an interrupt must be polled */
static bool ecm_listening(uint32_t *last) { (void)last; return ecm.dev != NULL; }

static const struct usb_class class = { "usb_cdc_ecm", ecm_match, ecm_attach, ecm_detach, ecm_service, ecm_listening };

static bool usb_cdc_ecm_start(void) { return usb_class_add(&class); }
DRIVER(usb_cdc_ecm, DRIVER_USB, 20, usb_cdc_ecm_start, devices);
