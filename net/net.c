#include "net.h"
#include "firewall.h"
#include "netmem.h"
#include "netdev.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/api.h"
#include "lwip/ip4_addr.h"
#include "lwip/sockets.h"

static sem_t ready;

static void status_changed(struct netif *n)
{
    if (netif_is_up(n) && !ip4_addr_isany_val(*netif_ip4_addr(n)))
        kprintf("[net] %c%c%d: address %s\n", n->name[0], n->name[1], n->num, ip4addr_ntoa(netif_ip4_addr(n)));
    netdev_status_changed(n);       /* several interfaces: which one gets the default route (net/netdev.c) */
}

/* For interfaces that appear after the stack has started (net/netdev.c) */
void net_watch(struct netif *n) { netif_set_status_callback(n, status_changed); }

/* Runs in the tcpip thread once the stack is up */
static void started(void *arg)
{
    netdev_stack_started();
#ifndef CONFIG_MODULES
    platform_net_start();
#endif
    for (struct netif *n = netif_list; n; n = n->next) netif_set_status_callback(n, status_changed);
    sem_post(&ready);
}

void net_init(void)
{
    fw_init();                          /* the rules are in place before the first packet can arrive */
    sem_init(&ready, 0);
    netmem_init();
    tcpip_init(started, NULL);
    sem_wait(&ready);
#ifndef CONFIG_MODULES
    if (!netdev_get(0)) kprintf("[net] waiting for a network interface\n");
#endif
}

#ifdef CONFIG_MODULES
/* The link drivers are modules, loaded after the stack has started: the init task starts them when they are there.
 * Until then the system has a stack without an interface, as it has for good on a machine without a network device. */
void net_drivers_start(void)
{
    platform_net_start();
    if (!netdev_get(0)) kprintf("[net] waiting for a network interface\n");
}
#endif

void net_listener_reclaim(struct net_listener *l)
{
    if (!l->open || task_alive(l->pid, l->serial)) return;     /* nothing left, or its owner still runs */
    lwip_close(l->sock);
    l->open = false;
}

void net_listener_keep(struct net_listener *l, int sock)
{
    l->sock = sock;
    l->pid = current_task->id;
    l->serial = current_task->serial;
    l->open = true;
}

bool net_resolve(const char *host, uint32_t *addr)
{
    ip_addr_t ip;
    if (ip4addr_aton(host, &ip)) { *addr = ip.addr; return true; }
    /* A lookup parks a pointer to this stack in lwIP until the answer or the last retry (a few seconds): the
     * caller must not be ended meanwhile (see net/netsock.c). */
    task_nokill_enter();
    bool found = netconn_gethostbyname(host, &ip) == ERR_OK;
    if (found) *addr = ip.addr;
    task_nokill_leave();
    return found;
}
