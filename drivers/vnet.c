/* virtio-net (modern, any transport: see virtio.h): an Ethernet interface for the network device layer (include/netdev.h).
 * QEMU: -netdev user,id=n0 -device virtio-net-device,netdev=n0 (ARM64) or virtio-net-pci (amd64)
 * Receive is interrupt driven (the ISR wakes the "vnet" task); transmit completions are collected on the
 * next transmit, without interrupts. No offloads are negotiated, so every frame is a plain Ethernet frame
 * behind a 12-byte virtio header. */
#include "kernel.h"
#include "virtio.h"
#include "netdev.h"
#include "driver.h"

#define F_MAC       (1u << 5)       /* the device has a MAC address in its config space */
#define F_STATUS    (1u << 16)      /* ... and a link status field */
#define HDR         12              /* struct virtio_net_hdr_v1, all zero: no checksum or segmentation offload */
#define FRAME_MAX   1514
#define BUF_SIZE    1536
#define RX_N        32
#define TX_N        16

static struct {
    struct virtio_dev dev;
    uint32_t features;
    struct virtq rx, tx;
    uint8_t *rx_buf, *tx_buf;       /* RX_N and TX_N buffers of BUF_SIZE */
    uint16_t tx_free[TX_N];
    int tx_nfree;
    sem_t wake;
} vn;
static struct netdev dev;

static bool link_now(void)
{
    if (!(vn.features & F_STATUS)) return true;
    return virtio_cfg_r16(&vn.dev, 6) & 1;
}

static void tx_reclaim(void)
{
    uint32_t id;
    while (virtq_take(&vn.tx, &id, NULL))
        if (id < TX_N && vn.tx_nfree < TX_N) vn.tx_free[vn.tx_nfree++] = (uint16_t)id;
}

static int vnet_send(struct netdev *d, const void *frame, size_t len)
{
    if (len > FRAME_MAX) return -1;
    irq_state_t f = arch_irq_save();
    tx_reclaim();
    if (!vn.tx_nfree) { arch_irq_restore(f); return -1; }
    uint16_t id = vn.tx_free[--vn.tx_nfree];
    arch_irq_restore(f);

    uint8_t *b = vn.tx_buf + (size_t)id * BUF_SIZE;
    memset(b, 0, HDR);
    memcpy(b + HDR, frame, len);
    vn.tx.desc[id] = (struct vq_desc){ virt_to_phys(b), HDR + (uint32_t)len, 0, 0 };
    virtq_add(&vn.tx, id);
    virtq_kick(&vn.tx);
    return 0;
}

static void vnet_isr(void *arg)
{
    if (virtio_irq_ack(&vn.dev)) sem_post(&vn.wake);        /* 0: the (shared) line was raised by another device */
}

static void vnet_task(void *arg)
{
    for (;;) {
        sem_wait_timeout(&vn.wake, 1000);       /* the timeout only matters if an interrupt got lost */
        uint32_t id, len;
        bool refilled = false;
        while (virtq_take(&vn.rx, &id, &len)) {
            if (id >= RX_N) continue;
            if (len > HDR && len <= BUF_SIZE) netdev_rx(&dev, vn.rx_buf + (size_t)id * BUF_SIZE + HDR, len - HDR);
            else dev.counters.rx_dropped++;
            virtq_add(&vn.rx, (uint16_t)id);    /* the descriptor still describes this buffer */
            refilled = true;
        }
        if (refilled) virtq_kick(&vn.rx);
        bool link = link_now();
        if (link != dev.link) netdev_set_link(&dev, link);
    }
}

static void vnet_status(struct netdev *d, struct net_info *info) { info->link_mbps = 1000; }

static const struct netdev_ops vnet_ops = { vnet_send, vnet_status };

/* False if QEMU has no virtio-net device */
static bool vnet_start(void)
{
    if (!virtio_find(V_ID_NET, 0, &vn.dev)) return false;
    if (!virtio_begin(&vn.dev, F_MAC | F_STATUS, &vn.features) || !(vn.features & F_MAC)) return false;
    if (!virtio_queue(&vn.rx, &vn.dev, 0, RX_N) || !virtio_queue(&vn.tx, &vn.dev, 1, TX_N)) return false;
    vn.rx_buf = kmalloc_owner((size_t)RX_N * BUF_SIZE, OWNER_KERNEL);
    vn.tx_buf = kmalloc_owner((size_t)TX_N * BUF_SIZE, OWNER_KERNEL);
    if (!vn.rx_buf || !vn.tx_buf) return false;
    sem_init(&vn.wake, 0);
    for (unsigned i = 0; i < RX_N; i++) {
        vn.rx.desc[i] = (struct vq_desc){ virt_to_phys(vn.rx_buf + (size_t)i * BUF_SIZE), BUF_SIZE, VD_WRITE, 0 };
        virtq_add(&vn.rx, (uint16_t)i);
    }
    for (unsigned i = 0; i < TX_N; i++) vn.tx_free[vn.tx_nfree++] = (uint16_t)i;
    VQ_AVAIL_FLAGS(&vn.tx) = 1;                 /* no interrupt for transmitted frames */
    virtio_ready(&vn.dev);
    virtq_kick(&vn.rx);

    dev.driver = "virtio-net";
    dev.type = NET_TYPE_ETHERNET;
    for (unsigned i = 0; i < 6; i++) dev.mac[i] = virtio_cfg_r8(&vn.dev, i);
    dev.link = link_now();
    dev.ops = &vnet_ops;
    if (netdev_register(&dev) != 0) return false;
    task_mark_essential(task_create("vnet", vnet_task, NULL, 4096, 3, NULL));
    virtio_irq_request(&vn.dev, vnet_isr, NULL);            /* without it the task still polls once a second */
    return true;
}

static const struct driver_device devices[] = { DEVICE_VIRTIO(V_ID_NET) };
DRIVER(vnet, DRIVER_NET, 10, vnet_start, devices);
