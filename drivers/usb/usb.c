/* USB core: the lock, the device tree (root ports and hubs), enumeration, class driver binding, hot plug.
 * See usb.h for the rules and docs/drivers/usb.md for the design. */
#include "kernel.h"
#include "ksync.h"
#include "pci.h"                /* dma_alloc */
#include "c3os.h"
#include "driver.h"
#include "usb.h"

#define MAX_PORTS   64          /* root hub ports looked at per controller */
#define CFG_MAX     512         /* bytes of a configuration descriptor that are read */
#define CFG_TRIES   4           /* configurations of a device that are looked at */

static struct rmutex lock = RMUTEX_INIT;      /* an rmutex: a task that is killed or faults while it holds it cannot block USB for ever */
static sem_t wake;
static struct xhci *hcs[USB_MAX_HC];
static unsigned nhc;
static struct usb_dev *port_dev[USB_MAX_HC][MAX_PORTS + 1];    /* devices on root ports; behind hubs: usb_dev.child[] */
static bool port_failed[USB_MAX_HC][MAX_PORTS + 1];    /* enumeration failed: wait for a re-plug or a retry */
static struct usb_retry port_retry[USB_MAX_HC][MAX_PORTS + 1];
bool usb_quiet;
static bool started;
/* One scan at a time: the trees of devices change only under this and the USB lock (taken in this order) */
static struct rmutex scan_lock = RMUTEX_INIT;
static struct task *enumerating;     /* the scanner while it brings up a device that nobody else can see yet */

void usb_lock(void)    { rmutex_lock(&lock); }
void usb_unlock(void)  { rmutex_unlock(&lock); }
void usb_wake(void)    { if (wake.count < 1) sem_post(&wake); }

void usb_msleep(uint32_t ms)
{
    if (usb_can_sleep()) task_sleep(ms);
    else platform_delay_us(ms * 1000);
}

/* False in early boot, in an interrupt and with interrupts off (a panic): there a wait spins */
bool usb_can_sleep(void) { return arch_irq_enabled() && !irq_nesting; }

/* Not the idle task, which cannot sleep, and not the scanner while it brings up a device: that one gives up
 * the USB lock in usb_pause(), and only one task may sleep on a controller */
bool usb_may_block(void) { return usb_can_sleep() && current_task->id && enumerating != current_task; }

/* For a transfer that does not end: has the device, or a hub above it, left its port? Locked. The usb task
 * cannot find that out itself while the transfer's task holds the lock. A hub is asked only after it has
 * reported a change, and not while a device is being brought up: the scanner lets others run in the middle of
 * its own transfers on the hubs. */
bool usb_dev_unplugged(struct usb_dev *d)
{
    if (xhci_port_lost(d->hc, d->root_port)) return true;
    for (; d->parent && !enumerating; d = d->parent)
        if (usb_hub_port_lost(d->parent, d->port)) return true;
    return false;
}

void usb_poll_locked(void)
{
    for (unsigned i = 0; i < nhc; i++) xhci_events(hcs[i]);
}

/* DMA buffers: the physical address is kept in front of the data */
#define BUF_HDR 64
void *usb_buf_alloc(size_t size)
{
    uint64_t phys;
    /* Aligned to its own size (rounded up to a power of two), so a buffer of up to 64 KB lies inside one
     * 64 KB page: the data stage of a control transfer is a single transfer block, which may not cross one. */
    size_t align = 64;
    while (align < size + BUF_HDR && align < 0x10000) align <<= 1;
    uint8_t *p = dma_alloc(size + BUF_HDR, align, DMA_BELOW_4G, &phys);
    if (!p) return NULL;
    *(uint64_t *)p = phys + BUF_HDR;
    return p + BUF_HDR;
}
void usb_buf_free(void *p) { if (p) dma_free((uint8_t *)p - BUF_HDR); }
void usb_buf_release(struct usb_dev *d, void *p) { if (!d || !d->stuck) usb_buf_free(p); }
uint64_t usb_buf_phys(const void *p) { return p ? *(const uint64_t *)((const uint8_t *)p - BUF_HDR) : 0; }

void usb_hc_add(struct xhci *x)
{
    if (nhc < USB_MAX_HC) hcs[nhc++] = x;
}

/* ---- enumeration ---- */
static const char *speed_name(int s)
{
    static const char *const n[] = { "?", "full", "low", "high", "super" };
    return s >= 1 && s <= 4 ? n[s] : s > 4 ? "super+" : n[0];
}

