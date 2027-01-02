/* The inbound firewall (docs/network/firewall.md). Every IPv4 packet passes fw_ip4_input() before the stack looks at
 * it; while the firewall is enabled, a new TCP connection or UDP datagram gets in only if a rule or an opening
 * of a listening service allows it, or if it answers UDP that this machine sent. Outgoing traffic is free.
 *
 * Locking: what the packet path reads (live, open, flows, counters) belongs to the TCP/IP core lock, which
 * the path already holds. 'edit' serialises changes of the rules and of the file; it is taken before the core
 * lock, never inside it. */
#include "firewall.h"
#include "fw.h"
#include "net.h"
#include "perm.h"
#include "proc.h"
#include "vfs.h"
#include "ksync.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/sys.h"

#define FW_FILE      "/etc/firewall.conf"
#define FW_NEW_FILE  "/etc/firewall.conf.new"
#define FW_BAD_FILE  "/etc/firewall.conf.damaged"       /* a damaged file, as it was before a save */
#define FW_OLD_FILE  "/etc/firewall"                 /* the format before this firewall: no longer read */
#define FW_LOG_MS    10000u                          /* at most one line about refused traffic in this time */

static struct rmutex edit = RMUTEX_INIT;
static bool unread;                                  /* no memory to read the file: see net/fw.h (under 'edit') */
static struct fw_config live = { .enabled = true, .limit = FW_LIMIT_DEFAULT };
static struct fw_opening openings[FW_MAX_OPENINGS];
static struct { bool with_task, app, listened; uint16_t uid; int pid; uint32_t serial; } owner[FW_MAX_OPENINGS];
static struct fw_flow flows[FW_FLOWS];
/* The sockets of processes that receive on a port, by lwIP's socket number */
static struct fw_sock socks[MEMP_NUM_NETCONN];
static uint32_t last_ticket;                         /* of the closes under way (net/fw_core.h) */
static uint32_t dropped, over_limit, last_log;
static bool logged;                                  /* last_log holds a time */

/* ---- openings (core lock held) ---- */

static bool listening(uint8_t proto, uint16_t port)
{
    if (proto == FW_PROTO_TCP) {
        for (struct tcp_pcb_listen *l = tcp_listen_pcbs.listen_pcbs; l; l = l->next)
            if (l->local_port == port) return true;
    } else {
        for (struct udp_pcb *u = udp_pcbs; u; u = u->next)
            if (u->local_port == port) return true;
    }
    return false;
}

/* Close what has lost its owner: a task that ended, or for an app the last listener of the port, so that the
 * next program to listen there does not inherit the yes */
static void tidy_openings(void)
{
    for (int i = 0; i < FW_MAX_OPENINGS; i++) {
        if (!openings[i].name[0]) continue;
        bool gone = owner[i].with_task && !task_alive(owner[i].pid, owner[i].serial);
        if (owner[i].app) {
            if (listening(openings[i].proto, openings[i].port)) owner[i].listened = true;
            else if (owner[i].listened) gone = true;
        }
        if (gone) openings[i].name[0] = 0;
    }
}

/* The slot of this opening (port 0: any of that name), else a free one, else -1. A service has one port. */
static int slot_of(const char *name, uint16_t uid, bool app, uint8_t proto, uint16_t port)
{
    int free = -1;
    for (int i = 0; i < FW_MAX_OPENINGS; i++) {
        if (!openings[i].name[0]) {
            if (free < 0) free = i;
        } else if (owner[i].app == app && !strcmp(openings[i].name, name) &&
                   (!app || (owner[i].uid == uid && openings[i].proto == proto && openings[i].port == port))) {
            return i;
        }
    }
    return free;
}

/* Is opening i this user's app's? */
static bool opening_of(int i, const char *app, uint16_t uid)
{
    return owner[i].app && owner[i].uid == uid && !strcmp(openings[i].name, app);
}

/* Core lock held: does a socket that is not this app's receive on the port already, or a service? */
static bool held(const char *app, uint16_t uid, uint8_t proto, uint16_t port)
{
    bool other = false, own = false;
    for (int i = 0; i < MEMP_NUM_NETCONN; i++)
        if (socks[i].used && socks[i].proto == proto && socks[i].port == port) {
            if (strcmp(socks[i].app, app) || socks[i].uid != uid) other = true;
            else own = true;
        }
    for (int i = 0; i < FW_MAX_OPENINGS; i++)
        if (openings[i].name[0] && openings[i].proto == proto && openings[i].port == port &&
            !opening_of(i, app, uid)) other = true;
    return other || (!own && listening(proto, port));        /* the last: the kernel's own sockets */
}

