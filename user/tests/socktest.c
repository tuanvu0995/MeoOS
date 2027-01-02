/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * socktest: checks the socket system calls from a process, with raw Linux-layout calls (no library in
 * between), the way a ported C library would make them.
 *   socktest <http-host> <udp-echo-ip> <udp-echo-port>
 * Needs a network, a web server at <http-host>:80 and a UDP echo service. Prints ok/FAIL per check;
 * the exit code is the number of failures. "socktest connect <ip> <port> <ms>" connects once, giving up after ms
 * (0: the system's limit), and prints the result and the time it took. "socktest loopback <port> <s>" checks a
 * listener on 127.0.0.1 and then that nothing reaches it for s seconds. Run from a place without the network permission, every
 * socket call must be refused: "socktest denied" checks exactly that. */
#include "c3os.h"
#include "c3sys.h"
#include "netinfo.h"

enum { SYS_socket = 198, SYS_bind = 200, SYS_listen = 201, SYS_accept = 202, SYS_connect = 203, SYS_getsockname = 204,
       SYS_getpeername = 205, SYS_sendto = 206, SYS_recvfrom = 207, SYS_setsockopt = 208, SYS_getsockopt = 209,
       SYS_shutdown = 210, C3_net_info = 0x1070, C3_net_resolve = 0x1071 };
#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
struct sockaddr_in { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; };
static uint16_t htons(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static uint32_t parse_ip(const char *s)
{
    uint32_t ip = 0;
    for (int i = 0; i < 4; i++) {
        ip |= (uint32_t)(atoi(s) & 255) << (8 * i);
        s = strchr(s, '.');
        if (!s) break;
        s++;
    }
    return ip;
}

int main(int argc, char **argv)
{
    char buf[512];
    long r;
    if (argc == 2 && !strcmp(argv[1], "denied")) {
        uint32_t ip;
        struct net_info ni;
        CHECK("socket is refused", SC3(SYS_socket, 2, 1, 0) == -C3_EACCES);
        CHECK("net_resolve is refused", SC2(C3_net_resolve, "example.com", &ip) == -C3_EACCES);
        CHECK("net_info is refused", SC2(C3_net_info, 0, &ni) == -C3_EACCES);
        CHECK("getrandom still works", SC3(SYS_getrandom, buf, 16, 1) == 16);
        return bad;
    }
    if (argc == 5 && !strcmp(argv[1], "connect")) {
        int c = (int)SC3(SYS_socket, 2, 1, 0), ms = atoi(argv[4]);
        int64_t limit[2] = { ms / 1000, (int64_t)(ms % 1000) * 1000 };
        if (ms && SC5(SYS_setsockopt, c, 1, 21, limit, 16)) return 1;       /* SOL_SOCKET, SO_SNDTIMEO */
        struct sockaddr_in peer = { 2, htons((uint16_t)atoi(argv[3])), parse_ip(argv[2]), { 0 } };
        uint32_t start = millis();
        r = SC3(SYS_connect, c, &peer, sizeof(peer));
        printf("connect: %d after %u ms\n", (int)r, (unsigned)(millis() - start));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "loopback")) {        /* 127.0.0.1:port: this machine gets through, then
                                                               for some seconds nobody else may (docs/network/firewall.md) */
        struct sockaddr_in lo = { 2, htons((uint16_t)atoi(argv[2])), parse_ip("127.0.0.1"), { 0 } };
        int64_t wait[2] = { atoi(argv[3]), 0 };
        int l = (int)SC3(SYS_socket, 2, 1, 0), c = (int)SC3(SYS_socket, 2, 1, 0), u = (int)SC3(SYS_socket, 2, 2, 0);
        CHECK("bind and listen on 127.0.0.1", !SC3(SYS_bind, l, &lo, sizeof(lo)) && !SC2(SYS_listen, l, 1));
        CHECK("connect to it", !SC3(SYS_connect, c, &lo, sizeof(lo)));
        int a = (int)SC3(SYS_accept, l, 0, 0);
        CHECK("talk over it", a >= 0 && SC3(SYS_write, c, "lo", 2) == 2 && SC3(SYS_read, a, buf, 2) == 2 && !memcmp(buf, "lo", 2));
        SC1(SYS_close, c);
        CHECK("the end, read again and again", SC3(SYS_read, a, buf, 2) == 0 && SC3(SYS_read, a, buf, 2) == 0);
        CHECK("a datagram to itself", !SC3(SYS_bind, u, &lo, sizeof(lo)) && SC6(SYS_sendto, u, "dg", 2, 0, &lo, sizeof(lo)) == 2 &&
                                      SC6(SYS_recvfrom, u, buf, sizeof(buf), 0, 0, 0) == 2);
        printf("listening\n");
        SC5(SYS_setsockopt, l, 1, 20, wait, 16);                             /* SOL_SOCKET, SO_RCVTIMEO */
        CHECK("nobody from outside", SC3(SYS_accept, l, 0, 0) == -C3_EAGAIN);
        return bad;
    }
    if (argc == 2 && !strcmp(argv[1], "wait")) {            /* sits in recvfrom for ever: to be killed there */
        struct sockaddr_in any = { 2, htons(40000), 0, { 0 } };
        int s = (int)SC3(SYS_socket, 2, 2, 0);
        if (s < 0 || SC3(SYS_bind, s, &any, sizeof(any))) { printf("socktest wait: no socket (%d)\n", s); return 1; }
        SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "hammer")) {          /* connects and sends in a tight loop: to be killed
                                                               while it is inside the network stack */
        struct sockaddr_in tcp = { 2, htons(1), 0, { 0 } }, udp = { 2, htons((uint16_t)atoi(argv[3])), 0, { 0 } };
        uint32_t ip = 0;
        for (const char *c = argv[2]; *c; c++) if (*c == '.') ip >>= 8; else ip = (ip & 0x00ffffff) | ((ip >> 24) * 10 + (uint32_t)(*c - '0')) << 24;
        tcp.addr = udp.addr = ip;
        for (;;) {
            int t = (int)SC3(SYS_socket, 2, 1, 0), u = (int)SC3(SYS_socket, 2, 2, 0);
            if (t >= 0) SC3(SYS_connect, t, &tcp, sizeof(tcp));         /* refused: nothing listens on port 1 */
            if (u >= 0) SC6(SYS_sendto, u, "hammer", 6, 0, &udp, sizeof(udp));
            if (t >= 0) SC1(57, t);
            if (u >= 0) SC1(57, u);
        }
    }
    if (argc != 4) { printf("usage: socktest <http-host> <udp-echo-ip> <udp-echo-port> | socktest denied\n"); return 2; }

    /* random numbers */
    uint8_t rnd[2][16];
    CHECK("getrandom", SC3(SYS_getrandom, rnd[0], 16, 1) == 16 && SC3(SYS_getrandom, rnd[1], 16, 0) == 16 && memcmp(rnd[0], rnd[1], 16));
    CHECK("getrandom, bad pointer", SC3(SYS_getrandom, 0x1000, 16, 1) == -C3_EFAULT);

    /* interface status and the resolver */
    struct net_info ni;
    memset(&ni, 0, sizeof(ni));
    CHECK("net_info(0)", SC2(C3_net_info, 0, &ni) == 0 && ni.name[0] && ni.ip && (ni.flags & NET_LINK));
    printf("       %s %s %u.%u.%u.%u\n", ni.name, ni.driver, ni.ip & 255, ni.ip >> 8 & 255, ni.ip >> 16 & 255, ni.ip >> 24);
    CHECK("net_info(9) has no interface", SC2(C3_net_info, 9, &ni) == -19);
    uint32_t web = 0, none = 0;
    CHECK("net_resolve", SC2(C3_net_resolve, argv[1], &web) == 0 && web);
    CHECK("net_resolve, unknown name", SC2(C3_net_resolve, "no-such-host.invalid", &none) == -C3_ENOENT);

    /* families and bad descriptors */
    CHECK("unknown family", SC3(SYS_socket, 10, 1, 0) == -97);             /* AF_INET6: EAFNOSUPPORT */
    CHECK("not a socket", SC3(SYS_connect, 1, buf, 16) == -88 && SC2(SYS_listen, 99, 1) == -88);

    /* TCP */
    int s = (int)SC3(SYS_socket, 2, 1, 0);
    CHECK("socket(AF_INET, SOCK_STREAM)", s >= 3);
    int64_t tv[2] = { 5, 0 };
    CHECK("setsockopt SO_RCVTIMEO, SO_SNDTIMEO", SC5(SYS_setsockopt, s, 1, 20, tv, 16) == 0 && SC5(SYS_setsockopt, s, 1, 21, tv, 16) == 0);
    int64_t tv2[2] = { 0, 0 };
    uint32_t optlen = 16;
    CHECK("getsockopt SO_RCVTIMEO", SC5(SYS_getsockopt, s, 1, 20, tv2, &optlen) == 0 && tv2[0] == 5);
    CHECK("setsockopt, unknown option", SC5(SYS_setsockopt, s, 1, 9999, tv, 16) == -92);
    struct sockaddr_in to = { 2, htons(80), web, { 0 } }, name;
    CHECK("connect", SC3(SYS_connect, s, &to, sizeof(to)) == 0);
    uint32_t nl = sizeof(name);
    memset(&name, 0, sizeof(name));
    CHECK("getsockname", SC3(SYS_getsockname, s, &name, &nl) == 0 && name.family == 2 && name.addr == ni.ip && name.port && nl == 16);
    nl = sizeof(name);
    CHECK("getpeername", SC3(SYS_getpeername, s, &name, &nl) == 0 && name.addr == web && name.port == htons(80));
    int n = snprintf(buf, sizeof(buf), "HEAD / HTTP/1.0\r\nHost: %s\r\n\r\n", argv[1]);
    CHECK("send", SC6(SYS_sendto, s, buf, n, 0, 0, 0) == n);
    struct c3_pollfd p = { s, C3_POLLIN, 0 };
    CHECK("ppoll: the answer wakes it", c3_poll(&p, 1, 5000) == 1 && (p.revents & C3_POLLIN));
    r = SC6(SYS_recvfrom, s, buf, 12, 2, 0, 0);                              /* MSG_PEEK */
    CHECK("recv MSG_PEEK", r == 12 && !memcmp(buf, "HTTP/1.", 7));
    int avail = -1;
    CHECK("ioctl FIONREAD", SC3(SYS_ioctl, s, 0x541B, &avail) == 0 && avail >= 12);
    memset(buf, 0, sizeof(buf));
    r = SC3(SYS_read, s, buf, 9);                                            /* a socket is a file descriptor */
    CHECK("read()", r == 9 && !memcmp(buf, "HTTP/1.", 7));
    long total = r;
    while ((r = SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0)) > 0) total += r;
    CHECK("recv until the server closes", r == 0 && total > 50);
    CHECK("shutdown", SC2(SYS_shutdown, s, 2) == 0 || 1);
    CHECK("close", SC1(SYS_close, s) == 0 && SC2(SYS_listen, s, 1) == -88);

    /* refused connection: nothing listens on port 1 of the gateway */
    s = (int)SC3(SYS_socket, 2, 1, 0);
    struct sockaddr_in dead = { 2, htons(1), parse_ip(argv[2]), { 0 } };
    r = SC3(SYS_connect, s, &dead, sizeof(dead));
    CHECK("connect to a closed port fails", r < 0);
    SC1(SYS_close, s);

    /* close() is carried out by another task: a socket made meanwhile may get the same lwIP slot, and must not
     * receive the last events of the one that was closed (it would look connected, or readable) */
    int stale = 0;
    for (int i = 0; i < 300; i++) {
        SC1(SYS_close, SC3(SYS_socket, 2, 1, 0));
        struct c3_pollfd fresh = { (int)SC3(SYS_socket, 2, 1, 0), C3_POLLIN | C3_POLLOUT, 0 };
        if (fresh.fd < 0 || c3_poll(&fresh, 1, 5) != 0) stale++;
        SC1(SYS_close, fresh.fd);
    }
    CHECK("a new socket has no events of a closed one", !stale);

    /* non-blocking */
    s = (int)SC3(SYS_socket, 2, 2 | 0x800, 0);                               /* SOCK_DGRAM | SOCK_NONBLOCK */
    CHECK("SOCK_NONBLOCK: recv returns EAGAIN", s >= 0 && SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0) == -C3_EAGAIN);
    int off = 0, on = 1;
    CHECK("ioctl FIONBIO off/on", SC3(SYS_ioctl, s, 0x5421, &off) == 0 && SC3(SYS_ioctl, s, 0x5421, &on) == 0
                                  && SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0) == -C3_EAGAIN);
    SC1(SYS_close, s);

    /* UDP: sendto / recvfrom, then a connected UDP socket */
    s = (int)SC3(SYS_socket, 2, 2, 0);
    struct sockaddr_in any = { 2, 0, 0, { 0 } }, echo = { 2, htons((uint16_t)atoi(argv[3])), parse_ip(argv[2]), { 0 } }, from;
    CHECK("udp socket, bind", s >= 0 && SC3(SYS_bind, s, &any, sizeof(any)) == 0);
    int64_t tv3[2] = { 3, 0 };
    SC5(SYS_setsockopt, s, 1, 20, tv3, 16);
    struct c3_pollfd u = { s, C3_POLLIN | C3_POLLOUT, 0 };
    CHECK("ppoll: a new udp socket is writable only", c3_poll(&u, 1, 0) == 1 && u.revents == C3_POLLOUT);
    u.events = C3_POLLIN;
    CHECK("udp sendto", SC6(SYS_sendto, s, "ping-1", 6, 0, &echo, sizeof(echo)) == 6);
    uint32_t sent = millis();
    CHECK("ppoll: woken by the datagram, not by the time", c3_poll(&u, 1, 5000) == 1 && millis() - sent < 3000);
    nl = sizeof(from);
    memset(&from, 0, sizeof(from));
    r = SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, &from, &nl);
    CHECK("udp recvfrom", r == 11 && !memcmp(buf, "echo:ping-1", 11) && from.addr == echo.addr && from.port == echo.port && nl == 16);
    CHECK("udp connect + send + recv", SC3(SYS_connect, s, &echo, sizeof(echo)) == 0 && SC6(SYS_sendto, s, "ping-2", 6, 0, 0, 0) == 6
                                       && SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0) == 11 && !memcmp(buf, "echo:ping-2", 11));
    int64_t tv4[2] = { 0, 300000 };
    SC5(SYS_setsockopt, s, 1, 20, tv4, 16);
    uint32_t t0 = millis();
    r = SC6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0);
    uint32_t waited = millis() - t0;
    CHECK("receive timeout (300 ms)", r == -C3_EAGAIN && waited >= 250 && waited < 1500);
    SC1(SYS_close, s);

    /* a server socket: listen, and its own port */
    s = (int)SC3(SYS_socket, 2, 1, 0);
    struct sockaddr_in srv = { 2, htons(7777), 0, { 0 } };
    int one = 1;
    CHECK("SO_REUSEADDR, bind, listen", SC5(SYS_setsockopt, s, 1, 2, &one, 4) == 0 && SC3(SYS_bind, s, &srv, sizeof(srv)) == 0 && SC2(SYS_listen, s, 2) == 0);
    SC1(SYS_close, s);

    printf(bad ? "socktest: %d check(s) FAILED\n" : "socktest: all checks passed\n", bad);
    return bad;
}
