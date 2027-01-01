/* The Wi-Fi core (lib/wifi/) against a simulated adapter of either kind and a simulated access point that runs
 * the other side of the WPA2 handshake. The access point and the core share SHA-1 and AES, so the published
 * vectors and the check value made with another implementation carry the weight for those. */
#include <stdlib.h>
#include "test.h"
#include "aes.h"
#include "../../lib/wifi/sha1.h"
#include "../../lib/wifi/wifi_int.h"

#define PASSWORD "correct horse"

static const uint8_t ap_mac[6] = { 2, 0, 0, 0, 0, 1 }, sta_mac[6] = { 2, 0, 0, 0, 0, 2 };
static const uint8_t ap_rsn[22] = { 0x30, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0x0C, 0 };

static struct {
    struct wifi_driver d;
    struct wifi_host *h;
    /* what the access point does */
    bool open, silent, refuse, downgrade, kick_on_wrong;
    uint8_t pmk[32], anonce[32], ptk[48], gtk[16], replay;
    /* what the driver was told */
    int pair_keys, group_keys, sent, disconnects, msg2, msg4, group_acks, unprotected_data, probes;
    uint16_t freq;                      /* host-managed: the channel the adapter listens on */
    uint8_t bssid[6];
    uint8_t last_tk[16], last_eapol[400];
    size_t last_len;
    /* queued frames for the core */
    struct { uint16_t len; uint8_t data[600]; int what; } q[32];
    int qhead, qcount;
} sim;

static struct { int count[4]; enum wifi_error error; int frames; size_t len; uint8_t frame[1514]; } seen;

enum { Q_RX, Q_SCAN, Q_CONNECTED };

static void on_event(void *arg, const struct wifi_event *e) { (void)arg; seen.count[e->type]++; if (e->error) seen.error = e->error; }
static void on_receive(void *arg, const uint8_t *f, size_t len) { (void)arg; seen.frames++; seen.len = len; memcpy(seen.frame, f, len); }
static void sim_random(void *arg, uint8_t *out, size_t len) { (void)arg; static uint8_t n; while (len--) *out++ = n++; }

static void queue(int what, const uint8_t *data, size_t len)
{
    CHECK(sim.qcount < 32 && len <= 600);
    if (sim.qcount >= 32 || len > 600) return;
    int i = (sim.qhead + sim.qcount++) % 32;
    sim.q[i].what = what;
    sim.q[i].len = (uint16_t)len;
    if (len) memcpy(sim.q[i].data, data, len);
}

/* ---- the access point ---- */
/* body of an EAPOL frame to the station, in whatever this kind of adapter delivers */
static void ap_frame(const uint8_t *body, size_t len, uint16_t type, bool protect)
{
    uint8_t f[600] = { 0 };
    size_t n;
    if (sim.d.kind == WIFI_FULLMAC) {
        memcpy(f, sta_mac, 6);
        memcpy(f + 6, ap_mac, 6);
        f[12] = (uint8_t)(type >> 8);
        f[13] = (uint8_t)type;
        n = 14;
    } else {
        put_le16(f, (uint16_t)(0x0208 | (protect ? 0x4000 : 0)));
        memcpy(f + 4, sta_mac, 6);
        memcpy(f + 10, ap_mac, 6);
        memcpy(f + 16, ap_mac, 6);
        memcpy(f + 24, "\xaa\xaa\x03\x00\x00\x00", 6);
        f[30] = (uint8_t)(type >> 8);
        f[31] = (uint8_t)type;
        n = 32;
    }
    memcpy(f + n, body, len);
    queue(Q_RX, f, n + len);
}

static void ap_mic(uint8_t *f, size_t len)
{
    uint8_t d[20];
    struct sha1_part p = { f, len };
    memset(f + 81, 0, 16);
    hmac_sha1(sim.ptk, 16, &p, 1, d);
    memcpy(f + 81, d, 16);
}