static bool set_opening(const char *name, uint16_t uid, bool app, uint8_t proto, uint16_t port, bool any_source, bool with_task,
                        int pid, uint32_t serial)
{
    LOCK_TCPIP_CORE();
    tidy_openings();
    int slot = app && held(name, uid, proto, port) ? -1 : slot_of(name, uid, app, proto, port);
    if (slot >= 0) {
        strlcpy(openings[slot].name, name, sizeof(openings[slot].name));
        openings[slot].proto = proto;
        openings[slot].port = port;
        openings[slot].any_source = any_source;
        owner[slot].app = app;
        owner[slot].uid = uid;
        owner[slot].listened = false;
        owner[slot].with_task = with_task;
        owner[slot].pid = pid;
        owner[slot].serial = serial;
        tidy_openings();                        /* notes a listener that is there already */
    }
    UNLOCK_TCPIP_CORE();
    return slot >= 0;
}

static void close_openings(const char *name, int uid, bool app, uint8_t proto, uint16_t port)
{
    LOCK_TCPIP_CORE();
    for (int i = 0; i < FW_MAX_OPENINGS; i++)
        if (owner[i].app == app && !strcmp(openings[i].name, name) && (uid < 0 || owner[i].uid == uid) &&
            (!port || (openings[i].proto == proto && openings[i].port == port))) openings[i].name[0] = 0;
    UNLOCK_TCPIP_CORE();
}

void fw_service_open(const char *name, uint8_t proto, uint16_t port, bool with_task)
{
    if (!set_opening(name, 0, false, proto, port, false, with_task, current_task->id, current_task->serial))
        kprintf("[firewall] too many open ports: %s stays closed\n", name);
}

void fw_service_close(const char *name) { close_openings(name, -1, false, 0, 0); }

bool fw_app_open(const char *app, uint16_t uid, uint8_t proto, uint16_t port, bool any_source, int pid, uint32_t serial)
{
    return set_opening(app, uid, true, proto, port, any_source, true, pid, serial);
}

void fw_app_close(const char *app, uint16_t uid, uint8_t proto, uint16_t port) { close_openings(app, uid, true, proto, port); }

void fw_check_listeners(void)
{
    LOCK_TCPIP_CORE();
    tidy_openings();
    UNLOCK_TCPIP_CORE();
}

/* ---- the sockets of processes ---- */

void fw_socket_bound(int fd, const struct proc *p, uint8_t proto, uint16_t port)
{
    if (fd < 0 || fd >= MEMP_NUM_NETCONN) return;
    LOCK_TCPIP_CORE();
    /* asked under the lock: a permission switched off meanwhile either shows here or cuts the record after */
    int scope = perm_listen_scope(p);
    struct fw_sock seen = { .proto = proto, .port = port, .uid = current_task->uid, .scope = (uint8_t)scope };
    strlcpy(seen.app, p->app_id, sizeof(seen.app));
    fw_sock_record(&socks[fd], &seen);
    UNLOCK_TCPIP_CORE();
}

void fw_socket_accepted(int from, int fd)
{
    if (from < 0 || from >= MEMP_NUM_NETCONN || fd < 0 || fd >= MEMP_NUM_NETCONN) return;
    LOCK_TCPIP_CORE();
    fw_sock_inherit(&socks[fd], &socks[from]);
    UNLOCK_TCPIP_CORE();
}

bool fw_port_opened(const char *app, uint16_t uid, uint8_t proto, uint16_t port)
{
    bool open = false;
    LOCK_TCPIP_CORE();
    tidy_openings();
    for (int i = 0; i < FW_MAX_OPENINGS; i++)
        if (openings[i].name[0] && openings[i].proto == proto && openings[i].port == port && opening_of(i, app, uid))
            open = true;
    UNLOCK_TCPIP_CORE();
    return open;
}