/* The class drivers: mass storage, and the ones that register (usb_class_add). Changed only under both locks. */
#define CLASSES 8
static const struct usb_class msc_class = { "usb_msc", usb_msc_match, usb_msc_attach, usb_msc_detach, usb_msc_service, NULL };
static const struct usb_class *classes[CLASSES] = { &msc_class };
static unsigned nclasses = 1;

bool usb_choosing_boot_disk;

/* Walk a configuration descriptor: collect the interfaces (alternate setting 0) a class driver wants, and note
 * the others in the device (without their endpoints) for a driver that registers later */
static unsigned parse_config(struct usb_dev *d, const uint8_t *b, unsigned total, struct usb_iface *ifs, int *cls)
{
    unsigned n = 0;
    struct usb_iface *cur = NULL;
    struct usb_ep_info *ep = NULL;
    bool bt = false;
    for (unsigned o = 0; o + 9 <= total && b[o] >= 2 && o + b[o] <= total; o += b[o])
        if (b[o + 1] == USB_DT_INTERFACE && b[o] >= 9) bt |= usb_is_bt_hci(b[o + 5], b[o + 6], b[o + 7], d->vendor);
    for (unsigned o = 0; o + 2 <= total && b[o] >= 2 && o + b[o] <= total; o += b[o]) {
        const uint8_t *p = b + o;
        if (p[1] == USB_DT_INTERFACE && p[0] >= 9) {
            cur = NULL;
            ep = NULL;
            if (p[3] != 0) continue;
            struct usb_iface i = { .num = p[2], .class = p[5], .subclass = p[6], .protocol = p[7], .vendor = d->vendor, .product = d->product,
                                   .bt_proxy = bt && p[5] == 3 };
            if (i.bt_proxy)
                kprintf("[usb] port %s: interface %u, HID %s of the Bluetooth controller (HID proxy, for the firmware): not used\n",
                        d->path, i.num, i.protocol == 1 ? "keyboard" : i.protocol == 2 ? "mouse" : "device");
            for (unsigned c = 0; c < nclasses && !cur && n < USB_MAX_IFACE; c++)
                if (classes[c]->match(&i)) { cls[n] = (int)c; cur = &ifs[n++]; *cur = i; }
            if (!cur && d->nspare < USB_MAX_IFACE) d->spare[d->nspare++] = i;
        } else if (p[1] == USB_DT_ENDPOINT && p[0] >= 7 && cur && cur->nep < USB_MAX_EP) {
            ep = &cur->ep[cur->nep++];
            *ep = (struct usb_ep_info){ .addr = p[2], .type = p[3] & 3, .mps = (uint16_t)(p[4] | p[5] << 8), .interval = p[6] };
        } else if (p[1] == USB_DT_SS_EP_COMP && p[0] >= 6 && ep) {
            ep->burst = p[2];
        }
    }
    return n;
}

int usb_set_interface(struct usb_dev *d, uint8_t ifnum, uint8_t alt, const struct usb_ep_info *eps, unsigned n)
{
    unsigned k = 0;
    while (k < d->nspare && d->spare[k].num != ifnum) k++;
    if (k == d->nspare) return USB_ERR;
    int r = xhci_configure(d, eps, n);                  /* the endpoints first, then the request (xHCI 4.6.6) */
    if (r == USB_OK) r = usb_control(d, 0x01, 11, alt, ifnum, NULL, 0);
    if (r < 0) return r;
    d->spare[k] = d->spare[--d->nspare];
    return USB_OK;
}

static void seen(struct usb_dev *d, const struct usb_iface *i, const char *driver)
{
    if (d->nseen == sizeof(d->seen) / sizeof(d->seen[0])) return;
    d->seen[d->nseen].class = i->class;
    d->seen[d->nseen].subclass = i->subclass;
    d->seen[d->nseen].protocol = i->protocol;
    d->seen[d->nseen++].driver = driver;
}

