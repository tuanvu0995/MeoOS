/* MediaTek (Ralink) MT7601U USB Wi-Fi adapters (148f:7601): a Wi-Fi driver of the kind that sends and receives
 * 802.11 frames (WIFI_HOSTMAC, include/wifi_drv.h); joining a network and WPA2 are the Wi-Fi core's
 * (lib/wifi/), and the Wi-Fi service (kernel/wifi.c) owns the adapter. The chip's MCU runs the firmware
 * mt7601u.bin that this driver carries (usb_mt7601u_fw.c). Registers are reached through vendor requests on
 * endpoint 0, MCU commands and frames go out on bulk endpoints, received frames come in on the first bulk IN.
 * CCMP is done by the chip with the keys the core installs; packet numbers are checked here.
 * usb_mt7601u_phy.c brings the radio up, usb_mt7601u_frame.c shapes the bytes. See docs/drivers/wifi.md. */
#include "kernel.h"
#include "c3os.h"
#include "driver.h"
#include "usb.h"
#include "wifi_service.h"
#include "usb_mt7601u_dev.h"
#include <string.h>

#define VENDOR_OUT      0x40
#define VENDOR_IN       0xC0
#define TRIES           10
#define CTRL_TIMEOUT_MS 300
#define ANSWER_MAX      1024
#define FAILURES_MAX    5

struct mtu mtu;

static struct {
    uint8_t *rx, *tx;                   /* the receive transfer; a frame or firmware piece being sent */
    bool     listening, failed;
    uint8_t  failures;
    bool     pairwise;                  /* a pairwise key is installed: unicast data is encrypted */
    struct mtu_replay replay;
} st;

static struct wifi_driver driver;

/* ---- registers ---- */
static int vendor(uint8_t type, uint8_t req, uint16_t value, uint16_t index, uint8_t *buf, uint16_t len)
{
    int r = USB_ERR;
    for (int i = 0; i < TRIES; i++) {
        usb_lock();
        r = mtu.usb && !mtu.usb->gone ? usb_control(mtu.usb, type, req, value, index, buf, len) : USB_GONE;
        usb_unlock();
        if (r >= 0 || r == USB_GONE) break;
        task_sleep(5);
    }
    return r;
}

int mtu_rr(uint32_t reg, uint32_t *val)
{
    if (vendor(VENDOR_IN, MT_VEND_MULTI_READ, 0, (uint16_t)reg, mtu.reg, 4) != 4) return -1;
    *val = (uint32_t)mtu.reg[0] | mtu.reg[1] << 8 | mtu.reg[2] << 16 | (uint32_t)mtu.reg[3] << 24;
    return 0;
}

static int write_halves(uint8_t req, uint32_t reg, uint32_t val)
{
    return vendor(VENDOR_OUT, req, (uint16_t)val, (uint16_t)reg, NULL, 0) < 0 ||
           vendor(VENDOR_OUT, req, (uint16_t)(val >> 16), (uint16_t)(reg + 2), NULL, 0) < 0 ? -1 : 0;
}

int mtu_wr(uint32_t reg, uint32_t val) { return write_halves(MT_VEND_WRITE, reg, val); }
int mtu_wr_fce(uint32_t reg, uint32_t val) { return write_halves(MT_VEND_WRITE_FCE, reg, val); }

int mtu_rmw(uint32_t reg, uint32_t mask, uint32_t val)
{
    uint32_t v;
    return mtu_rr(reg, &v) ? -1 : mtu_wr(reg, (v & ~mask) | val);
}

int mtu_poll(uint32_t reg, uint32_t mask, uint32_t want, unsigned ms)
{
    uint32_t end = millis() + ms;
    for (;;) {
        uint32_t v;
        if (mtu_rr(reg, &v)) return -1;
        if ((v & mask) == want) return 0;
        if ((int32_t)(millis() - end) > 0) return -1;
        task_sleep(1);
    }
}

/* ---- MCU commands ---- */
static int bulk_out(uint8_t ep, uint8_t *buf, size_t len)
{
    usb_lock();
    int r = mtu.usb && !mtu.usb->gone ? usb_bulk(mtu.usb, ep, buf, (uint32_t)len, 500) : USB_GONE;
    if (r == USB_STALL) usb_clear_halt(mtu.usb, ep);
    usb_unlock();
    return r == (int)len ? 0 : -1;
}

