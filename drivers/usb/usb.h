/* USB host stack: xHCI controller driver, device enumeration, HID boot keyboard/mouse and mass storage.
 * See docs/drivers/usb.md. Everything here is architecture-neutral; the only file that knows how the controller
 * is found is xhci_pci.c.
 *
 * Locking: one lock (usb_lock) covers every controller, device and transfer. Functions marked "locked"
 * expect the caller to hold it; the block device and input entry points take it themselves. Whoever
 * waits for a transfer processes the controller's event ring, so the stack works before the scheduler
 * runs (the root filesystem is mounted that early); a long wait sleeps, until the interrupt where
 * there is one. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "retry.h"

struct xhci;
struct usb_dev;
struct blockdev;

/* ---- for the rest of the kernel ---- */
/* Find controllers, enumerate what is plugged in. Safe to call again: then it only starts the class drivers that
 * were loaded since (include/driver.h, DRIVER_USB). */
void usb_init(void);
/* Disks (usb_msc.c). The nth disk, counted over the disks present; 512-byte sectors. Reading is allowed on
 * every disk, for the partition table reader. 0 or -1. */
unsigned usb_disk_count(void);
uint64_t usb_disk_sectors(unsigned nth);
bool usb_disk_read_only(unsigned nth);                 /* write protected: every write answers BLK_EROFS */
int  usb_disk_read_lba(unsigned nth, uint64_t lba, void *buf, uint32_t sectors);
/* The root view: the one window on a USB disk that the kernel lives on, [first_lba, first_lba + sectors)
 * of disk nth (sectors 0 = to the end of the disk). Opened once; returns its block device (include/hal.h:
 * 512-byte sectors counted from the start of the view) or NULL. The other calls are the disk half of
 * struct update_port (update.h) for that view, in bytes from its start. */
const struct blockdev *usb_root_open(unsigned nth, uint64_t first_lba, uint64_t sectors);
void usb_root_keep_blank(void);                     /* the open view gets BLK_KEEP_BLANK */
/* Bit 48 of the MeoOS partition's GPT attributes (the type's own bits): a blank partition may be formatted at the
 * first start. Without it a boot disk's partition is never formatted by itself (tools/mkgpt.py sets it). */
#define USB_C3OS_ATTR_FORMAT_BLANK (1ull << 48)
/* Pick and open the root view (usb_root.c): the MeoOS partition of the disk whose GPT disk GUID is
 * disk_guid (16 bytes as stored on disk), nothing else. disk_guid NULL (no loader, QEMU development): the
 * first disk with a MeoOS partition, else the first disk without a partition table, whole. */
const struct blockdev *usb_root_find(const uint8_t *disk_guid);
/* usb_init(), then usb_root_find() again and again until it succeeds or timeout_ms is over */
const struct blockdev *usb_root_wait(const uint8_t *disk_guid, uint32_t timeout_ms);
const uint8_t *qemu_boot_disk_guid(void);           /* drivers/qemu_bootdisk.c: a boot disk GUID from QEMU's command line, or NULL */
void usb_root_explain(const uint8_t *disk_guid);    /* logs why usb_root_find() found nothing on this disk */
/* A partition of the boot disk by GPT type (and partition GUID, if given), under the same rules as the root:
 * exactly one disk with that disk GUID, a table that passes its checksums, no overlap. Disk number or -1. */
