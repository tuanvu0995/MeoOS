/* The bytes between the BCM43602's firmware and the host (bwfm.h): ring indexes, the messages on the rings,
 * firmware variables, scan results and events. Messages are little-endian; events are big-endian. No PCI here. */
#include "bwfm.h"
#include <string.h>

#define BSS_INFO_MIN        128             /* struct bss_info up to its last field */
#define BSS_BSSID           8
#define BSS_CAPABILITY      16
#define BSS_CHANSPEC        72
#define BSS_RSSI            78
#define BSS_IE_OFFSET       116
#define BSS_IE_LENGTH       120
#define ESCAN_HEADER        12              /* buflen, version, sync_id, bss_count */
#define ETHERTYPE_LINK_CTL  0x886C

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

/* ---- rings ---- */
uint8_t *bwfm_ring_reserve(struct bwfm_ring *r)
{
    unsigned free = r->r > r->w ? (unsigned)(r->r - r->w) : (unsigned)(r->r + r->nitem - r->w);
    if (free <= 1) return NULL;
    uint8_t *item = r->buf + (size_t)r->w * r->itemsz;
    r->w = (uint16_t)((r->w + 1) % r->nitem);
    return item;
}

unsigned bwfm_ring_ready(const struct bwfm_ring *r)
{
    if (r->w >= r->nitem || r->r >= r->nitem) return 0;    /* an index the firmware broke: nothing to read */
    return r->w >= r->r ? (unsigned)(r->w - r->r) : (unsigned)(r->nitem - r->r);
}

void bwfm_ring_consume(struct bwfm_ring *r, unsigned n) { r->r = (uint16_t)((r->r + n) % r->nitem); }

/* ---- messages to the firmware ---- */
static void header(uint8_t *item, size_t size, uint8_t type, uint32_t request_id)
{
    memset(item, 0, size);
    item[0] = type;
    put32(item + 4, request_id);
}

void bwfm_msg_ioctl(uint8_t *item, uint16_t trans_id, uint32_t cmd, uint16_t in_len, uint16_t out_len, uint64_t buf)
{
    header(item, BWFM_ITEM_CTRL_SUBMIT, BWFM_MSG_IOCTLPTR_REQ, BWFM_IOCTL_PKTID);
    put32(item + 8, cmd);
    put16(item + 12, trans_id);
    put16(item + 14, in_len);
    put16(item + 16, out_len);
    put64(item + 24, buf);
}

void bwfm_msg_rx_buffer(uint8_t *item, uint8_t type, uint32_t pktid, uint16_t len, uint64_t buf)
{
    if (type == BWFM_MSG_RXBUF_POST) {
        header(item, BWFM_ITEM_RXPOST, type, pktid);
        put16(item + 10, len);
        put64(item + 24, buf);
    } else {
        header(item, BWFM_ITEM_CTRL_SUBMIT, type, pktid);
        put16(item + 8, len);
        put64(item + 16, buf);
    }
}

void bwfm_msg_flow_create(uint8_t *item, unsigned flow, const uint8_t da[6], const uint8_t sa[6], uint16_t nitem,
                          uint64_t ring)
{
    header(item, BWFM_ITEM_CTRL_SUBMIT, BWFM_MSG_FLOW_CREATE, 0);
    memcpy(item + 8, da, 6);
    memcpy(item + 14, sa, 6);
    put16(item + 22, (uint16_t)(flow + BWFM_H2D_COMMON));
    put16(item + 28, nitem);
    put16(item + 30, BWFM_ITEM_FLOW);
    put64(item + 32, ring);
}

void bwfm_msg_flow_delete(uint8_t *item, unsigned flow)
{
    header(item, BWFM_ITEM_CTRL_SUBMIT, BWFM_MSG_FLOW_DELETE, 0);
    put16(item + 8, (uint16_t)(flow + BWFM_H2D_COMMON));
}

void bwfm_msg_tx(uint8_t *item, uint32_t pktid, const uint8_t *frame, size_t len, uint64_t buf)
{
    header(item, BWFM_ITEM_FLOW, BWFM_MSG_TX_POST, pktid + 1);     /* 0 is no packet to the firmware */
    memcpy(item + 8, frame, 14);
    item[22] = 1;                           /* an 802.3 frame, priority 0 */
    item[23] = 1;                           /* one piece */
    put64(item + 32, buf + 14);
    put16(item + 42, (uint16_t)(len - 14));
}