int mtu_command(uint8_t cmd, const uint8_t *payload, size_t len, bool answer)
{
    if (len > MT_CMD_MAX) return -1;
    uint8_t seq = 0;
    if (answer) seq = mtu.seq = (uint8_t)(mtu.seq % 15 + 1);
    if (bulk_out(mtu.out_cmd, mtu.cmd, mtu_tx_command(mtu.cmd, cmd, seq, payload, len))) return -1;
    for (int i = 0; answer && i < 5; i++) {
        usb_lock();
        int n = mtu.usb && !mtu.usb->gone ? usb_bulk(mtu.usb, mtu.in_cmd, mtu.answer, ANSWER_MAX, 300) : USB_GONE;
        usb_unlock();
        if (n == USB_GONE) return -1;
        if (n > 0 && mtu_command_done(mtu.answer, (size_t)n, seq)) return 0;
    }
    return answer ? -1 : 0;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

int mtu_burst(uint32_t reg, const uint32_t *val, unsigned n)
{
    uint8_t p[MT_CMD_MAX];
    const unsigned per = MT_CMD_MAX / 4 - 1;
    for (unsigned i = 0; i < n; i += per) {
        unsigned k = n - i < per ? n - i : per;
        put32(p, MT_MEM_WLAN + reg + 4 * i);
        for (unsigned j = 0; j < k; j++) put32(p + 4 + 4 * j, val[i + j]);
        if (mtu_command(MT_CMD_BURST_WRITE, p, 4 + 4 * k, i + k == n)) return -1;
    }
    return 0;
}

int mtu_pairs(uint32_t space, const struct mtu_pair *pairs, unsigned n)
{
    uint8_t p[MT_CMD_MAX];
    const unsigned per = MT_CMD_MAX / 8;
    for (unsigned i = 0; i < n; i += per) {
        unsigned k = n - i < per ? n - i : per;
        for (unsigned j = 0; j < k; j++) {
            put32(p + 8 * j, space + pairs[i + j].reg);
            put32(p + 8 * j + 4, pairs[i + j].val);
        }
        if (mtu_command(MT_CMD_RANDOM_WRITE, p, 8 * k, i + k == n)) return -1;
    }
    return 0;
}

int mtu_calibrate(uint8_t what, uint32_t param)
{
    uint8_t p[8];
    put32(p, what);
    put32(p + 4, param);
    return mtu_command(MT_CMD_CALIBRATE, p, 8, true);
}

/* ---- firmware ---- */
static int upload(const uint8_t *data, uint32_t len, uint32_t addr)
{
    for (uint32_t done = 0; done < len; ) {
        uint32_t n = len - done < MT_FW_CHUNK ? len - done : MT_FW_CHUNK;
        uint32_t idx;
        if (mtu_wr_fce(MT_FCE_DMA_ADDR, addr + done) || mtu_wr_fce(MT_FCE_DMA_LEN, ((n + 3) & ~3u) << 16) ||
            bulk_out(mtu.out_cmd, st.tx, mtu_tx_firmware(st.tx, data + done, n)) ||
            mtu_rr(MT_FCE_CPU_DESC_IDX, &idx) || mtu_wr(MT_FCE_CPU_DESC_IDX, idx + 1) ||
            mtu_poll(MT_MCU_COM_REG1, 1u << 31, 1u << 31, 500))
            return -1;
        done += n;
    }
    return 0;
}

int mtu_load_firmware(void)
{
    uint32_t v;
    mtu_wr(MT_USB_DMA_CFG, MT_USB_RX_BULK_EN | MT_USB_TX_BULK_EN);
    size_t size = (size_t)(mtu_firmware_end - mtu_firmware);
    struct mtu_fw fw;
    if (!mtu_fw_parse(mtu_firmware, size, &fw)) {
        kprintf("[mt7601u] no usable firmware\n");
        return -1;
    }
    static const struct mtu_pair prepare[] = {
        { 0x0a44, 0 }, { 0x0230, 0x84210 }, { 0x0400, 0x80c00 }, { MT_FCE_PSE_CTRL, 1 },
    };
    mtu_wr(0x094c, 0);
    mtu_wr(MT_FCE_PSE_CTRL, 0);
    vendor(VENDOR_OUT, MT_VEND_DEV_MODE, 1, 0, NULL, 0);           /* reset the MCU */
    task_sleep(5);
    for (unsigned i = 0; i < sizeof(prepare) / sizeof(prepare[0]); i++) mtu_wr(prepare[i].reg, prepare[i].val);
    if (mtu_rmw(MT_PBF_CFG, 0, 0xf)) return -1;
    mtu_wr(MT_FCE_PSE_CTRL, 1);
    mtu_wr(MT_USB_DMA_CFG, MT_USB_RX_BULK_EN | MT_USB_TX_BULK_EN);
    mtu_wr(MT_USB_DMA_CFG, MT_USB_RX_BULK_EN | MT_USB_TX_BULK_EN | MT_USB_TX_CLR);
    mtu_wr(MT_USB_DMA_CFG, MT_USB_RX_BULK_EN | MT_USB_TX_BULK_EN);
    mtu_wr(0x09a0, 0x400230);                           /* the FCE's descriptors for the upload */
    mtu_wr(0x09a4, 1);
    mtu_wr(0x09c4, 0x44);
    mtu_wr(0x0a6c, 3);
    if (upload(fw.ilm, fw.ilm_len, MT_FW_IVB) || upload(fw.dlm, fw.dlm_len, MT_FW_DLM_ADDR)) return -1;
    memcpy(mtu.answer, fw.ivb, MT_FW_IVB);              /* start: the vector block, through endpoint 0 */
    if (vendor(VENDOR_OUT, MT_VEND_DEV_MODE, 0x12, 0, mtu.answer, MT_FW_IVB) < 0) return -1;
    for (int i = 0; i < 100; i++) {
        if (!mtu_rr(MT_MCU_COM_REG0, &v) && v == 1) {
            kprintf("[mt7601u] firmware %x.%x.%02x build %x running\n", fw.version >> 12, (fw.version >> 8) & 15,
                    fw.version & 0xff, fw.build);
            return 0;
        }
        task_sleep(10);
    }
    return -1;
}

/* ---- receiving: USB lock held, possibly inside another transfer ---- */
static void received(struct usb_dev *d, void *arg, int status, uint32_t bytes);

static void listen(void)
{
    if (usb_intr_start(mtu.usb, mtu.in_data, st.rx, MT_RX_BUF, received, NULL) != USB_OK) st.failed = true;
}

static void received(struct usb_dev *d, void *arg, int status, uint32_t bytes)
{
    (void)d;
    (void)arg;
    if (status != USB_OK) {                             /* restarted by service() */
        st.failed = true;
        return;
    }
    st.failures = 0;
    uint8_t *p = st.rx;
    size_t left = bytes, n;
    while ((n = mtu_rx_segment(p, left))) {
        struct mtu_rx f;
        if (mtu_rx_frame(p, n, &mtu.cal, &st.replay, &f)) wifi_service_rx(&driver, f.frame, f.len, f.rssi);
        p += n;
        left -= n;
    }
    listen();
}

/* ---- for the Wi-Fi core: the Wi-Fi task, or a task sending under the service's lock ---- */
static int op_start(struct wifi_driver *d)
{
    mtu.channel = 0;
    st.pairwise = false;
    if (mtu_hw_start()) return -1;
    memcpy(d->mac, mtu.cal.mac, 6);
    usb_lock();
    bool ok = mtu.usb && !mtu.usb->gone;
    if (ok) {
        st.listening = true;
        st.failed = false;
        listen();
    }
    usb_unlock();
    return ok ? 0 : -1;
}

static int op_set_channel(struct wifi_driver *d, uint16_t freq)
{
    (void)d;
    unsigned ch = freq == 2484 ? 14 : (freq - 2407u) / 5;
    return freq < 2412 || freq > 2484 ? -1 : mtu_set_channel(ch);
}

static int write_addr(uint32_t reg, const uint8_t *a)
{
    return mtu_wr(reg, (uint32_t)a[0] | a[1] << 8 | a[2] << 16 | (uint32_t)a[3] << 24) || mtu_wr(reg + 4, a[4] | a[5] << 8) ? -1 : 0;
}

static int op_set_bssid(struct wifi_driver *d, const uint8_t bssid[6])
{
    (void)d;
    memset(&st.replay, 0, sizeof(st.replay));
    if (write_addr(MT_MAC_BSSID_DW0, bssid) || mtu_wr(MT_WCID_ATTR(MT_WCID_AP), 0)) return -1;
    return write_addr(MT_WCID_ADDR(MT_WCID_AP), bssid) || mtu_rmw(MT_WCID_DROP, 1u << MT_WCID_AP, 0) ? -1 : 0;
}

static int op_disconnect(struct wifi_driver *d)
{
    (void)d;
    static const uint8_t none[6], any[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    static const uint32_t zero[8];
    st.pairwise = false;
    int r = mtu_wr(MT_WCID_ATTR(MT_WCID_AP), 0) | mtu_burst(MT_WCID_KEY(MT_WCID_AP), zero, 8) |
            mtu_wr(MT_SKEY_MODE, 0) | mtu_burst(MT_SKEY(0), zero, 8) | mtu_burst(MT_SKEY(1), zero, 8) |
            mtu_burst(MT_SKEY(2), zero, 8) | mtu_burst(MT_SKEY(3), zero, 8) |
            write_addr(MT_WCID_ADDR(MT_WCID_AP), any) | write_addr(MT_MAC_BSSID_DW0, none);
    return r ? -1 : 0;
}

static int op_set_key(struct wifi_driver *d, const struct wifi_key *k)
{
    (void)d;
    uint32_t key[8] = { 0 };
    for (int i = 0; i < 4; i++)
        key[i] = (uint32_t)k->key[4 * i] | k->key[4 * i + 1] << 8 | k->key[4 * i + 2] << 16 | (uint32_t)k->key[4 * i + 3] << 24;
    int r;
    if (!k->group) {
        /* the packet number of what we send starts at 1; the chip counts on from there */
        const uint32_t iv[2] = { 1u | (uint32_t)(0x20 | (k->index & 3) << 6) << 24, 0 };
        r = mtu_burst(MT_WCID_KEY(MT_WCID_AP), key, 8) || mtu_burst(MT_WCID_IV(MT_WCID_AP), iv, 2) ||
            mtu_wr(MT_WCID_ATTR(MT_WCID_AP), MT_CIPHER_CCMP << 1 | 1);
        st.pairwise = !r;
        st.replay.pairwise = 0;
    } else {
        unsigned i = k->index & 3;
        r = mtu_burst(MT_SKEY(i), key, 8) || mtu_rmw(MT_SKEY_MODE, 0xfu << (4 * i), MT_CIPHER_CCMP << (4 * i));
        uint64_t rsc = 0;
        for (int b = 5; b >= 0; b--) rsc = rsc << 8 | k->rsc[b];
        st.replay.group[i] = rsc;
    }
    memset(key, 0, sizeof(key));
    return r ? -1 : 0;
}

static int send(const uint8_t *frame, size_t len, uint8_t wcid, bool key, uint16_t rate)
{
    if (len < 24 || len > 2346) return -1;
    usb_lock();
    int r = -1;
    if (mtu.usb && !mtu.usb->gone) {
        size_t n = mtu_tx_frame(st.tx, frame, len, wcid, key, rate);
        r = usb_bulk(mtu.usb, mtu.out_data, st.tx, (uint32_t)n, 500);
        if (r == USB_STALL) usb_clear_halt(mtu.usb, mtu.out_data);
        r = r == (int)n ? 0 : -1;
    }
    usb_unlock();
    return r;
}

/* management frames at 1 Mbit/s and without a key; data at 54 Mbit/s, which the hardware lowers on retries */
static int op_tx_mgmt(struct wifi_driver *d, const uint8_t *f, size_t len) { (void)d; return send(f, len, MT_WCID_NONE, false, MT_RATE_CCK_1M); }

static int op_tx(struct wifi_driver *d, const uint8_t *f, size_t len)
{
    (void)d;
    bool key = st.pairwise && (f[1] & 0x40);
    return send(f, len, MT_WCID_AP, key, MT_RATE_OFDM(7));
}

static const struct wifi_ops ops = {
    .start = op_start, .disconnect = op_disconnect, .set_key = op_set_key, .tx = op_tx,
    .set_channel = op_set_channel, .set_bssid = op_set_bssid, .tx_mgmt = op_tx_mgmt,
};

/* ---- the USB side: the usb task, lock held ---- */
static const struct driver_device devices[] = { DEVICE_USB_PRODUCT(0x148f, 0x7601) };

static bool usb_mt7601u_match(const struct usb_iface *i)
{
    return i->class == 0xff && i->vendor == devices[0].vendor && i->product == devices[0].device;
}

/* The buffers are kept for the next adapter: the Wi-Fi task may be filling one when this one is unplugged */
static bool buffers(void)
{
    if (!mtu.reg) mtu.reg = usb_buf_alloc(4);
    if (!mtu.cmd) mtu.cmd = usb_buf_alloc(MT_TXINFO + MT_CMD_MAX + MT_TX_TAIL);
    if (!mtu.answer) mtu.answer = usb_buf_alloc(ANSWER_MAX);
    if (!st.rx) st.rx = usb_buf_alloc(MT_RX_BUF);
    if (!st.tx) st.tx = usb_buf_alloc(MT_TXINFO + MT_FW_CHUNK + MT_TX_TAIL);
    return mtu.reg && mtu.cmd && mtu.answer && st.rx && st.tx;
}

static void *usb_mt7601u_attach(struct usb_dev *d, const struct usb_iface *i)
{
    uint8_t in[2] = { 0 }, out[6] = { 0 };
    unsigned nin = 0, nout = 0;
    if (mtu.usb) return NULL;
    for (unsigned k = 0; k < i->nep; k++) {
        const struct usb_ep_info *e = &i->ep[k];
        if (e->type != USB_EP_BULK) continue;
        if ((e->addr & 0x80) && nin < 2) in[nin++] = e->addr;
        else if (!(e->addr & 0x80) && nout < 6) out[nout++] = e->addr;
    }
    /* IN: frames, answers to commands. OUT: commands, then one per access category (best effort is the second). */
    if (nin < 2 || nout < 3 || !buffers()) return NULL;
    mtu.in_data = in[0];
    mtu.in_cmd = in[1];
    mtu.out_cmd = out[0];
    mtu.out_data = out[2];
    st.listening = st.failed = st.pairwise = false;
    st.failures = 0;
    driver = (struct wifi_driver){ .ops = &ops, .name = "mt7601u", .kind = WIFI_HOSTMAC };
    mtu.usb = d;
    if (!wifi_service_add(&driver)) {
        mtu.usb = NULL;
        return NULL;
    }
    return &mtu;
}

static void usb_mt7601u_detach(void *priv)
{
    (void)priv;
    wifi_service_remove(&driver);
    mtu.usb = NULL;
    st.listening = false;
}

/* usb task: a receive that failed is cleared and started again, a few times */
static void usb_mt7601u_service(void)
{
    if (!mtu.usb || mtu.usb->gone || !st.listening || !st.failed || st.failures > FAILURES_MAX) return;
    st.failed = false;
    if (++st.failures > FAILURES_MAX) {
        kprintf("[usb] port %s: Wi-Fi adapter stopped answering\n", mtu.usb->path);
        st.failed = true;
        return;
    }
    usb_clear_halt(mtu.usb, mtu.in_data);
    listen();
}

/* Frames arrive at any time once the radio is on: a controller without an interrupt is polled */
static bool usb_mt7601u_listening(uint32_t *last) { (void)last; return mtu.usb && st.listening; }

static const struct usb_class class = { "usb_mt7601u", usb_mt7601u_match, usb_mt7601u_attach, usb_mt7601u_detach,
                                        usb_mt7601u_service, usb_mt7601u_listening };

static bool usb_mt7601u_start(void) { return usb_class_add(&class); }
DRIVER(usb_mt7601u, DRIVER_USB, 20, usb_mt7601u_start, devices);
