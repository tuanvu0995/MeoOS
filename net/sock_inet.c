/* AF_INET for the socket system calls (include/sockfam.h): IPv4 TCP, UDP and raw sockets on lwIP.
 * lwIP has BSD layouts and its own option numbers; everything Linux-shaped is translated here.
 * */
#include "net.h"
#include "sockfam.h"
#include "lwip/sockets.h"
#include "lwip/api.h"
#include "lwip/udp.h"
#include "lwip/priv/sockets_priv.h"
#include "netsock.h"
#include "firewall.h"
#include "fw_core.h"
#include "perm.h"
#include "proc.h"
#include "poll.h"               /* after lwIP's header: Linux's POLL* values */

enum { E_ACCES = 13, E_INVAL = 22, E_NOPROTOOPT = 92, E_AFNOSUPPORT = 97, E_ADDRINUSE = 98 };
#define L_AF_INET       2
#define L_MSG_PEEK      0x02
#define L_MSG_DONTWAIT  0x40
#define L_MSG_WAITALL   0x100
#define L_SOL_SOCKET    1
struct l_sockaddr_in { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; };

/* errno: set by lwIP's socket calls, one per task (net/arch/cc.h); Linux numbers */
static long fail(void) { return errno > 0 ? -errno : -E_INVAL; }

#define S(obj)   ((int)(intptr_t)(obj) - 1)
#define OBJ(s)   ((void *)(intptr_t)((s) + 1))

static long to_lwip(const void *addr, uint32_t len, struct sockaddr_in *out)
{
    const struct l_sockaddr_in *a = addr;
    if (len < sizeof(*a)) return -E_INVAL;
    if (a->family != L_AF_INET) return -E_AFNOSUPPORT;
    memset(out, 0, sizeof(*out));
    out->sin_len = sizeof(*out);
    out->sin_family = AF_INET;
    out->sin_port = a->port;
    out->sin_addr.s_addr = a->addr;
    return 0;
}

static void to_linux(const struct sockaddr_in *in, void *addr, uint32_t *len)
{
    struct l_sockaddr_in a = { L_AF_INET, in->sin_port, in->sin_addr.s_addr, { 0 } };
    memcpy(addr, &a, sizeof(a));
    *len = sizeof(a);
}

static int flags_of(int f)
{
    return (f & L_MSG_PEEK ? MSG_PEEK : 0) | (f & L_MSG_DONTWAIT ? MSG_DONTWAIT : 0) | (f & L_MSG_WAITALL ? MSG_WAITALL : 0);
}

static long in_create(int type, int protocol, void **obj)
{
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_RAW) return -E_INVAL;
    /* a raw socket is given packets from anywhere: not for a process that may only be reached from nearby */
    if (type == SOCK_RAW && perm_listen_scope(proc_current()) != PERM_LISTEN_ANY) return -E_ACCES;
    int s = net_socket(AF_INET, type, protocol);
    if (s < 0) return fail();
    *obj = OBJ(s);
    return 0;
}

/* Never waits: a process's descriptors are also closed by the collector of dead tasks (proc_destroy), which must
 * not. The close itself is a normal one, done by the network layer's own task (net/netsock.c). */
static void in_close(void *obj) { net_close_async(S(obj)); }

static bool in_stream(void *obj);

/* The socket receives on a port from now on: the firewall holds it to what its process may hear from */
static void note_port(void *obj)
{
    struct proc *p = proc_current();
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    if (lwip_getsockname(S(obj), (struct sockaddr *)&sa, &sl) || !sa.sin_port) return;
    fw_socket_bound(S(obj), p, in_stream(obj) ? FW_PROTO_TCP : FW_PROTO_UDP, lwip_ntohs(sa.sin_port));
}

/* A UDP socket that has no port yet: it gets one with its first datagram, and is noted then. Looking here saves
 * asking the stack again for every datagram after that. A raw socket has no port. */
static bool lacks_udp_port(void *obj)
{
    const struct lwip_sock *s = lwip_socket_dbg_get_socket(S(obj));
    return s && s->conn && NETCONNTYPE_GROUP(netconn_type(s->conn)) == NETCONN_UDP && s->conn->pcb.udp &&
           !s->conn->pcb.udp->local_port;
}

/* May the calling process be listened to on this port? The system and the vendor's apps may, where no app's
 * opening holds it. Any other app only on a port the user opened for it (C3_fw_allow): that keeps it off the
 * ports of services and of other programs, whatever address it binds. On 127.0.0.1 only this machine reaches it
 * (lwIP takes no loopback address from another interface, net/firewall.c no loopback source), so "net-listen"
 * is enough there. */
