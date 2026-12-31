/* httpd: a small web server. Serves the routes that apps register with HTTP_ROUTE() and the files
 * in /var/www, over HTTP/1.0, up to 3 requests at a time. */
#include "net.h"
#include "firewall.h"
#include "fw_core.h"
#include "ksync.h"
#include "c3os.h"
#include "pkg.h"
#include "service.h"
#include "lwip/sockets.h"
#include "netsock.h"
#include "lwip/netif.h"
#include "netdev.h"
#include "pathbuf.h"

#define HTTP_PORT 80
#define WEB_ROOT  "/var/www"

static const char *content_type(const char *path)
{
    static const struct { const char *ext, *type; } types[] = {
        { ".html", "text/html; charset=utf-8" }, { ".htm", "text/html; charset=utf-8" },
        { ".css", "text/css" }, { ".js", "application/javascript" }, { ".json", "application/json" },
        { ".txt", "text/plain; charset=utf-8" }, { ".png", "image/png" }, { ".jpg", "image/jpeg" },
        { ".gif", "image/gif" }, { ".svg", "image/svg+xml" }, { ".ico", "image/x-icon" },
    };
    const char *dot = strrchr(path, '.');
    for (unsigned i = 0; dot && i < sizeof(types) / sizeof(types[0]); i++)
        if (!strcmp(dot, types[i].ext)) return types[i].type;
    return "application/octet-stream";
}

static void send_str(int s, const char *text) { net_send(s, text, strlen(text), 0); }

static void send_error(int s, const char *status)
{
    char buf[200];
    ksnprintf(buf, sizeof(buf), "HTTP/1.0 %s\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n%s\n", status, status);
    send_str(s, buf);
}

/* ---- routes registered by apps (c3os.h) ---- */
extern const struct http_route __http_routes_start[], __http_routes_end[];

static bool route_matches(const struct http_route *r, const char *path)
{
    size_t n = strlen(r->path);
    return n && r->path[n - 1] == '*' ? !strncmp(path, r->path, n - 1) : !strcmp(path, r->path);
}

static const struct http_route *find_route(const char *path)
{
    for (const struct http_route *r = __http_routes_start; r != __http_routes_end; r++) {
        if (route_matches(r, path)) return r;
    }
    return NULL;
}

void http_begin(struct http_req *req, const char *status, const char *type)
{
    char head[160];
    if (req->started) return;
    req->started = true;
    ksnprintf(head, sizeof(head), "HTTP/1.0 %s\r\nServer: MeoOS\r\nContent-Type: %s\r\nConnection: close\r\n\r\n", status, type);
    send_str(req->sock, head);
}

void http_write(struct http_req *req, const void *data, int len)
{
    http_begin(req, "200 OK", "text/plain; charset=utf-8");
    if (len > 0) net_send(req->sock, data, (size_t)len, 0);
}

struct http_out { struct http_req *req; char buf[128]; int n; };

static void http_put(void *ctx, char c)
{
    struct http_out *o = ctx;
    o->buf[o->n++] = c;
    if (o->n == (int)sizeof(o->buf)) { http_write(o->req, o->buf, o->n); o->n = 0; }
}

void http_printf(struct http_req *req, const char *fmt, ...)
{
    struct http_out o;
    o.req = req;
    o.n = 0;
    va_list ap;
    va_start(ap, fmt);
    kvfmt(http_put, &o, fmt, ap);
    va_end(ap);
    http_write(req, o.buf, o.n);
}

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool find_arg(const char *s, const char *name, char *out, int max)
{
    size_t n = strlen(name);
    while (*s) {
        const char *end = s + strcspn(s, "&");
        if (!strncmp(s, name, n) && s[n] == '=') {
            int len = 0;
            for (s += n + 1; s < end && len < max - 1; s++) {
                if (*s == '+') out[len++] = ' ';
                else if (*s == '%' && s + 2 < end && hex_digit(s[1]) >= 0 && hex_digit(s[2]) >= 0) {
                    out[len++] = (char)(hex_digit(s[1]) * 16 + hex_digit(s[2]));
                    s += 2;
                } else out[len++] = *s;
            }
            out[len] = 0;
            return true;
        }
        s = *end ? end + 1 : end;
    }
    return false;
}

