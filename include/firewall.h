/* The inbound firewall (net/firewall.c, docs/network/firewall.md): what the rest of the kernel tells it. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct proc;

/* Read /etc/firewall.conf. Before the first interface exists (net_init). */
void fw_init(void);

/* A MeoOS service listens on 'port': open it for the local network. proto is FW_PROTO_TCP or FW_PROTO_UDP
 * (net/fw_core.h). with_task: the opening ends with the calling task; else it stays until
 * fw_service_close(). One opening per name: a second call moves it. Not from the TCP/IP task. */
void fw_service_open(const char *name, uint8_t proto, uint16_t port, bool with_task);
void fw_service_close(const char *name);

/* A socket is being closed, or was (net/netsock.c): an app's opening ends with its last listener */
void fw_check_listeners(void);

/* A process's socket 'fd' (lwIP's number) now receives on 'port'. From here until it is closed nothing from
 * outside 'scope' (PERM_LISTEN_*, include/perm.h) reaches that port, whether the firewall is on or off.
 * Answers to UDP sent from it still arrive. */
void fw_socket_bound(int fd, const struct proc *p, uint8_t proto, uint16_t port);
/* Around the close of a socket: the limit holds until the socket is gone, and the call after it leaves alone what
 * a new socket of the same number has recorded meanwhile. */
uint32_t fw_socket_closing(int fd);
void fw_socket_closed(int fd, uint32_t ticket);
/* A connection taken from the listening socket 'from': held to the same limit, and cut with it */
void fw_socket_accepted(int from, int fd);
/* Has this user opened exactly this port for the app, and is it still open? */
bool fw_port_opened(const char *app, uint16_t uid, uint8_t proto, uint16_t port);
/* May this user's 'app' bind this port? No while a yes to another app, or to another user's, holds it open. */
bool fw_port_free(const char *app, uint16_t uid, uint8_t proto, uint16_t port);

/* net/netdev.c: every frame that leaves, with the TCP/IP core lock held, so that the answers to outgoing UDP
 * are let in */
void fw_frame_sent(const void *frame, size_t len);

/* System calls of apps (network block, 0x1070; net/fw_apps.c, user/lib/net.c) */
#define C3_fw_allow     0x1072      /* (port or 0 for any free one, FW_PROTO_TCP or _UDP, FW_SCOPE_*): the
                                     * port, or a negative errno; -EADDRINUSE: somebody else has it */
#define C3_fw_close     0x1073      /* (port, proto): close the caller's opening; the user's yes is kept */
/* System Settings only (net/fw_ui.c, include/netapi.h) */
#define C3_fw_get       0x1074      /* (struct c3_fw_view *) */
#define C3_fw_set       0x1075      /* (const struct c3_fw_config *) */
#define C3_fw_revoke    0x1076      /* (const char *app) */
enum { FW_SCOPE_LAN = 0, FW_SCOPE_ANY = 1 };