/* Bring up the device on a port of 'hub' (NULL: a root port of controller h). NULL if it does not answer. */
static struct usb_dev *enumerate(unsigned h, struct usb_dev *hub, unsigned port)
{
    struct xhci *x = hcs[h];
    char path[sizeof(((struct usb_dev *)0)->path)];
    const char *step = "port reset";
    int r = 0;
    enumerating = current_task;
    if (hub) ksnprintf(path, sizeof(path), "%s.%u", hub->path, port);
    else ksnprintf(path, sizeof(path), "%u", port);
    int speed = hub ? usb_hub_port_reset(hub, port) : xhci_port_reset(x, port);
    if (!speed) {
        if (!usb_quiet) kprintf("[usb] port %s: connected, but the port did not come up after a reset\n", path);
        return NULL;
    }
    struct usb_dev *d = xhci_dev_open(x, hub, port, speed);
    uint8_t *b = usb_buf_alloc(CFG_MAX);
    struct usb_iface ifs[USB_MAX_IFACE];
    int cls[USB_MAX_IFACE];
    unsigned nif = 0, total = 0;
    step = "address";
    if (!d || !b) goto fail;
    memcpy(d->path, path, sizeof(d->path));
    usb_pause(10);                                      /* a device may take a moment to act on its new address */

    step = "device descriptor (first 8 bytes)";
    if ((r = usb_control(d, 0x80, 6, USB_DT_DEVICE << 8, 0, b, 8)) < 8) goto fail;
    step = "control endpoint packet size";
    if (speed == USB_SPEED_FULL && b[7] != 8 && (r = xhci_set_mps0(d, b[7])) != USB_OK) goto fail;
    step = "device descriptor";
    if ((r = usb_control(d, 0x80, 6, USB_DT_DEVICE << 8, 0, b, 18)) < 18) goto fail;
    d->vendor = (uint16_t)(b[8] | b[9] << 8);
    d->product = (uint16_t)(b[10] | b[11] << 8);
    unsigned dclass = b[4];
    bool is_hub = dclass == 9;
    /* The first configuration in which a driver wants an interface (a Realtek USB Ethernet adapter offers the
     * standard CDC Ethernet interfaces only in its second one). The spare interfaces are then those of that
     * configuration; with none, those of every configuration read, for a driver that comes later. */
    unsigned ncfg = is_hub || !b[17] ? 1 : b[17] < CFG_TRIES ? b[17] : CFG_TRIES;
    unsigned cfg = 0;
    int got = 0;
    for (unsigned c = 0; c < ncfg && !nif; c++) {
        step = "configuration descriptor";
        if ((r = usb_control(d, 0x80, 6, (uint16_t)(USB_DT_CONFIG << 8 | c), 0, b, 9)) < 9) { if (c) break; goto fail; }
        total = (unsigned)(b[2] | b[3] << 8);
        if (total > CFG_MAX) total = CFG_MAX;
        got = r = usb_control(d, 0x80, 6, (uint16_t)(USB_DT_CONFIG << 8 | c), 0, b, (uint16_t)total);
        if (got < 9) { if (c) break; goto fail; }
        cfg = b[5];
        if (is_hub) break;
        nif = parse_config(d, b, (unsigned)got, ifs, cls);
        if (nif && c) {                                 /* again, without the spares of the ones before */
            d->nspare = 0;
            nif = parse_config(d, b, (unsigned)got, ifs, cls);
        }
    }
    for (unsigned i = 0; i < nif; i++) { ifs[i].cfg = b; ifs[i].cfg_len = (uint16_t)got; }
    struct usb_ep_info eps[USB_MAX_IFACE * USB_MAX_EP];
    unsigned neps = 0;
    if (is_hub)                                         /* a hub's only endpoint: status change, interrupt IN */
        for (unsigned o = 0; o + 7 <= (unsigned)got && b[o] >= 2 && !neps; o += b[o])
            if (b[o + 1] == USB_DT_ENDPOINT && (b[o + 2] & 0x80) && (b[o + 3] & 3) == USB_EP_INTR) {
                eps[neps++] = (struct usb_ep_info){ .addr = b[o + 2], .type = USB_EP_INTR, .mps = (uint16_t)(b[o + 4] | b[o + 5] << 8), .interval = b[o + 6] };
                d->hub_ep = b[o + 2];
            }

