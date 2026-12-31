/* virtio-input (modern, any transport: see virtio.h): keyboard, tablet and mouse, for the input layer
 * (drivers/input.c, vinput.h).
 *
 * A device has only QN buffers and throws events away when they are all in use. Where the transport delivers the
 * device's interrupt, the handler moves the events into the layer's ring; a device without one is emptied by
 * whoever reads the ring. */
#include "kernel.h"
#include "virtio.h"
#include "vinput.h"
#include "driver.h"
#include "monocypher.h"         /* crypto_wipe */

#define QN 64                       /* buffers offered to a device; half of it if its queue is smaller */
#define DEVICES 4

struct vdev {
    struct virtio_dev dev;
    struct virtq q;
    struct { uint16_t type, code; uint32_t value; } *bufs;
    int kind;                       /* 1 keyboard, 2 pointer */
    int source;                     /* what input_add() gave */
    unsigned qn;                    /* buffers in use */
};

static struct vdev devs[DEVICES];

/* Move what a device has delivered into the ring and give the buffers back. Interrupts masked. Bounded: at
 * most two rounds of the device's buffers per call; what is left is taken by the next call. */
static void drain(void *arg)
{
    struct vdev *d = arg;
    unsigned moved = 0;
    uint32_t id;
    while (moved < 2 * d->qn && virtq_take(&d->q, &id, NULL)) {
        id %= d->qn;
        struct vinput_event e = { .type = d->bufs[id].type, .code = d->bufs[id].code, .value = d->bufs[id].value, .kind = (uint8_t)d->kind };
        input_event(&e);
        /* The event is in the ring now: no copy of it stays in the device's buffer (wiped before the
         * device gets the buffer back, never after) or on this stack. */
        crypto_wipe(&d->bufs[id], sizeof(d->bufs[id]));
        crypto_wipe(&e, sizeof(e));
        virtq_add(&d->q, (uint16_t)id);     /* give the buffer back */
        moved++;
    }
    if (!moved) return;
    virtq_kick(&d->q);
    input_moved(d->source, moved);
}

/* Interrupt context. The line may be shared with other devices: if the interrupt is not ours, leave the
 * queue alone. */
static void vinput_isr(void *arg)
{
    struct vdev *d = arg;
    if (virtio_irq_ack(&d->dev)) input_interrupt(d->source);
}

/* Does the device report events of this type? Read from its configuration space. */
static bool has_events(struct virtio_dev *dev, uint8_t type)
{
    /* Both selectors are written for every question: a read replaces the whole configuration space, and after
     * a question the device had no answer to, the selector there is zero. */
    virtio_cfg_w8(dev, 0, 0x11);            /* select = CFG_EV_BITS */
    virtio_cfg_w8(dev, 1, type);            /* subsel = the event type */
    return virtio_cfg_r8(dev, 2) != 0;      /* size of the bitmap of codes, 0 = none */
}

static bool setup(struct vdev *d)
{
    if (!virtio_begin(&d->dev, 0, NULL)) return false;
    /* we tell a keyboard from a pointer by the axes: a tablet has absolute ones, a mouse only relative ones */
    d->kind = has_events(&d->dev, 3 /* EV_ABS */) || has_events(&d->dev, 2 /* EV_REL */) ? 2 : 1;
    d->bufs = kmalloc_owner(sizeof(*d->bufs) * QN, OWNER_KERNEL);
    if (!d->bufs) return false;
    d->qn = QN;
    if (!virtio_queue(&d->q, &d->dev, 0, d->qn)) {
        d->qn = QN / 2;
        if (!virtio_queue(&d->q, &d->dev, 0, d->qn)) { kfree(d->bufs); return false; }
    }
    for (unsigned i = 0; i < d->qn; i++) {
        d->q.desc[i] = (struct vq_desc){ virt_to_phys(&d->bufs[i]), 8, VD_WRITE, 0 };
        virtq_add(&d->q, (uint16_t)i);
    }
    /* The device raises nothing before virtio_ready(), and the layer calls drain() only once it has the source */
#ifdef VINPUT_POLLED                    /* test builds: use the polled path although an interrupt is available */
    bool irq = false;
    (void)vinput_isr;
#else
    bool irq = virtio_irq_request(&d->dev, vinput_isr, d);
#endif
    if (!irq) VQ_AVAIL_FLAGS(&d->q) = 1;    /* polled: no interrupt wanted */
    d->source = input_add(&(struct input_source){ .drain = drain, .arg = d, .kind = (uint8_t)d->kind, .irq = irq,
                                                  .buffers = (uint16_t)d->qn });
    if (d->source < 0) return false;        /* the queue stays as it is: the device is never made ready */
    virtio_ready(&d->dev);
    virtq_kick(&d->q);
    return true;
}

/* False if QEMU has no virtio-input device */
static bool vinput_start(void)
{
    unsigned n = 0;
    for (unsigned nth = 0; n < DEVICES && virtio_find(V_ID_INPUT, nth, &devs[n].dev); nth++)
        if (setup(&devs[n])) n++;
    return n > 0;
}

static const struct driver_device devices[] = { DEVICE_VIRTIO(V_ID_INPUT) };
DRIVER(vinput, DRIVER_INPUT, 10, vinput_start, devices);
