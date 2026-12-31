/* Network device layer (include/netdev.h): glue between link drivers and lwIP, default-route choice
 * between several interfaces, and the status snapshot for apps (include/netinfo.h). */
#include "net.h"
#include "c3os.h"
#include "netdev.h"
#include "firewall.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/pbuf.h"

static struct netdev *devs[NETDEV_MAX];
static struct task *tcpip_task;

/* lwIP's core lock is already held inside the TCP/IP task (also in tcpip_init's callback) */
void netdev_stack_started(void) { tcpip_task = current_task; }
static bool lock(void)
{
    if (current_task == tcpip_task) return false;
    LOCK_TCPIP_CORE();
    return true;
}
static void unlock(bool locked) { if (locked) UNLOCK_TCPIP_CORE(); }

/* A message makes the TCP/IP task look at its timers again. If the queue is full it is busy and will anyway. */
static void look_again(void *arg) { (void)arg; }
void net_timer_started(void)
{
    if (current_task != tcpip_task) tcpip_try_callback(look_again, NULL);
}

static struct netdev *dev_of(struct netif *n)
{
    for (int i = 0; i < NETDEV_MAX; i++)
        if (devs[i] && devs[i]->stack == n) return devs[i];
    return NULL;
}

static unsigned metric_of(const struct netdev *d)
{
    if (d->metric) return d->metric;
    return d->type == NET_TYPE_ETHERNET ? 100 : d->type == NET_TYPE_WIFI ? 600 : 1000;
}

/* ---- the status word (netinfo.h: net_status_flags) ----
 * Rewritten in choose_default(), which every change of an interface passes through with the core lock held:
 * registration and removal, carrier changes (netdev_set_link), static addresses (netdev_set_ipv4) and, through
 * lwIP's status callback (netdev_status_changed), every address that DHCP sets or takes away. Readers take no
 * lock: one aligned 32-bit store and load, which neither architecture can tear. */
static volatile uint32_t status_word;

uint32_t net_status_flags(void) { return status_word; }

/* The name of the first online interface, packed into one word for the same reason */
static uint64_t status_name;

void net_status_name(char out[NET_NAME_LEN])
{
    uint64_t w = __atomic_load_n(&status_name, __ATOMIC_RELAXED);
    memcpy(out, &w, NET_NAME_LEN);
    out[NET_NAME_LEN - 1] = 0;
}

static bool usable(struct netif *n)
{
    return netif_is_up(n) && netif_is_link_up(n) && !ip4_addr_isany_val(*netif_ip4_addr(n));
}

/* 'via': the interface with the default route after the choice, or NULL. Core lock held. */
static void refresh_status(const struct netdev *via)
{
    uint32_t f = 0;
    uint64_t name = 0;
    const struct netdev *first = NULL;
    for (int i = 0; i < NETDEV_MAX; i++) {
        const struct netdev *d = devs[i];
        if (!d || !d->stack) continue;
        struct netif *n = d->stack;
        if (!first) first = d;
        f |= NET_ST_PRESENT;
        if (netif_is_link_up(n)) f |= NET_ST_LINK;
        if (!usable(n)) continue;
        if (!name) strlcpy((char *)&name, d->name, sizeof(name));
        f |= NET_ST_ONLINE | (d->type == NET_TYPE_ETHERNET ? NET_ST_ETHERNET : d->type == NET_TYPE_WIFI ? NET_ST_WIFI : 0);
    }
    bool via_online = via && via->stack && usable(via->stack);
    if (via_online && dhcp_supplied_address(via->stack)) f |= NET_ST_DHCP;
    const struct netdev *shown = via_online ? via : first;
    if (shown) f |= ((uint32_t)shown->type & 0xFF) << 8;
    __atomic_store_n(&status_name, name, __ATOMIC_RELAXED);
    status_word = f;
}

/* The default route goes through the usable interface (up, carrier, has an address) with the lowest
 * metric; registration order breaks ties. Subnet routes need nothing: lwIP matches them by address.
 * Runs with the core lock held. */
static void choose_default(void)
{
    struct netdev *best = NULL;
    bool any = false;
    for (int i = 0; i < NETDEV_MAX; i++) {
        struct netdev *d = devs[i];
        if (!d) continue;
        any = true;
        struct netif *n = d->stack;
        if (!usable(n)) continue;
        if (!best || metric_of(d) < metric_of(best)) best = d;
    }
    refresh_status(best);          /* 'best' is NULL here when nothing is usable: then nothing is online either */
    if (!any) return;
    if (!best) {
        /* nothing usable yet: keep the current choice if it is still registered, else take any (DHCP needs none) */
        if (netif_default && dev_of(netif_default)) return;
        for (int i = 0; i < NETDEV_MAX && !best; i++) best = devs[i];
    }
    if (netif_default != best->stack) {
        netif_set_default(best->stack);
        if (!ip4_addr_isany_val(*netif_ip4_addr((struct netif *)best->stack)))
            kprintf("[net] default route via %s\n", best->name);
    }
}