    const char *note = nif ? "" : " (no driver)";
    if (is_hub && d->depth >= USB_HUB_DEPTH) { is_hub = false; note = " (too many hubs in a row: not used)"; }
    else if (is_hub && usb_hub_setup(d) != USB_OK) { is_hub = false; note = " (hub does not answer: not used)"; }
    else if (is_hub) note = "";
    kprintf("[usb] port %s: %04x:%04x, %s speed, class %02x, slot %u%s\n", d->path, d->vendor, d->product, speed_name(speed),
            dclass ? dclass : (unsigned)(got >= 9 + 9 ? b[9 + 5] : 0), d->slot, note);
    if (nif || is_hub) {
        for (unsigned i = 0; i < nif; i++)
            for (unsigned k = 0; k < ifs[i].nep; k++) eps[neps++] = ifs[i].ep[k];
        step = "endpoint configuration";
        if ((r = xhci_configure(d, eps, neps)) != USB_OK) goto fail;
        step = "SET_CONFIGURATION";
        if ((r = usb_control(d, 0x00, 9, (uint16_t)cfg, 0, NULL, 0)) < 0) goto fail;
        enumerating = NULL;                             /* a driver makes the device visible to others */
        for (unsigned i = 0; i < nif; i++) {
            void *priv = classes[cls[i]]->attach(d, &ifs[i]);
            /* a vendor's own interface (class ff) does not say what it is: a driver may well leave it alone */
            if (priv || ifs[i].class != 0xff) driver_result(classes[cls[i]]->name, priv != NULL);
            if (priv) { d->drv[d->ndrv].detach = classes[cls[i]]->detach; d->drv[d->ndrv++].priv = priv; }
            seen(d, &ifs[i], priv ? classes[cls[i]]->name : NULL);
        }
        for (unsigned i = 0; i < d->nspare; i++) seen(d, &d->spare[i], NULL);
        if (is_hub) {
            step = "hub port power";
            if ((r = usb_hub_start(d)) != USB_OK) goto fail;
            kprintf("[usb] port %s: hub, %u ports\n", d->path, d->hub_ports);
        }
    }
    usb_buf_release(d, b);
    return d;                   /* kept also without a driver: the slot marks the port as known */
fail:
    /* One line that tells where and why, for a log read after the fact */
    if (usb_quiet) { }
    else if (d) kprintf("[usb] port %s: gave up at \"%s\": result %d, %s (code %u); %s speed, slot %u, route %05x\n", path, step, r,
                   xhci_cc_name(d->cc), d->cc, speed_name(speed), d->slot, (unsigned)d->route);
    else kprintf("[usb] port %s: gave up at \"%s\" (%s speed)\n", path, b ? step : "memory", speed_name(speed));
    if (d) xhci_slot_disable(d);                        /* first: ends whatever still uses the buffer */
    usb_buf_release(d, b);
    if (d) xhci_dev_free(d);
    return NULL;
}

/* The device left (or its hub did): everything behind it first, then its drivers, then its slot */
static void remove(struct usb_dev *d)
{
    for (unsigned p = 1; p <= d->hub_ports; p++)
        if (d->child[p]) { remove(d->child[p]); d->child[p] = NULL; }
    d->gone = true;
    xhci_slot_disable(d);                               /* before the drivers give up their buffers */
    for (unsigned i = 0; i < d->ndrv; i++) d->drv[i].detach(d->drv[i].priv);
    if (d->hub_ports) usb_hub_stop(d);
    kprintf("[usb] port %s: %04x:%04x removed\n", d->path, d->vendor, d->product);
    xhci_dev_free(d);
}

/* A wait that may be part of bringing up a device. A device that does not answer must not hold up disk
 * transfers, so the scanner gives up the USB lock for the time of it. */
void usb_pause(uint32_t ms)
{
    if (enumerating != current_task) { usb_msleep(ms); return; }
    bool quiet = usb_quiet;
    usb_quiet = false;                  /* others report their failures as usual */
    usb_unlock();
    usb_msleep(ms);
    usb_lock();
    usb_quiet = quiet;
}

/* Look at every port of a hub (NULL: the root ports of controller h), then at the hubs found there:
 * enumerate new devices, drop the ones that left. A hub that reported no change is not asked
 * (usb_hub_due), but the hubs behind it are still visited. */
