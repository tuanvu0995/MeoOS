/* The pure parts of the MT7601U driver (drivers/usb/usb_mt7601u_frame.c): the firmware file, the eFuse calibration,
 * the transfers to the chip and the frames that come back. */
#include "test.h"
#include "usb_mt7601u.h"
#include <string.h>

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void firmware(const char *path)
{
    SECTION("firmware file");
    uint8_t f[MT_FW_HEADER + 128 + 32] = { 0 };
    put32(f, 128);
    put32(f + 4, 32);
    f[8] = 0x34; f[9] = 0x12;           /* build */
    f[10] = 0x0c; f[11] = 0x01;         /* version */
    struct mtu_fw fw;
    CHECK(mtu_fw_parse(f, sizeof(f), &fw));
    CHECK(fw.ivb == f + MT_FW_HEADER && fw.ilm == f + MT_FW_HEADER + MT_FW_IVB && fw.ilm_len == 128 - MT_FW_IVB);
    CHECK(fw.dlm == f + MT_FW_HEADER + 128 && fw.dlm_len == 32);
    CHECK(fw.build == 0x1234 && fw.version == 0x010c);
    CHECK(!mtu_fw_parse(f, sizeof(f) - 4, &fw));       /* cut short */
    CHECK(!mtu_fw_parse(f, 16, &fw));
    put32(f, 64);                                       /* nothing after the vector block */
    CHECK(!mtu_fw_parse(f, MT_FW_HEADER + 64 + 32, &fw));
    put32(f, 126);
    CHECK(!mtu_fw_parse(f, MT_FW_HEADER + 126 + 32, &fw));
    put32(f, 0xfffffff0);                               /* would wrap */
    CHECK(!mtu_fw_parse(f, sizeof(f), &fw));

    /* the file shipped in the image */
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL);
    if (!fp) return;
    static uint8_t real[64 * 1024];
    size_t n = fread(real, 1, sizeof(real), fp);
    fclose(fp);
    CHECK(mtu_fw_parse(real, n, &fw));
    CHECK(fw.ilm_len + MT_FW_IVB + fw.dlm_len + MT_FW_HEADER == n);
}

static void calibration(void)
{
    SECTION("eFuse calibration");
    uint8_t ee[MT_EEPROM_SIZE];
    memset(ee, 0xff, sizeof(ee));       /* an empty eFuse */
    const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    memcpy(ee + 0x04, mac, 6);
    struct mtu_cal c;
    mtu_cal_parse(ee, 0x2d, &c);
    CHECK(!memcmp(c.mac, mac, 6));
    CHECK(c.freq_offset == 0);
    CHECK(c.rssi_offset == 0);
    for (int i = 0; i < 14; i++) CHECK(c.chan_power[i] == 6);
    CHECK(c.cck_power[0] == 0 && c.ofdm_power[1] == 0);
    CHECK(c.power_by_rate[0] == 0xffffffffu);

    ee[0x3a] = 0x20;                    /* frequency offset with a compensation of -3 */
    ee[0xdb] = 0x83;
    ee[0x46] = 0x05;
    ee[0x44] = 0x02;
    for (int i = 0; i < 14; i++) ee[0x52 + i] = (uint8_t)(i < 13 ? 0x10 + i : 0x40);    /* channel 14 above the limit */
    ee[0xde] = 0x3e;                    /* CCK -2 */
    ee[0xdf] = 0x03;
    ee[0xe0] = 0x04;
    ee[0xe1] = 0x05;
    mtu_cal_parse(ee, 0x2d, &c);
    CHECK(c.freq_offset == 0x1d);
    CHECK(c.rssi_offset == 5 && c.lna_gain == 2);
    CHECK(c.chan_power[0] == 0x10 && c.chan_power[12] == 0x1c && c.chan_power[13] == 6);
    CHECK(c.cck_power[0] == -2 && c.cck_power[1] == 3 && c.ofdm_power[0] == 4 && c.ofdm_power[1] == 5);
    CHECK(mtu_power_cfg0(&c, 6) == (0x05u << 24 | 0x04u << 16 | 0x03u << 8 | 0x3eu));
    CHECK(mtu_power_cfg0(&c, 14) == (0x05u << 24 | 0x04u << 16 | 0x01u << 8 | 0x3cu));

    ee[0x46] = 0x40;                    /* out of range: not used */
    mtu_cal_parse(ee, 0x2d, &c);
    CHECK(c.rssi_offset == 0);

    ee[0x36] = 0x00; ee[0x37] = 0x20;   /* power by measurement: one target */
    ee[0xd0] = 0x18;
    mtu_cal_parse(ee, 0x2d, &c);
    CHECK(c.chan_power[0] == 0x18 && c.chan_power[13] == 0x18);

    SECTION("signal");
    struct mtu_cal z = { 0 };
    int8_t strong = mtu_rssi(&z, 0x80 | 10, 0, 0), weak = mtu_rssi(&z, 0x80 | 40, 0, 0);
    CHECK(strong < 0 && weak < strong);
    CHECK(mtu_rssi(&z, 0, 0, 0) <= 0);
    CHECK(mtu_rssi(&z, 0xff, 0, 0) >= -127);
    z.rssi_offset = 3;
    CHECK(mtu_rssi(&z, 0x80 | 10, 0, 0) == strong - 3);
}