int usb_boot_partition(const uint8_t *disk_guid, const uint8_t type[16], const uint8_t *unique, uint64_t *first, uint64_t *count);
const uint8_t *usb_root_guid(void);                 /* GPT disk GUID of the root view's disk; NULL: none, or a disk without GPT */
/* GPT partition type of the MeoOS partition, 18443b15-07ab-4dae-8991-ee8e8c72ff56, in on-disk byte order */
#define USB_C3OS_PART_TYPE { 0x15, 0x3b, 0x44, 0x18, 0xab, 0x07, 0xae, 0x4d, 0x89, 0x91, 0xee, 0x8e, 0x8c, 0x72, 0xff, 0x56 }
int      usb_root_read(uint64_t addr, void *buf, uint32_t len);
int      usb_root_sys_write(uint64_t addr, const void *buf, uint32_t len);
void     usb_root_protect_system(uint64_t end);
void     usb_root_lock_readonly(uint64_t start, uint64_t end);
uint32_t usb_root_refused_writes(void);
int      usb_root_shutdown(void);                   /* for block_shutdown(): last flush; no writes afterwards */
/* The only other thing the kernel may write on a USB disk: one extent of the disk the root view is on (or
 * of disk nth, if there is no root view), opened once. For the kernel log file on the boot stick
 * (usb_log.c). Sectors count from the start of the extent; flush: SYNCHRONIZE CACHE after the write. */
bool usb_log_open(unsigned nth, uint64_t first_lba, uint64_t sectors);
int  usb_log_write(uint64_t sector, const void *buf, uint32_t count, bool flush);
/* The kernel log file on the boot stick (usb_log.c). Attach: find SENOS/KERNEL.LOG on the EFI system
 * partition (esp_guid: that partition's GUID, or NULL for the first one) of the disk with this GPT disk GUID;
 * false, and nothing is ever written, if the disk, the file or its layout is not as expected. After
 * that the usb task copies new kernel log lines to it about once a second (usb_log_poll), through
 * usb_log_bytes(), the one function that appends to the file. */
bool usb_log_attach(const uint8_t *disk_guid, const uint8_t *esp_guid);
void usb_log_bytes(const char *text, size_t n);
void usb_log_poll(void);
void usb_log_flush(void);                           /* the same from any task, for shutting down */

/* ---- descriptors (USB 2.0 chapter 9) ---- */
#define USB_DT_DEVICE       1
#define USB_DT_CONFIG       2
#define USB_DT_STRING       3
#define USB_DT_INTERFACE    4
#define USB_DT_ENDPOINT     5
#define USB_DT_SS_EP_COMP   0x30

#define USB_EP_CONTROL      0
#define USB_EP_ISOC         1
#define USB_EP_BULK         2
#define USB_EP_INTR         3

enum { USB_SPEED_FULL = 1, USB_SPEED_LOW = 2, USB_SPEED_HIGH = 3, USB_SPEED_SUPER = 4 };   /* xHCI port speed ids */

struct usb_ep_info {            /* one endpoint of an interface, from the configuration descriptor */
    uint8_t  addr;              /* bEndpointAddress: number | 0x80 for IN */
    uint8_t  type;              /* USB_EP_* */
    uint16_t mps;               /* wMaxPacketSize */
    uint8_t  interval;          /* bInterval */
    uint8_t  burst;             /* SuperSpeed: bMaxBurst */
};

#define USB_MAX_EP      8       /* endpoints kept per interface (a Wi-Fi chip has eight bulk ones) */

struct usb_iface {
    uint8_t num, class, subclass, protocol;
    uint16_t vendor, product;   /* of the device: for drivers of a vendor's own interface (class ff) */
    bool bt_proxy;              /* a HID interface of a Bluetooth controller (Apple's HID proxy): left alone */
    uint8_t nep;
    struct usb_ep_info ep[USB_MAX_EP];
    /* the whole configuration descriptor it is part of, for class-specific descriptors (CDC): only during attach */
    const uint8_t *cfg;
    uint16_t cfg_len;
};

/* A Bluetooth controller's HCI interface: wireless, RF, Bluetooth; Broadcom and Apple also use the vendor's
 * class for it. Apple's controllers in Macs also show the HID interfaces of their "HID proxy" mode, the
 * keyboard and mouse the firmware uses before a system takes over: those are not a keyboard and mouse here. */
static inline bool usb_is_bt_hci(uint8_t class, uint8_t subclass, uint8_t protocol, uint16_t vendor)
{
    return subclass == 1 && protocol == 1 && (class == 0xE0 || (class == 0xFF && (vendor == 0x0a5c || vendor == 0x05ac)));
}