static void scan_ports(unsigned h, struct usb_dev *hub, bool boot)
{
    unsigned np = hub ? hub->hub_ports : xhci_ports(hcs[h]);
    struct usb_dev **dev = hub ? hub->child : port_dev[h];
    bool due = !hub || usb_hub_due(hub) || boot;
    uint32_t now = (uint32_t)(platform_time_us() / 1000);
    for (unsigned p = 1; hub && p <= np && p <= USB_HUB_PORTS; p++)    /* a hub says nothing about a retry */
        if (hub->child_failed >> p & 1 && usb_retry_due(&hub->child_retry[p], now)) due = true;
    for (unsigned p = 1; p <= np && p <= MAX_PORTS; p++) {
        if (!due) {
            if (dev[p] && dev[p]->hub_ports) scan_ports(h, dev[p], boot);
            continue;
        }
        bool changed, on = hub ? usb_hub_port_connected(hub, p, &changed) : xhci_port_connected(hcs[h], p, &changed);
        bool failed = hub ? hub->child_failed >> p & 1 : port_failed[h][p];
        struct usb_retry *retry = hub ? &hub->child_retry[p] : &port_retry[h][p];
        if (changed || !on) { failed = false; retry->failures = 0; }
        if (failed && usb_retry_due(retry, now)) failed = false;
        if (dev[p] && (!on || changed)) { remove(dev[p]); dev[p] = NULL; }
        if (on && !dev[p] && !failed) {
            enumerating = current_task;
            if (!boot) usb_pause(100);                          /* let the plug settle */
            usb_quiet = retry->failures > 0;
            dev[p] = enumerate(h, hub, p);
            if (!dev[p]) dev[p] = enumerate(h, hub, p);         /* some devices need a second reset */
            bool c;
            usb_quiet = false;
            enumerating = NULL;
            if (!dev[p] && (hub ? usb_hub_port_connected(hub, p, &c) : xhci_port_connected(hcs[h], p, &c))) {
                if (!retry->failures) {
                    if (hub) kprintf("[usb] port %s.%u: device does not answer, trying again\n", hub->path, p);
                    else kprintf("[usb] port %u: device does not answer, trying again\n", p);
                }
                usb_retry_failed(retry, (uint32_t)(platform_time_us() / 1000));
                failed = true;
            } else if (dev[p] && retry->failures) {
                kprintf("[usb] port %s: device answers after %u failed attempts\n", dev[p]->path, (unsigned)retry->failures);
                retry->failures = 0;
            }
        }
        if (hub) hub->child_failed = (uint16_t)((hub->child_failed & ~(1u << p)) | (unsigned)failed << p);
        else port_failed[h][p] = failed;
        if (dev[p] && dev[p]->hub_ports) scan_ports(h, dev[p], boot);
    }
    if (hub && due) usb_hub_listen(hub);
}

static void scan_locked(bool boot)
{
    for (unsigned h = 0; h < nhc; h++) scan_ports(h, NULL, boot);
}

static bool rescan;             /* usb task: look at the ports now. Under the USB lock. */

/* A new class driver: drop the devices on these ports that wait for it, so that the usb task's next scan brings
 * them up with it. Only a device without any driver: one that is in use (a disk with a second interface) stays as it
 * is, and that interface is without a driver until the device is plugged in again. */
static bool rebind(const struct usb_class *c, struct usb_dev **dev, unsigned np)
{
    bool any = false;
    for (unsigned p = 1; p <= np; p++) {
        struct usb_dev *d = dev[p];
        if (!d) continue;
        if (d->hub_ports) {
            if (rebind(c, d->child, d->hub_ports < USB_HUB_PORTS ? d->hub_ports : USB_HUB_PORTS)) {
                d->hub_changed = true;          /* the hub reports nothing: without this the next scans pass it over */
                any = true;
            }
            continue;
        }
        bool wanted = false;
        for (unsigned i = 0; i < d->nspare; i++) wanted |= c->match(&d->spare[i]);
        if (!wanted) continue;
        if (d->ndrv) {
            kprintf("[usb] port %s: in use, its other interface gets the %s driver when it is plugged in again\n", d->path, c->name);
            continue;
        }
        kprintf("[usb] port %s: brought up again for the %s driver\n", d->path, c->name);
        remove(d);
        dev[p] = NULL;
        any = true;
    }
    return any;
}

bool usb_class_add(const struct usb_class *c)
{
    bool ok = false, any = false;
    rmutex_lock(&scan_lock);
    usb_lock();
    if (nclasses < CLASSES) {
        classes[nclasses++] = c;
        ok = true;
        for (unsigned h = 0; h < nhc; h++) any |= rebind(c, port_dev[h], MAX_PORTS);
        rescan |= any;
    }
    usb_unlock();
    rmutex_unlock(&scan_lock);
    if (any) usb_wake();
    return ok;
}

