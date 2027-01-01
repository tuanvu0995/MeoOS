/* Scan results, the connection's state, the key exchange and what may pass when. Security rules kept here:
 * only WPA2-PSK with CCMP, or an open network the caller chose by giving no password (never a fallback from a
 * password); no data goes out or is delivered before the keys are installed. */
#include "sha1.h"
#include "wifi_int.h"

static struct wifi_host hosts[WIFI_MAX_HOSTS];

/* our RSN element: version 1, group CCMP, one pairwise CCMP, one AKM PSK, no capabilities */
static const uint8_t rsn_own[22] = { 0x30, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
                                     1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0 };

static uint32_t at(const struct wifi_host *h, uint32_t ms) { return (h->now + ms) | 1; }
static bool expired(uint32_t now, uint32_t deadline) { return deadline && (int32_t)(now - deadline) >= 0; }

static void emit(struct wifi_host *h, enum wifi_event_type type, enum wifi_error error)
{
    h->cfg.event(h->cfg.arg, &(struct wifi_event){ .type = type, .error = error });
}

/* ---- scan results ---- */
/* Does the list of 4-byte suites at p (count first) hold 00-0F-AC:type? Advances *o past it. */
static bool has_suite(const uint8_t *p, size_t len, size_t *o, uint8_t type)
{
    if (*o + 2 > len) return false;
    unsigned n = le16(p + *o);
    *o += 2;
    bool found = false;
    for (; n && *o + 4 <= len; n--, *o += 4)
        found |= !memcmp(p + *o, "\x00\x0f\xac", 3) && p[*o + 3] == type;
    return found && !n;
}

/* p: the body of an RSN element. WPA2 if it can be joined (CCMP and a pre-shared key); WPA3 if it asks for SAE,
 * which is not done yet. */
static enum wifi_security rsn_security(const uint8_t *p, size_t len)
{
    size_t o = 6;
    if (len < 8 || le16(p) != 1 || !has_suite(p, len, &o, 4)) return WIFI_SEC_UNSUPPORTED;
    size_t akm = o;
    bool sae = has_suite(p, len, &akm, 8);
    if (memcmp(p + 2, "\x00\x0f\xac\x04", 4) || !has_suite(p, len, &o, 2)) return sae ? WIFI_SEC_WPA3 : WIFI_SEC_UNSUPPORTED;
    /* management frame protection required: not done yet */
    if (o + 2 <= len && (le16(p + o) & 0x0040)) return sae ? WIFI_SEC_WPA3 : WIFI_SEC_UNSUPPORTED;
    return WIFI_SEC_WPA2;
}

static void parse(struct bss *b, const struct wifi_bss *in)
{
    bool rsn = false;
    enum wifi_security sec = WIFI_SEC_UNSUPPORTED;
    memcpy(b->net.bssid, in->bssid, 6);
    b->net.freq = in->freq;
    b->net.rssi = in->rssi;
    for (size_t o = 0; o + 2 <= in->ies_len && o + 2u + in->ies[o + 1] <= in->ies_len; o += 2u + in->ies[o + 1]) {
        const uint8_t *e = in->ies + o;
        if (e[0] == 0 && e[1] <= WIFI_SSID_MAX && !b->net.ssid_len && e[1] && e[2]) {
            b->net.ssid_len = e[1];
            memcpy(b->net.ssid, e + 2, e[1]);
        } else if (e[0] == 0x30 && !rsn) {
            rsn = true;
            if (e[1] + 2u <= sizeof b->rsn) {
                sec = rsn_security(e + 2, e[1]);
                b->rsn_len = (uint8_t)(e[1] + 2);
                memcpy(b->rsn, e, b->rsn_len);
            }
        }
    }
    b->net.security = rsn ? sec : (in->capability & 0x10) ? WIFI_SEC_UNSUPPORTED : WIFI_SEC_OPEN;
}