/* ---- what comes back ---- */
bool bwfm_msg_parse(const uint8_t *item, size_t itemsz, struct bwfm_cmpl *c)
{
    memset(c, 0, sizeof *c);
    if (itemsz < 16) return false;
    c->type = item[0];
    c->request_id = le32(item + 4);
    c->status = (int16_t)le16(item + 8);
    switch (c->type) {
    case BWFM_MSG_GEN_STATUS: case BWFM_MSG_RING_STATUS: case BWFM_MSG_IOCTLPTR_REQ_ACK: case BWFM_MSG_TX_STATUS:
        return true;
    case BWFM_MSG_FLOW_CREATE_CMPLT: case BWFM_MSG_FLOW_DELETE_CMPLT:
        c->ring = le16(item + 10);
        return true;
    case BWFM_MSG_WL_EVENT:
        c->len = le16(item + 12);
        return true;
    case BWFM_MSG_IOCTL_CMPLT:
        c->len = le16(item + 12);
        c->trans_id = le16(item + 14);
        return true;
    case BWFM_MSG_D2H_MAILBOX_DATA:
        c->data = le32(item + 12);
        return true;
    case BWFM_MSG_RX_CMPLT:
        if (itemsz < 20) return false;
        c->len = le16(item + 14);
        c->offset = le16(item + 16);
        return true;
    }
    return false;
}

/* ---- firmware variables and their values ---- */
size_t bwfm_var_pack(uint8_t *out, size_t max, const char *name, const void *value, size_t len)
{
    size_t n = 0;
    while (name[n]) n++;
    n++;                                    /* with its 0 */
    if (n + len > max) return 0;
    memcpy(out, name, n);
    if (len) memcpy(out + n, value, len);
    return n + len;
}

size_t bwfm_var_pack_u32(uint8_t *out, size_t max, const char *name, uint32_t value)
{
    uint8_t v[4];
    put32(v, value);
    return bwfm_var_pack(out, max, name, v, 4);
}

void bwfm_event_mask(uint8_t mask[BWFM_EVENT_MASK_LEN])
{
    static const uint8_t wanted[] = { BWFM_E_SET_SSID, BWFM_E_AUTH, BWFM_E_DEAUTH, BWFM_E_DEAUTH_IND, BWFM_E_ASSOC,
                                      BWFM_E_DISASSOC, BWFM_E_DISASSOC_IND, BWFM_E_LINK, BWFM_E_ESCAN_RESULT,
                                      BWFM_E_EAPOL_MSG };
    memset(mask, 0, BWFM_EVENT_MASK_LEN);
    for (size_t i = 0; i < sizeof wanted; i++) mask[wanted[i] / 8] |= (uint8_t)(1u << (wanted[i] % 8));
}

void bwfm_escan_params(uint8_t out[BWFM_ESCAN_PARAMS_LEN], uint16_t sync_id)
{
    memset(out, 0, BWFM_ESCAN_PARAMS_LEN);
    put32(out, 1);                          /* version */
    put16(out + 4, 1);                      /* start */
    put16(out + 6, sync_id);
    memset(out + 44, 0xFF, 6);              /* any access point */
    out[50] = 2;                            /* any kind of network */
    out[51] = 0;                            /* active: probe requests */
    memset(out + 52, 0xFF, 16);             /* probes and dwell times: the firmware's own */
}

static void ssid_field(uint8_t *out, const uint8_t *ssid, size_t len)
{
    if (len > 32) len = 32;
    put32(out, (uint32_t)len);
    memcpy(out + 4, ssid, len);
}

void bwfm_join_params(uint8_t out[BWFM_JOIN_PARAMS_LEN], const uint8_t *ssid, size_t ssid_len, const uint8_t bssid[6])
{
    memset(out, 0, BWFM_JOIN_PARAMS_LEN);
    ssid_field(out, ssid, ssid_len);
    out[36] = 0xFF;                         /* scan type: the firmware's own */
    memset(out + 40, 0xFF, 16);
    memcpy(out + 56, bssid, 6);
}

void bwfm_ssid_params(uint8_t out[BWFM_SSID_PARAMS_LEN], const uint8_t *ssid, size_t ssid_len, const uint8_t bssid[6])
{
    memset(out, 0, BWFM_SSID_PARAMS_LEN);
    ssid_field(out, ssid, ssid_len);
    memcpy(out + 36, bssid, 6);
}

void bwfm_wsec_key(uint8_t out[BWFM_WSEC_KEY_LEN], const struct wifi_key *k, const uint8_t ap[6])
{
    memset(out, 0, BWFM_WSEC_KEY_LEN);
    put32(out, k->index);
    put32(out + 4, 16);
    memcpy(out + 8, k->key, 16);
    put32(out + 112, 4);                    /* AES-CCM */
    if (k->group) put32(out + 116, 2);      /* the primary key of its index */
    else memcpy(out + 156, ap, 6);
}

