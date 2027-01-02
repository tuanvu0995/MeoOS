# Network device layer (netdev)

One interface between link drivers and the TCP/IP stack. A driver (virtio-net, Wi-Fi, ...) never calls lwIP:
it describes itself in a `struct netdev`, registers it, hands received frames to `netdev_rx()` and transmits
what it gets through `ops->send()`. The layer does the rest: lwIP interface, DHCP, ARP, default route,
counters and the status that `ifconfig` and System Settings > Network show.

Header: [`include/netdev.h`](../../include/netdev.h) (drivers), [`sdk/include/netinfo.h`](../../sdk/include/netinfo.h) (apps).
Implementation: `net/netdev.c`. Reference driver: `drivers/vnet.c`; a PCI one with polling: `drivers/e1000e.c`
([e1000e.md](e1000e.md)); a USB one that registers from its own task: `drivers/usb/usb_cdc_ecm.c`
([usb.md](usb.md#usb-ethernet-cdc-ecm)).

## Frames

Complete Ethernet II frames: 6 bytes destination, 6 bytes source, 2 bytes type, payload. No FCS, no minimum
length. Up to `mtu + 14` bytes (`NETDEV_FRAME_MAX` = 1514 with the default MTU). A Wi-Fi driver converts to
and from 802.11 itself (most Wi-Fi chips and blobs already hand over Ethernet frames).

## API

```c
struct netdev_ops {
    int  (*send)(struct netdev *dev, const void *frame, size_t len);    /* required */
    void (*status)(struct netdev *dev, struct net_info *info);          /* optional */
};

struct netdev {
    /* set by the driver before netdev_register() */
    const char *driver;             /* "virtio-net", "esp-wifi" */
    enum net_type type;             /* NET_TYPE_ETHERNET, NET_TYPE_WIFI, NET_TYPE_OTHER */
    uint8_t  mac[6];
    uint16_t mtu;                   /* 0 = 1500 */
    uint16_t metric;                /* route preference, lower wins; 0 = by type (Ethernet 100, Wi-Fi 600) */
    bool     link;                  /* carrier at registration time */
    const struct netdev_ops *ops;
    void    *priv;                  /* for the driver */
    /* owned by the layer */
    char     name[8];               /* "en0", "wl1" */
    struct net_counters counters;
    void    *stack;
    uint8_t *txbuf;
};

int  netdev_register(struct netdev *dev);                   /* 0 or -1 */
void netdev_unregister(struct netdev *dev);
void netdev_set_link(struct netdev *dev, bool up);
void netdev_rx(struct netdev *dev, const void *frame, size_t len);
int  netdev_set_ipv4(struct netdev *dev, uint32_t ip, uint32_t netmask, uint32_t gateway);   /* ip 0 = DHCP */
struct netdev *netdev_get(int index);

int  net_info(int index, struct net_info *out);             /* netinfo.h: status snapshot for apps */
```

## Writing a driver

```c
static struct netdev dev;

static int my_send(struct netdev *d, const void *frame, size_t len)
{
    /* copy the frame into the hardware's transmit queue; 0 = taken, <0 = dropped */
}

static void my_status(struct netdev *d, struct net_info *info)    /* optional, Wi-Fi example */
{
    strlcpy(info->ssid, current_ssid, sizeof(info->ssid));
    info->rssi = -52; info->channel = 6; info->security = 3; info->link_mbps = 72;
}

static const struct netdev_ops my_ops = { my_send, my_status };

static void my_rx_task(void *arg)                 /* woken by the receive interrupt */
{
    for (;;) {
        wait_for_frames();
        while (have_frame()) netdev_rx(&dev, frame_data, frame_len);     /* the layer copies it */
        if (carrier_changed()) netdev_set_link(&dev, carrier());
    }
}

static bool my_start(void)                        /* a task: started through DRIVER(), see below */
{
    dev.driver = "my-nic";
    dev.type = NET_TYPE_ETHERNET;                 /* or NET_TYPE_WIFI */
    memcpy(dev.mac, hardware_mac, 6);
    dev.link = carrier();                         /* Wi-Fi: false until associated */
    dev.ops = &my_ops;
    return netdev_register(&dev) == 0;
}

static const struct driver_device devices[] = { DEVICE_PCI(0x1234, 0x5678) };   /* loaded only if one is there */
DRIVER(my_nic, DRIVER_NET, 30, my_start, devices); /* include/driver.h: platform_net_start() starts every one */
```

Rules:

* **Context.** `netdev_register`, `netdev_unregister`, `netdev_set_link`, `netdev_rx` and `netdev_set_ipv4` are
  called from a task, never from an interrupt handler. An ISR only acknowledges the device and wakes the
  driver's task (`sem_post`). They may also be called from `platform_net_start()` (which runs in the TCP/IP task, or with `MODULES=1` in the
  init task once the [driver modules](driver-modules.md) are loaded).
* **`send`** is called from the TCP/IP task or from the task that is sending, one frame at a time per device.
  The frame is contiguous and valid only during the call. Do not wait long: if the queue is full, drop
  (return <0); TCP retransmits.
* **`netdev_rx`** copies the frame, so the driver can reuse its buffer immediately.
* **Link.** `netdev_set_link(dev, true)` (cable in, Wi-Fi associated) restarts DHCP; `false` drops the
  lease and the interface stops being used for routing. A Wi-Fi driver registers once at start with
  `link = false` and reports association changes; it does not need to unregister when it disconnects.
* **Counters.** The layer counts packets and bytes in both directions and frames it had to drop. A driver
  may add to `dev->counters.rx_dropped` / `tx_dropped` for frames it lost itself.
* **`status`** fills the type-specific fields of `struct net_info` (`ssid`, `rssi`, `channel`, `security`,
  `link_mbps`); the generic fields are filled by the layer. Anything beyond that (scan, connect, passwords)
  is the driver's own API, not part of this layer.

## Address conflicts

A DHCP address is used as soon as the server acknowledges it. The check for another host with the same address
(RFC 5227: three ARP probes, then two announcements, 6 to 9 s in all) runs beside that use. If somebody else
answers, the address is removed, which ends the connections made with it, the server gets DHCPDECLINE and a new
address is asked for after 10 s. The check goes on as long as the address is held. Static addresses are not
checked.

This is a trade-off against the RFC, which forbids using the address before the probes are done: on a network
that hands out an address twice, the other host can be disturbed for those few seconds. Waiting instead costs
about 8 s after every boot and every time a cable is plugged in. The switch is `LWIP_DHCP_ACD_BESIDE` in
`net/lwipopts.h`; `tools/dhcp-test.py` checks both the delay and the refusal of a taken address.

## Timers at rest

lwIP counts the address check in steps of 100 ms (`acd_tmr`) and the waits for a DHCP server's answer in steps of
500 ms (`dhcp_fine_tmr`). Both run only while there is something to count (`LWIP_TIMERS_ON_DEMAND`,
`net/lwipopts.h`), as the TCP timer always has, so an idle stack wakes the `tcpip` task once a second (ARP, DNS,
reassembly) and not ten times. Because a socket call or a link driver can start one of these timers while the task
sleeps until a later one, starting a timer from another task sends the task a message (`net_timer_started`,
`net/netdev.c`); without it the timer would be up to a second late.

## Several interfaces

Up to `NETDEV_MAX` (4) at the same time. Names come from the type plus a system-wide number: `en0`, `wl1`.
Packets to a directly connected subnet leave through the interface on that subnet. Everything else uses the
default route, which the layer gives to the usable interface (up, carrier, has an address) with the lowest
`metric`; by default Ethernet (100) wins over Wi-Fi (600). The choice is re-made whenever an interface gets or
loses its address or carrier, so pulling the cable moves traffic to Wi-Fi.

Limits: IPv4 only. The DNS servers are system-wide (lwIP keeps one list): the interface whose DHCP lease
arrived last sets them. No bridging or forwarding between interfaces.

## Status for apps

`net_info(index, &info)` returns one interface per index (0, 1, ... until it returns -1): name, driver, type,
flags (`NET_UP`, `NET_LINK`, `NET_DHCP`, `NET_DEFAULT`, `NET_COUNTERS`), MAC, MTU, IPv4 address, netmask,
gateway, DNS servers, counters and the type-specific fields. Rust apps use `meokit::net::interfaces()`.
