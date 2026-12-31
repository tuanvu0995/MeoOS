/* virtio-mmio transport (modern, version 2): the devices sit in VIRTIO_SLOTS register blocks of 0x200 bytes
 * at VIRTIO_BASE (soc.h). QEMU must run with -global virtio-mmio.force-legacy=false. */
#include "kernel.h"
#include "soc.h"
#include "virtio.h"

#define V_MAGIC         0x000
#define V_VERSION       0x004
#define V_DEVID         0x008
#define V_DEVFEAT       0x010
#define V_DEVFSEL       0x014
#define V_DRVFEAT       0x020
#define V_DRVFSEL       0x024
#define V_QSEL          0x030
#define V_QMAX          0x034
#define V_QNUM          0x038
#define V_QREADY        0x044
#define V_QNOTIFY       0x050
#define V_INTSTATUS     0x060
#define V_INTACK        0x064
#define V_STATUS        0x070
#define V_QDESCLO       0x080
#define V_QDESCHI       0x084
#define V_QAVAILLO      0x090
#define V_QAVAILHI      0x094
#define V_QUSEDLO       0x0a0
#define V_QUSEDHI       0x0a4
#define V_CONFIG        0x100
#define V_MAGIC_VALUE   0x74726976u     /* "virt" */

static bool mmio_find(unsigned device_id, unsigned nth, struct virtio_dev *d)
{
    for (unsigned i = 0; i < VIRTIO_SLOTS; i++) {
        uintptr_t base = VIRTIO_BASE + 0x200u * i;
        if (mmio_read32(base + V_MAGIC) != V_MAGIC_VALUE || mmio_read32(base + V_DEVID) != device_id) continue;
        if (mmio_read32(base + V_VERSION) != 2) {
            kprintf("[virtio] slot %u is a legacy device: start QEMU with -global virtio-mmio.force-legacy=false\n", i);
            continue;
        }
        if (nth--) continue;
        memset(d, 0, sizeof(*d));
        d->base = base;
        d->irq = (int)(IRQ_VIRTIO0 + i);
        return true;
    }
    return false;
}

bool virtio_slot_id(unsigned slot, unsigned *id)
{
    if (slot >= VIRTIO_SLOTS) return false;
    uintptr_t base = VIRTIO_BASE + 0x200u * slot;
    *id = mmio_read32(base + V_MAGIC) == V_MAGIC_VALUE ? mmio_read32(base + V_DEVID) : 0;
    return true;
}

static bool mmio_begin(struct virtio_dev *d, uint32_t want, uint32_t *got)
{
    uintptr_t base = d->base;
    mmio_write32(base + V_STATUS, 0);
    mmio_write32(base + V_STATUS, VS_ACK);
    mmio_write32(base + V_STATUS, VS_ACK | VS_DRIVER);
    mmio_write32(base + V_DEVFSEL, 0);
    uint32_t feat = mmio_read32(base + V_DEVFEAT) & want;
    mmio_write32(base + V_DRVFSEL, 0);
    mmio_write32(base + V_DRVFEAT, feat);
    mmio_write32(base + V_DRVFSEL, 1);
    mmio_write32(base + V_DRVFEAT, 1);                    /* VIRTIO_F_VERSION_1 (bit 32) */
    mmio_write32(base + V_STATUS, VS_ACK | VS_DRIVER | VS_FEATURES_OK);
    if (!(mmio_read32(base + V_STATUS) & VS_FEATURES_OK)) return false;
    if (got) *got = feat;
    return true;
}

static bool mmio_queue_attach(struct virtq *q)
{
    uintptr_t base = q->dev->base;
    mmio_write32(base + V_QSEL, q->index);
    if (mmio_read32(base + V_QMAX) < q->num) return false;
    uint64_t desc = virt_to_phys((const void *)q->desc), avail = virt_to_phys((const void *)q->avail),
             used = virt_to_phys((const void *)q->used);
    mmio_write32(base + V_QNUM, q->num);
    mmio_write32(base + V_QDESCLO, (uint32_t)desc);   mmio_write32(base + V_QDESCHI, (uint32_t)(desc >> 32));
    mmio_write32(base + V_QAVAILLO, (uint32_t)avail); mmio_write32(base + V_QAVAILHI, (uint32_t)(avail >> 32));
    mmio_write32(base + V_QUSEDLO, (uint32_t)used);   mmio_write32(base + V_QUSEDHI, (uint32_t)(used >> 32));
    mmio_write32(base + V_QREADY, 1);
    return true;
}

static void mmio_ready(struct virtio_dev *d)
{
    mmio_write32(d->base + V_STATUS, VS_ACK | VS_DRIVER | VS_FEATURES_OK | VS_DRIVER_OK);
    __sync_synchronize();
}

static uint32_t mmio_irq_ack(struct virtio_dev *d)
{
    uint32_t s = mmio_read32(d->base + V_INTSTATUS);
    mmio_write32(d->base + V_INTACK, s);
    return s;
}

/* One interrupt line per slot. The platform's interrupt code calls virtio_mmio_isr() for those lines. */
static struct { int irq; void (*handler)(void *); void *arg; } handlers[8];
static int nhandlers;

static bool mmio_irq_request(struct virtio_dev *d, void (*handler)(void *arg), void *arg)
{
    if (nhandlers == (int)(sizeof(handlers) / sizeof(handlers[0]))) return false;
    irq_state_t f = arch_irq_save();
    handlers[nhandlers].irq = d->irq;
    handlers[nhandlers].handler = handler;
    handlers[nhandlers].arg = arg;
    nhandlers++;
    arch_irq_restore(f);
    platform_irq_enable((unsigned)d->irq);
    return true;
}

void virtio_mmio_isr(unsigned irq)
{
    for (int i = 0; i < nhandlers; i++)
        if (handlers[i].irq == (int)irq) handlers[i].handler(handlers[i].arg);
}

static uint8_t  mmio_cfg_r8(struct virtio_dev *d, unsigned off)  { return mmio_read8(d->base + V_CONFIG + off); }
static uint16_t mmio_cfg_r16(struct virtio_dev *d, unsigned off) { return mmio_read16(d->base + V_CONFIG + off); }
static uint32_t mmio_cfg_r32(struct virtio_dev *d, unsigned off) { return mmio_read32(d->base + V_CONFIG + off); }
static void     mmio_cfg_w8(struct virtio_dev *d, unsigned off, uint8_t v) { mmio_write8(d->base + V_CONFIG + off, v); }

static void mmio_kick(struct virtq *q) { mmio_write32(q->dev->base + V_QNOTIFY, q->index); }

const struct virtio_transport virtio_mmio_transport = {
    .find = mmio_find, .begin = mmio_begin, .ready = mmio_ready,
    .irq_request = mmio_irq_request, .irq_ack = mmio_irq_ack,
    .cfg_r8 = mmio_cfg_r8, .cfg_r16 = mmio_cfg_r16, .cfg_r32 = mmio_cfg_r32, .cfg_w8 = mmio_cfg_w8,
    .kick = mmio_kick, .queue_attach = mmio_queue_attach,
};