static long port_for_listening(void *obj, uint16_t port, const struct sockaddr_in *at)
{
    struct proc *p = proc_current();
    uint8_t proto = in_stream(obj) ? FW_PROTO_TCP : FW_PROTO_UDP;
    if (!fw_port_free(p->app_id, current_task->uid, proto, port)) return -E_ADDRINUSE;
    int scope = perm_listen_scope(p);
    if (lwip_ntohl(at->sin_addr.s_addr) >> 24 == 127) return scope == PERM_LISTEN_NONE ? -E_ACCES : 0;
    if (scope != PERM_LISTEN_ANY && !fw_port_opened(p->app_id, current_task->uid, proto, port)) return -E_ACCES;
    return 0;
}

static long in_bind(void *obj, const void *addr, uint32_t len)
{
    struct sockaddr_in sa;
    long r = to_lwip(addr, len, &sa);
    if (r) return r;
    /* A datagram socket on a chosen port is a server. A stream socket is one only when it listens, but a port
     * the user opened for one app is not for another to slip under. */
    if (sa.sin_port) {
        long no = in_stream(obj) ? (fw_port_free(proc_current()->app_id, current_task->uid, FW_PROTO_TCP, lwip_ntohs(sa.sin_port)) ? 0 : -E_ADDRINUSE)
                                 : port_for_listening(obj, lwip_ntohs(sa.sin_port), &sa);
        if (no) return no;
    }
    if (lwip_bind(S(obj), (struct sockaddr *)&sa, sizeof(sa))) return fail();
    if (!in_stream(obj)) note_port(obj);
    return 0;
}

static long in_connect(void *obj, const void *addr, uint32_t len)
{
    struct sockaddr_in sa;
    long r = to_lwip(addr, len, &sa);
    if (r) return r;
    bool stream = in_stream(obj);
    long e = net_connect(S(obj), (struct sockaddr *)&sa, sizeof(sa)) ? fail() : 0;
    if (e == -ECONNRESET) e = -ECONNREFUSED;    /* lwIP's word for a reset answer to the first packet; Linux's is this */
    if (!stream) note_port(obj);        /* connecting gives a datagram socket its port, also when it then fails */
    return e;
}

static long in_listen(void *obj, int backlog)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    if (lwip_getsockname(S(obj), (struct sockaddr *)&sa, &sl)) return fail();
    long no = port_for_listening(obj, lwip_ntohs(sa.sin_port), &sa);    /* port 0: nobody has opened it */
    if (no) return no;
    if (lwip_listen(S(obj), backlog)) return fail();
    note_port(obj);
    return 0;
}

static long in_accept(void *obj, void **newobj, void *addr, uint32_t *len)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    int c = net_accept(S(obj), (struct sockaddr *)&sa, &sl);
    if (c < 0) return fail();
    fw_socket_accepted(S(obj), c);
    to_linux(&sa, addr, len);
    *newobj = OBJ(c);
    return 0;
}

static long in_send(void *obj, const void *data, size_t n, int flags, const void *addr, uint32_t len)
{
    struct sockaddr_in sa;
    int r;
    if (addr) {
        long e = to_lwip(addr, len, &sa);
        if (e) return e;
        /* sending gives an unbound datagram socket its port, also when the send then fails */
        bool unbound = lacks_udp_port(obj);
        r = net_sendto(S(obj), data, n, flags_of(flags), (struct sockaddr *)&sa, sizeof(sa));
        long err = r < 0 ? fail() : 0;          /* before note_port() makes its own calls */
        if (unbound) note_port(obj);
        if (err) return err;
    } else {
        r = net_send(S(obj), data, n, flags_of(flags));
    }
    return r < 0 ? fail() : r;
}

/* lwIP gives the end of a stream once and ENOTCONN from then on; Linux reads 0 for ever once the other side has
 * closed, or this side was shut for reading. Its queue of what arrives is gone then. */
static bool read_over(void *obj)
{
    if (errno != ENOTCONN || !in_stream(obj)) return false;
    const struct lwip_sock *s = lwip_socket_dbg_get_socket(S(obj));
    return s && s->conn && (!sys_mbox_valid(&s->conn->recvmbox) || (s->conn->flags & NETCONN_FLAG_MBOXCLOSED));
}

static long in_recv(void *obj, void *data, size_t n, int flags, void *addr, uint32_t *len)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    int r = addr ? net_recvfrom(S(obj), data, n, flags_of(flags), (struct sockaddr *)&sa, &sl)
                 : net_recv(S(obj), data, n, flags_of(flags));
    if (r < 0) return read_over(obj) ? 0 : fail();
    if (addr) to_linux(&sa, addr, len);
    return r;
}

