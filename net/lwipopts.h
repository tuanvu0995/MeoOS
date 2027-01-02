/* lwIP configuration for MeoOS */
#pragma once

#define NO_SYS                      0
#define SYS_LIGHTWEIGHT_PROT        1
#define LWIP_COMPAT_MUTEX           0       /* real mutexes (net/sys_arch.c): whoever holds one cannot be ended */

/* All lwIP memory comes from the kernel heap, so nothing is reserved while the network is idle. It goes through
 * net/netmem.c, which holds the whole stack to one limit that scales with the RAM. */
#include "netmem.h"
#define MEM_CUSTOM_ALLOCATOR        1
#define MEM_CUSTOM_MALLOC           netmem_alloc
#define MEM_CUSTOM_CALLOC           netmem_calloc
#define MEM_CUSTOM_FREE             netmem_free
#define MEMP_MEM_MALLOC             1
#define MEM_ALIGNMENT               4

#define LWIP_IPV4                   1
#define LWIP_IPV6                   0
#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1
#define LWIP_RAW                    1
#define LWIP_UDP                    1
#define LWIP_TCP                    1
#define LWIP_DHCP                   1
/* Use a leased address at once and look for a conflict beside it: waiting for the check costs about 8 s after
 * every lease (docs/drivers/netif.md). */
#define LWIP_DHCP_ACD_BESIDE        1
#define LWIP_DNS                    1
#define LWIP_IGMP                   0
#define LWIP_NETIF_HOSTNAME         1
#define LWIP_NETIF_STATUS_CALLBACK  1
/* 127.0.0.1 on an interface of its own ("lo", not a network device): programs talk to themselves and to each other
 * there. Packets to the machine's own address on a network take the same short way. */
#define LWIP_NETIF_LOOPBACK         1
#define LWIP_HAVE_LOOPIF            1

#define LWIP_NETCONN                1
#define LWIP_SOCKET                 1
#define LWIP_COMPAT_SOCKETS         0
#define LWIP_SO_RCVTIMEO            1
#define LWIP_SO_SNDTIMEO            1
#define LWIP_SO_RCVBUF              1       /* SO_RCVBUF, and FIONREAD (bytes waiting in a socket) */
#define LWIP_TCP_KEEPALIVE          1
#define SO_REUSE                    1
#define LWIP_TIMEVAL_PRIVATE        1
#define LWIP_PROVIDE_ERRNO          1
#define LWIP_NO_CTYPE_H             1

#define TCP_MSS                     1460
/* A connection moves at most one window per round trip. The receive window and the send buffer start at 45
 * segments (64 KB) and double each time a whole one is used within 300 ms, up to 720 segments (1 MB: 70 MB/s at
 * 15 ms), unless the stack is short of memory. All of these are upper bounds, not reservations: memory is taken
 * for queued data only. More than 64 KB needs window scaling (RFC 7323). */
#define TCP_WINDOW_SEGMENTS         720
#define LWIP_TCP_AUTOTUNE           1
#define TCP_WND_INITIAL             (45 * TCP_MSS)
#define TCP_SND_BUF_INITIAL         (45 * TCP_MSS)
#define TCP_AUTOTUNE_MAY_GROW()     (!netmem_tight())
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               5
#define TCP_WND                     (TCP_WINDOW_SEGMENTS * TCP_MSS)
#define TCP_SND_BUF                 (TCP_WINDOW_SEGMENTS * TCP_MSS)
#define TCP_SND_QUEUELEN            (4 * TCP_WINDOW_SEGMENTS)
#define TCP_SNDLOWAT                (32 * 1024)         /* writable again: this much room in the send buffer */
#define LWIP_TCP_SACK_OUT           1       /* after a loss the sender repeats only what is missing */
#define TCP_OOSEQ_MAX_PBUFS         TCP_WINDOW_SEGMENTS
#define MEMP_NUM_TCP_PCB            16
#define MEMP_NUM_TCP_PCB_LISTEN     4
#define MEMP_NUM_NETCONN            16
#define PBUF_POOL_SIZE              12
#define TCP_LISTEN_BACKLOG          1
/* TIME_WAIT lasts 2*MSL and every closed connection costs a ~176 byte pcb in it: with the default 60 s a flood of
 * short connections ate the whole heap (docs/security/ssh-security.md). 3 s is plenty on a LAN or behind a router. */
#define TCP_MSL                     3000UL
/* How long a connect() waits for a peer that does not answer: lwIP sends the SYN again every 3 s (no back-off)
 * and gives up after this many times, about 36 s (about a minute for a local address that does not answer ARP); slow servers and lossy links get through. 12 is the most lwIP
 * accepts (a longer wait would need a slower first retry, LWIP_TCP_RTO_TIME, or a change to the library).
 * Cost: a dead address holds one of the TCP pcbs and sockets for that long, unless the caller sets SO_SNDTIMEO
 * or the task is ended. It does not bound half-open incoming connections (lwIP drops those after
 * TCP_SYN_RCVD_TIMEOUT, 20 s). */
#define TCP_SYNMAXRTX               12

/* The DHCP and address check timers run only while needed, so the TCP/IP task wakes once a second at rest and
 * not ten times. A timer started from another task wakes it, or it would see the timer late (net/netdev.c). */
#define LWIP_TIMERS_ON_DEMAND       1
void net_timer_started(void);
#define LWIP_HOOK_TIMER_STARTED()   net_timer_started()

#define TCPIP_THREAD_NAME           "tcpip"
#define TCPIP_THREAD_STACKSIZE      6144
#define TCPIP_THREAD_PRIO           3
/* A queue holds a window's worth of segments, or a burst of frames from a driver: what does not fit is lost */
#define TCPIP_MBOX_SIZE             1024
#define DEFAULT_THREAD_STACKSIZE    4096
#define DEFAULT_RAW_RECVMBOX_SIZE   4
#define DEFAULT_UDP_RECVMBOX_SIZE   4
#define DEFAULT_TCP_RECVMBOX_SIZE   768
#define DEFAULT_ACCEPTMBOX_SIZE     4

#define LWIP_STATS                  0
/* Random numbers for lwIP (DNS ids and ports, DHCP xid, UDP ports) and TCP initial sequence numbers
 * (without the hook lwIP counts up from 6510, so anybody can predict them). See net/netrand.c. */
unsigned int net_rand(void);
#define LWIP_RAND()                 ((u32_t)net_rand())
#define LWIP_HOOK_TCP_ISN(l, lp, r, rp) ((u32_t)net_rand())
/* The inbound firewall sees every IPv4 packet before the stack does (net/firewall.c) */
struct pbuf;
struct netif;
int fw_ip4_input(struct pbuf *p, struct netif *inp);
#define LWIP_HOOK_IP4_INPUT(p, inp) fw_ip4_input(p, inp)
#define LWIP_CHKSUM_ALGORITHM       3