static void sending(void)
{
    SECTION("frames to send");
    uint8_t frame[30], out[MT_TX_MAX];
    for (int i = 0; i < 30; i++) frame[i] = (uint8_t)(i + 1);
    frame[4] = 0xff;                    /* to everyone */
    size_t n = mtu_tx_frame(out, frame, 30, 0xff, false, MT_RATE_CCK_1M);
    CHECK(n == MT_TXINFO + 52 + MT_TX_TAIL);
    uint32_t info = le32(out);
    CHECK((info & 0xffff) == 52);       /* TXWI and frame, padded to 4 */
    CHECK(info & (1u << 19));           /* an 802.11 frame */
    CHECK(info & (1u << 24));           /* no key */
    CHECK(((info >> 25) & 3) == 2);
    const uint8_t *w = out + MT_TXINFO;
    CHECK(w[2] == 0 && w[3] == 0);      /* CCK 1M */
    CHECK(w[4] == 0);                   /* no acknowledgement for a group address */
    CHECK(w[5] == 0xff);
    CHECK((w[6] | w[7] << 8) == 30);
    CHECK(!memcmp(w + MT_TXWI, frame, 30));
    CHECK(w[MT_TXWI + 30] == 0 && w[MT_TXWI + 31] == 0 && le32(out + n - 4) == 0);

    frame[4] = 0x02;                    /* to one station, encrypted */
    n = mtu_tx_frame(out, frame, 28, 1, true, MT_RATE_OFDM(7));
    CHECK(n == MT_TXINFO + 48 + MT_TX_TAIL);
    CHECK(!(le32(out) & (1u << 24)));
    CHECK(out[MT_TXINFO + 2] == 7 && out[MT_TXINFO + 3] == 0x40);
    CHECK(out[MT_TXINFO + 4] == 1 && out[MT_TXINFO + 5] == 1);

    SECTION("commands");
    const uint8_t pay[6] = { 1, 2, 3, 4, 5, 6 };
    n = mtu_tx_command(out, 0x30, 5, pay, sizeof(pay));
    CHECK(n == MT_TXINFO + 8 + MT_TX_TAIL);
    info = le32(out);
    CHECK((info & 0xffff) == 8);
    CHECK(((info >> 27) & 7) == 2);     /* to the MCU */
    CHECK((info >> 30) == 1);
    CHECK(((info >> 20) & 0x7f) == 0x30 && ((info >> 16) & 0xf) == 5);
    CHECK(!memcmp(out + MT_TXINFO, pay, 6) && out[MT_TXINFO + 6] == 0 && out[MT_TXINFO + 7] == 0);
    n = mtu_tx_firmware(out, pay, 4);
    CHECK(n == MT_TXINFO + 4 + MT_TX_TAIL && (le32(out) >> 30) == 0 && ((le32(out) >> 27) & 7) == 2);

    uint8_t ans[4];
    put32(ans, 5u << 16);
    CHECK(mtu_command_done(ans, 4, 5));
    CHECK(!mtu_command_done(ans, 4, 6));
    put32(ans, 5u << 16 | 1u << 20);    /* another kind of answer */
    CHECK(!mtu_command_done(ans, 4, 5));
    CHECK(!mtu_command_done(ans, 3, 5));
}

/* one received segment: DMA header, RXWI, the frame (pad bytes first if l2pad), padding, FCE info */
static size_t segment(uint8_t *out, uint32_t rxinfo, const uint8_t *frame, size_t len, bool l2pad)
{
    size_t pad = l2pad ? 2 : 0, body = (28 + pad + len + 3) & ~(size_t)3;
    memset(out, 0, 4 + body + 4);
    put32(out, (uint32_t)body);
    uint8_t *wi = out + 4;
    put32(wi, rxinfo | (l2pad ? 1u << 14 : 0));
    put32(wi + 4, (uint32_t)len << 16);
    wi[17] = 0;
    wi[18] = 0x80 | 20;
    size_t hdr = 24 + ((frame[0] & 0x0c) == 0x08 && (frame[0] & 0x80) ? 2 : 0);
    memcpy(wi + 28, frame, hdr);
    memcpy(wi + 28 + hdr + pad, frame + hdr, len - hdr);
    return 4 + body + 4;
}