unsigned bwfm_chanspec_freq(uint16_t chanspec)
{
    unsigned chan = chanspec & 0xFF, sb = (chanspec >> 8) & 7, bw = chanspec & 0x3800, subbands;
    switch (bw) {
    case 0x1000: subbands = 1; break;      /* 20 MHz */
    case 0x1800: subbands = 2; break;      /* 40 */
    case 0x2000: subbands = 4; break;      /* 80 */
    case 0x2800: subbands = 8; break;      /* 160 */
    default: return 0;
    }
    if (sb >= subbands || chan < 2 * (subbands - 1)) return 0;
    chan = chan - 2 * (subbands - 1) + 4 * sb;                 /* the control channel */
    if ((chanspec & 0xC000) == 0) {
        if (chan < 1 || chan > 14) return 0;
        return chan == 14 ? 2484 : 2407 + 5 * chan;
    }
    if ((chanspec & 0xC000) != 0xC000 || chan < 1 || chan > 196) return 0;
    return 5000 + 5 * chan;
}

/* ---- events ---- */
bool bwfm_event_parse(const uint8_t *frame, size_t len, struct bwfm_event *ev)
{
    static const uint8_t oui[3] = { 0x00, 0x10, 0x18 };
    if (len < BWFM_EVENT_HEADER || be16(frame + 12) != ETHERTYPE_LINK_CTL || memcmp(frame + 19, oui, 3) ||
        be16(frame + 22) != 1)
        return false;
    ev->flags = be16(frame + 26);
    ev->type = be32(frame + 28);
    ev->status = be32(frame + 32);
    ev->reason = be32(frame + 36);
    size_t data = be32(frame + 44);
    if (ev->type >= BWFM_E_LAST || data > len - BWFM_EVENT_HEADER) return false;
    ev->data = frame + BWFM_EVENT_HEADER;
    ev->len = data;
    return true;
}

enum bwfm_step bwfm_event_step(const struct bwfm_event *ev, enum bwfm_link link)
{
    bool ok = ev->status == BWFM_E_STATUS_SUCCESS;
    switch (ev->type) {
    case BWFM_E_ESCAN_RESULT:
        return ev->status == BWFM_E_STATUS_PARTIAL ? BWFM_STEP_RESULTS : BWFM_STEP_SCAN_DONE;
    case BWFM_E_LINK:
        if (ok && (ev->flags & BWFM_EVENT_LINK_UP)) return link == BWFM_LINK_JOINING ? BWFM_STEP_JOINED : BWFM_STEP_NONE;
        return link == BWFM_LINK_JOINING ? BWFM_STEP_JOIN_FAILED : link == BWFM_LINK_UP ? BWFM_STEP_LINK_LOST : BWFM_STEP_NONE;
    case BWFM_E_SET_SSID: case BWFM_E_AUTH: case BWFM_E_ASSOC:
        return link == BWFM_LINK_JOINING && !ok && ev->status != BWFM_E_STATUS_PARTIAL ? BWFM_STEP_JOIN_FAILED : BWFM_STEP_NONE;
    case BWFM_E_DEAUTH: case BWFM_E_DEAUTH_IND: case BWFM_E_DISASSOC: case BWFM_E_DISASSOC_IND:
        return link == BWFM_LINK_UP ? BWFM_STEP_LINK_LOST : link == BWFM_LINK_JOINING ? BWFM_STEP_JOIN_FAILED : BWFM_STEP_NONE;
    }
    return BWFM_STEP_NONE;
}

int bwfm_escan_results(const uint8_t *data, size_t len, void (*found)(void *arg, const struct wifi_bss *b), void *arg)
{
    if (len < ESCAN_HEADER) return -1;
    unsigned count = le16(data + 10), n = 0;
    size_t at = ESCAN_HEADER;
    for (; count && len - at >= BSS_INFO_MIN; count--) {
        const uint8_t *b = data + at;
        uint32_t blen = le32(b + 4);
        if (blen < BSS_INFO_MIN || blen > len - at) return -1;
        at += blen;
        uint16_t ieoff = le16(b + BSS_IE_OFFSET);
        uint32_t ielen = le32(b + BSS_IE_LENGTH);
        unsigned freq = bwfm_chanspec_freq(le16(b + BSS_CHANSPEC));
        if (ieoff > blen || ielen > blen - ieoff || !freq) continue;
        int rssi = (int16_t)le16(b + BSS_RSSI);
        struct wifi_bss w = { .freq = (uint16_t)freq, .rssi = (int8_t)(rssi < -128 ? -128 : rssi > 0 ? 0 : rssi),
                              .capability = le16(b + BSS_CAPABILITY), .ies = b + ieoff, .ies_len = ielen };
        memcpy(w.bssid, b + BSS_BSSID, 6);
        found(arg, &w);
        n++;
    }
    return (int)n;
}
