/* Network device layer: the one interface between link drivers (virtio-net, Wi-Fi, ...) and the TCP/IP
 * stack. A driver never touches lwIP: it fills in a struct netdev, registers it, calls netdev_rx() for
 * every received frame and gets frames to transmit through ops->send(). See docs/drivers/netif.md.
 *
 * Frames are complete Ethernet II frames (14-byte header, no FCS, no padding needed), also for Wi-Fi:
 * a Wi-Fi driver converts to and from 802.11 itself. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "netinfo.h"

#define NETDEV_MAX          4       /* interfaces at the same time */
#define NETDEV_FRAME_MAX    1514    /* largest frame with the default MTU of 1500 */

struct netdev;

struct netdev_ops {
    /* Transmit one frame (required). The frame is contiguous and only valid during the call: copy it.
     * Called from the TCP/IP task or from a task that is sending; never from an interrupt and never
     * for two frames of the same device at the same time. Do not block for long.
     * Return 0 if the frame was taken, a negative value if it was dropped (queue full, link down). */
    int  (*send)(struct netdev *dev, const void *frame, size_t len);
    /* Optional: fill the type-specific fields of *info (ssid, rssi, channel, security, link_mbps).
     * Called from any task. */
    void (*status)(struct netdev *dev, struct net_info *info);
};

struct netdev {
    /* ---- set by the driver before netdev_register(), not changed afterwards ---- */
    const char *driver;             /* short name for people: "virtio-net", "esp-wifi" */
    enum net_type type;             /* NET_TYPE_ETHERNET, NET_TYPE_WIFI, ... (netinfo.h) */
    uint8_t  mac[6];
    uint16_t mtu;                   /* 0 = 1500 */
    uint16_t metric;                /* route preference, lower wins; 0 = by type (Ethernet 100, Wi-Fi 600) */
    bool     link;                  /* carrier at registration time; later use netdev_set_link() */
    const struct netdev_ops *ops;
    void    *priv;                  /* for the driver */

    /* ---- owned by the layer; drivers may read ---- */
    char     name[8];               /* "en0", "wl1": assigned by netdev_register() */
    struct net_counters counters;   /* packets and bytes are counted by the layer; a driver may add to
                                       rx_dropped / tx_dropped for frames it lost itself */
    void    *stack;                 /* the stack's own interface object */
    uint8_t *txbuf;                 /* used when a packet arrives from the stack in several pieces */
};

/* Add the interface to the stack and start DHCP on it. The struct must stay valid until
 * netdev_unregister(). Call from a task (a driver's start function is one), after the driver is able to
 * transmit. Returns 0, or -1 (table full, no memory, bad arguments). */
int  netdev_register(struct netdev *dev);

/* Remove the interface: its address and routes are dropped, ops->send() is not called any more once
 * this returns. Call from a task. */
void netdev_unregister(struct netdev *dev);

/* Carrier changed (cable, Wi-Fi association). Up restarts DHCP, down drops the lease. Call from a
 * task, not from an interrupt. */
void netdev_set_link(struct netdev *dev, bool up);

/* Deliver one received frame to the stack. The frame is copied before this returns. Call from a
 * task, not from an interrupt (wake a task from the ISR, as drivers/vnet.c does). */
void netdev_rx(struct netdev *dev, const void *frame, size_t len);

/* Static IPv4 configuration instead of DHCP (addresses in network byte order); ip 0 switches back to
 * DHCP. Returns 0 or -1. */
int  netdev_set_ipv4(struct netdev *dev, uint32_t ip, uint32_t netmask, uint32_t gateway);

/* The interface's IPv4 address in network byte order, 0 while it has none. Any task. */
uint32_t netdev_ipv4(struct netdev *dev);

/* Registered device number 'index' (registration order), or NULL */
struct netdev *netdev_get(int index);
