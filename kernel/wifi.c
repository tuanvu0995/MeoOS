/* The Wi-Fi service (include/wifi_service.h): one task that owns the Wi-Fi core (lib/wifi/) for the adapter a
 * driver added. It starts the adapter, feeds the core the frames and the clock, adds the adapter to the network
 * as a wl interface (DHCP once joined), joins the networks the user chose and, once one worked, joins it again by
 * itself: after a start, after the link is lost, whenever it is in range. Remembered networks and their passwords
 * are in a file only root can read. The "wifi" command, the bar (gui/wifi.c), and System Settings through the
 * C3_wifi_* calls. See docs/wifi.md. */
#include "kernel.h"
#include "ksync.h"
#include "c3os.h"
#include "vfs.h"
#include "monocypher.h"
#include "netdev.h"
#include "netapi.h"
#include "proc.h"
#include "sandbox.h"
#include "settings.h"
#include "wifi.h"
#include "wifi_service.h"
#include <string.h>

#define QUEUE_LEN   32
#define RX_MAX      1600                /* the largest data frame with a 1500-byte payload, and beacons */
#define TICK_MS     100
#define SCAN_TICK_MS 20                 /* while the channels are hopped */
#define LOOK_MS     30000               /* not joined, networks remembered: how often to look for them */
#define REJOIN_MS   2000                /* after the link was lost */
#define SAVED_MAX   16
#define SAVED_DIR   "/data/system"
#define SAVED_FILE  SAVED_DIR "/wifi"
#define SAVED_NEW   SAVED_DIR "/wifi.new"
#define WAIT_MS     20000               /* the wifi command, for a scan or a join */

/* what drivers hand over, under qlock */
static struct rmutex qlock = RMUTEX_INIT;
static struct wifi_driver *adapter;     /* NULL: none */
static unsigned generation;             /* moves when the adapter comes or goes */
/* a frame (what 0), or a report of a full-MAC adapter (enum wifi_report; a network's elements in data) */
static struct { uint8_t what; uint16_t len; int8_t rssi; struct wifi_bss bss; uint8_t data[RX_MAX]; } queue[QUEUE_LEN];
static unsigned qhead, qcount;
static sem_t wake;
static bool started;
/* what the bar shows, as of the end of the task's last round; and what it asked for, done in the next one */
static struct { struct c3_wifi_status status; struct c3_wifi_network list[C3_WIFI_NETWORKS]; unsigned n, version; } shown;
static struct { int what; uint8_t ssid_len, ssid[WIFI_SSID_MAX]; char password[64]; } asked;

/* the core and what the service does with it, under lock (taken before the driver's locks, never while holding
 * qlock, never while holding the network stack's lock: netdev_set_link() is called without it) */
static struct rmutex lock = RMUTEX_INIT;
static struct wifi_host *host;
static struct saved { uint8_t ssid_len, ssid[WIFI_SSID_MAX]; char password[64]; bool refused; } saved[SAVED_MAX];
static unsigned nsaved;
static bool loaded;
enum { NOTHING, BEST_KNOWN, CHOSEN };   /* what to join when the scan is done */
/* read without the lock by status calls: single bytes, a moment old at worst */
static struct {
    uint8_t state, error;               /* C3_WIFI_*, as in netapi.h */
    bool scanning, link;
    uint8_t ssid_len, ssid[WIFI_SSID_MAX];
    uint8_t channel;
    int8_t rssi;
} st;
static struct {
    char password[64];                  /* of the network being joined, until the join ends */
    bool remember;                      /* the user chose it: remember it once it works */
    int after_scan;
    bool paused;                        /* the user left: no join by itself until the next join */
    uint32_t look_at;                   /* when to look for remembered networks again */
} join;
static bool off;                        /* the setting wifi.on is 0: no scan, no join */

static struct netdev wl;

static void random_fill(void *arg, uint8_t *out, size_t len) { (void)arg; random_bytes(out, len); }
static void forget_password(void) { crypto_wipe(join.password, sizeof(join.password)); }

/* ---- remembered networks: a header and the records, root only ---- */
static const uint8_t magic[4] = { 'C', '3', 'W', 'F' };
struct record { uint8_t ssid_len, ssid[WIFI_SSID_MAX]; char password[64]; };