void wifi_scan_result(struct wifi_host *h, const struct wifi_bss *in)
{
    struct bss b = { 0 };
    parse(&b, in);
    unsigned i = 0, weakest = 0;
    for (; i < h->nbss && memcmp(h->bss[i].net.bssid, in->bssid, 6); i++)
        if (h->bss[i].net.rssi < h->bss[weakest].net.rssi) weakest = i;
    if (i == WIFI_MAX_BSS) {
        if (h->bss[weakest].net.rssi >= in->rssi) return;
        i = weakest;
    } else if (i == h->nbss) {
        h->nbss++;
    } else if (!b.net.ssid_len) {                       /* a beacon that hides the name a probe response told */
        b.net.ssid_len = h->bss[i].net.ssid_len;
        memcpy(b.net.ssid, h->bss[i].net.ssid, b.net.ssid_len);
    }
    h->bss[i] = b;
}

void wifi_scan_done(struct wifi_host *h)
{
    if (!h->scan_deadline) return;
    h->scan_deadline = 0;
    emit(h, WIFI_EV_SCAN_DONE, WIFI_ERR_NONE);
}

static uint16_t channel_freq(unsigned ch) { return (uint16_t)(2407 + 5 * ch); }

/* Host-managed: the next channel, or the end. While connected the access point is away for the scan. */
static void hop(struct wifi_host *h)
{
    while (++h->scan_channel <= SCAN_LAST_CHANNEL) {
        if (h->d->ops->set_channel(h->d, channel_freq(h->scan_channel)) < 0) continue;
        if (h->scan_channel <= SCAN_PROBE_CHANNELS) mlme_probe(h);
        h->hop_deadline = at(h, SCAN_DWELL_MS);
        return;
    }
    h->scan_channel = 0;
    h->hop_deadline = 0;
    if (h->state == ST_CONNECTED) {
        h->d->ops->set_channel(h->d, h->ap.net.freq);
        h->beacon_deadline = at(h, BEACON_LOSS_MS);
    }
    wifi_scan_done(h);
}

int wifi_scan(struct wifi_host *h)
{
    if (h->scan_deadline || (h->state != ST_IDLE && h->state != ST_CONNECTED)) return -1;
    h->nbss = 0;
    h->scan_deadline = at(h, SCAN_TIMEOUT_MS);
    if (h->d->kind == WIFI_HOSTMAC) {
        h->scan_channel = 0;
        hop(h);
    } else if (h->d->ops->scan(h->d) < 0) {
        h->scan_deadline = 0;
        return -1;
    }
    return 0;
}

bool wifi_scanning(const struct wifi_host *h) { return h->scan_deadline != 0; }

unsigned wifi_network_count(const struct wifi_host *h) { return h->nbss; }

bool wifi_network_at(const struct wifi_host *h, unsigned i, struct wifi_network *out)
{
    if (i >= h->nbss) return false;
    *out = h->bss[i].net;
    return true;
}

/* ---- joining ---- */
static void reset(struct wifi_host *h)
{
    h->state = ST_IDLE;
    h->deadline = h->beacon_deadline = 0;
    h->keyed = false;
    memset(&h->wpa, 0, sizeof h->wpa);                  /* wipes the keys */
}

static void leave(struct wifi_host *h)
{
    if (h->d->kind == WIFI_HOSTMAC) mlme_leave(h);
    h->d->ops->disconnect(h->d);
    reset(h);
}

void wifi_fail(struct wifi_host *h, enum wifi_error e)
{
    if (h->state == ST_IDLE) return;
    bool was = h->state == ST_CONNECTED;
    leave(h);
    emit(h, was ? WIFI_EV_DISCONNECTED : WIFI_EV_FAILED, was ? WIFI_ERR_NONE : e);
}

void wifi_left(struct wifi_host *h)
{
    if (h->state == ST_IDLE) return;
    /* kicked right after our answer in the handshake: that is how a wrong password looks */
    wifi_fail(h, h->state == ST_HANDSHAKE && h->answered ? WIFI_ERR_PASSWORD : WIFI_ERR_REFUSED);
}

static void connected(struct wifi_host *h)
{
    h->state = ST_CONNECTED;
    h->deadline = 0;
    /* a full-MAC chip watches the access point itself and says when it is gone (wifi_link_lost) */
    if (h->d->kind == WIFI_HOSTMAC) h->beacon_deadline = at(h, BEACON_LOSS_MS);
    emit(h, WIFI_EV_CONNECTED, WIFI_ERR_NONE);
}