/* RFC 3394, wrapping: only the access point needs it */
static void wrap(const uint8_t *kek, const uint8_t *in, size_t len, uint8_t *out)
{
    size_t n = len / 8;
    uint8_t a[8], b[16];
    memset(a, 0xA6, 8);
    memcpy(out + 8, in, len);
    for (unsigned j = 0; j < 6; j++)
        for (size_t i = 1; i <= n; i++) {
            memcpy(b, a, 8);
            memcpy(b + 8, out + 8 * i, 8);
            aes128_encrypt(kek, b, b);
            memcpy(a, b, 8);
            a[7] ^= (uint8_t)(n * j + i);
            memcpy(out + 8 * i, b + 8, 8);
        }
    memcpy(out, a, 8);
}

static void ap_key_frame(uint16_t info, const uint8_t *data, size_t len, bool protect)
{
    uint8_t f[300] = { 2, 3 };
    size_t total = 99 + len;
    f[3] = (uint8_t)(total - 4);
    f[2] = (uint8_t)((total - 4) >> 8);
    f[4] = 2;
    f[5] = (uint8_t)(info >> 8);
    f[6] = (uint8_t)info;
    f[16] = ++sim.replay;
    if (info & 0x0008) memcpy(f + 17, sim.anonce, 32);
    f[97] = (uint8_t)(len >> 8);
    f[98] = (uint8_t)len;
    if (len) memcpy(f + 99, data, len);
    if (info & 0x0100) ap_mic(f, total);
    memcpy(sim.last_eapol, f, total);
    sim.last_len = total;
    ap_frame(f, total, 0x888E, protect);
}

static void ap_msg1(void) { ap_key_frame(0x008A, NULL, 0, false); }

/* the group key (and, in message 3, the RSN element), wrapped */
static void ap_keys(bool pairwise, bool protect)
{
    uint8_t plain[64] = { 0 }, wrapped[72];
    size_t n = 0;
    if (pairwise) {
        memcpy(plain, ap_rsn, sizeof ap_rsn);
        if (sim.downgrade) plain[13] = 2;               /* TKIP in the handshake only */
        n = sizeof ap_rsn;
    }
    static const uint8_t kde[8] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 0x01, 0x00 };
    memcpy(plain + n, kde, 8);
    memcpy(plain + n + 8, sim.gtk, 16);
    n += 24;
    plain[n] = 0xDD;                                    /* padding */
    n = (n + 8) / 8 * 8;
    wrap(sim.ptk + 16, plain, n, wrapped);
    ap_key_frame(pairwise ? 0x13CA : 0x1382, wrapped, n + 8, protect);
}

static void ap_eapol(const uint8_t *f, size_t len)
{
    uint16_t info = (uint16_t)(f[5] << 8 | f[6]);
    uint8_t got[20], copy[400];
    CHECK(len >= 99 && len < sizeof copy);
    memcpy(copy, f, len);
    if (!(info & 0x0200) && (info & 0x0008)) {          /* message 2: derive as the station must have */
        uint8_t d[76];
        const uint8_t *sn = f + 17;
        bool first = memcmp(sim.anonce, sn, 32) < 0;
        memcpy(d, ap_mac, 6);
        memcpy(d + 6, sta_mac, 6);
        memcpy(d + 12, first ? sim.anonce : sn, 32);
        memcpy(d + 44, first ? sn : sim.anonce, 32);
        wpa_prf(sim.pmk, "Pairwise key expansion", d, sizeof d, sim.ptk, 48);
    }
    memset(copy + 81, 0, 16);
    struct sha1_part p = { copy, len };
    hmac_sha1(sim.ptk, 16, &p, 1, got);
    if (memcmp(got, f + 81, 16)) {                      /* wrong password */
        if (sim.kick_on_wrong) {
            uint8_t deauth[26] = { 0xC0 };
            memcpy(deauth + 4, sta_mac, 6);
            memcpy(deauth + 10, ap_mac, 6);
            queue(Q_RX, deauth, sizeof deauth);
        }
        return;
    }
    if ((info & 0x0008) && !(info & 0x0200)) { sim.msg2++; ap_keys(true, false); }
    else if (info & 0x0008) sim.msg4++;
    else sim.group_acks++;
}