static void receiving(void)
{
    SECTION("received frames");
    static uint8_t buf[4096];
    uint8_t beacon[40];
    memset(beacon, 0, sizeof(beacon));
    beacon[0] = 0x80;
    for (int i = 24; i < 40; i++) beacon[i] = (uint8_t)i;
    struct mtu_cal c = { 0 };
    struct mtu_replay r = { 0 };
    struct mtu_rx rx;

    size_t a = segment(buf, 0, beacon, 40, false);
    uint8_t qos[34];                    /* a QoS data frame, its body after two pad bytes */
    memset(qos, 0, sizeof(qos));
    qos[0] = 0x88;
    qos[1] = 0x02;
    for (int i = 26; i < 34; i++) qos[i] = (uint8_t)(0xa0 + i);
    size_t b = segment(buf + a, 0, qos, 34, true);

    CHECK(mtu_rx_segment(buf, a + b) == a);
    CHECK(mtu_rx_segment(buf + a, b) == b);
    CHECK(mtu_rx_segment(buf + a + b, 0) == 0);
    CHECK(mtu_rx_segment(buf, a - 1) == 0);
    CHECK(mtu_rx_frame(buf, a, &c, &r, &rx));
    CHECK(rx.len == 40 && !memcmp(rx.frame, beacon, 40) && rx.rssi < 0);
    CHECK(mtu_rx_frame(buf + a, b, &c, &r, &rx));
    CHECK(rx.len == 34 && !memcmp(rx.frame, qos, 34));

    SECTION("damaged frames");
    a = segment(buf, 1u << 8, beacon, 40, false);       /* CRC error */
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));
    a = segment(buf, 0, beacon, 40, false);
    put32(buf + a - 4, 1u << 30);                       /* not a packet */
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));
    uint8_t ctl[24] = { 0xd4 };                         /* control frames are not passed on */
    a = segment(buf, 0, ctl, 24, false);
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));
    a = segment(buf, 0, beacon, 40, false);
    put32(buf + 8, 400u << 16);                         /* longer than the segment */
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));

    SECTION("decrypted frames and replays");
    uint8_t data[24 + 8 + 12];                          /* data with its CCMP header left in */
    memset(data, 0, sizeof(data));
    data[0] = 0x08;
    data[1] = 0x42;                                     /* from the AP, protected */
    data[4] = 0x02;
    uint8_t *iv = data + 24;
    iv[0] = 5; iv[3] = 0x20;                            /* PN 5, extended IV, key 0 */
    for (int i = 32; i < 44; i++) data[i] = (uint8_t)i;
    const uint32_t decrypted = 1u << 16, pn_kept = 7u << 19;
    a = segment(buf, decrypted | pn_kept, data, sizeof(data), false);
    CHECK(mtu_rx_frame(buf, a, &c, &r, &rx));
    CHECK(rx.len == sizeof(data) - 8 && !memcmp(rx.frame, data, 24) && !memcmp(rx.frame + 24, data + 32, 12));
    CHECK(r.pairwise == 5);
    a = segment(buf, decrypted | pn_kept, data, sizeof(data), false);
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));         /* the same PN again */
    iv[1] = 1;                                          /* PN 261 */
    a = segment(buf, decrypted | pn_kept, data, sizeof(data), false);
    CHECK(mtu_rx_frame(buf, a, &c, &r, &rx) && r.pairwise == 261);

    data[4] = 0x01;                                     /* to a group, key 1: its own counter */
    iv[0] = 2; iv[1] = 0; iv[3] = 0x60;
    a = segment(buf, decrypted | pn_kept, data, sizeof(data), false);
    CHECK(mtu_rx_frame(buf, a, &c, &r, &rx) && r.group[1] == 2 && r.pairwise == 261);

    a = segment(buf, 0, data, sizeof(data), false);    /* protected, not decrypted */
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));
    iv[3] = 0x40;                                       /* no extended IV: not CCMP */
    a = segment(buf, decrypted | pn_kept, data, sizeof(data), false);
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));
    a = segment(buf, decrypted | (1u << 9), data, sizeof(data), false);  /* ICV error */
    CHECK(!mtu_rx_frame(buf, a, &c, &r, &rx));
}

int main(int argc, char **argv)
{
    firmware(argc > 1 ? argv[1] : "../../third_party/firmware/mt7601u.bin");
    calibration();
    sending();
    receiving();
    return test_end("mt7601u_test");
}
