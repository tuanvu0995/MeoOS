/* The listening sockets of services with "start = demand". init opens one, waits for the first connection
 * without polling, starts the service and lets it take the socket; the service accepts the connection
 * itself. When the service ends, the socket stays with init, or is opened anew if the service did not end
 * on purpose. docs/system/services.md, "Start on demand".
 *
 * Init is woken through the socket's netconn callback: the callback lwIP installed is kept and called first,
 * so poll() and accept() work as before. A connection accepted from such a socket inherits the callback,
 * which is why the netconn is compared with the listening ones before init is woken. */
#include "svc.h"
#include "service.h"
#include "firewall.h"
#include "netsock.h"
#include "lwip/sockets.h"
#include "lwip/api.h"
#include "lwip/priv/sockets_priv.h"

static struct listener {
    char name[SVC_NAME_MAX];            /* empty: free */
    int sock;
    uint16_t port;
    uint32_t idle_s;
    volatile bool handed, taken, went_idle;
    struct netconn *volatile conn;
} listeners[SVC_LISTEN_MAX];

static netconn_callback socket_event;   /* lwIP's own callback for sockets */

static void on_event(struct netconn *conn, enum netconn_evt evt, u16_t len)
{
    socket_event(conn, evt, len);
    if (evt != NETCONN_EVT_RCVPLUS) return;
    for (int i = 0; i < SVC_LISTEN_MAX; i++)
        if (listeners[i].conn == conn) { init_wake(); return; }
}

static struct listener *find(const char *name)
{
    for (int i = 0; i < SVC_LISTEN_MAX; i++)
        if (listeners[i].name[0] && !strcmp(listeners[i].name, name)) return &listeners[i];
    return NULL;
}

int svc_listen_open(const char *name, uint32_t addr, uint16_t port, uint32_t idle_s)
{
    struct listener *l = find(name);
    for (int i = 0; i < SVC_LISTEN_MAX && !l; i++) if (!listeners[i].name[0]) l = &listeners[i];
    if (!l) return SVC_LISTEN_FULL;
    if (l->name[0]) return 0;
    struct sockaddr_in sa;
    int one = 1;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = lwip_htons(port);
    sa.sin_addr.s_addr = addr;
    int s = net_socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return SVC_LISTEN_FAILED;
    lwip_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (lwip_bind(s, (struct sockaddr *)&sa, sizeof(sa)) || lwip_listen(s, 10)) {
        net_close(s);
        return SVC_LISTEN_FAILED;
    }
    struct netconn *conn = lwip_socket_dbg_get_socket(s)->conn;
    l->sock = s;
    l->port = port;
    l->idle_s = idle_s;
    l->handed = l->taken = l->went_idle = false;
    strlcpy(l->name, name, sizeof(l->name));
    socket_event = conn->callback;
    l->conn = conn;
    conn->callback = on_event;
    return 0;
}

void svc_listen_close(const char *name)
{
    struct listener *l = find(name);
    if (!l) return;
    fw_service_close(name);
    l->conn = NULL;
    l->name[0] = 0;
    net_close(l->sock);
}

bool svc_listen_pending(const char *name)
{
    struct listener *l = find(name);
    if (!l) return false;
    struct pollfd p = { l->sock, POLLIN, 0 };
    return lwip_poll(&p, 1, 0) > 0;
}

void svc_listen_hand(const char *name, bool handed)
{
    struct listener *l = find(name);
    if (!l) return;
    l->taken = false;
    l->handed = handed;
}

bool svc_listen_went_idle(const char *name)
{
    struct listener *l = find(name);
    if (!l || !l->went_idle) return false;
    l->went_idle = false;
    return true;
}

int svc_listen_port(const char *name)
{
    const struct listener *l = find(name);
    return l ? l->port : 0;
}

/* ---- for the service itself (include/service.h) ---- */

int service_listen_fd(uint32_t *idle_s)
{
    struct listener *l = find(current_task->name);
    if (!l || !l->handed || l->taken) return -1;
    l->taken = true;
    *idle_s = l->idle_s;
    return l->sock;
}

void service_idle_exit(void)
{
    struct listener *l = find(current_task->name);
    if (l && l->handed) l->went_idle = true;
}