static void load(void)
{
    if (loaded) return;
    int fd = vfs_open(SAVED_FILE, VO_READ);
    if (fd == VE_NOENT) { loaded = true; return; }
    if (fd < 0) return;                 /* no file system yet: later */
    loaded = true;
    uint8_t head[4];
    struct record r;
    if (vfs_read(fd, head, 4) == 4 && !memcmp(head, magic, 4))
        while (nsaved < SAVED_MAX && vfs_read(fd, &r, sizeof(r)) == (int)sizeof(r))
            if (r.ssid_len && r.ssid_len <= WIFI_SSID_MAX && memchr(r.password, 0, sizeof(r.password))) {
                struct saved *s = &saved[nsaved++];
                *s = (struct saved){ .ssid_len = r.ssid_len };
                memcpy(s->ssid, r.ssid, r.ssid_len);
                memcpy(s->password, r.password, sizeof(r.password));
            }
    crypto_wipe(&r, sizeof(r));
    vfs_close(fd);
}

static void store(void)
{
    vfs_mkdir("/data");
    vfs_mkdir(SAVED_DIR);
    int fd = vfs_create(SAVED_NEW, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    if (fd < 0) { kprintf("[wifi] cannot write %s\n", SAVED_NEW); return; }
    vfs_chmod(SAVED_NEW, 0600);
    bool ok = vfs_write(fd, magic, 4) == 4;
    struct record r;
    for (unsigned i = 0; ok && i < nsaved; i++) {
        memset(&r, 0, sizeof(r));
        r.ssid_len = saved[i].ssid_len;
        memcpy(r.ssid, saved[i].ssid, saved[i].ssid_len);
        memcpy(r.password, saved[i].password, sizeof(r.password));
        ok = vfs_write(fd, &r, sizeof(r)) == (int)sizeof(r);
    }
    crypto_wipe(&r, sizeof(r));
    ok = vfs_fsync(fd) >= 0 && ok;
    ok = vfs_close(fd) >= 0 && ok;
    /* the rename replaces the old file in one step: a power cut leaves the old or the new one */
    if (!ok || vfs_rename(SAVED_NEW, SAVED_FILE) < 0) {
        vfs_remove(SAVED_NEW);
        kprintf("[wifi] cannot write %s\n", SAVED_FILE);
    }
}

static struct saved *find_saved(const uint8_t *ssid, size_t len)
{
    for (unsigned i = 0; i < nsaved; i++)
        if (saved[i].ssid_len == len && !memcmp(saved[i].ssid, ssid, len)) return &saved[i];
    return NULL;
}

static void drop_saved(struct saved *s)
{
    crypto_wipe(s->password, sizeof(s->password));
    memmove(s, s + 1, (size_t)(&saved[nsaved] - (s + 1)) * sizeof(*s));
    nsaved--;
}

static void remember(void)
{
    struct saved *s = find_saved(st.ssid, st.ssid_len);
    if (s) drop_saved(s);
    if (nsaved == SAVED_MAX) drop_saved(&saved[0]);     /* the one joined longest ago */
    s = &saved[nsaved++];
    *s = (struct saved){ .ssid_len = st.ssid_len };
    memcpy(s->ssid, st.ssid, st.ssid_len);
    memcpy(s->password, join.password, sizeof(s->password));
    store();
}

/* ---- joining ---- */
static void start_join(const uint8_t *ssid, size_t len, const char *password, bool chosen)
{
    if (ssid != st.ssid) memcpy(st.ssid, ssid, len);
    st.ssid_len = (uint8_t)len;
    if (password != join.password) strlcpy(join.password, password, sizeof(join.password));
    join.remember = chosen;
    st.error = C3_WIFI_OK;
    st.state = C3_WIFI_JOINING;
    /* a failure shows as an event, before this returns */
    if (wifi_connect(host, ssid, len, password[0] ? join.password : NULL) < 0) {
        st.state = C3_WIFI_IDLE;
        st.error = C3_WIFI_DRIVER;
        forget_password();
    }
}

/* after a scan: the strongest remembered network in range that did not refuse us */
static void join_best_known(void)
{
    struct wifi_network n;
    for (unsigned i = 0; wifi_network_at(host, i, &n); i++) {
        struct saved *s = find_saved(n.ssid, n.ssid_len);
        if (s && !s->refused) { start_join(s->ssid, s->ssid_len, s->password, false); return; }
    }
    /* "Ask before joining new networks" off: the strongest open one */
    for (unsigned i = 0; !setting_get_int("wifi.ask", 1) && wifi_network_at(host, i, &n); i++)
        if (n.ssid_len && n.security == WIFI_SEC_OPEN) { start_join(n.ssid, n.ssid_len, "", false); return; }
}

static bool scan(int then)
{
    if (wifi_scan(host) < 0) return false;
    st.scanning = true;
    join.after_scan = then;
    return true;
}

static void event(void *arg, const struct wifi_event *e)
{
    (void)arg;
    switch (e->type) {
    case WIFI_EV_SCAN_DONE:
        st.scanning = false;
        if (off) ;
        else if (join.after_scan == BEST_KNOWN && st.state == C3_WIFI_IDLE && !join.paused) join_best_known();
        else if (join.after_scan == CHOSEN) start_join(st.ssid, st.ssid_len, join.password, true);
        join.after_scan = NOTHING;
        break;
    case WIFI_EV_CONNECTED: {
        st.state = C3_WIFI_CONNECTED;
        st.link = true;
        struct saved *s = find_saved(st.ssid, st.ssid_len);
        if (s) s->refused = false;
        if (join.remember) remember();
        forget_password();
        kprintf("[wifi] joined %.*s\n", st.ssid_len, st.ssid);
        break;
    }
    case WIFI_EV_DISCONNECTED:
        st.state = C3_WIFI_IDLE;
        st.link = false;
        join.look_at = millis() + REJOIN_MS;
        kprintf("[wifi] left %.*s\n", st.ssid_len, st.ssid);
        break;
    case WIFI_EV_FAILED: {
        st.state = C3_WIFI_IDLE;
        st.error = (uint8_t)e->error;
        forget_password();
        /* a remembered network whose password no longer works is not tried again by itself */
        struct saved *s = e->error == WIFI_ERR_PASSWORD ? find_saved(st.ssid, st.ssid_len) : NULL;
        if (s) s->refused = true;
        join.look_at = millis() + LOOK_MS;
        kprintf("[wifi] could not join %.*s (%d)\n", st.ssid_len, st.ssid, e->error);
        break;
    }
    }
}

static void receive(void *arg, const uint8_t *frame, size_t len) { (void)arg; netdev_rx(&wl, frame, len); }

/* the network stack sends: its lock held */
static int wl_send(struct netdev *dev, const void *frame, size_t len)
{
    (void)dev;
    rmutex_lock(&lock);
    int r = host ? wifi_send(host, frame, len) : -1;
    rmutex_unlock(&lock);
    return r;
}

static void wl_status(struct netdev *dev, struct net_info *info)
{
    (void)dev;
    if (st.state != C3_WIFI_CONNECTED) return;
    memcpy(info->ssid, st.ssid, st.ssid_len);
    info->ssid[st.ssid_len] = 0;
    info->rssi = st.rssi;
    info->channel = st.channel;
    info->security = 3;
}

static const struct netdev_ops wl_ops = { wl_send, wl_status };

/* the joined network's channel and signal, from the last scan */
static void note_signal(void)
{
    struct wifi_network n;
    for (unsigned i = 0; st.state == C3_WIFI_CONNECTED && wifi_network_at(host, i, &n); i++)
        if (n.ssid_len == st.ssid_len && !memcmp(n.ssid, st.ssid, n.ssid_len)) {
            st.rssi = n.rssi;
            st.channel = (uint8_t)(n.freq == 2484 ? 14 : (n.freq - 2407) / 5);
            return;
        }
}

/* the service's own decisions, each time round */
static void automatic(void)
{
    uint32_t now = millis();
    load();
    bool was = off;
    off = !setting_get_int("wifi.on", 1);
    if (off && !was) {                  /* switched off: leave, and stop what was going on */
        join.after_scan = NOTHING;
        if (st.state == C3_WIFI_JOINING || st.state == C3_WIFI_CONNECTED) wifi_disconnect(host);
        st.state = C3_WIFI_IDLE;
        forget_password();
    }
    if (!off && was) join = (typeof(join)){ .look_at = now };
    if (off || st.state != C3_WIFI_IDLE || st.scanning || join.paused || (int32_t)(now - join.look_at) < 0) return;
    join.look_at = now + LOOK_MS;
    bool any = !setting_get_int("wifi.ask", 1);
    for (unsigned i = 0; i < nsaved; i++) any |= !saved[i].refused;
    if (any) scan(BEST_KNOWN);
}

static bool open_host(struct wifi_driver *d)
{
    st = (typeof(st)){ .state = C3_WIFI_STARTING };
    if (d->ops->start && d->ops->start(d) < 0) {
        kprintf("[wifi] %s did not start\n", d->name);
        st.state = C3_WIFI_FAILED;
        return false;
    }
    struct wifi_config cfg = { .event = event, .receive = receive, .random = random_fill, .now_ms = millis() };
    host = wifi_open(d, &cfg);
    if (!host) { st.state = C3_WIFI_FAILED; return false; }
    st.state = C3_WIFI_IDLE;
    join = (typeof(join)){ .look_at = millis() };
    kprintf("[wifi] %s ready, %02x:%02x:%02x:%02x:%02x:%02x\n", d->name, d->mac[0], d->mac[1], d->mac[2], d->mac[3],
            d->mac[4], d->mac[5]);
    wl = (struct netdev){ .driver = d->name, .type = NET_TYPE_WIFI, .ops = &wl_ops };
    memcpy(wl.mac, d->mac, 6);
    load();
    off = !setting_get_int("wifi.on", 1);
    if (!off) scan(BEST_KNOWN);         /* what is around, and a remembered network to join */
    return true;
}

static void close_host(void)
{
    if (host) wifi_close(host);
    host = NULL;
    forget_password();
    st = (typeof(st)){ 0 };
}

static void publish(void);
static void answer(void);

static void wifi_task(void *arg)
{
    static uint8_t data[RX_MAX];
    unsigned opened = 0;
    bool registered = false, link = false;
    uint32_t wait = 0;
    (void)arg;
    for (;;) {
        sem_wait_timeout(&wake, wait);  /* a frame, a request, an adapter that comes or goes, or the clock */
        rmutex_lock(&lock);
        rmutex_lock(&qlock);
        struct wifi_driver *d = adapter;
        unsigned gen = generation;
        rmutex_unlock(&qlock);
        bool drop = false, add = false;
        if (gen != opened) {
            opened = gen;
            drop = registered;
            close_host();
            add = d && open_host(d);
        }
        while (host) {
            bool got = false;
            uint8_t what = 0;
            size_t len = 0;
            int8_t rssi = 0;
            struct wifi_bss bss;
            rmutex_lock(&qlock);
            if (qcount && generation == opened) {
                got = true;
                what = queue[qhead].what;
                len = queue[qhead].len;
                rssi = queue[qhead].rssi;
                bss = queue[qhead].bss;
                memcpy(data, queue[qhead].data, len);
                qhead = (qhead + 1) % QUEUE_LEN;
                qcount--;
            }
            rmutex_unlock(&qlock);
            if (!got) break;
            switch (what) {
            case 0: wifi_rx(host, data, len, rssi); break;
            case WIFI_REPORT_BSS: bss.ies = data; bss.ies_len = len; wifi_scan_result(host, &bss); break;
            case WIFI_REPORT_SCAN_DONE: wifi_scan_done(host); break;
            case WIFI_REPORT_JOINED: wifi_connected(host, true); break;
            case WIFI_REPORT_JOIN_FAILED: wifi_connected(host, false); break;
            case WIFI_REPORT_LINK_LOST: wifi_link_lost(host); break;
            }
        }
        if (host) {
            wifi_tick(host, millis());
            automatic();
            note_signal();
        }
        bool want = st.link;
        wait = !host ? 0 : wifi_scanning(host) ? SCAN_TICK_MS : TICK_MS;
        publish();
        rmutex_unlock(&lock);
        /* the network stack's calls, outside the lock: it calls wl_send() with its own lock held */
        if (drop) {
            netdev_unregister(&wl);
            registered = link = false;
        }
        if (add) registered = netdev_register(&wl) == 0;
        if (registered && want != link) {
            link = want;
            netdev_set_link(&wl, link);
        }
        answer();
    }
}

/* ---- for the driver ---- */
bool wifi_service_add(struct wifi_driver *d)
{
    rmutex_lock(&qlock);
    bool ok = !adapter;
    if (ok) {
        adapter = d;
        generation++;
        qcount = 0;
        if (!started) {
            sem_init(&wake, 0);
            started = task_create("wifi", wifi_task, NULL, 12288, 3, NULL) >= 0;
        }
        if (started) sem_post(&wake);
    }
    rmutex_unlock(&qlock);
    return ok;
}

void wifi_service_remove(struct wifi_driver *d)
{
    rmutex_lock(&qlock);
    if (adapter == d) {
        adapter = NULL;
        generation++;
        qcount = 0;
        if (started) sem_post(&wake);
    }
    rmutex_unlock(&qlock);
}

static bool enqueue(struct wifi_driver *d, uint8_t what, const struct wifi_bss *bss, const uint8_t *data, size_t len,
                    int8_t rssi)
{
    rmutex_lock(&qlock);
    bool ok = d == adapter && qcount < QUEUE_LEN && len <= RX_MAX;
    if (ok) {
        unsigned i = (qhead + qcount++) % QUEUE_LEN;
        queue[i].what = what;
        queue[i].len = (uint16_t)len;
        queue[i].rssi = rssi;
        if (bss) queue[i].bss = *bss;
        if (len) memcpy(queue[i].data, data, len);
        sem_post(&wake);
    }
    rmutex_unlock(&qlock);
    return ok;
}

void wifi_service_rx(struct wifi_driver *d, const uint8_t *frame, size_t len, int8_t rssi)
{
    enqueue(d, 0, NULL, frame, len, rssi);
}

bool wifi_service_report(struct wifi_driver *d, enum wifi_report what, const struct wifi_bss *bss)
{
    if (what == WIFI_REPORT_BSS) return bss && enqueue(d, (uint8_t)what, bss, bss->ies, bss->ies_len, bss->rssi);
    return enqueue(d, (uint8_t)what, NULL, NULL, 0, 0);
}

/* ---- what the user asks: the command and System Settings ---- */
static void request_end(void)
{
    rmutex_unlock(&lock);
    sem_post(&wake);
}

static int request_scan(void)
{
    rmutex_lock(&lock);
    int r = !host ? -19 : off ? -100 : st.scanning || scan(join.after_scan) ? 0 : -16;    /* ENODEV, ENETDOWN, EBUSY */
    request_end();
    return r;
}

static unsigned networks(struct c3_wifi_network *out, unsigned max)
{
    rmutex_lock(&lock);
    load();
    struct wifi_network n;
    unsigned k = 0;
    for (unsigned i = 0; host && !off && k < max && wifi_network_at(host, i, &n); i++) {
        if (!n.ssid_len) continue;
        struct c3_wifi_network *o = &out[k++];
        *o = (struct c3_wifi_network){ .ssid_len = n.ssid_len, .rssi = n.rssi,
                                       .channel = (uint8_t)(n.freq == 2484 ? 14 : (n.freq - 2407) / 5),
                                       .security = n.security == WIFI_SEC_OPEN ? 0 : n.security == WIFI_SEC_WPA2 ? 1
                                                 : n.security == WIFI_SEC_WPA3 ? 3 : 2,
                                       .known = find_saved(n.ssid, n.ssid_len) != NULL };
        memcpy(o->ssid, n.ssid, n.ssid_len);
        o->connected = st.state == C3_WIFI_CONNECTED && st.ssid_len == n.ssid_len && !memcmp(st.ssid, n.ssid, n.ssid_len);
    }
    rmutex_unlock(&lock);
    return k;
}

/* password NULL or "": the remembered one, or none */
static int request_join(const uint8_t *ssid, size_t len, const char *password)
{
    if (!len || len > WIFI_SSID_MAX || (password && strlen(password) > 63)) return -22;     /* EINVAL */
    rmutex_lock(&lock);
    int r = !host ? -19 : off ? -100 : 0;
    if (!r) {
        load();
        struct saved *s = find_saved(ssid, len);
        if (!password || !password[0]) password = s ? s->password : "";
        if (st.state == C3_WIFI_JOINING || st.state == C3_WIFI_CONNECTED) wifi_disconnect(host);
        join.paused = false;
        bool seen = false;
        struct wifi_network n;
        for (unsigned i = 0; !seen && wifi_network_at(host, i, &n); i++)
            seen = n.ssid_len == len && !memcmp(n.ssid, ssid, len);
        if (seen && !st.scanning) {
            start_join(ssid, len, password, true);
        } else {                        /* not seen yet: joined when the scan is done */
            memcpy(st.ssid, ssid, len);
            st.ssid_len = (uint8_t)len;
            strlcpy(join.password, password, sizeof(join.password));
            st.error = C3_WIFI_OK;
            st.state = C3_WIFI_JOINING;
            if (st.scanning) join.after_scan = CHOSEN;
            else if (!scan(CHOSEN)) { st.state = C3_WIFI_IDLE; st.error = C3_WIFI_DRIVER; forget_password(); }
        }
    }
    request_end();
    return r;
}

static int request_leave(void)
{
    rmutex_lock(&lock);
    int r = host ? 0 : -19;
    if (host) {
        join.paused = true;
        if (join.after_scan == CHOSEN) { st.state = C3_WIFI_IDLE; forget_password(); }
        join.after_scan = NOTHING;
        wifi_disconnect(host);
    }
    request_end();
    return r;
}

static int request_forget(const uint8_t *ssid, size_t len)
{
    rmutex_lock(&lock);
    load();
    struct saved *s = find_saved(ssid, len);
    if (s) {
        drop_saved(s);
        store();
    }
    bool current = host && st.ssid_len == len && !memcmp(st.ssid, ssid, len) && st.state != C3_WIFI_IDLE;
    rmutex_unlock(&lock);
    if (current) request_leave();
    return s ? 0 : -2;                  /* ENOENT */
}

static void status(struct c3_wifi_status *out)
{
    rmutex_lock(&qlock);
    bool present = adapter;
    rmutex_unlock(&qlock);
    *out = (struct c3_wifi_status){ .state = !present ? C3_WIFI_NONE : off && host ? C3_WIFI_OFF : st.state,
                                    .error = st.error, .scanning = st.scanning, .ssid_len = st.ssid_len, .rssi = st.rssi };
    memcpy(out->ssid, st.ssid, sizeof(out->ssid));
}

/* ---- for the bar (include/wifi_service.h): it never waits for the lock ---- */
/* the task, with the lock held */
static void publish(void)
{
    static struct c3_wifi_status s;
    static struct c3_wifi_network list[C3_WIFI_NETWORKS];
    status(&s);
    unsigned n = networks(list, C3_WIFI_NETWORKS);
    rmutex_lock(&qlock);
    if (memcmp(&s, &shown.status, sizeof(s)) || n != shown.n || memcmp(list, shown.list, n * sizeof(list[0]))) {
        shown.status = s;
        memcpy(shown.list, list, n * sizeof(list[0]));
        shown.n = n;
        shown.version++;
    }
    rmutex_unlock(&qlock);
}

/* the task, without the lock: what the bar asked for */
static void answer(void)
{
    rmutex_lock(&qlock);
    typeof(asked) a = asked;
    crypto_wipe(&asked, sizeof(asked));
    rmutex_unlock(&qlock);
    if (a.what == WIFI_ASK_SCAN) request_scan();
    else if (a.what == WIFI_ASK_JOIN) request_join(a.ssid, a.ssid_len, a.password);
    else if (a.what == WIFI_ASK_LEAVE) request_leave();
    else if (a.what == WIFI_ASK_FORGET) request_forget(a.ssid, a.ssid_len);
    crypto_wipe(&a, sizeof(a));
}

#ifndef DESIGN_SAMPLE
bool wifi_service_present(void)
{
    rmutex_lock(&qlock);
    bool r = adapter;
    rmutex_unlock(&qlock);
    return r;
}

unsigned wifi_service_view(struct c3_wifi_status *status, struct c3_wifi_network *list, unsigned max, unsigned *version)
{
    rmutex_lock(&qlock);
    *status = shown.status;
    if (!adapter) status->state = C3_WIFI_NONE;
    unsigned n = adapter ? (shown.n < max ? shown.n : max) : 0;
    memcpy(list, shown.list, n * sizeof(list[0]));
    *version = shown.version;
    rmutex_unlock(&qlock);
    return n;
}

void wifi_service_ask(int what, const uint8_t *ssid, size_t len, const char *password)
{
    if (len > WIFI_SSID_MAX || strlen(password) >= sizeof(asked.password)) return;
    rmutex_lock(&qlock);
    asked.what = what;
    asked.ssid_len = (uint8_t)len;
    memcpy(asked.ssid, ssid, len);
    strlcpy(asked.password, password, sizeof(asked.password));
    if (started) sem_post(&wake);
    rmutex_unlock(&qlock);
}
#else
/* Design screenshots (tools/design/): the networks of the design boards, with no adapter. "wifi sample <name>"
 * picks a board; a join with a password that starts with "wrong" fails as a wrong password, any other one stays joining. */
static struct {
    struct c3_wifi_status status;
    struct c3_wifi_network list[5];
    unsigned n, version;
} sample;

static void sample_net(const char *name, int8_t rssi, uint8_t security, bool connected)
{
    struct c3_wifi_network *o = &sample.list[sample.n++];
    *o = (struct c3_wifi_network){ .ssid_len = (uint8_t)strlen(name), .rssi = rssi, .channel = 6,
                                   .security = security, .known = connected, .connected = connected };
    memcpy(o->ssid, name, o->ssid_len);
}

static void sample_state(uint8_t state, const char *ssid, uint8_t error)
{
    sample.status = (struct c3_wifi_status){ .state = state, .error = error, .ssid_len = (uint8_t)strlen(ssid), .rssi = -45 };
    memcpy(sample.status.ssid, ssid, sample.status.ssid_len);
    sample.version++;
}

static bool sample_board(const char *name)
{
    sample.n = 0;
    if (!strcmp(name, "connected")) {
        sample_state(C3_WIFI_CONNECTED, "Home 5G", 0);
        sample_net("Home 5G", -45, 3, true);
    } else if (!strcmp(name, "connecting")) {
        sample_state(C3_WIFI_JOINING, "Garden", 0);
        sample_net("Garden", -52, 1, false);
        sample_net("Home 5G", -56, 3, false);
    } else if (!strcmp(name, "nearby") || !strcmp(name, "none")) {
        sample_state(C3_WIFI_IDLE, "", 0);
    } else if (!strcmp(name, "settings")) {          /* the board of the Settings page has its own list */
        sample_state(C3_WIFI_CONNECTED, "Home 5G", 0);
        sample_net("Home 5G", -45, 3, true);
        sample_net("Home 2.4G", -60, 1, false);
        sample_net("Office", -70, 1, false);
        sample_net("Cafe guest", -80, 0, false);
        return true;
    } else {
        return false;
    }
    if (!strcmp(name, "none")) return true;
    if (strcmp(name, "connecting")) sample_net("Garden", -60, 1, false);
    sample_net("Home 2.4G", -60, 1, false);
    sample_net("Cafe guest", -68, 0, false);
    if (strcmp(name, "connecting")) sample_net("Office", -82, 1, false);
    return true;
}

bool wifi_service_present(void) { return true; }

unsigned wifi_service_view(struct c3_wifi_status *status, struct c3_wifi_network *list, unsigned max, unsigned *version)
{
    if (!sample.version) sample_board("connected");
    *status = sample.status;
    if (!setting_get_int("wifi.on", 1)) status->state = C3_WIFI_OFF;
    unsigned n = status->state == C3_WIFI_OFF ? 0 : sample.n < max ? sample.n : max;
    memcpy(list, sample.list, n * sizeof(list[0]));
    *version = sample.version;
    return n;
}

void wifi_service_ask(int what, const uint8_t *ssid, size_t len, const char *password)
{
    if (what == WIFI_ASK_LEAVE) {
        sample_state(C3_WIFI_IDLE, "", 0);
        for (unsigned i = 0; i < sample.n; i++) sample.list[i].connected = 0;
    } else if (what == WIFI_ASK_FORGET) {
        for (unsigned i = 0; i < sample.n; i++)
            if (sample.list[i].ssid_len == len && !memcmp(sample.list[i].ssid, ssid, len)) sample.list[i].known = 0;
        sample.version++;
    } else if (what == WIFI_ASK_JOIN && len < sizeof(sample.status.ssid)) {
        char name[WIFI_SSID_MAX + 1] = { 0 };
        memcpy(name, ssid, len);
        sample_state(strncmp(password, "wrong", 5) ? C3_WIFI_JOINING : C3_WIFI_IDLE, name,
                     strncmp(password, "wrong", 5) ? 0 : C3_WIFI_PASSWORD);
    }
}
#endif

/* ---- system calls: System Settings only ---- */
static bool is_settings(const struct proc *p) { return p->is_system && !strcmp(p->app_id, SBX_APP_SETTINGS); }

/* what the calls change: at once, or in a design-sample build the sample */
static int act(int what, const uint8_t *ssid, size_t len, const char *password)
{
#ifdef DESIGN_SAMPLE
    wifi_service_ask(what, ssid, len, password);
    return 0;
#else
    return what == WIFI_ASK_SCAN ? request_scan() : what == WIFI_ASK_JOIN ? request_join(ssid, len, password)
         : what == WIFI_ASK_LEAVE ? request_leave() : request_forget(ssid, len);
#endif
}

static long sys_wifi_status(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -13;
    static struct rmutex view_lock = RMUTEX_INIT;
    static struct c3_wifi_network list[C3_WIFI_NETWORKS];
    struct c3_wifi_status s;
    unsigned version;
    rmutex_lock(&view_lock);
    wifi_service_view(&s, list, C3_WIFI_NETWORKS, &version);
    rmutex_unlock(&view_lock);
    return copy_to_user(p, a[0], &s, sizeof(s)) ? -14 : 0;
}

static long sys_wifi_scan(struct proc *p, const uint64_t *a)
{
    (void)a;
    return is_settings(p) ? act(WIFI_ASK_SCAN, NULL, 0, "") : -13;
}

static long sys_wifi_list(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -13;
    static struct rmutex list_lock = RMUTEX_INIT;
    static struct c3_wifi_network list[C3_WIFI_NETWORKS];
    struct c3_wifi_status s;
    unsigned version, max = a[1] < C3_WIFI_NETWORKS ? (unsigned)a[1] : C3_WIFI_NETWORKS;
    rmutex_lock(&list_lock);
    unsigned n = wifi_service_view(&s, list, max, &version);
    long r = copy_to_user(p, a[0], list, n * sizeof(list[0])) ? -14 : (long)n;
    rmutex_unlock(&list_lock);
    return r;
}

static long sys_wifi_join(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -13;
    struct c3_wifi_join j;
    if (copy_from_user(p, &j, a[0], sizeof(j))) return -14;
    long r = !memchr(j.password, 0, sizeof(j.password)) || !j.ssid_len || j.ssid_len > WIFI_SSID_MAX ? -22
           : act(WIFI_ASK_JOIN, j.ssid, j.ssid_len, j.password);
    crypto_wipe(&j, sizeof(j));
    return r;
}

static long sys_wifi_leave(struct proc *p, const uint64_t *a)
{
    (void)a;
    return is_settings(p) ? act(WIFI_ASK_LEAVE, NULL, 0, "") : -13;
}

static long sys_wifi_forget(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -13;
    uint8_t ssid[WIFI_SSID_MAX];
    if (!a[1] || a[1] > WIFI_SSID_MAX) return -22;
    if (copy_from_user(p, ssid, a[0], a[1])) return -14;
    return act(WIFI_ASK_FORGET, ssid, a[1], "");
}

SYSCALL(C3_wifi_status, PERM_NONE, sys_wifi_status);
SYSCALL(C3_wifi_scan, PERM_NONE, sys_wifi_scan);
SYSCALL(C3_wifi_list, PERM_NONE, sys_wifi_list);
SYSCALL(C3_wifi_join, PERM_NONE, sys_wifi_join);
SYSCALL(C3_wifi_leave, PERM_NONE, sys_wifi_leave);
SYSCALL(C3_wifi_forget, PERM_NONE, sys_wifi_forget);

/* ---- the command ---- */
static const char *const errors[] = { "", "not in range", "its security is not supported", "wrong password",
                                      "no answer", "refused", "adapter error" };

static void show_list(void)
{
    static struct c3_wifi_network list[C3_WIFI_NETWORKS];
    unsigned n = networks(list, C3_WIFI_NETWORKS);
    for (unsigned i = 0; i < n; i++)
        printf("%c %4d dBm  ch %2u  %-5s %.*s%s\n", list[i].connected ? '*' : ' ', list[i].rssi, list[i].channel,
               list[i].security == 0 ? "open" : list[i].security == 1 ? "WPA2" : list[i].security == 3 ? "WPA3" : "other", list[i].ssid_len,
               (const char *)list[i].ssid, list[i].known ? "  (known)" : "");
    if (!n) printf("no networks found\n");
}

/* until the scan or the join has ended, or WAIT_MS */
static void await(bool for_join)
{
    for (uint32_t t0 = millis(); millis() - t0 < WAIT_MS; task_sleep(200)) {
        if (for_join ? st.state != C3_WIFI_JOINING : !st.scanning) return;
    }
}

APP_DEFINE(wifi, "[scan | join <name> [password] | leave | forget <name>]", "Wi-Fi networks", CMD_ROOT, 0)
{
    if (argc == 2 && !strcmp(argv[1], "scan")) {
        int r = request_scan();
        if (r < 0) { printf("wifi: %s\n", r == -19 ? "no adapter" : "busy"); return 1; }
        task_sleep(100);
        await(false);
        show_list();
        return 0;
    }
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "join")) {
        size_t len = strlen(argv[2]);
        if (request_join((const uint8_t *)argv[2], len, argc == 4 ? argv[3] : NULL) < 0) {
            printf("wifi: %s\n", host ? "name or password too long" : "no adapter");
            return 1;
        }
        await(true);
        if (st.state == C3_WIFI_CONNECTED) printf("joined %s\n", argv[2]);
        else if (st.state == C3_WIFI_JOINING) printf("still joining %s\n", argv[2]);
        else printf("wifi: could not join %s: %s\n", argv[2], errors[st.error < 7 ? st.error : 6]);
        return st.state == C3_WIFI_CONNECTED ? 0 : 1;
    }
