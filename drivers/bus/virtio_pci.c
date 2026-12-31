/* virtio-pci transport (modern): the device's register structures are found through the vendor capabilities
 * in PCI configuration space (include/pci.h) and are memory mapped. */
#include "kernel.h"
#include "arch.h"       /* mmio_read8/16/32, mmio_write8/16/32 */
#include "pci.h"
#include "virtio.h"

/* common configuration structure */
#define C_DFSEL     0x00
#define C_DFEAT     0x04
#define C_GFSEL     0x08
#define C_GFEAT     0x0c
#define C_STATUS    0x14
#define C_QSEL      0x16
#define C_QSIZE     0x18
#define C_QENABLE   0x1c
#define C_QNOTIFY   0x1e
#define C_QDESC     0x20
#define C_QAVAIL    0x28
#define C_QUSED     0x30

/* Walk the capability list for the virtio structures (vendor capability, id 9) */
static bool map_caps(const struct pci_dev *p, struct virtio_dev *d)
{
    memset(d, 0, sizeof(*d));
    d->bus_dev = p;
    for (unsigned c = 0; (c = pci_find_cap(p, 9, c)); ) {
        unsigned type = pci_cfg_r8(p, c + 3);
        if (type < 1 || type > 4) continue;
        struct pci_bar b;
        uint8_t *bar = pci_map_bar(p, pci_cfg_r8(p, c + 4), IO_UNCACHED, &b);
        uint32_t off = pci_cfg_r32(p, c + 8), len = pci_cfg_r32(p, c + 12);
        if (!bar || off > b.size || len > b.size - off) continue;    /* a structure outside its BAR is not used */
        uintptr_t a = (uintptr_t)bar + off;
        if (type == 1 && !d->base) d->base = a;
        else if (type == 2 && !d->notify) { d->notify = a; d->notify_mul = pci_cfg_r32(p, c + 16); }
        else if (type == 3 && !d->isr) d->isr = a;
        else if (type == 4 && !d->config) d->config = a;
    }
    return d->base && d->notify && d->isr;
}

/* 0x1040 + id, or a transitional device with the id as its subsystem id */
unsigned virtio_pci_id(const struct pci_dev *p)
{
    if (p->vendor != 0x1af4 || p->device < 0x1000 || p->device >= 0x1080) return 0;
    return p->device >= 0x1040 ? p->device - 0x1040u : pci_cfg_r16(p, 0x2e);
}

static bool vp_find(unsigned device_id, unsigned nth, struct virtio_dev *d)
{
    static const struct pci_match virtio = { 0x1af4, PCI_ANY, PCI_ANY, PCI_ANY, PCI_ANY };
    const struct pci_dev *p;
    for (unsigned i = 0; (p = pci_find(&virtio, i)); i++) {
        if (virtio_pci_id(p) != device_id) continue;
        if (nth--) continue;
        pci_enable(p);
        if (map_caps(p, d)) return true;
        kprintf("[virtio] PCI device %02x:%02x.%u has no usable modern interface\n", p->bus, PCI_DEV(p), PCI_FN(p));
        return false;
    }
    return false;
}

static bool vp_begin(struct virtio_dev *d, uint32_t want, uint32_t *got)
{
    uintptr_t c = d->base;
    mmio_write8(c + C_STATUS, 0);
    for (int i = 0; i < 100000 && mmio_read8(c + C_STATUS); i++) { }      /* reset is complete when it reads 0 */
    mmio_write8(c + C_STATUS, VS_ACK);
    mmio_write8(c + C_STATUS, VS_ACK | VS_DRIVER);
    mmio_write32(c + C_DFSEL, 0);
    uint32_t feat = mmio_read32(c + C_DFEAT) & want;
    mmio_write32(c + C_GFSEL, 0);
    mmio_write32(c + C_GFEAT, feat);
    mmio_write32(c + C_GFSEL, 1);
    mmio_write32(c + C_GFEAT, 1);                         /* VIRTIO_F_VERSION_1 (bit 32) */
    mmio_write8(c + C_STATUS, VS_ACK | VS_DRIVER | VS_FEATURES_OK);
    if (!(mmio_read8(c + C_STATUS) & VS_FEATURES_OK)) return false;
    if (got) *got = feat;
    return true;
}

