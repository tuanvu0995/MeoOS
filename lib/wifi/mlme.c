/* Station management and data framing for chips that leave 802.11 to the host: probe requests, beacons and
 * probe responses for the scan, open-system authentication, association, deauthentication, and Ethernet II <->
 * data frames with an LLC/SNAP header. Legacy rates only
 * (no HT, VHT or HE yet). Fragmented and aggregated (A-MSDU) frames are dropped, which also closes the known
 * attacks through them. */
#include "wifi_int.h"

#define FC_ASSOC_REQ    0x0000
#define FC_ASSOC_RESP   0x0010
#define FC_PROBE_REQ    0x0040
#define FC_PROBE_RESP   0x0050
#define FC_BEACON       0x0080
#define FC_DISASSOC     0x00A0
#define FC_AUTH         0x00B0
#define FC_DEAUTH       0x00C0
#define FC_TYPE_MASK    0x000C
#define FC_DATA         0x0008
#define FC_QOS          0x0080
#define FC_NO_BODY      0x0040
#define FC_TO_DS        0x0100
#define FC_FROM_DS      0x0200
#define FC_MORE_FRAG    0x0400
#define FC_PROTECTED    0x4000
#define HDR             24

static const uint8_t snap[6] = { 0xAA, 0xAA, 0x03, 0, 0, 0 };
static const uint8_t broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t cck[4] = { 0x82, 0x84, 0x8B, 0x96 };
static const uint8_t ofdm[8] = { 12, 18, 24, 36, 48, 72, 96, 108 };

static size_t header(struct wifi_host *h, uint8_t *f, uint16_t fc, const uint8_t *a1, const uint8_t *a3)
{
    memset(f, 0, HDR);
    put_le16(f, fc);
    memcpy(f + 4, a1, 6);
    memcpy(f + 10, h->d->mac, 6);
    memcpy(f + 16, a3, 6);
    put_le16(f + 22, (uint16_t)(h->seq++ << 4));
    return HDR;
}

static size_t element(uint8_t *p, uint8_t id, const uint8_t *data, size_t len)
{
    p[0] = id;
    p[1] = (uint8_t)len;
    if (len) memcpy(p + 2, data, len);
    return 2 + len;
}

static void send_auth(struct wifi_host *h)
{
    uint8_t f[HDR + 6];
    size_t n = header(h, f, FC_AUTH, h->ap.net.bssid, h->ap.net.bssid);
    put_le16(f + n, 0);                 /* open system */
    put_le16(f + n + 2, 1);
    put_le16(f + n + 4, 0);
    h->d->ops->tx_mgmt(h->d, f, sizeof f);
}

/* the rates of 2.4 GHz: the four of 802.11b and the first OFDM ones, the rest as extended rates */
static size_t rates_24(uint8_t *p)
{
    uint8_t first[8];
    memcpy(first, cck, 4);
    memcpy(first + 4, ofdm, 4);
    size_t n = element(p, 1, first, 8);
    return n + element(p + n, 50, ofdm + 4, 4);
}

void mlme_probe(struct wifi_host *h)
{
    uint8_t f[HDR + 2 + 10 + 6];
    size_t n = header(h, f, FC_PROBE_REQ, broadcast, broadcast);
    n += element(f + n, 0, NULL, 0);                   /* any network */
    n += rates_24(f + n);
    h->d->ops->tx_mgmt(h->d, f, n);
}

static void send_assoc(struct wifi_host *h)
{
    uint8_t f[HDR + 4 + 34 + 10 + 10 + 32];
    size_t n = header(h, f, FC_ASSOC_REQ, h->ap.net.bssid, h->ap.net.bssid);
    bool wpa = h->ap.net.security == WIFI_SEC_WPA2;
    put_le16(f + n, (uint16_t)(0x0001 | (wpa ? 0x0010 : 0)));     /* ESS, privacy */
    put_le16(f + n + 2, 10);                                      /* listen interval */
    n += 4;
    n += element(f + n, 0, h->ap.net.ssid, h->ap.net.ssid_len);
    if (h->ap.net.freq < 3000) n += rates_24(f + n);
    else n += element(f + n, 1, ofdm, 8);
    if (wpa) {
        memcpy(f + n, h->wpa.own_rsn, h->wpa.own_rsn_len);
        n += h->wpa.own_rsn_len;
    }
    h->d->ops->tx_mgmt(h->d, f, n);
}

void mlme_join(struct wifi_host *h)
{
    h->tries++;
    h->deadline = (h->now + JOIN_STEP_MS) | 1;
    if (h->state == ST_AUTH) send_auth(h);
    else send_assoc(h);
}

void mlme_leave(struct wifi_host *h)
{
    uint8_t f[HDR + 2];
    size_t n = header(h, f, FC_DEAUTH, h->ap.net.bssid, h->ap.net.bssid);
    put_le16(f + n, 3);                 /* we are leaving */
    h->d->ops->tx_mgmt(h->d, f, sizeof f);
}

