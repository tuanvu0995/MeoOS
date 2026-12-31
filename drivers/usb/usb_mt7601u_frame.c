/* The bytes of the MT7601U (usb_mt7601u.h): transfers to the chip, what comes back from it, the firmware file and
 * the calibration in its eFuse. No USB and no state of the driver here. */
#include "usb_mt7601u.h"
#include <string.h>

#define TXINFO_80211    (1u << 19)
#define TXINFO_WIV      (1u << 24)      /* the frame is sent as it is: no key */
#define TXINFO_QSEL_EDCA (2u << 25)
#define PORT_CPU_TX     2u
#define TYPE_COMMAND    1u
#define ACK_REQUIRED    0x01

#define RXINFO_CRCERR   (1u << 8)
#define RXINFO_ICVERR   (1u << 9)
#define RXINFO_MICERR   (1u << 10)
#define RXINFO_L2PAD    (1u << 14)      /* two bytes after the 802.11 header */
#define RXINFO_DECRYPT  (1u << 16)
#define RXINFO_PN_LEN   (7u << 19)      /* the CCMP header was left in */
#define RXWI            28
#define DMA_HDR         4
#define FCE_INFO        4

#define FC_PROTECTED    0x4000
#define CCMP_HDR        8

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) { put_le16(p, (uint16_t)v); put_le16(p + 2, (uint16_t)(v >> 16)); }
static size_t up4(size_t n) { return (n + 3) & ~(size_t)3; }

/* ---- the firmware file ---- */
bool mtu_fw_parse(const uint8_t *file, size_t len, struct mtu_fw *out)
{
    if (len < MT_FW_HEADER) return false;
    uint32_t ilm = le32(file), dlm = le32(file + 4);
    if (ilm <= MT_FW_IVB || ilm > len || dlm > len || len != MT_FW_HEADER + (size_t)ilm + dlm || (ilm | dlm) & 3)
        return false;
    *out = (struct mtu_fw){ .ivb = file + MT_FW_HEADER, .ilm = file + MT_FW_HEADER + MT_FW_IVB,
                            .ilm_len = ilm - MT_FW_IVB, .dlm = file + MT_FW_HEADER + ilm, .dlm_len = dlm,
                            .build = le16(file + 8), .version = le16(file + 10) };
    return true;
}

/* ---- calibration ---- */
enum { EE_MAC = 0x04, EE_NIC_CONF_1 = 0x36, EE_FREQ_OFFSET = 0x3a, EE_LNA_GAIN = 0x44, EE_RSSI_OFFSET = 0x46,
       EE_POWER_OFFSET = 0x52, EE_TSSI_TARGET = 0xd0, EE_REF_TEMP = 0xd1, EE_FREQ_COMP = 0xdb, EE_BY_RATE = 0xde };
#define DEFAULT_POWER   6

static uint8_t valid(uint8_t v) { return v == 0xff ? 0 : v; }       /* an unwritten byte of the eFuse */
static int s6(uint8_t v) { return (v & 0x20) ? (v & 0x3f) - 64 : v & 0x3f; }
static uint32_t to_s6(int v) { return v < -32 ? 0x20 : v > 31 ? 0x1f : (uint32_t)v & 0x3f; }

void mtu_cal_parse(const uint8_t ee[MT_EEPROM_SIZE], uint8_t max_power, struct mtu_cal *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out->mac, ee + EE_MAC, 6);
    uint8_t comp = valid(ee[EE_FREQ_COMP]);
    out->freq_offset = (uint8_t)(valid(ee[EE_FREQ_OFFSET]) + ((comp & 0x80) ? -(comp & 0x7f) : comp));
    out->lna_gain = (int8_t)valid(ee[EE_LNA_GAIN]);
    uint8_t ro = valid(ee[EE_RSSI_OFFSET]);                 /* sign and magnitude */
    out->rssi_offset = (int8_t)((ro & 0x80) ? -(ro & 0x7f) : ro);
    if (out->rssi_offset < -10 || out->rssi_offset > 10) out->rssi_offset = 0;
    out->ref_temp = ee[EE_REF_TEMP];
    uint16_t nic1 = le16(ee + EE_NIC_CONF_1);
    bool tssi = nic1 != 0xffff && (nic1 & (1u << 13));     /* power by measurement: one target for all */
    for (int i = 0; i < 14; i++) {
        int p = valid(tssi ? ee[EE_TSSI_TARGET] : ee[EE_POWER_OFFSET + i]);
        out->chan_power[i] = (uint8_t)(p && p <= max_power ? p : DEFAULT_POWER);
    }
    for (int i = 0; i < 5; i++) out->power_by_rate[i] = le32(ee + EE_BY_RATE + 4 * i);
    const uint8_t *r = ee + EE_BY_RATE;
    for (int i = 0; i < 2; i++) {
        out->cck_power[i] = (int8_t)(r[i] == 0xff ? 0 : s6(r[i]));
        out->ofdm_power[i] = (int8_t)(r[2 + i] == 0xff ? 0 : s6(r[2 + i]));
    }
}

int8_t mtu_rssi(const struct mtu_cal *c, uint8_t gain, uint8_t ant, uint16_t rate)
{
    static const int8_t lna[2][2][3] = { { { -2, 15, 33 }, { 0, 16, 34 } }, { { -2, 15, 33 }, { -2, 16, 34 } } };
    unsigned id = gain >> 6;            /* 0, 2 or 3 */
    if (id) id--;
    int v = 8 - lna[ant >> 7][(rate >> 7) & 1][id] - (gain & 0x3f) - c->lna_gain - c->rssi_offset;
    return (int8_t)(v < -127 ? -127 : v > 0 ? 0 : v);
}