static void w64(uintptr_t a, uint64_t v) { mmio_write32(a, (uint32_t)v); mmio_write32(a + 4, (uint32_t)(v >> 32)); }

static bool vp_queue_attach(struct virtq *q)
{
    uintptr_t c = q->dev->base;
    mmio_write16(c + C_QSEL, (uint16_t)q->index);
    if (mmio_read16(c + C_QSIZE) < q->num) return false;
    mmio_write16(c + C_QSIZE, (uint16_t)q->num);
    w64(c + C_QDESC, virt_to_phys((const void *)q->desc));
    w64(c + C_QAVAIL, virt_to_phys((const void *)q->avail));
    w64(c + C_QUSED, virt_to_phys((const void *)q->used));
    q->kick = q->dev->notify + (uintptr_t)mmio_read16(c + C_QNOTIFY) * q->dev->notify_mul;
    mmio_write16(c + C_QENABLE, 1);
    return true;
}

static void vp_ready(struct virtio_dev *d)
{
    mmio_write8(d->base + C_STATUS, VS_ACK | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK);
    __sync_synchronize();
}

/* The legacy INTx line (shared with other devices; the handler finds out with virtio_irq_ack()). MSI-X is
 * not used: it would need a vector per queue programmed into the common configuration structure. */
static bool vp_irq_request(struct virtio_dev *d, void (*handler)(void *arg), void *arg)
{
    return pci_irq_request(d->bus_dev, handler, arg) >= 0;
}

static uint32_t vp_irq_ack(struct virtio_dev *d) { return mmio_read8(d->isr); }     /* reading clears it */

static uint8_t  vp_cfg_r8(struct virtio_dev *d, unsigned off)  { return mmio_read8(d->config + off); }
static uint16_t vp_cfg_r16(struct virtio_dev *d, unsigned off) { return mmio_read16(d->config + off); }
static uint32_t vp_cfg_r32(struct virtio_dev *d, unsigned off) { return mmio_read32(d->config + off); }
static void     vp_cfg_w8(struct virtio_dev *d, unsigned off, uint8_t v) { mmio_write8(d->config + off, v); }

static void vp_kick(struct virtq *q) { mmio_write16(q->kick, (uint16_t)q->index); }

/* A shared memory region (vendor capability type 8, struct virtio_pci_cap64): a part of a BAR, not mapped here */
static bool vp_shm_region(struct virtio_dev *d, unsigned id, uint64_t *phys, uint64_t *len)
{
    const struct pci_dev *p = d->bus_dev;
    for (unsigned c = 0; (c = pci_find_cap(p, 9, c)); ) {
        if (pci_cfg_r8(p, c + 3) != 8 || pci_cfg_r8(p, c + 5) != id) continue;
        struct pci_bar bar;
        uint64_t off = pci_cfg_r32(p, c + 8) | (uint64_t)pci_cfg_r32(p, c + 16) << 32;
        uint64_t n = pci_cfg_r32(p, c + 12) | (uint64_t)pci_cfg_r32(p, c + 20) << 32;
        if (!pci_bar(p, pci_cfg_r8(p, c + 4), &bar) || off > bar.size || n > bar.size - off) return false;
        *phys = bar.addr + off;
        *len = n;
        return true;
    }
    return false;
}

const struct virtio_transport virtio_pci_transport = {
    .find = vp_find, .begin = vp_begin, .ready = vp_ready,
    .irq_request = vp_irq_request, .irq_ack = vp_irq_ack,
    .cfg_r8 = vp_cfg_r8, .cfg_r16 = vp_cfg_r16, .cfg_r32 = vp_cfg_r32, .cfg_w8 = vp_cfg_w8,
    .kick = vp_kick, .queue_attach = vp_queue_attach,
    .shm_region = vp_shm_region,
};
