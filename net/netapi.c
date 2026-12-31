/* The network API for apps (include/netapi.h), for apps linked into the kernel image: straight onto lwIP.
 * Apps that run as processes get the same functions from user/lib/net.c. */
#include "net.h"
#include "netapi.h"
#include "lwip/sockets.h"
#include "netsock.h"

static int fail(void) { return errno > 0 ? -errno : -22; }

static void addr_of(struct sockaddr_in *sa, uint32_t ip, uint16_t port)
{
    memset(sa, 0, sizeof(*sa));
    sa->sin_len = sizeof(*sa);
    sa->sin_family = AF_INET;
    sa->sin_port = lwip_htons(port);
    sa->sin_addr.s_addr = ip;
}

/* Who opened which socket, so that an app that is ended does not keep any (net_close_owner). lwIP's socket
 * numbers are 0 .. MEMP_NUM_NETCONN-1. The owner is the app: its threads end with it. 0 = nobody. */
static uint8_t owner_of[MEMP_NUM_NETCONN];

static int owned(int fd)
{
    if (fd >= 0 && fd < MEMP_NUM_NETCONN) owner_of[fd] = current_task->app ? current_task->app : (uint8_t)current_task->id;
    return fd;
}

void net_close_owner(int task_id)
{
    /* called by the collector of dead tasks, which must never wait: the close itself is done elsewhere */
    for (int fd = 0; fd < MEMP_NUM_NETCONN; fd++)
        if (owner_of[fd] && owner_of[fd] == task_id) { owner_of[fd] = 0; net_close_async(fd); }
}

int c3_socket(int type)
{
    /* the owner is noted inside the same no-kill section: a kill that was held off during the call is carried
     * out when the section ends, and a socket without an owner would never be closed */
    task_nokill_enter();
    int s = net_socket(AF_INET, type == C3_SOCK_DGRAM ? SOCK_DGRAM : SOCK_STREAM, 0);
    int r = s < 0 ? fail() : owned(s);
    task_nokill_leave();
    return r;
}

int c3_connect(int fd, uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    addr_of(&sa, ip, port);
    return net_connect(fd, (struct sockaddr *)&sa, sizeof(sa)) ? fail() : 0;
}

int c3_bind(int fd, uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    addr_of(&sa, ip, port);
    return lwip_bind(fd, (struct sockaddr *)&sa, sizeof(sa)) ? fail() : 0;
}

/* Apps inside the kernel image are the system: nothing to ask for */
int c3_inbound_allow(uint16_t port, int proto, int scope) { (void)port; (void)proto; (void)scope; return -38; }
int c3_inbound_close(uint16_t port, int proto) { (void)port; (void)proto; return -38; }

int c3_fw_get(struct c3_fw_view *out) { (void)out; return -38; }
int c3_fw_set(const struct c3_fw_config *in) { (void)in; return -38; }
int c3_fw_revoke(const char *app) { (void)app; return -38; }

/* Wi-Fi is for System Settings, which runs as a process; the shell has the wifi command */
int c3_wifi_status(struct c3_wifi_status *out) { (void)out; return -38; }
int c3_wifi_scan(void) { return -38; }
int c3_wifi_list(struct c3_wifi_network *out, int max) { (void)out; (void)max; return -38; }
int c3_wifi_join(const struct c3_wifi_join *in) { (void)in; return -38; }
int c3_wifi_leave(void) { return -38; }
int c3_wifi_forget(const uint8_t *ssid, int len) { (void)ssid; (void)len; return -38; }

int c3_listen(int fd, int backlog) { return lwip_listen(fd, backlog) ? fail() : 0; }

int c3_accept(int fd, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    task_nokill_enter();            /* as in c3_socket: the owner is noted before a held-off kill can strike */
    int c = net_accept(fd, (struct sockaddr *)&sa, &sl);
    int r = c < 0 ? fail() : owned(c);
    task_nokill_leave();
    if (c < 0) return r;
    if (ip) *ip = sa.sin_addr.s_addr;
    if (port) *port = lwip_ntohs(sa.sin_port);
    return c;
}

int c3_send(int fd, const void *data, size_t n)
{
    int r = net_send(fd, data, n, 0);
    return r < 0 ? fail() : r;
}

int c3_recv(int fd, void *buf, size_t n)
{
    int r = net_recv(fd, buf, n, 0);
    return r < 0 ? fail() : r;
}

int c3_sendto(int fd, const void *data, size_t n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    addr_of(&sa, ip, port);
    int r = net_sendto(fd, data, n, 0, (struct sockaddr *)&sa, sizeof(sa));
    return r < 0 ? fail() : r;
}

int c3_recvfrom(int fd, void *buf, size_t n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    int r = net_recvfrom(fd, buf, n, 0, (struct sockaddr *)&sa, &sl);
    if (r < 0) return fail();
    if (ip) *ip = sa.sin_addr.s_addr;
    if (port) *port = lwip_ntohs(sa.sin_port);
    return r;
}

int c3_sock_timeout(int fd, uint32_t ms)
{
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    if (lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv))) return fail();
    return lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) ? fail() : 0;
}

int c3_sock_nonblock(int fd, int on)
{
    int v = on != 0;
    return lwip_ioctl(fd, FIONBIO, &v) ? fail() : 0;
}

int c3_shutdown(int fd, int how) { return net_shutdown(fd, how) ? fail() : 0; }
int c3_sock_close(int fd)
{
    if (fd >= 0 && fd < MEMP_NUM_NETCONN) owner_of[fd] = 0;
    return net_close(fd) ? fail() : 0;
}
int c3_resolve(const char *host, uint32_t *ip) { return net_resolve(host, ip) ? 0 : -2; }