/* Hot plug, endpoint recovery, and the steady look at the controllers that keeps USB alive whatever the
 * interrupt does.
 *
 * A controller without an interrupt is polled, at a rate that follows what can be waiting (poll_interval).
 * Only the reports of keyboards and mice and the changes of ports and hubs reach the system through this
 * task: whoever does a transfer or a command processes the event ring itself and does not wait for it.
 *
 * A controller with an interrupt is still looked at every IRQ_CHECK_MS: on a real PC an interrupt can be
 * granted and never arrive (a legacy line that is not routed the way the firmware tables say). If such a look
 * keeps finding events that no interrupt announced, the interrupt is not trusted any more and the controller
 * is polled like one without. */
#define POLL_MS         8       /* a keyboard or mouse in use */
#define POLL_IDLE_MS    16      /* a keyboard or mouse, quiet for POLL_ACTIVE_MS: only its first report waits longer */
#define POLL_QUIET_MS   100     /* no keyboard or mouse: only plugging and unplugging is waited for */
#define POLL_ACTIVE_MS  5000
#define IRQ_CHECK_MS    100
#define IRQ_MISSES      8       /* looks that found unannounced events before the interrupt is given up */

/* How long the usb task sleeps between two looks at a controller it has no interrupt for. Locked. */
static uint32_t poll_interval(void)
{
    /* a driver that names no time (a Bluetooth adapter's events) is polled like a quiet keyboard: a wireless
     * mouse would need the fast rate (Planned) */
    uint32_t now = ticks, age = POLL_ACTIVE_MS;
    bool any = false;
    for (unsigned c = 0; c < nclasses; c++) {
        uint32_t last = now - POLL_ACTIVE_MS;
        if (!classes[c]->listening || !classes[c]->listening(&last)) continue;
        any = true;
        if (now - last < age) age = now - last;
    }
    if (!any) return POLL_QUIET_MS;
    return age < POLL_ACTIVE_MS ? POLL_MS : POLL_IDLE_MS;
}

static void usb_task(void *arg)
{
    uint32_t last_scan = 0;
    unsigned misses = 0;
    bool irq = true;
    for (unsigned i = 0; i < nhc; i++) irq = irq && xhci_has_irq(hcs[i]);
    uint32_t poll = POLL_MS;
    for (;;) {
        bool woken = sem_wait_timeout(&wake, irq ? IRQ_CHECK_MS : poll);
        rmutex_lock(&scan_lock);
        usb_lock();
        bool found = false;
        for (unsigned i = 0; i < nhc; i++) found |= xhci_events(hcs[i]);
        if (irq && !woken && found && ++misses == IRQ_MISSES) {
            kprintf("[usb] events arrive without their interrupt: polling from now on\n");
            irq = false;
            for (unsigned i = 0; i < nhc; i++) xhci_irq_distrust(hcs[i]);
        }
        bool ev = false;
        for (unsigned i = 0; i < nhc; i++) ev |= xhci_port_event(hcs[i]);
        ev |= usb_hub_event();
        if (ev || rescan || ticks - last_scan >= 1000) {
            rescan = false;                  /* the periodic look is only a safety net */
            scan_locked(false);
            for (unsigned c = 0; c < nclasses; c++)
                if (classes[c]->service) classes[c]->service();
            usb_log_poll();
            last_scan = ticks;
        }
        poll = poll_interval();
        usb_unlock();
        rmutex_unlock(&scan_lock);
    }
}

void usb_init(void)
{
    bool first = !started;
    if (first) sem_init(&wake, 0);
    started = true;
    /* The class drivers there are by now. In a later call: the ones loaded as modules since, when USB was started
     * for the system disk before any module could be read (usb_class_add() brings their devices up). */
    drivers_start_all(DRIVER_USB);
    if (!first) return;
    xhci_pci_probe();
    if (!nhc) return;
    usb_lock();
    usb_msleep(100);            /* after the controller reset, ports need a moment to report their devices */
    usb_poll_locked();
    scan_locked(true);
    usb_unlock();
    task_create("usb", usb_task, NULL, 8192, 3, NULL);
}

/* Boot from USB: find and open the root view (usb_root_find). The stick may report itself a little after
 * the controller starts, and behind a hub later still: rescan until it is there or the time is over.
 * The boot disk (disk_guid) is taken as soon as it is there. A copy of it (same GUID) that is seen by then
 * makes both be refused; one that reports later is not noticed. While the disk is missing, and without a
 * GUID (development: the first disk that fits), the choice waits for the set of disks to settle
 * (SETTLE_MIN_MS since the start and no disk appearing for SETTLE_QUIET_MS). */