uint32_t mtu_power_cfg0(const struct mtu_cal *c, unsigned channel)
{
    int cut = channel == 14 ? 2 : 0;    /* channel 14 is narrower on CCK */
    return to_s6(c->ofdm_power[1]) << 24 | to_s6(c->ofdm_power[0]) << 16 | to_s6(c->cck_power[1] - cut) << 8 |
           to_s6(c->cck_power[0] - cut);
}

/* ---- sending ---- */
size_t mtu_tx_frame(uint8_t *out, const uint8_t *frame, size_t len, uint8_t wcid, bool key, uint16_t rate)
{
    size_t body = up4(MT_TXWI + len);
    put_le32(out, (uint32_t)body | TXINFO_80211 | TXINFO_QSEL_EDCA | (key ? 0 : TXINFO_WIV));
    uint8_t *w = out + MT_TXINFO;
    memset(w, 0, body + MT_TX_TAIL);
    put_le16(w + 2, rate);
    w[4] = (frame[4] & 1) ? 0 : ACK_REQUIRED;      /* a group address answers nothing */
    w[5] = wcid;
    put_le16(w + 6, (uint16_t)(len & 0xfff));
    memcpy(w + MT_TXWI, frame, len);
    return MT_TXINFO + body + MT_TX_TAIL;
}

static size_t to_mcu(uint8_t *out, uint32_t info, const uint8_t *data, size_t len)
{
    size_t body = up4(len);
    put_le32(out, (uint32_t)body | PORT_CPU_TX << 27 | info);
    memset(out + MT_TXINFO, 0, body + MT_TX_TAIL);
    memcpy(out + MT_TXINFO, data, len);
    return MT_TXINFO + body + MT_TX_TAIL;
}

size_t mtu_tx_command(uint8_t *out, uint8_t cmd, uint8_t seq, const uint8_t *payload, size_t len)
{
    return to_mcu(out, TYPE_COMMAND << 30 | (uint32_t)(cmd & 0x7f) << 20 | (uint32_t)(seq & 0xf) << 16, payload, len);
}

size_t mtu_tx_firmware(uint8_t *out, const uint8_t *data, size_t len) { return to_mcu(out, 0, data, len); }

bool mtu_command_done(const uint8_t *in, size_t len, uint8_t seq)
{
    if (len < 4) return false;
    uint32_t v = le32(in);
    return ((v >> 16) & 0xf) == seq && ((v >> 20) & 0xf) == 0;
}

/* ---- receiving ---- */
size_t mtu_rx_segment(const uint8_t *p, size_t left)
{
    const size_t least = DMA_HDR + RXWI + FCE_INFO;
    if (left < least) return 0;
    size_t n = le16(p);
    if (!n || (n & 3) || n + DMA_HDR + FCE_INFO > left || n + DMA_HDR + FCE_INFO < least) return 0;
    return n + DMA_HDR + FCE_INFO;
}

/* The length of the 802.11 header; 0 for what is not passed on (control frames) */
static size_t header_len(const uint8_t *f, size_t len)
{
    if (len < 24) return 0;
    uint16_t fc = le16(f);
    switch (fc & 0x0c) {
    case 0x00: return 24;
    case 0x08: {
        size_t n = 24 + ((fc & 0x0300) == 0x0300 ? 6 : 0) + ((fc & 0x0080) ? 2 : 0);
        return n <= len ? n : 0;
    }
    default:   return 0;
    }
}

bool mtu_rx_frame(uint8_t *seg, size_t len, const struct mtu_cal *c, struct mtu_replay *r, struct mtu_rx *out)
{
    if (len < DMA_HDR + RXWI + FCE_INFO || le32(seg + len - FCE_INFO) >> 30) return false;   /* not a packet */
    const uint8_t *wi = seg + DMA_HDR;
    uint32_t info = le32(wi), ctl = le32(wi + 4);
    if (info & (RXINFO_CRCERR | RXINFO_ICVERR | RXINFO_MICERR)) return false;
    uint8_t *f = seg + DMA_HDR + RXWI;
    size_t room = len - DMA_HDR - RXWI - FCE_INFO, n = (ctl >> 16) & 0xfff;
    size_t pad = (info & RXINFO_L2PAD) ? 2 : 0;
    if (n < 10 || n + pad > room) return false;
    size_t hdr = header_len(f, n);
    if (!hdr) return false;
    if (pad) {
        memmove(f + pad, f, hdr);
        f += pad;
    }
    if (le16(f) & FC_PROTECTED) {
        if (!(info & RXINFO_DECRYPT)) return false;         /* never pass on what the chip could not open */
        if (info & RXINFO_PN_LEN) {
            if (n < hdr + CCMP_HDR || !(f[hdr + 3] & 0x20)) return false;
            const uint8_t *iv = f + hdr;
            uint64_t pn = (uint64_t)iv[0] | (uint64_t)iv[1] << 8 | (uint64_t)iv[4] << 16 | (uint64_t)iv[5] << 24 |
                          (uint64_t)iv[6] << 32 | (uint64_t)iv[7] << 40;
            uint64_t *last = (f[4] & 1) ? &r->group[iv[3] >> 6] : &r->pairwise;
            if (pn <= *last) return false;
            *last = pn;
            memmove(f + CCMP_HDR, f, hdr);
            f += CCMP_HDR;
            n -= CCMP_HDR;
        }
    }
    *out = (struct mtu_rx){ .frame = f, .len = n, .rssi = mtu_rssi(c, wi[18], wi[17], (uint16_t)le16(wi + 10)) };
    return true;
}