/* ---- the adapter ---- */
static int op_scan(struct wifi_driver *d) { (void)d; queue(Q_SCAN, NULL, 0); return 0; }
static int op_disconnect(struct wifi_driver *d) { (void)d; sim.disconnects++; return 0; }
static int op_set_channel(struct wifi_driver *d, uint16_t freq) { (void)d; sim.freq = freq; return 0; }
static int op_set_bssid(struct wifi_driver *d, const uint8_t bssid[6]) { (void)d; memcpy(sim.bssid, bssid, 6); return 0; }

/* a beacon or probe response of the network, on channel 6 */
static void ap_beacon(uint16_t fc)
{
    uint8_t f[80] = { 0 };
    put_le16(f, fc);
    memset(f + 4, 0xFF, 6);
    memcpy(f + 10, ap_mac, 6);
    memcpy(f + 16, ap_mac, 6);
    put_le16(f + 34, sim.open ? 1 : 0x11);
    size_t n = 36;
    memcpy(f + n, "\x00\x04home\x03\x01\x06", 9);
    n += 9;
    if (!sim.open) { memcpy(f + n, ap_rsn, sizeof ap_rsn); n += sizeof ap_rsn; }
    queue(Q_RX, f, n);
}

static int op_set_key(struct wifi_driver *d, const struct wifi_key *k)
{
    (void)d;
    if (k->group) { sim.group_keys++; CHECK(k->index == 1 && !memcmp(k->key, sim.gtk, 16)); }
    else { sim.pair_keys++; memcpy(sim.last_tk, k->key, 16); CHECK(!memcmp(k->key, sim.ptk + 32, 16)); }
    return 0;
}

static int op_tx(struct wifi_driver *d, const uint8_t *f, size_t len)
{
    sim.sent++;
    size_t n = 14;
    uint16_t type;
    if (d->kind == WIFI_HOSTMAC) {
        CHECK(len >= 32 && (le16(f) & 0x010C) == 0x0108 && !memcmp(f + 4, ap_mac, 6));
        type = (uint16_t)(f[30] << 8 | f[31]);
        n = 32;
        if (type != 0x888E && !(le16(f) & 0x4000)) sim.unprotected_data++;
    } else {
        type = (uint16_t)(f[12] << 8 | f[13]);
    }
    if (type == 0x888E) ap_eapol(f + n, len - n);
    return 0;
}

static int op_connect(struct wifi_driver *d, const uint8_t bssid[6], const uint8_t *ssid, size_t ssid_len,
                      uint16_t freq, const uint8_t *rsn, size_t rsn_len)
{
    (void)d; (void)ssid; (void)ssid_len; (void)freq;
    CHECK(!memcmp(bssid, ap_mac, 6) && !rsn == sim.open && (!rsn || rsn_len == 22));
    if (sim.silent) return 0;
    uint8_t ok = !sim.refuse;
    queue(Q_CONNECTED, &ok, 1);
    if (ok && !sim.open) ap_msg1();
    return 0;
}

static int op_tx_mgmt(struct wifi_driver *d, const uint8_t *f, size_t len)
{
    (void)d;
    uint16_t fc = le16(f);
    uint8_t r[30] = { 0 };
    if (fc == 0x0040) {                                 /* a probe request: answered on our channel only */
        sim.probes++;
        CHECK(len >= 26 && f[24] == 0 && f[25] == 0);
        if (sim.freq == 2437) ap_beacon(0x0050);
        return 0;
    }
    CHECK(sim.freq == 2437 && !memcmp(sim.bssid, ap_mac, 6));
    if (sim.silent) return 0;
    memcpy(r + 4, sta_mac, 6);
    memcpy(r + 10, ap_mac, 6);
    if (fc == 0x00B0) {
        r[0] = 0xB0;
        r[26] = 2;                                      /* sequence */
        r[28] = sim.refuse;
        queue(Q_RX, r, 30);
    } else if (fc == 0x0000) {
        r[0] = 0x10;
        r[28] = 1;                                      /* association id */
        queue(Q_RX, r, 30);
        if (!sim.open) ap_msg1();
    }
    return 0;
}