#define SETTLE_MIN_MS   1000
#define SETTLE_QUIET_MS 500
const struct blockdev *usb_root_wait(const uint8_t *disk_guid, uint32_t timeout_ms)
{
    usb_choosing_boot_disk = true;
    usb_init();
    uint64_t start = platform_time_us(), changed = start;
    unsigned seen = 0;
    bool news = false;                      /* disks appeared since the last look */
    if (timeout_ms < SETTLE_MIN_MS + SETTLE_QUIET_MS) timeout_ms = SETTLE_MIN_MS + SETTLE_QUIET_MS;
    for (; nhc; usb_msleep(20)) {
        uint64_t now = platform_time_us();
        if (usb_disk_count() != seen) { seen = usb_disk_count(); changed = now; news = true; }
        bool settled = now - start >= SETTLE_MIN_MS * 1000ull && now - changed >= SETTLE_QUIET_MS * 1000ull;
        if (settled || (disk_guid && news)) {
            news = false;
            const struct blockdev *dev = usb_root_find(disk_guid);
            if (dev) {
                usb_choosing_boot_disk = false;
                return dev;
            }
        }
        if (now - start > (uint64_t)timeout_ms * 1000) break;
        rmutex_lock(&scan_lock);
        usb_lock();
        usb_poll_locked();
        scan_locked(true);
        usb_unlock();
        rmutex_unlock(&scan_lock);
    }
    if (nhc && disk_guid) usb_root_explain(disk_guid);
    usb_choosing_boot_disk = false;
    return NULL;
}

static unsigned list(unsigned h, struct usb_dev *d)
{
    unsigned n = 1;
    printf("controller %u port %s (USB %c): %04x:%04x %s speed%s\n", h, d->path, xhci_port_usb3(hcs[h], d->root_port) ? '3' : '2',
           d->vendor, d->product, speed_name(d->speed), d->hub_ports ? ", hub" : d->ndrv ? "" : ", no driver");
    for (unsigned p = 1; p <= d->hub_ports; p++)
        if (d->child[p]) n += list(h, d->child[p]);
    return n;
}

static int hardware(char *b, int max, unsigned h, const struct usb_dev *d)
{
    int n = 0;
    if (d->hub_ports && n < max)
        n += ksnprintf(b, (size_t)max, "usb %u-%s %04x:%04x 09.00.00 kernel started\n", h, d->path, d->vendor, d->product);
    for (unsigned i = 0; !d->hub_ports && i < d->nseen && n < max; i++)
        n += ksnprintf(b + n, (size_t)(max - n), "usb %u-%s %04x:%04x %02x.%02x.%02x %s%s\n", h, d->path, d->vendor, d->product,
                       d->seen[i].class, d->seen[i].subclass, d->seen[i].protocol,
                       !d->seen[i].driver ? "- none" : d->seen[i].driver == msc_class.name ? "kernel" : d->seen[i].driver,
                       d->seen[i].driver ? " started" : "");
    for (unsigned p = 1; p <= d->hub_ports && p <= USB_HUB_PORTS && n < max; p++)
        if (d->child[p]) n += hardware(b + n, max - n, h, d->child[p]);
    return n;
}

int usb_hardware(char *b, int max)
{
    int n = 0;
    usb_lock();
    for (unsigned h = 0; h < nhc; h++)
        for (unsigned p = 1; p <= MAX_PORTS; p++)
            if (port_dev[h][p] && n < max) n += hardware(b + n, max - n, h, port_dev[h][p]);
    usb_unlock();
    return n;
}

APP(lsusb, "", "list USB devices")
{
    unsigned n = 0;
    usb_lock();
    for (unsigned h = 0; h < nhc; h++)
        for (unsigned p = 1; p <= MAX_PORTS; p++)
            if (port_dev[h][p]) n += list(h, port_dev[h][p]);
    usb_unlock();
    if (!nhc) printf("no USB controller\n");
    else if (!n) printf("no USB devices\n");
    if (nhc) {
        usb_lock();
        struct usb_wait_stats w = xhci_wait_stats();
        usb_unlock();
        printf("transfers waited for: %llu, %llu us spinning, %llu us in %llu sleeps%s\n", (unsigned long long)w.transfers,
               (unsigned long long)w.spin_us, (unsigned long long)w.sleep_us, (unsigned long long)w.sleeps,
               w.lost_irq ? ", interrupt lost" : "");
    }
    return 0;
}