uint32_t fw_socket_closing(int fd)
{
    if (fd < 0 || fd >= MEMP_NUM_NETCONN) return 0;
    LOCK_TCPIP_CORE();
    if (!++last_ticket) last_ticket = 1;
    uint32_t ticket = last_ticket;
    fw_sock_closing(&socks[fd], ticket);
    UNLOCK_TCPIP_CORE();
    return ticket;
}

void fw_socket_closed(int fd, uint32_t ticket)
{
    if (fd < 0 || fd >= MEMP_NUM_NETCONN) return;
    LOCK_TCPIP_CORE();
    fw_sock_closed(&socks[fd], ticket);
    UNLOCK_TCPIP_CORE();
}

/* Core lock held: is this source outside what a socket on that port may hear from? */
static bool out_of_scope(const struct fw_packet *p)
{
    for (int i = 0; i < MEMP_NUM_NETCONN; i++)
        if (socks[i].used && socks[i].proto == p->proto && socks[i].port == p->dport &&
            (socks[i].scope == PERM_LISTEN_NONE || (socks[i].scope == PERM_LISTEN_LAN && !p->lan))) return true;
    return false;
}

bool fw_port_free(const char *app, uint16_t uid, uint8_t proto, uint16_t port)
{
    bool ok = true;
    LOCK_TCPIP_CORE();
    tidy_openings();
    for (int i = 0; i < FW_MAX_OPENINGS; i++)
        if (openings[i].name[0] && owner[i].app && openings[i].proto == proto && openings[i].port == port &&
            !opening_of(i, app, uid)) ok = false;
    UNLOCK_TCPIP_CORE();
    return ok;
}

/* Core lock held: end every TCP connection that came in to the port */
static void abort_port(uint16_t port)
{
    struct tcp_pcb *pcb = tcp_active_pcbs;
    while (pcb) {
        if (pcb->local_port == port) {
            tcp_abort(pcb);
            pcb = tcp_active_pcbs;              /* the list changed under us: from the start */
        } else pcb = pcb->next;
    }
}

void fw_app_cut(const char *app, int uid)
{
    LOCK_TCPIP_CORE();
    for (int i = 0; i < FW_MAX_OPENINGS; i++)
        if (openings[i].name[0] && owner[i].app && !strcmp(openings[i].name, app) && (uid < 0 || owner[i].uid == uid)) {
            if (openings[i].proto == FW_PROTO_TCP) abort_port(openings[i].port);
            openings[i].name[0] = 0;
        }
    for (int i = 0; i < MEMP_NUM_NETCONN; i++)
        if (socks[i].used && !strcmp(socks[i].app, app) && (uid < 0 || socks[i].uid == uid)) {
            socks[i].scope = PERM_LISTEN_NONE;
            if (socks[i].proto == FW_PROTO_TCP) abort_port(socks[i].port);
        }
    UNLOCK_TCPIP_CORE();
}

bool fw_port_held(const char *app, uint16_t uid, uint8_t proto, uint16_t port)
{
    LOCK_TCPIP_CORE();
    tidy_openings();
    bool r = held(app, uid, proto, port);
    UNLOCK_TCPIP_CORE();
    return r;
}

/* ---- the packet path (TCP/IP task, core lock held) ---- */

/* One line per FW_LOG_MS: a flood must not flood the console */
static void log_refused(const char *what, uint32_t src, unsigned port, const char *why)
{
    if (logged && ticks - last_log < FW_LOG_MS) return;
    logged = true;
    last_log = ticks;
    kprintf("[firewall] %s from %u.%u.%u.%u to port %u %s (more in 'firewall')\n", what, (unsigned)(src >> 24),
            (unsigned)(src >> 16 & 255), (unsigned)(src >> 8 & 255), (unsigned)(src & 255), port, why);
}