void wifi_joined(struct wifi_host *h)
{
    if (h->ap.net.security == WIFI_SEC_OPEN) { connected(h); return; }
    h->state = ST_HANDSHAKE;
    h->deadline = at(h, HANDSHAKE_MS);
}

int wifi_connect(struct wifi_host *h, const uint8_t *ssid, size_t ssid_len, const char *password)
{
    if (h->state != ST_IDLE || !ssid_len || ssid_len > WIFI_SSID_MAX) return -1;
    size_t n = password ? strlen(password) : 0;
    if (password && (n < 8 || n > 63)) return -1;
    enum wifi_security want = password ? WIFI_SEC_WPA2 : WIFI_SEC_OPEN;
    const struct bss *best = NULL;
    bool seen = false;
    for (unsigned i = 0; i < h->nbss; i++) {
        const struct bss *b = &h->bss[i];
        if (b->net.ssid_len != ssid_len || memcmp(b->net.ssid, ssid, ssid_len)) continue;
        seen = true;
        if (b->net.security == want && (!best || b->net.rssi > best->net.rssi)) best = b;
    }
    if (!best) {
        emit(h, WIFI_EV_FAILED, seen ? WIFI_ERR_UNSUPPORTED : WIFI_ERR_NOT_FOUND);
        return 0;
    }
    h->scan_deadline = h->hop_deadline = 0;
    h->scan_channel = 0;
    h->ap = *best;
    h->tries = 0;
    h->answered = false;
    memset(&h->wpa, 0, sizeof h->wpa);
    if (password) {
        wpa_passphrase_to_pmk(password, ssid, ssid_len, h->wpa.pmk);
        memcpy(h->wpa.aa, best->net.bssid, 6);
        memcpy(h->wpa.spa, h->d->mac, 6);
        memcpy(h->wpa.ap_rsn, best->rsn, best->rsn_len);
        h->wpa.ap_rsn_len = best->rsn_len;
        memcpy(h->wpa.own_rsn, rsn_own, sizeof rsn_own);
        h->wpa.own_rsn_len = sizeof rsn_own;
        h->wpa.random = h->cfg.random;
        h->wpa.arg = h->cfg.arg;
    }
    if (h->d->kind == WIFI_HOSTMAC) {
        h->state = ST_AUTH;
        if (h->d->ops->set_channel(h->d, best->net.freq) < 0 ||
            (h->d->ops->set_bssid && h->d->ops->set_bssid(h->d, best->net.bssid) < 0))
            wifi_fail(h, WIFI_ERR_DRIVER);
        else
            mlme_join(h);
    } else {
        h->state = ST_JOINING;
        h->deadline = at(h, FULLMAC_TIMEOUT_MS);
        if (h->d->ops->connect(h->d, best->net.bssid, ssid, ssid_len, best->net.freq,
                               password ? rsn_own : NULL, password ? sizeof rsn_own : 0) < 0)
            wifi_fail(h, WIFI_ERR_DRIVER);
    }
    return 0;
}

void wifi_connected(struct wifi_host *h, bool ok)
{
    if (h->state != ST_JOINING) return;
    if (ok) wifi_joined(h);
    else wifi_fail(h, WIFI_ERR_REFUSED);
}

void wifi_link_lost(struct wifi_host *h) { wifi_left(h); }

int wifi_disconnect(struct wifi_host *h)
{
    if (h->state == ST_IDLE) return -1;
    bool was = h->state == ST_CONNECTED;
    leave(h);
    if (was) emit(h, WIFI_EV_DISCONNECTED, WIFI_ERR_NONE);
    return 0;
}

/* ---- data ---- */
int wifi_send_frame(struct wifi_host *h, const uint8_t *frame, size_t len)
{
    if (h->d->kind == WIFI_HOSTMAC) return mlme_send(h, frame, len);
    return h->d->ops->tx(h->d, frame, len);
}