/* ---- transfer results ---- */
#define USB_OK          0
#define USB_ERR         (-1)    /* transaction error, babble, controller refused */
#define USB_STALL       (-2)    /* the endpoint answered STALL (the stack has already reset the endpoint) */
#define USB_TIMEOUT     (-3)
#define USB_GONE        (-4)    /* the device was unplugged */

/* ---- a device (one xHCI slot) ---- */
struct usb_ep;                  /* private to xhci.c */
#define USB_MAX_IFACE   4
extern bool usb_quiet;          /* a retry: failures already said are not said again */
#define USB_HUB_PORTS   15      /* ports used per hub (a route string holds 4 bits per hub) */
#define USB_HUB_DEPTH   5       /* hubs between a device and the root port, the limit of USB itself */
struct usb_dev {
    struct xhci *hc;
    uint8_t  slot, speed;
    uint8_t  port;              /* the port it is plugged into: on its parent hub, or a root port */
    bool     gone;              /* unplugged: transfers fail with USB_GONE */
    bool     stuck;             /* the controller may still use its memory: none of it is freed */
    uint8_t  cc;                /* xHCI completion code of the last transfer or command that failed (0: a timeout), for logs */
    uint16_t vendor, product;
    char     path[2 * USB_HUB_DEPTH + 4];      /* for messages: root port, then hub ports, e.g. "5.1.2" */
    /* where it is in the tree (set by xhci_dev_open, they go into the slot context) */
    struct usb_dev *parent;     /* the hub, NULL on a root port */
    uint8_t  root_port, depth;  /* depth: number of hubs above it */
    uint32_t route;             /* xHCI route string */
    uint8_t  tt_slot, tt_port;  /* low/full speed behind a high-speed hub: that hub's slot and port */
    /* a hub: hub_ports != 0 */
    uint8_t  hub_ports, hub_ttt;
    uint16_t hub_power_ms;
    uint8_t  hub_ep;            /* status change endpoint, 0 if it has none */
    uint8_t *hub_buf;
    bool     hub_changed, hub_listening, hub_poll;     /* see usb_hub.c */
    uint8_t  hub_idle;          /* scans since its ports were last looked at */
    uint16_t child_failed;      /* bitmap by port: enumeration failed, wait for a re-plug or the next retry */
    struct usb_retry child_retry[USB_HUB_PORTS + 1];
    struct usb_dev *child[USB_HUB_PORTS + 1];
    void    *out_ctx, *in_ctx;  /* xHCI device and input contexts */
    uint64_t in_phys;
    struct usb_ep *ep[32];      /* by device context index: 1 = control, 2n = OUT n, 2n+1 = IN n */
    struct { void (*detach)(void *priv); void *priv; } drv[USB_MAX_IFACE];
    unsigned ndrv;
    struct usb_iface spare[USB_MAX_IFACE];      /* interfaces no class driver wanted (endpoints not kept) */
    unsigned nspare;
    /* every interface and its driver, NULL for none: only for usb_hardware() */
    struct { uint8_t class, subclass, protocol; const char *driver; } seen[2 * USB_MAX_IFACE];
    unsigned nseen;
};

/* ---- for class drivers: the caller holds the lock ("locked") ---- */
/* Control transfer on endpoint 0. 'data' must come from usb_buf_alloc(). Returns bytes moved in the data stage or USB_*. */
int  usb_control(struct usb_dev *d, uint8_t reqtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len);
/* Bulk transfer, waits for the end. 'data' from usb_buf_alloc(). Returns bytes moved or USB_*. */
int  usb_bulk(struct usb_dev *d, uint8_t ep_addr, void *data, uint32_t len, uint32_t timeout_ms);
/* Interrupt IN: ask for one report; done() is called with the lock held when it arrives (possibly from
 * inside another task's transfer), so it must not start control or bulk transfers. It calls
 * usb_intr_start() again to keep listening. */
