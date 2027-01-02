/* Socket calls for kernel code: lwIP's BSD calls, made safe against the caller being ended (net/netsock.c).
 * Same arguments and results as the lwip_* call of the same name (-1 and errno on failure), with one
 * difference: a caller with a kill pending gets -1 and EINTR from a call that would wait. Everything in net/ uses these instead of the
 * lwip_* calls; the calls not listed here (bind, listen, the socket options, ...) never wait and are safe as
 * they are. See docs/network/network.md, "Ending a task that is using the network". */
#pragma once
#include "lwip/sockets.h"

int  net_socket(int domain, int type, int protocol);
int  net_connect(int fd, const struct sockaddr *addr, socklen_t len);
int  net_accept(int fd, struct sockaddr *addr, socklen_t *len);
long net_recv(int fd, void *buf, size_t n, int flags);
long net_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fromlen);
long net_send(int fd, const void *data, size_t n, int flags);
long net_sendto(int fd, const void *data, size_t n, int flags, const struct sockaddr *to, socklen_t tolen);
int  net_shutdown(int fd, int how);
int  net_close(int fd);
/* Close without ever waiting: the socket's number is noted, and a task of the network layer closes it in the
 * normal way soon after (what was written still goes out; see net_close_retry in netapi.h). For whoever must
 * not wait: the collector of dead tasks, and the close of a process's descriptor. Callable from any task, also
 * with interrupts masked. The caller must not use the number again. */
void net_close_async(int fd);

/* What poll_notify() (poll.h) is called with when the state of the socket changes */
const void *net_poll_key(int fd);