int mlme_send(struct wifi_host *h, const uint8_t *eth, size_t len)
{
    uint8_t f[HDR + sizeof snap + FRAME_MAX];
    /* once the pairwise key is in place everything is protected, also the handshake's own later messages */
    uint16_t fc = FC_DATA | FC_TO_DS | (h->keyed ? FC_PROTECTED : 0);
    size_t n = header(h, f, fc, h->ap.net.bssid, eth);
    memcpy(f + n, snap, sizeof snap);
    n += sizeof snap;
    memcpy(f + n, eth + 12, len - 12);
    return h->d->ops->tx(h->d, f, n + len - 12);
}

static void data(struct wifi_host *h, const uint8_t *f, size_t len, uint16_t fc)
{
    if (h->state != ST_HANDSHAKE && h->state != ST_CONNECTED) return;
    if ((fc & (FC_TO_DS | FC_FROM_DS)) != FC_FROM_DS || (fc & (FC_MORE_FRAG | FC_NO_BODY)) || (f[22] & 0x0F)) return;
    if (memcmp(f + 10, h->ap.net.bssid, 6) || (!(f[4] & 1) && memcmp(f + 4, h->d->mac, 6))) return;
    size_t n = HDR;
    if (fc & FC_QOS) {
        if (len < n + 2 || (f[n] & 0x80)) return;       /* A-MSDU */
        n += 2;
    }
    if (len < n + sizeof snap + 2 || memcmp(f + n, snap, sizeof snap)) return;
    n += sizeof snap;
    uint16_t type = (uint16_t)(f[n] << 8 | f[n + 1]);
    if (type == ETH_EAPOL) {
        if (!(f[4] & 1)) wifi_eapol(h, f + n + 2, len - n - 2);
        return;
    }
    /* on a WPA network only what arrived encrypted is real */
    if (h->state != ST_CONNECTED || (h->ap.net.security == WIFI_SEC_WPA2 && !(fc & FC_PROTECTED))) return;
    if (len - n + 12 > FRAME_MAX) return;
    uint8_t eth[FRAME_MAX];
    memcpy(eth, f + 4, 6);
    memcpy(eth + 6, f + 16, 6);
    memcpy(eth + 12, f + n, len - n);
    h->cfg.receive(h->cfg.arg, eth, len - n + 12);
}

/* A beacon or probe response: a scan result while scanning; from our access point, a sign it is still there */
static void beacon(struct wifi_host *h, const uint8_t *f, size_t len, int8_t rssi)
{
    if (len < HDR + 12) return;
    if (h->state == ST_CONNECTED && !memcmp(f + 16, h->ap.net.bssid, 6)) h->beacon_deadline = (h->now + BEACON_LOSS_MS) | 1;
    if (!h->scan_channel) return;
    struct wifi_bss b = { .rssi = rssi, .capability = le16(f + HDR + 10), .ies = f + HDR + 12, .ies_len = len - HDR - 12 };
    memcpy(b.bssid, f + 16, 6);
    b.freq = (uint16_t)(2407 + 5 * h->scan_channel);
    for (size_t o = 0; o + 2 <= b.ies_len && o + 2u + b.ies[o + 1] <= b.ies_len; o += 2u + b.ies[o + 1])
        if (b.ies[o] == 3 && b.ies[o + 1] == 1 && b.ies[o + 2] >= 1 && b.ies[o + 2] <= 13)     /* its own channel */
            b.freq = (uint16_t)(2407 + 5 * b.ies[o + 2]);
    wifi_scan_result(h, &b);
}

void mlme_rx(struct wifi_host *h, const uint8_t *f, size_t len, int8_t rssi)
{
    if (len < HDR) return;
    uint16_t fc = le16(f);
    if ((fc & 0x00FC) == FC_BEACON || (fc & 0x00FC) == FC_PROBE_RESP) { beacon(h, f, len, rssi); return; }
    if (h->state == ST_IDLE) return;
    if ((fc & FC_TYPE_MASK) == FC_DATA) { data(h, f, len, fc); return; }
    if ((fc & FC_TYPE_MASK) || memcmp(f + 10, h->ap.net.bssid, 6)) return;
    const uint8_t *p = f + HDR;
    size_t n = len - HDR;
    switch (fc & 0x00F0) {
    case FC_AUTH:
        if (h->state != ST_AUTH || n < 6 || memcmp(f + 4, h->d->mac, 6) || le16(p) != 0 || le16(p + 2) != 2) return;
        if (le16(p + 4)) { wifi_fail(h, WIFI_ERR_REFUSED); return; }
        h->state = ST_ASSOC;
        h->tries = 0;
        mlme_join(h);
        break;
    case FC_ASSOC_RESP:
        if (h->state != ST_ASSOC || n < 6 || memcmp(f + 4, h->d->mac, 6)) return;
        if (le16(p + 2)) { wifi_fail(h, WIFI_ERR_REFUSED); return; }
        wifi_joined(h);
        break;
    case FC_DEAUTH:             /* not authenticated (no protected management frames yet) */
    case FC_DISASSOC:
        if (!memcmp(f + 4, h->d->mac, 6) || (f[4] & 1)) wifi_left(h);
        break;
    }
}