typedef void (*usb_done_fn)(struct usb_dev *d, void *arg, int status, uint32_t bytes);
int  usb_intr_start(struct usb_dev *d, uint8_t ep_addr, void *data, uint32_t len, usb_done_fn done, void *arg);
int  usb_clear_halt(struct usb_dev *d, uint8_t ep_addr);       /* CLEAR_FEATURE(ENDPOINT_HALT) */
/* From attach: take another interface of the device that no driver wanted (a CDC data interface), switch it to
 * alternate setting 'alt' (SET_INTERFACE) and open the endpoints of that setting, which the caller read from
 * i->cfg. USB_OK, USB_ERR if the interface is not free, or the error of the command. */
int  usb_set_interface(struct usb_dev *d, uint8_t ifnum, uint8_t alt, const struct usb_ep_info *eps, unsigned n);

/* Buffers the controller reads and writes directly (DMA). Zeroed. One of up to 64 KB never crosses a 64 KB
 * boundary, so it can be the data of a single transfer block (a control transfer's data stage). */
void    *usb_buf_alloc(size_t size);
void     usb_buf_free(void *p);
void     usb_buf_release(struct usb_dev *d, void *p); /* a buffer that was given to d: freed unless d is stuck */
uint64_t usb_buf_phys(const void *p);

void usb_lock(void);
void usb_unlock(void);
void usb_poll_locked(void);                         /* process pending events of every controller */
bool usb_dev_unplugged(struct usb_dev *d);          /* its port, or one of a hub above it, lost the connection */
void usb_msleep(uint32_t ms);                       /* sleeps when the scheduler runs, otherwise busy-waits */
bool usb_can_sleep(void);                           /* false: a wait has to spin */
bool usb_may_block(void);                           /* a transfer may be slept on until its interrupt */
void usb_pause(uint32_t ms);                        /* usb_msleep() that lets others use USB meanwhile, if this is
                                                     * the scanner bringing up a device */

/* ---- class drivers ----
 * A driver for a class of devices gives the core one of these with usb_class_add(), from its start function
 * (DRIVER_USB in include/driver.h), and the core calls it with the lock held:
 * match:     does the driver want this interface?
 * attach:    the interface is configured and its endpoints are open. Returns NULL to leave it alone, else
 *            its private data. A device with several configurations runs the first one in which a driver
 *            wants an interface.
 * detach:    the device is gone: release everything, start no transfer.
 * service:   usb task, after each look at the ports: restart endpoints that failed. May be NULL.
 * listening: usb task: true if the driver waits for reports, which a controller without an interrupt must be
 *            polled for. A driver whose reports are a person's input also sets *last to the ticks of the
 *            latest one, for the poll rate. May be NULL.
 * The structure must stay where it is: the core keeps the pointer. */
struct usb_class {
    const char *name;
    bool  (*match)(const struct usb_iface *i);
    void *(*attach)(struct usb_dev *d, const struct usb_iface *i);
    void  (*detach)(void *priv);
    void  (*service)(void);
    bool  (*listening)(uint32_t *last);
};
/* Any task, without the lock. A device that is already plugged in and has no driver yet, with an interface this
 * class wants, is brought up again as if it had just been plugged in (a driver loaded as a module comes after
 * the first look at the ports). False: no room. */
bool usb_class_add(const struct usb_class *c);

int usb_hardware(char *b, int max);     /* the lines of /proc/hardware (kernel/hardware.c) */

/* mass storage is a part of the core: the system disk may be a USB disk */
bool  usb_msc_match(const struct usb_iface *i);
void *usb_msc_attach(struct usb_dev *d, const struct usb_iface *i);
void  usb_msc_detach(void *priv);
void  usb_msc_service(void);                          /* usb task: media put in or pulled (card readers) */
extern bool usb_choosing_boot_disk;                   /* usb.c: usb_root_wait() is numbering the disks */