void wifi_eapol(struct wifi_host *h, const uint8_t *p, size_t len)
{
    if (h->ap.net.security != WIFI_SEC_WPA2 || (h->state != ST_HANDSHAKE && h->state != ST_CONNECTED)) return;
    uint8_t out[14 + WPA_FRAME_MAX];
    struct wpa_result r;
    if (!wpa_rx(&h->wpa, p, len, out + 14, &r)) return;
    if (r.reply_len) {
        memcpy(out, h->ap.net.bssid, 6);
        memcpy(out + 6, h->d->mac, 6);
        out[12] = ETH_EAPOL >> 8;
        out[13] = ETH_EAPOL & 0xFF;
        if (wifi_send_frame(h, out, 14 + r.reply_len) < 0) return;      /* the access point asks again */
        h->answered = true;
    }
    struct wifi_key k = { 0 };
    int bad = 0;
    if (r.set_pairwise) {
        memcpy(k.key, r.tk, 16);
        bad |= h->d->ops->set_key(h->d, &k) < 0;
        h->keyed = !bad;
    }
    if (r.set_group) {
        k = (struct wifi_key){ .group = true, .index = r.gtk_index };
        memcpy(k.key, r.gtk, 16);
        memcpy(k.rsc, r.gtk_rsc, 6);
        bad |= h->d->ops->set_key(h->d, &k) < 0;
    }
    memset(&k, 0, sizeof k);
    memset(&r.tk, 0, sizeof r.tk);
    if (bad) wifi_fail(h, WIFI_ERR_DRIVER);
    else if (r.done) connected(h);
}

int wifi_send(struct wifi_host *h, const uint8_t *frame, size_t len)
{
    if (h->state != ST_CONNECTED || len < 14 || len > FRAME_MAX) return -1;
    if ((frame[12] << 8 | frame[13]) == ETH_EAPOL) return -1;   /* the handshake is the core's */
    return wifi_send_frame(h, frame, len);
}

void wifi_rx(struct wifi_host *h, const uint8_t *frame, size_t len, int8_t rssi)
{
    if (h->d->kind == WIFI_HOSTMAC) { mlme_rx(h, frame, len, rssi); return; }
    if (len < 14 || len > FRAME_MAX || h->state == ST_IDLE) return;
    if ((frame[12] << 8 | frame[13]) == ETH_EAPOL) {
        if (!memcmp(frame + 6, h->ap.net.bssid, 6)) {
            /* the chip may hand over message 1 before it says that the join succeeded */
            if (h->state == ST_JOINING) wifi_joined(h);
            wifi_eapol(h, frame + 14, len - 14);
        }
    } else if (h->state == ST_CONNECTED) {
        h->cfg.receive(h->cfg.arg, frame, len);
    }
}

/* ---- the host ---- */
struct wifi_host *wifi_open(struct wifi_driver *d, const struct wifi_config *cfg)
{
    for (int i = 0; i < WIFI_MAX_HOSTS; i++) {
        struct wifi_host *h = &hosts[i];
        if (h->used) continue;
        memset(h, 0, sizeof *h);
        h->used = true;
        h->d = d;
        h->cfg = *cfg;
        h->now = cfg->now_ms;
        return h;
    }
    return NULL;
}

void wifi_close(struct wifi_host *h)
{
    if (h->state != ST_IDLE) leave(h);
    memset(h, 0, sizeof *h);
}

void wifi_tick(struct wifi_host *h, uint32_t now_ms)
{
    h->now = now_ms;
    if (expired(now_ms, h->hop_deadline)) hop(h);
    if (expired(now_ms, h->scan_deadline)) wifi_scan_done(h);      /* what has arrived is the result */
    if (h->state == ST_CONNECTED && !h->scan_channel && expired(now_ms, h->beacon_deadline)) {
        wifi_left(h);
        return;
    }
    if (!expired(now_ms, h->deadline)) return;
    if ((h->state == ST_AUTH || h->state == ST_ASSOC) && h->tries < JOIN_TRIES) mlme_join(h);
    else if (h->state == ST_HANDSHAKE) wifi_fail(h, h->answered ? WIFI_ERR_PASSWORD : WIFI_ERR_TIMEOUT);
    else wifi_fail(h, WIFI_ERR_TIMEOUT);
}