#ifdef DESIGN_SAMPLE
    if (argc == 3 && !strcmp(argv[1], "sample")) return !sample_board(argv[2]);
#endif
    if (argc == 2 && !strcmp(argv[1], "leave")) return request_leave() < 0;
    if (argc == 3 && !strcmp(argv[1], "forget")) {
        int r = request_forget((const uint8_t *)argv[2], strlen(argv[2]));
        if (r < 0) printf("wifi: %s is not remembered\n", argv[2]);
        return r < 0;
    }
    if (argc != 1 && !(argc == 2 && !strcmp(argv[1], "list"))) return USAGE;
    static const char *const states[] = { "no adapter", "starting", "adapter failed", "not joined", "joining", "joined", "off" };
    struct c3_wifi_status s;
    status(&s);
    printf("Wi-Fi: %s", states[s.state]);
    if (s.state == C3_WIFI_CONNECTED || s.state == C3_WIFI_JOINING) printf(" %.*s", s.ssid_len, (const char *)s.ssid);
    if (s.state == C3_WIFI_IDLE && s.error) printf(" (%.*s: %s)", s.ssid_len, (const char *)s.ssid, errors[s.error < 7 ? s.error : 6]);
    printf("%s\n", s.scanning ? ", scanning" : "");
    if (s.state >= C3_WIFI_IDLE && s.state != C3_WIFI_OFF) show_list();
    rmutex_lock(&lock);
    load();
    for (unsigned i = 0; i < nsaved; i++)
        printf("remembered: %.*s%s\n", saved[i].ssid_len, (const char *)saved[i].ssid,
               saved[i].refused ? " (password refused)" : "");
    rmutex_unlock(&lock);
    return 0;
}