static const struct wifi_ops ops = { .scan = op_scan, .disconnect = op_disconnect, .set_key = op_set_key, .tx = op_tx,
                                     .connect = op_connect, .set_channel = op_set_channel, .set_bssid = op_set_bssid,
                                     .tx_mgmt = op_tx_mgmt };

static void pump(void)
{
    while (sim.qcount) {
        int i = sim.qhead;
        sim.qhead = (sim.qhead + 1) % 32;
        sim.qcount--;
        uint8_t copy[600];
        size_t len = sim.q[i].len;
        memcpy(copy, sim.q[i].data, len);
        if (sim.q[i].what == Q_RX) wifi_rx(sim.h, copy, len, -40);
        else if (sim.q[i].what == Q_CONNECTED) wifi_connected(sim.h, copy[0]);
        else {
            uint8_t ies[64] = { 0, 4, 'h', 'o', 'm', 'e' };
            size_t n = 6;
            if (!sim.open) { memcpy(ies + n, ap_rsn, sizeof ap_rsn); n += sizeof ap_rsn; }
            struct wifi_bss b = { .freq = 2437, .rssi = -40, .capability = sim.open ? 1 : 0x11, .ies = ies, .ies_len = n };
            memcpy(b.bssid, ap_mac, 6);
            wifi_scan_result(sim.h, &b);
            wifi_scan_done(sim.h);
        }
    }
}

static struct wifi_host *start(enum wifi_kind kind, bool open)
{
    if (sim.h) wifi_close(sim.h);
    memset(&sim, 0, sizeof sim);
    memset(&seen, 0, sizeof seen);
    sim.d = (struct wifi_driver){ .ops = &ops, .name = "sim", .kind = kind };
    memcpy(sim.d.mac, sta_mac, 6);
    sim.open = open;
    wpa_passphrase_to_pmk(PASSWORD, (const uint8_t *)"home", 4, sim.pmk);
    for (int i = 0; i < 32; i++) sim.anonce[i] = (uint8_t)i;
    for (int i = 0; i < 16; i++) sim.gtk[i] = (uint8_t)(0x50 + i);
    static const struct wifi_config cfg = { .event = on_event, .receive = on_receive, .random = sim_random, .now_ms = 100000 };
    sim.h = wifi_open(&sim.d, &cfg);
    CHECK(wifi_scan(sim.h) == 0);
    pump();
    for (int t = 0; kind == WIFI_HOSTMAC && wifi_scanning(sim.h) && t < 100; t++) {
        wifi_tick(sim.h, sim.h->now + 50);
        pump();
    }
    CHECK(seen.count[WIFI_EV_SCAN_DONE] == 1 && wifi_network_count(sim.h) == 1);
    CHECK(kind == WIFI_FULLMAC || sim.probes == SCAN_PROBE_CHANNELS);
    struct wifi_network net;
    CHECK(wifi_network_at(sim.h, 0, &net) && net.freq == 2437 && net.rssi == -40);
    return sim.h;
}

static void join(const char *password)
{
    CHECK(wifi_connect(sim.h, (const uint8_t *)"home", 4, password) == 0);
    pump();
}

static void wait_ms(unsigned ms)
{
    for (unsigned t = 0; t <= ms; t += 100) { wifi_tick(sim.h, sim.h->now + 100); pump(); }
}

/* a data frame from the network */
static void incoming(bool protect)
{
    ap_frame((const uint8_t *)"payload", 7, 0x0800, protect);
    pump();
}

