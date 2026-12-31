/* virtio (modern, version 1) for the drivers in drivers/: split virtqueues and a small transport interface.
 * The transport is how the device's registers are reached: virtio-mmio (drivers/bus/virtio_mmio.c, ARM64 QEMU
 * virt) or virtio-pci (drivers/bus/virtio_pci.c, amd64 PC). A platform names the ones it builds in SOC_SRCS
 * (soc/<soc>/soc.mk). Each transport is a table of functions, so both can be in one kernel: virtio_find() looks
 * on the machine's primary transport (mmio where it is built, else PCI), virtio_find_pci() on PCI for a device
 * that needs it (the GPU: shared memory regions). The drivers are the same on every machine. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define V_ID_NET        1
#define V_ID_BLOCK      2
#define V_ID_RNG        4
#define V_ID_GPU        16
#define V_ID_INPUT      18
#define V_ID_SOUND      25

#define VS_ACK          1
#define VS_DRIVER       2
#define VS_DRIVER_OK    4
#define VS_FEATURES_OK  8

#define VD_NEXT         1
#define VD_WRITE        2               /* the device writes into this buffer */

struct virtio_transport;

/* One device as the transport found it. Drivers treat it as opaque. */
struct virtio_dev {
    const struct virtio_transport *transport;
    uintptr_t base;                     /* mmio: the register block; pci: the common configuration structure */
    uintptr_t notify, isr, config;      /* pci: the other structures (unused by mmio) */
    uint32_t  notify_mul;               /* pci: queue notify address = notify + queue_notify_off * notify_mul */
    const void *bus_dev;                /* pci: the struct pci_dev */
    int       irq;                      /* mmio: the interrupt number of the slot */
};

struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct vq_used_elem { uint32_t id, len; };

/* One split virtqueue. The three rings live in one heap block; ring sizes are powers of two. */
struct virtq {
    struct virtio_dev *dev;
    uintptr_t kick;                     /* pci: where to write the queue index to notify the device */
    unsigned index, num;
    struct vq_desc *desc;
    uint16_t *avail;                    /* flags, idx, ring[num] */
    volatile uint16_t *used;            /* flags, idx, then vq_used_elem ring[num] */
    uint16_t last_used;
};

#define VQ_AVAIL_FLAGS(q)   ((q)->avail[0])
#define VQ_AVAIL_IDX(q)     ((q)->avail[1])
#define VQ_AVAIL_RING(q, i) ((q)->avail[2 + ((i) % (q)->num)])
#define VQ_USED_IDX(q)      ((q)->used[1])
#define VQ_USED_ELEM(q, i)  (((volatile struct vq_used_elem *)((q)->used + 2))[(i) % (q)->num])

/* ---- transports (drivers/bus/virtio_<transport>.c) ----
 * What one transport implements. Drivers call the virtio_*() functions below, never these directly. */
struct virtio_transport {
    bool     (*find)(unsigned device_id, unsigned nth, struct virtio_dev *d);
    bool     (*begin)(struct virtio_dev *d, uint32_t want, uint32_t *got);
    void     (*ready)(struct virtio_dev *d);
    bool     (*irq_request)(struct virtio_dev *d, void (*handler)(void *arg), void *arg);
    uint32_t (*irq_ack)(struct virtio_dev *d);
    uint8_t  (*cfg_r8)(struct virtio_dev *d, unsigned off);
    uint16_t (*cfg_r16)(struct virtio_dev *d, unsigned off);
    uint32_t (*cfg_r32)(struct virtio_dev *d, unsigned off);
    void     (*cfg_w8)(struct virtio_dev *d, unsigned off, uint8_t v);
    void     (*kick)(struct virtq *q);
    bool     (*queue_attach)(struct virtq *q);
    /* NULL if the transport has no shared memory regions */
    bool     (*shm_region)(struct virtio_dev *d, unsigned id, uint64_t *phys, uint64_t *len);
};
extern const struct virtio_transport virtio_mmio_transport, virtio_pci_transport;

/* ---- common (drivers/virtio.c) ---- */
/* The nth (0, 1, ...) modern device with this id. Returns false when there is no such device. */
bool     virtio_find(unsigned device_id, unsigned nth, struct virtio_dev *d);
bool     virtio_find_pci(unsigned device_id, unsigned nth, struct virtio_dev *d);   /* the same, on PCI only */
/* Reset the device and negotiate features: 'want' is what the driver can use (VIRTIO_F_VERSION_1 is added).
 * Returns false if the device refuses; *got receives the low 32 feature bits that are in effect. */
struct pci_dev;
unsigned virtio_pci_id(const struct pci_dev *p);            /* the virtio id of a PCI function, 0: it is no virtio device */
bool     virtio_slot_id(unsigned slot, unsigned *id);       /* mmio: what is in the slot, 0 for nothing. False: no such slot */
bool     virtio_begin(struct virtio_dev *d, uint32_t want, uint32_t *got);
void     virtio_ready(struct virtio_dev *d);                /* DRIVER_OK */
/* Call handler (in interrupt context) when the device raises its interrupt; the handler acknowledges it with
 * virtio_irq_ack(). False if the platform cannot deliver the interrupt: the driver then has to poll. */
bool     virtio_irq_request(struct virtio_dev *d, void (*handler)(void *arg), void *arg);
uint32_t virtio_irq_ack(struct virtio_dev *d);              /* read and acknowledge the interrupt status */
uint8_t  virtio_cfg_r8(struct virtio_dev *d, unsigned off); /* device-specific configuration */
uint16_t virtio_cfg_r16(struct virtio_dev *d, unsigned off);
uint32_t virtio_cfg_r32(struct virtio_dev *d, unsigned off);
void     virtio_cfg_w8(struct virtio_dev *d, unsigned off, uint8_t v);
/* Shared memory region 'id' of the device: its physical address and length. False if it has none. */
bool     virtio_shm_region(struct virtio_dev *d, unsigned id, uint64_t *phys, uint64_t *len);
void     virtq_kick(struct virtq *q);
/* Give the device the rings of q (again, after a reset). False if the device's queue is smaller than q->num. */
bool     virtio_queue_attach(struct virtq *q);
bool virtio_queue(struct virtq *q, struct virtio_dev *d, unsigned index, unsigned num);    /* allocate and attach */
void virtq_add(struct virtq *q, uint16_t desc_id);          /* offer a descriptor chain to the device */
/* Take one finished chain from the used ring: returns false if there is none */
bool virtq_take(struct virtq *q, uint32_t *desc_id, uint32_t *len);