/* /etc/resolv.conf mirrors the DNS servers that DHCP supplied, in the standard format, for programs that
 * resolve names themselves (a libc resolver). Written by a short-lived task, because the TCP/IP task must
 * not wait for the disk; only written when the content changes. */
#define RESOLV_CONF "/etc/resolv.conf"
static volatile bool resolv_busy, resolv_again;

static void resolv_task(void *arg)
{
    do {
        char text[160], old[160];
        resolv_again = false;
        int n = ksnprintf(text, sizeof(text), "# Written by the network stack from DHCP. Changes are overwritten.\n");
        LOCK_TCPIP_CORE();
        for (int i = 0; i < DNS_MAX_SERVERS; i++) {
            const ip_addr_t *s = dns_getserver((u8_t)i);
            if (s && !ip_addr_isany(s)) n += ksnprintf(text + n, sizeof(text) - (size_t)n, "nameserver %s\n", ipaddr_ntoa(s));
        }
        UNLOCK_TCPIP_CORE();
        int have = file_read(RESOLV_CONF, old, sizeof(old));
        if (have != n || memcmp(old, text, (size_t)n)) file_write(RESOLV_CONF, text, n);
    } while (resolv_again);
    resolv_busy = false;
}

/* Called by net.c whenever an interface's address or state changes (TCP/IP task, core lock held) */
void netdev_status_changed(struct netif *n)
{
    choose_default();
    resolv_again = true;
    if (!resolv_busy) {
        resolv_busy = true;
        if (task_create("resolvconf", resolv_task, NULL, 8192, 2, NULL) < 0) resolv_busy = false;
    }
}

static err_t link_output(struct netif *n, struct pbuf *p)
{
    struct netdev *d = n->state;
    const void *frame = p->payload;
    if (p->tot_len > d->mtu + 14u) return ERR_BUF;
    if (p->next) {
        pbuf_copy_partial(p, d->txbuf, p->tot_len, 0);
        frame = d->txbuf;
    }
    fw_frame_sent(frame, p->tot_len);
    if (d->ops->send(d, frame, p->tot_len) != 0) {
        d->counters.tx_dropped++;
        return ERR_BUF;
    }
    d->counters.tx_packets++;
    d->counters.tx_bytes += p->tot_len;
    return ERR_OK;
}

static err_t stack_init(struct netif *n)
{
    struct netdev *d = n->state;
    n->name[0] = d->type == NET_TYPE_WIFI ? 'w' : 'e';
    n->name[1] = d->type == NET_TYPE_WIFI ? 'l' : 'n';
    n->hostname = "meoos";
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, d->mac, 6);
    n->mtu = d->mtu;
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | (d->link ? NETIF_FLAG_LINK_UP : 0);
    n->output = etharp_output;
    n->linkoutput = link_output;
    return ERR_OK;
}

int netdev_register(struct netdev *dev)
{
    if (!dev || !dev->ops || !dev->ops->send) return -1;
    if (!dev->mtu) dev->mtu = 1500;
    struct netif *n = kmalloc_owner(sizeof(*n), OWNER_KERNEL);
    dev->txbuf = kmalloc_owner(dev->mtu + 14u, OWNER_KERNEL);
    if (!n || !dev->txbuf) { kfree(n); kfree(dev->txbuf); return -1; }
    memset(n, 0, sizeof(*n));
    memset(&dev->counters, 0, sizeof(dev->counters));

    bool l = lock();
    int slot = -1;
    for (int i = 0; i < NETDEV_MAX && slot < 0; i++)
        if (!devs[i]) slot = i;
    if (slot < 0 || !netif_add(n, NULL, NULL, NULL, dev, stack_init, tcpip_input)) {
        unlock(l);
        kfree(n); kfree(dev->txbuf);
        return -1;
    }
    dev->stack = n;
    ksnprintf(dev->name, sizeof(dev->name), "%c%c%d", n->name[0], n->name[1], n->num);
    devs[slot] = dev;
    net_watch(n);
    netif_set_up(n);
    dhcp_start(n);                              /* waits for the carrier if there is none yet */
    choose_default();
    unlock(l);
    kprintf("[net] %s: %s %02x:%02x:%02x:%02x:%02x:%02x, link %s\n", dev->name, dev->driver ? dev->driver : "?",
            dev->mac[0], dev->mac[1], dev->mac[2], dev->mac[3], dev->mac[4], dev->mac[5], dev->link ? "up" : "down");
    return 0;
}