static void connect_and_use(enum wifi_kind kind)
{
    SECTION(kind == WIFI_FULLMAC ? "join with a full-MAC chip" : "join with a host-managed chip");
    struct wifi_host *h = start(kind, false);
    struct wifi_network net;
    CHECK(wifi_network_at(h, 0, &net) && net.security == WIFI_SEC_WPA2 && net.ssid_len == 4);
    uint8_t out[60] = { 2, 0, 0, 0, 0, 9, 2, 0, 0, 0, 0, 2, 0x08, 0x00 };
    CHECK(wifi_send(h, out, sizeof out) == -1);
    join(PASSWORD);
    CHECK(seen.count[WIFI_EV_CONNECTED] == 1 && sim.msg2 == 1 && sim.msg4 == 1);
    CHECK(sim.pair_keys == 1 && sim.group_keys == 1);
    int before = sim.sent;
    CHECK(wifi_send(h, out, sizeof out) == 0 && sim.sent == before + 1 && !sim.unprotected_data);
    incoming(true);
    CHECK(seen.frames == 1 && seen.len == 21 && !memcmp(seen.frame + 14, "payload", 7));
    if (kind == WIFI_HOSTMAC) {
        incoming(false);                                /* injected in the clear */
        CHECK(seen.frames == 1);
    }
    out[12] = 0x88;
    out[13] = 0x8E;
    CHECK(wifi_send(h, out, sizeof out) == -1);         /* the handshake is the core's */

    SECTION("message 3 again installs nothing");
    uint8_t msg3[300];
    size_t len = sim.last_len;
    memcpy(msg3, sim.last_eapol, len);
    ap_frame(msg3, len, 0x888E, true);                  /* the very same: an old replay counter */
    pump();
    CHECK(sim.pair_keys == 1 && sim.msg4 == 1);
    ap_keys(true, true);                                /* sent again by the access point */
    pump();
    CHECK(sim.pair_keys == 1 && sim.group_keys == 1 && sim.msg4 == 2);

    SECTION("group key change, with a forged message 1 before it");
    uint8_t ptk[48];
    memcpy(ptk, sim.ptk, 48);
    uint8_t forged[99] = { 2, 3, 0, 95, 2, 0x00, 0x8A };
    forged[16] = (uint8_t)(sim.replay + 1);
    forged[17] = 0x77;
    ap_frame(forged, sizeof forged, 0x888E, false);
    pump();
    memcpy(sim.ptk, ptk, 48);
    for (int i = 0; i < 16; i++) sim.gtk[i] = (uint8_t)(0x90 + i);
    ap_keys(false, true);
    pump();
    CHECK(sim.group_keys == 2 && sim.group_acks == 1 && sim.pair_keys == 1);

    if (kind == WIFI_FULLMAC) {
        SECTION("a full-MAC link needs no beacons");
        wait_ms(20000);
        out[12] = 0x08;
        out[13] = 0x00;
        CHECK(seen.count[WIFI_EV_DISCONNECTED] == 0 && wifi_send(h, out, sizeof out) == 0);
    }

    SECTION("the access point ends it");
    uint8_t deauth[26] = { 0xC0 };
    memcpy(deauth + 4, sta_mac, 6);
    memcpy(deauth + 10, ap_mac, 6);
    if (kind == WIFI_HOSTMAC) wifi_rx(h, deauth, sizeof deauth, -40);
    else wifi_link_lost(h);
    CHECK(seen.count[WIFI_EV_DISCONNECTED] == 1 && sim.disconnects == 1);
    CHECK(wifi_send(h, out, sizeof out) == -1);
}

/* host-managed: the access point is watched through its beacons, also across a scan */
static void beacon_watch(void)
{
    SECTION("beacons keep the link; their absence ends it");
    struct wifi_host *h = start(WIFI_HOSTMAC, false);
    join(PASSWORD);
    CHECK(seen.count[WIFI_EV_CONNECTED] == 1);
    for (int s = 0; s < 12; s++) { ap_beacon(0x0080); wait_ms(900); }
    CHECK(seen.count[WIFI_EV_DISCONNECTED] == 0);
    CHECK(wifi_scan(h) == 0);
    for (int t = 0; wifi_scanning(h) && t < 100; t++) { wifi_tick(h, h->now + 50); pump(); }
    CHECK(seen.count[WIFI_EV_SCAN_DONE] == 2 && sim.freq == 2437 && wifi_network_count(h) == 1);
    CHECK(seen.count[WIFI_EV_DISCONNECTED] == 0);
    wait_ms(BEACON_LOSS_MS + 200);
    CHECK(seen.count[WIFI_EV_DISCONNECTED] == 1 && sim.disconnects == 1);
}

