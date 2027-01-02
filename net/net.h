/* Networking: lwIP TCP/IP stack plus the services built on it */
#pragma once
#include "kernel.h"

struct netif;
void net_watch(struct netif *n);    /* log address changes of an interface added later (tcpip thread) */
void netdev_stack_started(void);     /* net/netdev.c: internal */
void netdev_status_changed(struct netif *n);
void net_init(void);                /* start the TCP/IP stack and the platform's interfaces */
void net_drivers_start(void);       /* MODULES=1: the interfaces, once the driver modules are loaded (kernel/init.c) */
bool net_resolve(const char *host, uint32_t *addr);     /* dotted quad or DNS name -> IPv4 (network order) */

/* The per-source connection limit of the firewall (net/firewall.c): call right after accept(). peer_ip is the
 * peer's address in network byte order (sockaddr_in.sin_addr.s_addr). False means: close the connection.
 * Who may connect at all is decided earlier, packet by packet (docs/network/firewall.md). */
bool net_allowed(uint32_t peer_ip, uint16_t local_port);

/* The listening socket of a service. Nothing closes the lwIP sockets of a task that was killed, so the
 * socket of a killed listener would hold its port for ever and the restarted service could not listen.
 * A service keeps one static struct net_listener, calls net_listener_reclaim() before it creates its
 * socket (this closes what an earlier run that is dead left behind) and net_listener_keep() once it listens. */
struct net_listener { bool open; int sock, pid; uint32_t serial; };
void net_listener_reclaim(struct net_listener *l);
void net_listener_keep(struct net_listener *l, int sock);