void netdev_unregister(struct netdev *dev)
{
    struct netif *n = dev ? dev->stack : NULL;
    if (!n) return;
    bool l = lock();
    for (int i = 0; i < NETDEV_MAX; i++)
        if (devs[i] == dev) devs[i] = NULL;
    dhcp_release_and_stop(n);
    netif_remove(n);                            /* also clears netif_default if it was this one */
    dev->stack = NULL;
    choose_default();
    unlock(l);
    kprintf("[net] %s: removed\n", dev->name);
    kfree(n);
    kfree(dev->txbuf);
    dev->txbuf = NULL;
}

void netdev_set_link(struct netdev *dev, bool up)
{
    struct netif *n = dev ? dev->stack : NULL;
    if (!n) return;
    bool l = lock();
    bool was = netif_is_link_up(n);
    dev->link = up;
    if (up && !was) netif_set_link_up(n);       /* lwIP restarts DHCP and announces the address by ARP */
    if (!up && was) {
        netif_set_link_down(n);
        if (dhcp_supplied_address(n)) { dhcp_release_and_stop(n); dhcp_start(n); }     /* forget the lease */
    }
    choose_default();
    unlock(l);
    if (up != was) kprintf("[net] %s: link %s\n", dev->name, up ? "up" : "down");
}

void netdev_rx(struct netdev *dev, const void *frame, size_t len)
{
    struct netif *n = dev->stack;
    struct pbuf *p = n && len >= 14 && len <= dev->mtu + 18u ? pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL) : NULL;
    if (p) pbuf_take(p, frame, (u16_t)len);
    if (p && n->input(p, n) == ERR_OK) {
        dev->counters.rx_packets++;
        dev->counters.rx_bytes += len;
    } else {
        if (p) pbuf_free(p);
        dev->counters.rx_dropped++;
    }
}

int netdev_set_ipv4(struct netdev *dev, uint32_t ip, uint32_t netmask, uint32_t gateway)
{
    struct netif *n = dev ? dev->stack : NULL;
    if (!n) return -1;
    bool l = lock();
    if (ip) {
        ip4_addr_t a = { ip }, m = { netmask }, g = { gateway };
        dhcp_release_and_stop(n);
        netif_set_addr(n, &a, &m, &g);
    } else if (!netif_dhcp_data(n) || !dhcp_supplied_address(n)) {
        netif_set_addr(n, NULL, NULL, NULL);
        dhcp_start(n);
    }
    choose_default();
    unlock(l);
    return 0;
}

uint32_t netdev_ipv4(struct netdev *dev)
{
    bool l = lock();
    uint32_t ip = dev->stack ? netif_ip4_addr((struct netif *)dev->stack)->addr : 0;
    unlock(l);
    return ip;
}

struct netdev *netdev_get(int index)
{
    for (int i = 0; i < NETDEV_MAX; i++)
        if (devs[i] && index-- == 0) return devs[i];
    return NULL;
}

/* ---- status snapshot (netinfo.h) ---- */
int net_info(int index, struct net_info *out)
{
    if (index < 0 || !out) return -1;
    memset(out, 0, sizeof(*out));
    bool l = lock();
    struct netdev *d = netdev_get(index);
    if (!d) { unlock(l); return -1; }
    struct netif *n = d->stack;
    strlcpy(out->name, d->name, sizeof(out->name));
    if (d->driver) strlcpy(out->driver, d->driver, sizeof(out->driver));
    out->type = d->type;
    out->flags = (netif_is_up(n) ? NET_UP : 0) | (netif_is_link_up(n) ? NET_LINK : 0) |
                 (dhcp_supplied_address(n) ? NET_DHCP : 0) | (n == netif_default ? NET_DEFAULT : 0) | NET_COUNTERS;
    out->mtu = n->mtu;
    memcpy(out->mac, n->hwaddr, 6);
    out->ip = netif_ip4_addr(n)->addr;
    out->netmask = netif_ip4_netmask(n)->addr;
    out->gateway = netif_ip4_gw(n)->addr;
    for (int i = 0; i < 2 && i < DNS_MAX_SERVERS; i++) {
        const ip_addr_t *s = dns_getserver((u8_t)i);
        out->dns[i] = s ? ip_2_ip4(s)->addr : 0;
    }
    out->counters = d->counters;
    unlock(l);
    if (d->ops->status) d->ops->status(d, out);
    return 0;
}