/* ---- hubs (usb_hub.c), used by usb.c like the root port calls below ---- */
int  usb_hub_setup(struct usb_dev *hub);                        /* before configuring: port count into *hub */
int  usb_hub_start(struct usb_dev *hub);                        /* after configuring: power the ports */
void usb_hub_stop(struct usb_dev *hub);                         /* the hub is gone */
bool usb_hub_due(struct usb_dev *hub);                          /* its ports should be looked at now */
void usb_hub_listen(struct usb_dev *hub);                       /* the ports were looked at: wait for the next change */
bool usb_hub_event(void);                                       /* a hub reported a change since the last call */
bool usb_hub_port_connected(struct usb_dev *hub, unsigned port, bool *changed);
bool usb_hub_port_lost(struct usb_dev *hub, unsigned port);    /* after a reported change; the scan still sees it */
int  usb_hub_port_reset(struct usb_dev *hub, unsigned port);

/* ---- controller driver (xhci.c) and its glue (xhci_pci.c) ---- */
#define USB_MAX_HC      4
void xhci_pci_probe(void);                                      /* find controllers, call usb_hc_add() for each */
/* Reset and run a controller; NULL on failure. dma(arg, on) lets the controller reach memory (PCI bus
 * mastering): the glue leaves it as the firmware had it; the driver turns it off once the firmware has handed
 * the controller over, on again only after the reset, and off for good if the controller fails. */
struct xhci *xhci_start(void *mmio, const char *name, void (*dma)(void *arg, bool on), void *arg);
void xhci_irq_enable(struct xhci *x, bool msi);   /* msi: a message of its own, not a shared line */
void xhci_irq(struct xhci *x);                                  /* acknowledge the interrupt (interrupt context) */
bool xhci_has_irq(const struct xhci *x);
void xhci_irq_distrust(struct xhci *x);             /* it does not arrive: transfers are not slept on */
void usb_hc_add(struct xhci *x);                                /* glue -> core: a running controller */
void usb_wake(void);                                            /* interrupt context: wake the usb task */

unsigned xhci_ports(const struct xhci *x);                      /* root hub ports are numbered 1..n */
bool xhci_port_usb3(const struct xhci *x, unsigned port);
bool xhci_port_event(struct xhci *x);                           /* a port changed since the last call */
bool xhci_port_lost(struct xhci *x, unsigned port);             /* disconnected, or was; acknowledges nothing */
/* Acknowledge the port's change bits. Returns true if a device is connected; *changed if it was (re)plugged. */
bool xhci_port_connected(struct xhci *x, unsigned port, bool *changed);
/* Reset/enable the port and return the device's speed (USB_SPEED_*), 0 if it does not come up. */
int  xhci_port_reset(struct xhci *x, unsigned port);
bool xhci_events(struct xhci *x);                               /* process the event ring; true if there were events */
struct usb_wait_stats {                             /* what waiting for transfers has cost since the start */
    uint64_t transfers;                             /* transfers that were waited for */
    uint64_t spin_us;                               /* time the waiting task kept a core busy */
    uint64_t sleep_us;                              /* time it slept instead, */
    uint64_t sleeps;                                /* in this many sleeps */
    bool     lost_irq;                              /* an interrupt was given up for transfers */
};
struct usb_wait_stats xhci_wait_stats(void);        /* USB lock held */

/* A device slot with the default control endpoint open and the device addressed; NULL on failure.
 * 'port' is a port of 'hub', or a root port if hub is NULL. */
struct usb_dev *xhci_dev_open(struct xhci *x, struct usb_dev *hub, unsigned port, int speed);
const char *xhci_cc_name(unsigned cc);                          /* completion code -> text, for logs */
bool xhci_slot_disable(struct usb_dev *d);         /* false: the slot did not stop (d->stuck) */
void xhci_dev_free(struct usb_dev *d);             /* after xhci_slot_disable() and usb_buf_release() */
int  xhci_set_mps0(struct usb_dev *d, unsigned mps);            /* full speed: the real bMaxPacketSize0 */
/* Open the endpoints of the chosen configuration (one Configure Endpoint command; for a hub it also
 * tells the controller the port count). 0 or USB_ERR. */
int  xhci_configure(struct usb_dev *d, const struct usb_ep_info *eps, unsigned n);
