/* virtio: split virtqueues and the calls into the transport tables, the part that does not depend on the
 * transport (see virtio.h) */
#include "kernel.h"
#include "virtio.h"

/* Weak: a machine links only the transports named in its SOC_SRCS, the others are NULL */
extern const struct virtio_transport virtio_mmio_transport __attribute__((weak));
extern const struct virtio_transport virtio_pci_transport __attribute__((weak));

static bool find_on(const struct virtio_transport *t, unsigned id, unsigned nth, struct virtio_dev *d)
{
    if (!t || !t->find(id, nth, d)) return false;
    d->transport = t;
    return true;
}

__attribute__((weak)) bool virtio_slot_id(unsigned slot, unsigned *id) { (void)slot; (void)id; return false; }

bool virtio_find(unsigned id, unsigned nth, struct virtio_dev *d)
{
    return find_on(&virtio_mmio_transport ? &virtio_mmio_transport : &virtio_pci_transport, id, nth, d);
}

bool virtio_find_pci(unsigned id, unsigned nth, struct virtio_dev *d)
{
    return find_on(&virtio_pci_transport, id, nth, d);
}

bool virtio_begin(struct virtio_dev *d, uint32_t want, uint32_t *got) { return d->transport->begin(d, want, got); }
void virtio_ready(struct virtio_dev *d) { d->transport->ready(d); }
bool virtio_irq_request(struct virtio_dev *d, void (*handler)(void *arg), void *arg)
{
    return d->transport->irq_request(d, handler, arg);
}
uint32_t virtio_irq_ack(struct virtio_dev *d) { return d->transport->irq_ack(d); }
uint8_t  virtio_cfg_r8(struct virtio_dev *d, unsigned off)  { return d->transport->cfg_r8(d, off); }
uint16_t virtio_cfg_r16(struct virtio_dev *d, unsigned off) { return d->transport->cfg_r16(d, off); }
uint32_t virtio_cfg_r32(struct virtio_dev *d, unsigned off) { return d->transport->cfg_r32(d, off); }
void     virtio_cfg_w8(struct virtio_dev *d, unsigned off, uint8_t v) { d->transport->cfg_w8(d, off, v); }
void     virtq_kick(struct virtq *q) { q->dev->transport->kick(q); }
bool     virtio_queue_attach(struct virtq *q) { return q->dev->transport->queue_attach(q); }

bool virtio_shm_region(struct virtio_dev *d, unsigned id, uint64_t *phys, uint64_t *len)
{
    return d->transport->shm_region && d->transport->shm_region(d, id, phys, len);
}

bool virtio_queue(struct virtq *q, struct virtio_dev *d, unsigned index, unsigned num)
{
    size_t desc_bytes = sizeof(struct vq_desc) * num;
    size_t avail_bytes = (2 + num + 1) * sizeof(uint16_t);
    size_t used_bytes = 2 * sizeof(uint16_t) + sizeof(struct vq_used_elem) * num + sizeof(uint16_t);
    size_t total = desc_bytes + avail_bytes + 8 + used_bytes + 16;
    uint8_t *block = kmalloc_owner(total, OWNER_KERNEL);
    if (!block) return false;
    memset(block, 0, total);
    uint8_t *mem = (uint8_t *)(((uintptr_t)block + 15) & ~(uintptr_t)15);
    q->dev = d;
    q->index = index;
    q->num = num;
    q->last_used = 0;
    q->desc = (struct vq_desc *)mem;
    q->avail = (uint16_t *)(mem + desc_bytes);
    q->used = (volatile uint16_t *)(((uintptr_t)q->avail + avail_bytes + 3) & ~(uintptr_t)3);
    if (!virtio_queue_attach(q)) { kfree(block); return false; }
    return true;
}

void virtq_add(struct virtq *q, uint16_t desc_id)
{
    VQ_AVAIL_RING(q, VQ_AVAIL_IDX(q)) = desc_id;
    __sync_synchronize();
    VQ_AVAIL_IDX(q) = (uint16_t)(VQ_AVAIL_IDX(q) + 1);
    __sync_synchronize();
}

bool virtq_take(struct virtq *q, uint32_t *desc_id, uint32_t *len)
{
    __sync_synchronize();
    if (q->last_used == VQ_USED_IDX(q)) return false;
    /* The index says the chain is finished; what the device wrote before it (the element, the status byte, the
     * data) must be read after it. A real core may otherwise have read those early and hand out old contents. */
    __sync_synchronize();
    volatile struct vq_used_elem *e = &VQ_USED_ELEM(q, q->last_used);
    if (desc_id) *desc_id = e->id;
    if (len) *len = e->len;
    q->last_used++;
    return true;
}