/* Linux option -> lwIP option; false if the stack has no such option */
static bool map_option(int level, int name, int *llevel, int *lname)
{
    if (level == L_SOL_SOCKET) {
        static const struct { int linux_name, lwip_name; } so[] = {
            { 2, SO_REUSEADDR }, { 3, SO_TYPE }, { 4, SO_ERROR }, { 6, SO_BROADCAST }, { 8, SO_RCVBUF },
            { 9, SO_KEEPALIVE }, { 20, SO_RCVTIMEO }, { 21, SO_SNDTIMEO },
        };
        for (unsigned i = 0; i < sizeof(so) / sizeof(so[0]); i++)
            if (so[i].linux_name == name) { *llevel = SOL_SOCKET; *lname = so[i].lwip_name; return true; }
        return false;
    }
    if (level == IPPROTO_TCP && name == 1) { *llevel = IPPROTO_TCP; *lname = TCP_NODELAY; return true; }
    if (level == IPPROTO_IP && (name == 1 || name == 2)) { *llevel = IPPROTO_IP; *lname = name; return true; }   /* IP_TOS, IP_TTL */
    return false;
}

/* Values need no translation: ints are ints, and a timeval is two 64-bit fields on both sides */
static long in_setsockopt(void *obj, int level, int name, const void *value, uint32_t len)
{
    int ll, ln;
    /* IP_RECVERR: taken and without effect. lwIP passes no ICMP errors to sockets, so there is never anything on
     * an error queue; a datagram that is refused looks like one never answered. glibc's resolver turns it on
     * and gives up on every query when it is refused. */
    if (level == IPPROTO_IP && name == 11) return len >= sizeof(int) ? 0 : -E_INVAL;
    if (!map_option(level, name, &ll, &ln)) return -E_NOPROTOOPT;
    return lwip_setsockopt(S(obj), ll, ln, value, len) ? fail() : 0;
}

static long in_getsockopt(void *obj, int level, int name, void *value, uint32_t *len)
{
    int ll, ln;
    socklen_t sl = *len;
    if (!map_option(level, name, &ll, &ln)) return -E_NOPROTOOPT;
    if (lwip_getsockopt(S(obj), ll, ln, value, &sl)) return fail();
    *len = sl;
    return 0;
}

static long in_shutdown(void *obj, int how) { return net_shutdown(S(obj), how) ? fail() : 0; }   /* 0/1/2 on both sides */

static long in_name(void *obj, bool peer, void *addr, uint32_t *len)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    if ((peer ? lwip_getpeername : lwip_getsockname)(S(obj), (struct sockaddr *)&sa, &sl)) return fail();
    to_linux(&sa, addr, len);
    return 0;
}

static long in_nonblock(void *obj, bool on)
{
    int v = on;
    return lwip_ioctl(S(obj), FIONBIO, &v) ? fail() : 0;
}

static long in_pending(void *obj)
{
    int v = 0;
    return lwip_ioctl(S(obj), FIONREAD, &v) ? fail() : v;
}

static bool in_stream(void *obj)
{
    int type = 0;
    socklen_t sl = sizeof(type);
    lwip_getsockopt(S(obj), SOL_SOCKET, SO_TYPE, &type, &sl);
    return type == SOCK_STREAM;
}

/* A look that never waits. lwIP does not tell a hang-up apart: the end of a stream shows as readable. */
static unsigned in_poll(void *obj)
{
    int fd = S(obj);
    poll_watch(net_poll_key(fd));
    fd_set r, w, e;
    struct timeval none = { 0, 0 };
    FD_ZERO(&r); FD_SET(fd, &r);
    FD_ZERO(&w); FD_SET(fd, &w);
    FD_ZERO(&e); FD_SET(fd, &e);
    if (lwip_select(fd + 1, &r, &w, &e, &none) < 0) return POLLERR;
    return (FD_ISSET(fd, &r) ? POLLIN : 0) | (FD_ISSET(fd, &w) ? POLLOUT : 0) | (FD_ISSET(fd, &e) ? POLLERR : 0);
}

/* A datagram socket on a chosen port receives from anybody who knows the port: that is a server. Port 0, any
 * free port, is what a client does before it sends. A stream socket is reachable only after listen(). */
static bool in_bind_listens(void *obj, const void *addr, uint32_t len)
{
    struct sockaddr_in sa;
    return !to_lwip(addr, len, &sa) && sa.sin_port && !in_stream(obj);
}

static const struct sock_family inet_family = {
    .family = L_AF_INET, .create = in_create, .close = in_close, .bind = in_bind, .connect = in_connect,
    .listen = in_listen, .accept = in_accept, .send = in_send, .recv = in_recv, .setsockopt = in_setsockopt,
    .getsockopt = in_getsockopt, .shutdown = in_shutdown, .name = in_name, .nonblock = in_nonblock,
    .pending = in_pending, .stream = in_stream, .poll = in_poll, .bind_listens = in_bind_listens,
};
SOCK_FAMILY(inet_family);