/* LWIP_HOOK_IP4_INPUT (net/lwipopts.h): 1 if the packet was taken (and freed) */
int fw_ip4_input(struct pbuf *p, struct netif *inp)
{
    /* What the machine sends itself (127.0.0.1) never passes a wire; from a wire, no packet may claim to be it */
    if (ip4_addr_isloopback(netif_ip4_addr(inp))) return 0;
    uint8_t head[FW_HEADER_MAX];
    size_t len = pbuf_copy_partial(p, head, sizeof(head), 0);
    if (len >= 20 && head[12] == 127) {
        pbuf_free(p);
        return 1;
    }
    struct fw_packet k;
    enum fw_class class = fw_classify(head, len, p->tot_len, &k);
    if (class == FW_PASS || (class == FW_DROP && !live.enabled)) return 0;
    uint32_t ip = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(inp)));
    uint32_t mask = lwip_ntohl(ip4_addr_get_u32(netif_ip4_netmask(inp)));
    k.lan = ip && mask && (k.src & mask) == (ip & mask);
    if (class == FW_CHECK) {
        if (fw_flow_reply(flows, &k, ticks)) return 0;
        tidy_openings();
        if (!out_of_scope(&k) && (!live.enabled || fw_allowed(&live, openings, FW_MAX_OPENINGS, &k))) return 0;
    }
    if (k.dst == ip) {                  /* broadcast and multicast noise of the network is not worth counting */
        dropped++;
        log_refused(k.proto == FW_PROTO_TCP ? "connection" : "packet", k.src, k.dport, "blocked");
    }
    pbuf_free(p);
    return 1;
}

void fw_frame_sent(const void *frame, size_t len)
{
    const uint8_t *f = frame, *ip = f + 14;
    if (len < 14 + 20 + 8 || f[12] != 0x08 || f[13] != 0x00 || ip[9] != FW_PROTO_UDP) return;
    size_t ihl = (size_t)(ip[0] & 15) * 4;
    if (ihl < 20 || len < 14 + ihl + 8 || (ip[6] & 0x1F) || ip[7]) return;      /* a later fragment: no ports */
    const uint8_t *udp = ip + ihl;
    uint32_t dst = (uint32_t)ip[16] << 24 | (uint32_t)ip[17] << 16 | (uint32_t)ip[18] << 8 | ip[19];
    fw_flow_sent(flows, dst, (uint16_t)(udp[2] << 8 | udp[3]), (uint16_t)(udp[0] << 8 | udp[1]), ticks);
}

/* ---- the per-source limit ---- */

/* Connections of one peer to one local port that lwIP knows about (includes the one just accepted) */
static int connections_from(uint32_t peer, uint16_t port)
{
    int count = 0;
    sys_prot_t p = sys_arch_protect();          /* the list belongs to the tcpip thread: look quickly */
    for (struct tcp_pcb *pcb = tcp_active_pcbs; pcb; pcb = pcb->next)
        if (pcb->local_port == port && ip4_addr_get_u32(ip_2_ip4(&pcb->remote_ip)) == peer) count++;
    sys_arch_unprotect(p);
    return count;
}

bool net_allowed(uint32_t peer_ip, uint16_t local_port)
{
    LOCK_TCPIP_CORE();
    bool ok = !live.limit || connections_from(peer_ip, local_port) <= live.limit;
    if (!ok) {
        over_limit++;
        log_refused("connection", lwip_ntohl(peer_ip), local_port, "is over the per-source limit");
    }
    UNLOCK_TCPIP_CORE();
    return ok;
}

/* ---- the rules and their file ---- */

/* Parse the rule file as it is on the disk: how many things are wrong with it, -1 if it cannot be read in full,
 * or -2 if there is no memory to look. In the last two cases 'out' holds the defaults. */
static int load_file(struct fw_config *out)
{
    fw_config_defaults(out);
    char *text = kmalloc(FW_CONFIG_MAX + 2);
    if (!text) return -2;
    int fd = vfs_open(FW_FILE, VO_READ), n = 0, got = 0;
    if (fd >= 0) {
        while (n <= FW_CONFIG_MAX && (got = vfs_read(fd, text + n, (uint32_t)(FW_CONFIG_MAX + 1 - n))) > 0) n += got;
        vfs_close(fd);
    }
    int bad = -1;
    if (fd >= 0 && got >= 0 && n <= FW_CONFIG_MAX) {
        text[n] = 0;
        bad = fw_config_parse(text, (size_t)n, out);
    }
    kfree(text);
    return bad;
}

/* The stored rules. A missing file means the defaults (enabled, no rules); a file that cannot be read in full
 * leaves the machine closed the same way. */
static int read_file(struct fw_config *out)
{
    struct vstat st;
    if (vfs_stat(FW_FILE, &st)) {
        fw_config_defaults(out);
        if (!vfs_stat(FW_OLD_FILE, &st)) kprintf("[firewall] %s is no longer read: use %s\n", FW_OLD_FILE, FW_FILE);
        return 0;
    }
    int bad = load_file(out);
    if (bad == -2) kprintf("[firewall] no memory to read %s\n", FW_FILE);
    else if (bad < 0) kprintf("[firewall] cannot read %s: enabled without rules\n", FW_FILE);
    else if (bad) kprintf("[firewall] %s is damaged (%d bad line(s)): enabled, its allow rules ignored\n", FW_FILE, bad);
    return bad;
}