static void failures(enum wifi_kind kind)
{
    SECTION("wrong password");
    for (int kick = 0; kick < 2; kick++) {
        start(kind, false);
        sim.kick_on_wrong = kick && kind == WIFI_HOSTMAC;
        join("wrong password");
        wait_ms(6000);
        CHECK(seen.count[WIFI_EV_FAILED] == 1 && seen.error == WIFI_ERR_PASSWORD && !sim.pair_keys);
    }
    SECTION("weaker security announced in the handshake");
    start(kind, false);
    sim.downgrade = true;
    join(PASSWORD);
    wait_ms(6000);
    CHECK(seen.count[WIFI_EV_FAILED] == 1 && !sim.pair_keys && !sim.group_keys);

    SECTION("no answer, refusal, no such network, an open one with a password");
    start(kind, false);
    sim.silent = true;
    join(PASSWORD);
    wait_ms(11000);
    CHECK(seen.count[WIFI_EV_FAILED] == 1 && seen.error == WIFI_ERR_TIMEOUT);
    start(kind, false);
    sim.refuse = true;
    join(PASSWORD);
    CHECK(seen.count[WIFI_EV_FAILED] == 1 && seen.error == WIFI_ERR_REFUSED);
    struct wifi_host *h = start(kind, false);
    CHECK(wifi_connect(h, (const uint8_t *)"away", 4, PASSWORD) == 0 && seen.error == WIFI_ERR_NOT_FOUND);
    CHECK(wifi_connect(h, (const uint8_t *)"home", 4, "short") == -1);
    CHECK(wifi_connect(h, (const uint8_t *)"home", 4, NULL) == 0 && seen.error == WIFI_ERR_UNSUPPORTED);
    h = start(kind, true);                              /* someone imitates the network without encryption */
    CHECK(wifi_connect(h, (const uint8_t *)"home", 4, PASSWORD) == 0 && seen.error == WIFI_ERR_UNSUPPORTED);

    SECTION("open network");
    start(kind, true);
    join(NULL);
    CHECK(seen.count[WIFI_EV_CONNECTED] == 1 && !sim.pair_keys);
    incoming(false);
    CHECK(seen.frames == 1);
}

static void garbage(void)
{
    SECTION("random frames");
    srand(7);
    for (int kind = WIFI_FULLMAC; kind <= WIFI_HOSTMAC; kind++) {
        struct wifi_host *h = start(kind, false);
        join(PASSWORD);
        for (int i = 0; i < 4000; i++) {
            uint8_t f[200];
            size_t len = (size_t)rand() % sizeof f;
            for (size_t k = 0; k < len; k++) f[k] = (uint8_t)rand();
            if (kind == WIFI_HOSTMAC && len >= 32 && i % 2) {
                put_le16(f, i % 4 == 1 ? 0x4208 : 0x0288);
                memcpy(f + 4, sta_mac, 6);
                memcpy(f + 10, ap_mac, 6);
                memcpy(f + 24, "\xaa\xaa\x03\x00\x00\x00\x88\x8e", 8);
            } else if (kind == WIFI_FULLMAC && len >= 14) {
                memcpy(f + 6, ap_mac, 6);
                f[12] = 0x88;
                f[13] = 0x8E;
            }
            uint8_t *tight = malloc(len ? len : 1);     /* so that reading past the end is seen */
            memcpy(tight, f, len);
            wifi_rx(h, tight, len, -40);
            struct wifi_bss b = { .rssi = (int8_t)rand(), .ies = tight, .ies_len = len };
            if (len >= 6) memcpy(b.bssid, tight, 6);
            wifi_scan_result(h, &b);
            free(tight);
            pump();
        }
        CHECK(wifi_network_count(h) <= WIFI_MAX_BSS && sim.pair_keys <= 1);
    }
}

static void fixed_nonce(void *arg, uint8_t *out, size_t len)
{
    (void)arg;
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)(100 + i);
}