bool http_arg(struct http_req *req, const char *name, char *out, int max)
{
    if (max < 1) return false;
    out[0] = 0;
    return find_arg(req->query, name, out, max) || find_arg(req->body, name, out, max);
}

/* Limits: a client gets REQ_MS in total to deliver its request (not per read, or one byte every few seconds
 * would hold the only worker for hours) and SEND_MS to take a file. */
#define FIRST_MS  2000      /* a client that has not sent a byte after this long is idle, not slow */
#define REQ_MS    8000
#define SEND_MS   30000
#define BODY_MAX  1024
#define REQ_SIZE  1536
#define WORKERS   3         /* simultaneous requests: a stalled client must not block everybody */

static int recv_by(int s, void *buf, size_t n, uint32_t deadline)
{
    int32_t left = (int32_t)(deadline - ticks);
    if (left <= 0) return -1;
    struct timeval tv = { left / 1000, (left % 1000) * 1000 };
    lwip_setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return net_recv(s, buf, n, 0);
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* Content-Length from the header lines (the request line is skipped). 0 if absent, -1 if repeated with
 * another value, malformed or larger than BODY_MAX. */
static int content_length(const char *req, const char *body)
{
    static const char name[] = "content-length:";
    int found = -2;
    for (const char *p = strchr(req, '\n'); p && p + 1 < body; p = strchr(p + 1, '\n')) {
        const char *h = p + 1;
        size_t i = 0;
        while (name[i] && lower(h[i]) == name[i]) i++;
        if (name[i]) continue;
        h += i;
        while (*h == ' ' || *h == '\t') h++;
        if (*h < '0' || *h > '9') return -1;
        uint32_t v = 0;
        while (*h >= '0' && *h <= '9') { v = v * 10 + (uint32_t)(*h++ - '0'); if (v > BODY_MAX) return -1; }
        if (found != -2 && found != (int)v) return -1;
        found = (int)v;
    }
    return found == -2 ? 0 : found;
}

/* Where `path` leads once its links are followed, in abs (VPATH_MAX bytes): is that in the web root? */
static bool in_web_root(const char *path, char *abs)
{
    struct vfs_resolved walked;
    size_t rl = strlen(WEB_ROOT);
    return !vfs_realpath("/", path, VFS_FOLLOW_LAST | VFS_MISSING_LAST_OK, NULL, abs, &walked) &&
           !strncmp(abs, WEB_ROOT, rl) && (!abs[rl] || abs[rl] == '/');
}

static struct rmutex route_lock = RMUTEX_INIT;      /* route handlers were written for one request at a time: keep that */

static void serve(int s, char *req)     /* req: REQ_SIZE bytes, one per worker, off the task's stack */
{
    uint32_t start = ticks, deadline = start + FIRST_MS;
    PATH_BUF(path);
    PATH_BUF(abs);
    char buf[512];
    struct vstat st;
    int len = 0;
    char *body = NULL;
    /* read until the end of the request header */
    while (len < (int)REQ_SIZE - 1) {
        int n = recv_by(s, req + len, REQ_SIZE - 1 - (size_t)len, deadline);
        if (n <= 0) { if (n < 0 && len) send_error(s, "408 Request Timeout"); return; }
        deadline = start + REQ_MS;
        if (memchr(req + len, 0, (size_t)n)) { send_error(s, "400 Bad Request"); return; }    /* would hide the rest from strstr */
        len += n;
        req[len] = 0;
        if ((body = strstr(req, "\r\n\r\n")) != NULL) { body += 4; break; }
        if ((body = strstr(req, "\n\n")) != NULL) { body += 2; break; }
    }
    if (!body) { send_error(s, "431 Request Header Fields Too Large"); return; }
    /* the rest of a POST body, as far as it fits */
    int want = content_length(req, body);
    if (want < 0 || want > req + REQ_SIZE - 1 - body) { send_error(s, "413 Payload Too Large"); return; }
    while (req + len - body < want && len < (int)REQ_SIZE - 1) {
        int n = recv_by(s, req + len, REQ_SIZE - 1 - (size_t)len, deadline);
        if (n <= 0) { send_error(s, "408 Request Timeout"); return; }
        if (memchr(req + len, 0, (size_t)n)) { send_error(s, "400 Bad Request"); return; }
        len += n;
        req[len] = 0;
    }

    char *method = req, *url = req + strcspn(req, " ");
    if (*url != ' ') { send_error(s, "400 Bad Request"); return; }
    *url++ = 0;
    char *end = url + strcspn(url, " ?\r\n"), *query = "";
    if (*end == '?') {
        *end++ = 0;
        query = end;
        end += strcspn(end, " \r\n");
    }
    *end = 0;

    const struct http_route *route = find_route(url);
    if (route) {
        struct http_req r = { method, url, query, body, s, false };
        rmutex_lock(&route_lock);
        route->fn(&r);
        rmutex_unlock(&route_lock);
        http_begin(&r, "200 OK", "text/plain; charset=utf-8");     /* in case the handler sent nothing */
        return;
    }
    bool head = !strcmp(method, "HEAD");
    if (strcmp(method, "GET") && !head) { send_error(s, "405 Method Not Allowed"); return; }
    if (!path || !abs) { send_error(s, "503 Service Unavailable"); return; }
    if (url[0] != '/' || ksnprintf(path, VPATH_MAX, "%s%s", WEB_ROOT, url) >= VPATH_MAX) { send_error(s, "400 Bad Request"); return; }

    /* The test is about where the file really is, after its links: ".." or a link may lead out of the web root */
    if (!in_web_root(path, abs)) { send_error(s, "403 Forbidden"); return; }
    if (!vfs_stat(abs, &st) && st.type == VT_DIR) {
        if (ksnprintf(path, VPATH_MAX, "%s/index.html", abs) >= VPATH_MAX) { send_error(s, "404 Not Found"); return; }
        if (!in_web_root(path, abs)) { send_error(s, "403 Forbidden"); return; }
    }
    int fd = vfs_stat(abs, &st) || st.type != VT_FILE ? VE_NOENT : vfs_open(abs, VO_READ);
    if (fd < 0) { send_error(s, "404 Not Found"); return; }

    ksnprintf(buf, sizeof(buf), "HTTP/1.0 200 OK\r\nServer: MeoOS\r\nContent-Type: %s\r\nContent-Length: %llu\r\nConnection: close\r\n\r\n",
              content_type(abs), (unsigned long long)st.size);
    send_str(s, buf);
    int n;
    uint32_t send_by = ticks + SEND_MS;
    while (!head && (n = vfs_read(fd, buf, sizeof(buf))) > 0)
        if (net_send(s, buf, (size_t)n, 0) != n || (int32_t)(send_by - ticks) < 0) break;
    vfs_close(fd);
}

/* One slot per request task. A task can die without finishing (an app that owns the route was stopped
 * while the handler ran, a fault): its socket is then closed here and the slot reused. */
static struct worker { int sock, pid; uint32_t serial; } wk[WORKERS] = { { -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 } };

static void worker(void *arg)
{
    struct worker *w = arg;
    char *req = kmalloc(REQ_SIZE);
    if (req) serve(w->sock, req); else send_error(w->sock, "503 Service Unavailable");
    kfree(req);
    net_close(w->sock);
    w->sock = -1;
}

static struct worker *free_worker(void)
{
    for (int i = 0; i < WORKERS; i++)
        if (wk[i].sock >= 0 && wk[i].pid && !task_alive(wk[i].pid, wk[i].serial)) { net_close(wk[i].sock); wk[i].sock = -1; }
    for (int i = 0; i < WORKERS; i++)
        if (wk[i].sock < 0) return &wk[i];
    return NULL;
}

/* Is a request being served? */
static bool serving(void)
{
    free_worker();                                  /* closes what dead request tasks left */
    for (int i = 0; i < WORKERS; i++) if (wk[i].sock >= 0) return true;
    return false;
}

static int cmd_httpd(struct tty *t, int argc, char **argv)
{
    struct sockaddr_in addr, peer;
    struct vstat st;
    int one = 1;
    while (!netdev_get(0)) task_sleep(10000);   /* nothing to serve without a network interface */
    if (vfs_stat(WEB_ROOT, &st)) {
        vfs_mkdir("/var");
        vfs_mkdir(WEB_ROOT);
        int fd = vfs_open(WEB_ROOT "/index.html", VO_WRITE | VO_CREAT | VO_TRUNC);
        if (fd >= 0) {
            static const char page[] = "<!doctype html>\n<html><head><meta charset=\"utf-8\"><title>MeoOS</title></head>\n"
                                       "<body><h1>It works!</h1><p>This page is served by MeoOS. Edit /var/www/index.html.</p></body></html>\n";
            vfs_write(fd, page, sizeof(page) - 1);
            vfs_close(fd);
        }
    }
    static struct net_listener listener;
    uint32_t idle_s = 0;
    int ls = service_listen_fd(&idle_s);            /* started on demand: init listens already */
    if (ls < 0) {
        net_listener_reclaim(&listener);
        ls = net_socket(AF_INET, SOCK_STREAM, 0);
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = lwip_htons(HTTP_PORT);
        lwip_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (ls < 0 || lwip_bind(ls, (struct sockaddr *)&addr, sizeof(addr)) || lwip_listen(ls, 10)) {
            kprintf("[httpd] cannot listen on port %d\n", HTTP_PORT);
            if (ls >= 0) net_close(ls);
            task_sleep(5000);
            return -1;
        }
        net_listener_keep(&listener, ls);
        fw_service_open("httpd", FW_PROTO_TCP, HTTP_PORT, true);
    }
    struct timeval poll = { 1, 0 };             /* accept() wakes up every second to close the sockets of dead request tasks */
    lwip_setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &poll, sizeof(poll));
    kprintf("[httpd] serving %s on port %d\n", WEB_ROOT, HTTP_PORT);
    uint32_t busy = ticks;
    for (;;) {
        socklen_t plen = sizeof(peer);
        struct worker *w;
        while (!(w = free_worker())) task_sleep(10);    /* the rest waits in the listen queue */
        int s = net_accept(ls, (struct sockaddr *)&peer, &plen);
        if (s >= 0 || serving()) busy = ticks;
        else if (idle_s && ticks - busy >= idle_s * 1000u) { service_idle_exit(); return 0; }
        if (s < 0) { task_sleep(100); continue; }
        if (!net_allowed(peer.sin_addr.s_addr, HTTP_PORT)) { net_close(s); continue; }
        struct timeval tv = { 5, 0 };
        lwip_setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        lwip_setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        w->sock = s;
        int pid = task_create("httpd-req", worker, w, 6144, 2, NULL);
        if (pid < 0) {
            send_error(s, "503 Service Unavailable");
            net_close(s);
            w->sock = -1;
        } else {
            w->pid = pid;
            w->serial = tasks[pid].serial;
        }
    }
    return 0;
}

const struct cmd httpd_cmds[] = {
    { "httpd", "", "web server for /var/www (started by init)", cmd_httpd, CMD_ROOT },
    { NULL, NULL, NULL, NULL, 0 }
};