/* Before the file is replaced: if it is damaged, the rules in use lack what it says, so keep it beside the new
 * one. 0, or -1 if it could not be kept (then nothing may overwrite it). */
static int keep_damaged(struct fw_config *scratch)
{
    struct vstat st;
    if (vfs_stat(FW_FILE, &st)) return 0;
    int bad = load_file(scratch);
    if (!bad) return 0;
    if (bad == -2) return -1;           /* not known to be damaged: an earlier copy must not be replaced */
    char part[256];
    int from = vfs_open(FW_FILE, VO_READ), to = -1, n = -1;
    if (from >= 0) to = vfs_open(FW_BAD_FILE, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (to >= 0)
        while ((n = vfs_read(from, part, sizeof(part))) > 0)
            if (vfs_write(to, part, (uint32_t)n) != n) { n = -1; break; }
    bool ok = !n && !vfs_fsync(to);
    if (to >= 0) vfs_close(to);
    if (from >= 0) vfs_close(from);
    if (ok) kprintf("[firewall] the damaged %s was copied to %s\n", FW_FILE, FW_BAD_FILE);
    else kprintf("[firewall] cannot copy the damaged %s to %s: not saving over it\n", FW_FILE, FW_BAD_FILE);
    return ok ? 0 : -1;
}

static void make_live(const struct fw_config *c)
{
    LOCK_TCPIP_CORE();
    live = *c;
    UNLOCK_TCPIP_CORE();
}

void fw_init(void)
{
    static struct fw_config c;          /* start-up only: too large for the stack */
    unread = read_file(&c) == -2;
    live = c;                           /* no TCP/IP task yet, hence no lock */
    if (fw_apps_init) fw_apps_init();
    kprintf("[firewall] %s, %d rule(s)\n", c.enabled ? "enabled" : "disabled", c.nrules);
}

/* Read the file into the rules in use. False: no memory; the rules in use stay and nothing may be saved. */
static bool load(void)
{
    struct fw_config *c = kmalloc(sizeof(*c));
    unread = !c || read_file(c) == -2;
    if (!unread) make_live(c);
    kfree(c);
    return !unread;
}

void fw_edit_begin(void)
{
    rmutex_lock(&edit);
    if (unread) load();
}

void fw_edit_end(void)   { rmutex_unlock(&edit); }

void fw_snapshot(struct fw_status *out)
{
    LOCK_TCPIP_CORE();
    tidy_openings();
    out->config = live;
    memcpy(out->open, openings, sizeof(openings));
    out->dropped = dropped;
    out->over_limit = over_limit;
    out->unread = unread;
    UNLOCK_TCPIP_CORE();
}

static int write_file(const struct fw_config *c)
{
    char *text = kmalloc(FW_CONFIG_MAX + 1);
    struct fw_config *scratch = kmalloc(sizeof(*scratch));
    int n = -1;
    if (text && scratch && !keep_damaged(scratch)) {
        n = fw_config_format_checked(c, text, FW_CONFIG_MAX + 1, scratch);
        if (n < 0) kprintf("[firewall] refusing to write rules that would not be read back\n");
    }
    int fd = n < 0 ? -1 : vfs_open(FW_NEW_FILE, VO_WRITE | VO_CREAT | VO_TRUNC);
    bool ok = fd >= 0 && vfs_write(fd, text, (uint32_t)n) == n && !vfs_fsync(fd);
    if (fd >= 0) vfs_close(fd);
    kfree(scratch);
    kfree(text);
    return ok && !vfs_rename(FW_NEW_FILE, FW_FILE) ? 0 : -1;
}

int fw_apply(const struct fw_config *c)
{
    if (unread) return -1;              /* the file may hold rules that 'c' lacks */
    uint16_t uid = current_task->uid;
    current_task->uid = 0;
    int r = write_file(c);
    current_task->uid = uid;
    if (r) return -1;
    make_live(c);
    return 0;
}

int fw_reload(void) { return load() ? 0 : -1; }