static void vectors(void)
{
    SECTION("published vectors and an independent check value");
    uint8_t d[20], pmk[32], out[24], key[20];
    struct sha1_part abc = { "what do ya want for nothing?", 28 };
    hmac_sha1((const uint8_t *)"Jefe", 4, &abc, 1, d);             /* RFC 2202, case 2 */
    CHECK(!memcmp(d, "\xef\xfc\xdf\x6a\xe5\xeb\x2f\xa2\xd2\x74\x16\xd5\xf1\x84\xdf\x9c\x25\x9a\x7c\x79", 20));
    memset(key, 0x0B, 20);
    struct sha1_part hi = { "Hi There", 8 };
    hmac_sha1(key, 20, &hi, 1, d);                                  /* case 1 */
    CHECK(!memcmp(d, "\xb6\x17\x31\x86\x55\x05\x72\x64\xe2\x8b\xc0\xb6\xfb\x37\x8c\x8e\xf1\x46\xbe\x00", 20));
    wpa_passphrase_to_pmk("password", (const uint8_t *)"IEEE", 4, pmk);        /* IEEE 802.11, annex J */
    CHECK(!memcmp(pmk, "\xf4\x2c\x6f\xc5\x2d\xf0\xeb\xef\x9e\xbb\x4b\x90\xb3\x8a\x5f\x90"
                       "\x2e\x83\xfe\x1b\x13\x5a\x70\xe2\x3a\xed\x76\x2e\x97\x10\xa1\x2e", 32));
    uint8_t kek[16];
    for (int i = 0; i < 16; i++) kek[i] = (uint8_t)i;
    static const uint8_t wrapped[24] = { 0x1F, 0xA6, 0x8B, 0x0A, 0x81, 0x12, 0xB4, 0x47, 0xAE, 0xF3, 0x4B, 0xD8,
                                         0xFB, 0x5A, 0x7B, 0x82, 0x9D, 0x3E, 0x86, 0x23, 0x71, 0xD2, 0xCF, 0xE5 };
    CHECK(aes128_unwrap(kek, wrapped, 24, out));                    /* RFC 3394, 4.1 */
    CHECK(!memcmp(out, "\x00\x11\x22\x33\x44\x55\x66\x77\x88\x99\xaa\xbb\xcc\xdd\xee\xff", 16));
    kek[0] ^= 1;
    CHECK(!aes128_unwrap(kek, wrapped, 24, out));

    /* message 2 for fixed inputs, its MIC and key computed with Python's hashlib and hmac */
    struct wpa w = { .random = sim_random };
    wpa_passphrase_to_pmk(PASSWORD, (const uint8_t *)"home", 4, w.pmk);
    memcpy(w.aa, ap_mac, 6);
    memcpy(w.spa, sta_mac, 6);
    static const uint8_t rsn[22] = { 0x30, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0, 0 };
    memcpy(w.own_rsn, rsn, 22);
    w.own_rsn_len = 22;
    uint8_t msg1[99] = { 2, 3, 0, 95, 2, 0x00, 0x8A }, reply[WPA_FRAME_MAX];
    msg1[16] = 1;
    for (int i = 0; i < 32; i++) msg1[17 + i] = (uint8_t)i;
    static const uint8_t mic[16] = { 0xf6, 0xf5, 0xf5, 0x2b, 0x47, 0xb8, 0xa3, 0x0d, 0xdd, 0xbb, 0x4e, 0x98, 0xb5, 0x91, 0xe6, 0xe8 };
    static const uint8_t tk[16] = { 0x05, 0x57, 0x71, 0x0b, 0xb5, 0xaa, 0xcb, 0x44, 0xa4, 0x40, 0xd7, 0xee, 0x9f, 0x18, 0x5a, 0x4a };
    w.random = fixed_nonce;
    struct wpa_result r;
    CHECK(wpa_rx(&w, msg1, sizeof msg1, reply, &r) && r.reply_len == 121);
    CHECK(!memcmp(reply + 81, mic, 16) && !memcmp(w.tk, tk, 16));
}

int main(void)
{
    vectors();
    for (int kind = WIFI_FULLMAC; kind <= WIFI_HOSTMAC; kind++) {
        connect_and_use(kind);
        failures(kind);
    }
    beacon_watch();
    garbage();
    wifi_close(sim.h);
    return test_end("wifi_test");
}
