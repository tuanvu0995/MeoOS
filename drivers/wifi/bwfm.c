/* Broadcom BCM43602 PCIe Wi-Fi (PCI 14E4:43BA), a full-MAC chip (WIFI_FULLMAC, include/wifi_drv.h): this file
 * uploads the firmware, sets up the rings in host memory and hands the adapter to the Wi-Fi service
 * (include/wifi_service.h). The firmware scans, joins and encrypts; the Wi-Fi core does the WPA2 handshake over
 * the Ethernet frames that pass here. The byte layouts are in bwfm_chip.c and bwfm_msg.c (bwfm.h).
 * Written from OpenBSD's bwfm(4) (ISC licence, NOTICE.md). See docs/drivers/wifi.md.
 *
 * Tasks: the Wi-Fi service's task calls the operations (one at a time, under the service's lock); it is the only
 * one that sends commands and waits for their answers. The network stack's task calls tx. The driver's own task
 * "bwfm" reads the completion rings: it answers commands, passes received frames and events on, and posts the
 * receive buffers again. bw.lock covers the submission rings, the send buffers and the link state. */
#include "kernel.h"
#include "c3os.h"
#include "driver.h"
#include "hal.h"
#include "iommu.h"
#include "monocypher.h"
#include "pci.h"
#include "vfs.h"
#include "wifi_service.h"
#include "bwfm.h"
#include "firmware.h"
#include <string.h>

#define FW_NAME         "brcm/brcmfmac43602-pcie.bin"   /* below FIRMWARE_DIR */
#define NVRAM_NAME      "brcm/brcmfmac43602-pcie.txt"
#define FW_MAX          (1024 * 1024)
#define NVRAM_MAX       (16 * 1024)
#define BUF_SIZE        2048            /* a receive, event or send buffer */
#define RX_DATA_N       63              /* receive buffers: pktid 0..62 */
#define EVENT_N         8               /* event buffers: pktid 63..70 */
#define RX_N            (RX_DATA_N + EVENT_N)
#define RESP_PKTID      RX_N            /* the buffer for the answers to commands (BWFM_IOCTL_MAX) */
#define TX_N            63
#define FLOW_N          64
#define IOCTL_IN_MAX    1518            /* what the firmware takes as a command */
#define IOCTL_WAIT_MS   2000
#define BOOT_WAIT_MS    2000
#define POLL_MS         100
#define POLL_BUSY_MS    10              /* scanning or joining with no interrupt */
#define OWED_MAX        8
#define EAPOL_WAIT_MS   500             /* for a handshake frame to leave before a key goes in */

static const uint16_t ring_items[BWFM_RING_COMMON] = { 32, 64, 32, 64, 64 };
static const uint16_t ring_size[BWFM_RING_COMMON] = {
    BWFM_ITEM_CTRL_SUBMIT, BWFM_ITEM_RXPOST, BWFM_ITEM_CTRL_COMPLETE, BWFM_ITEM_TX_COMPLETE, BWFM_ITEM_RX_COMPLETE
};

enum flow_state { FLOW_NONE, FLOW_MAKING, FLOW_UP, FLOW_DELETING };

static struct {
    const struct pci_dev *pci;
    volatile uint8_t *regs, *tcm;
    uint64_t tcm_size;
    uint32_t window;
    uint8_t *fw, *nvram;
    size_t fw_len, nvram_len;
    struct bwfm_chip chip;
    uint32_t shared, flags, version, idx_size;
    uint8_t *idx;                       /* the ring indexes in host memory; NULL: they are in the chip's RAM */
    uint16_t rx_dataoffset;
    struct bwfm_ring ring[BWFM_RING_COMMON], flow;
    uint8_t *rxbuf, *txbuf, *req, *resp;
    uint64_t rxbuf_phys, txbuf_phys, req_phys, resp_phys;
    bool rx_posted[RX_N + 1], tx_busy[TX_N];
    bool tx_eapol[TX_N];                /* the busy buffer holds a handshake frame */
    uint16_t trans_id, waiting;
    int16_t status;
    uint16_t answer_len;
    sem_t wake, answered;
    struct rmutex lock;
    enum bwfm_link link;
    enum flow_state flow_state;
    bool scanning, irq, booted;
    uint8_t bssid[6];
    enum wifi_report owed[OWED_MAX];
    unsigned nowed;
    struct wifi_driver drv;
} bw = { .lock = RMUTEX_INIT, .window = ~0u };

/* ---- registers, the backplane window and the chip's RAM ---- */
static uint32_t reg(uint32_t off) { return *(volatile uint32_t *)(bw.regs + off); }
static void reg_w(uint32_t off, uint32_t v) { *(volatile uint32_t *)(bw.regs + off) = v; }
static uint32_t pcie(uint32_t off) { return reg(BWFM_BAR0_PCIE2 + off); }
static void pcie_w(uint32_t off, uint32_t v) { reg_w(BWFM_BAR0_PCIE2 + off, v); }
static uint32_t tcm(uint32_t at) { return *(volatile uint32_t *)(bw.tcm + at); }
static void tcm_w(uint32_t at, uint32_t v) { *(volatile uint32_t *)(bw.tcm + at) = v; }
static uint16_t tcm16(uint32_t at) { return *(volatile uint16_t *)(bw.tcm + at); }
static void tcm16_w(uint32_t at, uint16_t v) { *(volatile uint16_t *)(bw.tcm + at) = v; }

static void tcm_copy(uint32_t at, const uint8_t *p, size_t len)
{
    size_t i = 0;
    for (; i + 4 <= len; i += 4) tcm_w(at + (uint32_t)i, (uint32_t)p[i] | p[i + 1] << 8 | p[i + 2] << 16 | (uint32_t)p[i + 3] << 24);
    if (i < len) {
        uint8_t last[4] = { 0 };
        memcpy(last, p + i, len - i);
        tcm_w(at + (uint32_t)i, (uint32_t)last[0] | last[1] << 8 | last[2] << 16 | (uint32_t)last[3] << 24);
    }
}

static void window(uint32_t base)
{
    if (bw.window == base) return;
    pci_cfg_w32(bw.pci, BWFM_CFG_BAR0_WINDOW, base);
    if (pci_cfg_r32(bw.pci, BWFM_CFG_BAR0_WINDOW) != base) pci_cfg_w32(bw.pci, BWFM_CFG_BAR0_WINDOW, base);
    bw.window = base;
}

static uint32_t bp_read(void *arg, uint32_t addr)
{
    (void)arg;
    window(addr & ~(BWFM_BAR0_WINDOW_SIZE - 1));
    return reg(addr & (BWFM_BAR0_WINDOW_SIZE - 1));
}

static void bp_write(void *arg, uint32_t addr, uint32_t v)
{
    (void)arg;
    window(addr & ~(BWFM_BAR0_WINDOW_SIZE - 1));
    reg_w(addr & (BWFM_BAR0_WINDOW_SIZE - 1), v);
}

static void bp_delay(void *arg, unsigned us) { (void)arg; platform_delay_us(us); }

static const struct bwfm_bp bp = { bp_read, bp_write, bp_delay, NULL };

/* ---- the chip: reset, firmware upload, start ---- */
static const uint16_t pcie2_cfg[] = { 0x004, 0x04C, 0x058, 0x05C, 0x060, 0x064, 0x0BC, 0x0DC, 0x228, 0x248, 0x4E0, 0x4F4 };

/* The whole chip through its watchdog, with link power saving off meanwhile, as OpenBSD's bwfm_pci_buscore_reset() */
static void chip_reset(void)
{
    const struct bwfm_core *pcie2 = bwfm_chip_core(&bw.chip, BWFM_CORE_PCIE2);
    uint32_t link = pci_cfg_r32(bw.pci, BWFM_CFG_LINK_CTRL);
    pci_cfg_w32(bw.pci, BWFM_CFG_LINK_CTRL, link & ~3u);
    bp_write(NULL, BWFM_CHIP_BASE + BWFM_CC_WATCHDOG, 4);
    task_sleep(100);
    bw.window = ~0u;                    /* the window register may have been reset with the chip */
    pci_cfg_w32(bw.pci, BWFM_CFG_LINK_CTRL, link);
    window(pcie2->base);
    if (pcie2->rev <= 13)
        for (size_t i = 0; i < sizeof pcie2_cfg / sizeof pcie2_cfg[0]; i++) {
            pcie_w(BWFM_PCIE2_CONFIGADDR, pcie2_cfg[i]);
            pcie_w(BWFM_PCIE2_CONFIGDATA, pcie(BWFM_PCIE2_CONFIGDATA));
        }
    uint32_t st = pcie(BWFM_PCIE2_MAILBOXINT);
    if (st != 0xFFFFFFFFu) pcie_w(BWFM_PCIE2_MAILBOXINT, st);
}

/* Firmware and NVRAM into the chip's RAM, the CPU started, its shared structure found: its address, or 0 */
static uint32_t boot_firmware(void)
{
    const struct bwfm_core *cr4 = bwfm_chip_core(&bw.chip, BWFM_CORE_ARM_CR4);
    uint32_t base = bw.chip.rambase, size = bw.chip.ramsize, top = base + size;
    bp_write(NULL, cr4->base + BWFM_CR4_BANKIDX, 5);      /* the 43602's two RAM banks that start powered down */
    bp_write(NULL, cr4->base + BWFM_CR4_BANKPDA, 0);
    bp_write(NULL, cr4->base + BWFM_CR4_BANKIDX, 7);
    bp_write(NULL, cr4->base + BWFM_CR4_BANKPDA, 0);
    tcm_copy(base, bw.fw, bw.fw_len);
    tcm_w(top - 4, 0);
    if (bw.nvram_len) {
        uint32_t at = top - (uint32_t)bw.nvram_len;
        tcm_copy(at, bw.nvram, bw.nvram_len);
        uint8_t seed[BWFM_SEED_LEN];        /* below the NVRAM: a footer, and random bytes under it */
        tcm_w(at - 8, BWFM_SEED_LEN);
        tcm_w(at - 4, BWFM_SEED_MAGIC);
        random_bytes(seed, sizeof seed);
        tcm_copy(at - 8 - BWFM_SEED_LEN, seed, sizeof seed);
        crypto_wipe(seed, sizeof seed);
    }
    uint32_t written = tcm(top - 4);
    const struct bwfm_core *mem = bwfm_chip_core(&bw.chip, BWFM_CORE_INTERNAL_MEM);
    if (mem) bwfm_core_reset(&bp, mem, 0, 0, 0);
    tcm_w(0, (uint32_t)bw.fw[0] | bw.fw[1] << 8 | bw.fw[2] << 16 | (uint32_t)bw.fw[3] << 24);  /* reset vector */
    bwfm_core_reset(&bp, cr4, BWFM_IOCTL_CPUHALT, 0, 0);
    for (unsigned waited = 0; waited < BOOT_WAIT_MS; waited += 5) {
        task_sleep(5);
        uint32_t v = tcm(top - 4);
        if (v == written) continue;
        if (v < base || v >= top - 4) {
            kprintf("[bwfm] the firmware gave a shared structure outside its RAM: %x\n", v);
            return 0;
        }
        return v;
    }
    kprintf("[bwfm] the firmware did not start within %u ms\n", BOOT_WAIT_MS);
    return 0;
}

/* ---- ring indexes ---- */
static uint16_t idx_read(uint32_t at)
{
    if (!bw.idx) return tcm16(at);
    return *(volatile uint16_t *)(bw.idx + at);
}

static void idx_write(uint32_t at, uint16_t v)
{
    if (!bw.idx) tcm16_w(at, v);
    else *(volatile uint16_t *)(bw.idx + at) = v;
}

/* With bw.lock: the next item of a submission ring, NULL when it is full */
static uint8_t *submit_begin(struct bwfm_ring *r)
{
    r->r = idx_read(r->r_idx);
    return bwfm_ring_reserve(r);
}

static void submit_end(struct bwfm_ring *r)
{
    __sync_synchronize();               /* the item before the index the firmware reads */
    idx_write(r->w_idx, r->w);
    pcie_w(BWFM_PCIE2_H2D_MAILBOX_0, 1);
}

static bool ring_alloc(struct bwfm_ring *r, uint16_t nitem, uint16_t itemsz, uint32_t w_idx, uint32_t r_idx)
{
    *r = (struct bwfm_ring){ .nitem = nitem, .itemsz = itemsz, .w_idx = w_idx, .r_idx = r_idx };
    r->buf = dma_alloc((size_t)nitem * itemsz, 4096, 0, &r->phys);
    if (!r->buf) return false;
    idx_write(w_idx, 0);
    idx_write(r_idx, 0);
    return true;
}

/* ---- receive buffers ---- */
static uint64_t rx_phys(unsigned pktid)
{
    return pktid == RESP_PKTID ? bw.resp_phys : bw.rxbuf_phys + (uint64_t)pktid * BUF_SIZE;
}

/* With bw.lock: buffer pktid back to the firmware */
static bool post(unsigned pktid)
{
    bool data = pktid < RX_DATA_N;
    struct bwfm_ring *r = &bw.ring[data ? BWFM_RING_RXPOST : BWFM_RING_CTRL_SUBMIT];
    uint8_t *item = submit_begin(r);
    if (!item) return false;
    uint8_t type = data ? BWFM_MSG_RXBUF_POST : pktid == RESP_PKTID ? BWFM_MSG_IOCTLRESP_BUF_POST : BWFM_MSG_EVENT_BUF_POST;
    bwfm_msg_rx_buffer(item, type, pktid, pktid == RESP_PKTID ? BWFM_IOCTL_MAX : BUF_SIZE, rx_phys(pktid));
    submit_end(r);
    bw.rx_posted[pktid] = true;
    return true;
}

/* A buffer the firmware gave back: false for a pktid it does not hold */
static bool take(uint32_t pktid, bool data)
{
    if (pktid > RESP_PKTID || !bw.rx_posted[pktid] || (pktid < RX_DATA_N) != data) return false;
    bw.rx_posted[pktid] = false;
    return true;
}

/* ---- reports to the Wi-Fi core: kept until the service's queue takes them ---- */
static void owe(enum wifi_report what)
{
    if (bw.nowed < OWED_MAX) bw.owed[bw.nowed++] = what;
}

static void pay(void)
{
    unsigned paid = 0;
    while (paid < bw.nowed && wifi_service_report(&bw.drv, bw.owed[paid], NULL)) paid++;
    memmove(bw.owed, bw.owed + paid, (bw.nowed - paid) * sizeof bw.owed[0]);
    bw.nowed -= paid;
}

/* ---- the flow ring for data to send ---- */
static void flow_create(void)
{
    uint8_t *item = submit_begin(&bw.ring[BWFM_RING_CTRL_SUBMIT]);
    if (!item) {
        bw.link = BWFM_LINK_IDLE;
        owe(WIFI_REPORT_JOIN_FAILED);
        return;
    }
    bw.flow.r = bw.flow.w = 0;
    idx_write(bw.flow.w_idx, 0);
    idx_write(bw.flow.r_idx, 0);
    bwfm_msg_flow_create(item, 0, bw.bssid, bw.drv.mac, FLOW_N, bw.flow.phys);
    submit_end(&bw.ring[BWFM_RING_CTRL_SUBMIT]);
    bw.flow_state = FLOW_MAKING;
}

static void flow_delete(void)
{
    if (bw.flow_state != FLOW_UP && bw.flow_state != FLOW_MAKING) return;
    uint8_t *item = submit_begin(&bw.ring[BWFM_RING_CTRL_SUBMIT]);
    if (!item) return;                  /* stays: the next join uses it as it is */
    bwfm_msg_flow_delete(item, 0);
    submit_end(&bw.ring[BWFM_RING_CTRL_SUBMIT]);
    bw.flow_state = FLOW_DELETING;
}

/* ---- events ---- */
static void found(void *arg, const struct wifi_bss *b)
{
    (void)arg;
    if (bw.scanning) (void)wifi_service_report(&bw.drv, WIFI_REPORT_BSS, b);   /* lost when the queue is full */
}

/* With bw.lock */
static void event(const uint8_t *frame, size_t len)
{
    struct bwfm_event ev;
    if (!bwfm_event_parse(frame, len, &ev)) return;
    if (ev.type == BWFM_E_EAPOL_MSG) {
        /* Apple's firmware (7.35) hands the access point's handshake over as an event, never as received data:
         * given to the core as the Ethernet frame it would otherwise have been */
        if (bw.link != BWFM_LINK_UP) return;
        if (ev.len >= 14 && ev.data[12] == 0x88 && ev.data[13] == 0x8e) {
            if (ev.len <= BUF_SIZE) wifi_service_rx(&bw.drv, ev.data, ev.len, 0);
        } else if (ev.len >= 4 && ev.len <= BUF_SIZE - 14) {
            static uint8_t f[BUF_SIZE];                 /* with bw.lock */
            memcpy(f, bw.drv.mac, 6);
            memcpy(f + 6, frame + BWFM_EVENT_ADDR, 6);
            f[12] = 0x88;
            f[13] = 0x8e;
            memcpy(f + 14, ev.data, ev.len);
            wifi_service_rx(&bw.drv, f, 14 + ev.len, 0);
        }
        return;
    }
    switch (bwfm_event_step(&ev, bw.link)) {
    case BWFM_STEP_RESULTS:
        if (bwfm_escan_results(ev.data, ev.len, found, NULL) < 0) kprintf("[bwfm] a broken scan result\n");
        break;
    case BWFM_STEP_SCAN_DONE:
        if (bw.scanning) owe(WIFI_REPORT_SCAN_DONE);
        bw.scanning = false;
        break;
    case BWFM_STEP_JOINED:              /* reported once the flow ring is there */
        bw.link = BWFM_LINK_UP;
        if (bw.flow_state == FLOW_NONE) flow_create();
        else if (bw.flow_state == FLOW_UP) owe(WIFI_REPORT_JOINED);
        break;
    case BWFM_STEP_JOIN_FAILED:
        kprintf("[bwfm] join failed: event %u, status %u, reason %u\n", ev.type, ev.status, ev.reason);
        bw.link = BWFM_LINK_IDLE;
        owe(WIFI_REPORT_JOIN_FAILED);
        break;
    case BWFM_STEP_LINK_LOST:
        kprintf("[bwfm] link lost: event %u, reason %u\n", ev.type, ev.reason);
        bw.link = BWFM_LINK_IDLE;
        flow_delete();
        owe(WIFI_REPORT_LINK_LOST);
        break;
    case BWFM_STEP_NONE:
        break;
    }
}

/* ---- the completion rings ---- */
static void completion(const uint8_t *item, size_t size)
{
    struct bwfm_cmpl c;
    if (!bwfm_msg_parse(item, size, &c)) return;
    switch (c.type) {
    case BWFM_MSG_IOCTL_CMPLT:
        if (!take(c.request_id, false) || c.request_id != RESP_PKTID) return;
        if (c.trans_id == bw.waiting) {
            bw.status = c.status;
            bw.answer_len = c.len < BWFM_IOCTL_MAX ? c.len : BWFM_IOCTL_MAX;
            bw.waiting = 0;
            sem_post(&bw.answered);
        }
        post(RESP_PKTID);
        return;
    case BWFM_MSG_WL_EVENT: {
        if (c.request_id == RESP_PKTID || !take(c.request_id, false)) return;
        size_t room = BUF_SIZE - bw.rx_dataoffset;
        event(bw.rxbuf + (size_t)c.request_id * BUF_SIZE + bw.rx_dataoffset, c.len < room ? c.len : room);
        post(c.request_id);
        return;
    }
    case BWFM_MSG_RX_CMPLT: {
        if (!take(c.request_id, true)) return;
        size_t off = c.offset ? c.offset : bw.rx_dataoffset;
        if (off < BUF_SIZE && c.len <= BUF_SIZE - off && bw.link == BWFM_LINK_UP)
            wifi_service_rx(&bw.drv, bw.rxbuf + (size_t)c.request_id * BUF_SIZE + off, c.len, 0);
        post(c.request_id);
        return;
    }
    case BWFM_MSG_TX_STATUS:
        if (c.request_id >= 1 && c.request_id <= TX_N) bw.tx_busy[c.request_id - 1] = false;
        return;
    case BWFM_MSG_FLOW_CREATE_CMPLT:
        if (bw.flow_state != FLOW_MAKING || c.ring != BWFM_H2D_COMMON) return;
        if (c.status) {
            kprintf("[bwfm] no flow ring: status %d\n", c.status);
            bw.flow_state = FLOW_NONE;
            if (bw.link == BWFM_LINK_UP) owe(WIFI_REPORT_LINK_LOST);
            bw.link = BWFM_LINK_IDLE;
            return;
        }
        bw.flow_state = FLOW_UP;
        if (bw.link == BWFM_LINK_UP) owe(WIFI_REPORT_JOINED);
        else flow_delete();
        return;
    case BWFM_MSG_FLOW_DELETE_CMPLT:
        if (bw.flow_state != FLOW_DELETING || c.ring != BWFM_H2D_COMMON) return;
        bw.flow_state = FLOW_NONE;
        memset(bw.tx_busy, 0, sizeof bw.tx_busy);   /* the firmware is done with the send buffers */
        if (bw.link == BWFM_LINK_UP) flow_create();
        return;
    case BWFM_MSG_D2H_MAILBOX_DATA:
        if (c.data & BWFM_D2H_FWHALT) {
            kprintf("[bwfm] the firmware stopped\n");
            if (bw.link != BWFM_LINK_IDLE) owe(bw.link == BWFM_LINK_UP ? WIFI_REPORT_LINK_LOST : WIFI_REPORT_JOIN_FAILED);
            bw.link = BWFM_LINK_IDLE;
        }
        return;
    }
}

static void drain(struct bwfm_ring *r)
{
    for (;;) {
        r->w = idx_read(r->w_idx);
        unsigned n = bwfm_ring_ready(r);
        if (!n) return;
        for (unsigned i = 0; i < n; i++)
            completion(r->buf + (size_t)(r->r + i) * r->itemsz + bw.rx_dataoffset, r->itemsz - bw.rx_dataoffset);
        bwfm_ring_consume(r, n);
        idx_write(r->r_idx, r->r);
    }
}

static void isr(void *arg)
{
    (void)arg;
    uint32_t st = pcie(BWFM_PCIE2_MAILBOXINT);
    if (!st || st == 0xFFFFFFFFu) return;   /* not ours (a shared line), or the device is gone */
    pcie_w(BWFM_PCIE2_MAILBOXMASK, 0);
    pcie_w(BWFM_PCIE2_MAILBOXINT, st);
    if (bw.wake.count < 1) sem_post(&bw.wake);
}

static void task(void *arg)
{
    (void)arg;
    for (;;) {
        bool busy = bw.scanning || bw.link == BWFM_LINK_JOINING;
        sem_wait_timeout(&bw.wake, bw.irq || !busy ? POLL_MS : POLL_BUSY_MS);
        if (!bw.irq) {
            uint32_t st = pcie(BWFM_PCIE2_MAILBOXINT);
            if (st && st != 0xFFFFFFFFu) pcie_w(BWFM_PCIE2_MAILBOXINT, st);
        }
        rmutex_lock(&bw.lock);
        drain(&bw.ring[BWFM_RING_CTRL_COMPLETE]);
        drain(&bw.ring[BWFM_RING_RX_COMPLETE]);
        drain(&bw.ring[BWFM_RING_TX_COMPLETE]);
        pay();
        rmutex_unlock(&bw.lock);
        if (bw.irq) pcie_w(BWFM_PCIE2_MAILBOXMASK, BWFM_MB_FN0 | BWFM_MB_D2H_DB);
    }
}

/* ---- commands: only from the Wi-Fi service's task ---- */
static int command(uint32_t cmd, const void *in, size_t in_len, void *out, size_t out_max)
{
    if (in_len > IOCTL_IN_MAX || out_max > BWFM_IOCTL_MAX) return -22;
    rmutex_lock(&bw.lock);
    uint8_t *item = submit_begin(&bw.ring[BWFM_RING_CTRL_SUBMIT]);
    if (!item) {
        rmutex_unlock(&bw.lock);
        return -16;
    }
    if (in_len) memcpy(bw.req, in, in_len);
    if (!++bw.trans_id) bw.trans_id = 1;            /* 0: nobody waits */
    bw.waiting = bw.trans_id;
    size_t out_len = out_max > in_len ? out_max : in_len;
    bwfm_msg_ioctl(item, bw.trans_id, cmd, (uint16_t)in_len, (uint16_t)out_len, bw.req_phys);
    submit_end(&bw.ring[BWFM_RING_CTRL_SUBMIT]);
    rmutex_unlock(&bw.lock);
    bool answered = sem_wait_timeout(&bw.answered, IOCTL_WAIT_MS);
    rmutex_lock(&bw.lock);
    crypto_wipe(bw.req, in_len);                    /* keys pass here */
    if (!answered && !bw.waiting) {
        answered = true;                            /* it came between the end of the wait and the lock */
        (void)sem_wait_timeout(&bw.answered, 1);   /* posted: does not sleep */
    }
    bw.waiting = 0;
    int16_t status = bw.status;
    size_t got = bw.answer_len < out_max ? bw.answer_len : out_max;
    if (answered && status >= 0 && out) memcpy(out, bw.resp, got);
    rmutex_unlock(&bw.lock);
    if (!answered) {
        kprintf("[bwfm] no answer to command %u\n", cmd);
        return -110;
    }
    return status < 0 ? -5 : 0;
}

static int command_u32(uint32_t cmd, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return command(cmd, b, 4, NULL, 0);
}

static int set_var(const char *name, const void *value, size_t len)
{
    uint8_t b[256];
    size_t n = bwfm_var_pack(b, sizeof b, name, value, len);
    int r = n ? command(BWFM_C_SET_VAR, b, n, NULL, 0) : -22;
    crypto_wipe(b, sizeof b);
    return r;
}

static int set_var_u32(const char *name, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return set_var(name, b, 4);
}

static int get_var(const char *name, void *out, size_t len)
{
    uint8_t b[32];
    size_t n = bwfm_var_pack(b, sizeof b, name, NULL, 0);
    return n ? command(BWFM_C_GET_VAR, b, n, out, len) : -22;
}

/* ---- setting up: rings, buffers, the firmware's settings ---- */
static bool setup_rings(void)
{
    uint32_t s = bw.shared;
    bw.flags = tcm(s + BWFM_SHARED_INFO);
    bw.version = bw.flags & BWFM_SHARED_VERSION_MASK;
    if (bw.version < BWFM_SHARED_VERSION_MIN || bw.version > BWFM_SHARED_VERSION_MAX) {
        kprintf("[bwfm] shared structure version %u is not supported\n", bw.version);
        return false;
    }
    if (bw.version >= 6) {
        uint32_t cap = bw.version | BWFM_HOST_CAP_DS_NO_OOB_DW;
        if (bw.flags & BWFM_SHARED_HOSTRDY_DB1) cap |= BWFM_HOST_CAP_HOSTRDY;
        tcm_w(s + BWFM_SHARED_HOST_CAP, cap);
        tcm_w(s + BWFM_SHARED_HOST_CAP2, 0);
    }
    uint16_t max_rxbufpost = tcm16(s + BWFM_SHARED_MAX_RXBUFPOST);
    bw.rx_dataoffset = (uint16_t)tcm(s + BWFM_SHARED_RX_DATAOFFSET);
    uint32_t ri = tcm(s + BWFM_SHARED_RING_INFO_ADDR);
    kprintf("[bwfm] shared structure at %x: version %u, flags %x, max_rxbufpost %u, ring_info_addr %x, console_addr %x\n",
            s, bw.version, bw.flags, max_rxbufpost, ri, tcm(s + BWFM_SHARED_CONSOLE_ADDR));
    if (bw.rx_dataoffset >= BWFM_ITEM_TX_COMPLETE || ri < bw.chip.rambase || ri >= bw.chip.rambase + bw.chip.ramsize) {
        kprintf("[bwfm] the shared structure is not usable\n");
        return false;
    }
    unsigned submission, completion;
    if (bw.version >= 6) {
        submission = tcm16(ri + BWFM_RI_MAX_SUBMISSION);
        completion = tcm16(ri + BWFM_RI_MAX_COMPLETION);
    } else {
        submission = tcm16(ri + BWFM_RI_MAX_FLOWRINGS);
        completion = BWFM_RING_COMMON - BWFM_H2D_COMMON;
    }
    if (submission < BWFM_H2D_COMMON + 1 || submission > 1024 || completion < 3 || completion > 1024) {
        kprintf("[bwfm] the firmware offers %u submission and %u completion rings\n", submission, completion);
        return false;
    }
    uint32_t h2d_w, h2d_r, d2h_w, d2h_r, step;
    if (bw.flags & BWFM_SHARED_DMA_INDEX) {
        step = bw.flags & BWFM_SHARED_DMA_2B_IDX ? 2 : 4;
        uint64_t phys;
        bw.idx = dma_alloc((size_t)(submission + completion) * step * 2, 4096, 0, &phys);
        if (!bw.idx) return false;
        h2d_w = 0;
        h2d_r = submission * step;
        d2h_w = h2d_r + submission * step;
        d2h_r = d2h_w + completion * step;
        const uint32_t host[4][2] = { { BWFM_RI_H2D_W_HOST, h2d_w }, { BWFM_RI_H2D_R_HOST, h2d_r },
                                      { BWFM_RI_D2H_W_HOST, d2h_w }, { BWFM_RI_D2H_R_HOST, d2h_r } };
        for (int i = 0; i < 4; i++) {
            tcm_w(ri + host[i][0], (uint32_t)(phys + host[i][1]));
            tcm_w(ri + host[i][0] + 4, (uint32_t)((phys + host[i][1]) >> 32));
        }
    } else {
        step = 4;
        h2d_w = tcm(ri + BWFM_RI_H2D_W_PTR);
        h2d_r = tcm(ri + BWFM_RI_H2D_R_PTR);
        d2h_w = tcm(ri + BWFM_RI_D2H_W_PTR);
        d2h_r = tcm(ri + BWFM_RI_D2H_R_PTR);
    }
    uint32_t mem = tcm(ri + BWFM_RI_RINGMEM);
    for (unsigned i = 0; i < BWFM_RING_COMMON; i++) {
        bool h2d = i < BWFM_H2D_COMMON;
        unsigned n = h2d ? i : i - BWFM_H2D_COMMON;
        struct bwfm_ring *r = &bw.ring[i];
        if (!ring_alloc(r, ring_items[i], ring_size[i], (h2d ? h2d_w : d2h_w) + n * step, (h2d ? h2d_r : d2h_r) + n * step))
            return false;
        tcm_w(mem + BWFM_RINGMEM_BASE_LOW, (uint32_t)r->phys);
        tcm_w(mem + BWFM_RINGMEM_BASE_HIGH, (uint32_t)(r->phys >> 32));
        tcm16_w(mem + BWFM_RINGMEM_MAX_ITEM, r->nitem);
        tcm16_w(mem + BWFM_RINGMEM_LEN_ITEMS, r->itemsz);
        mem += BWFM_RINGMEM_SIZE;
    }
    if (!ring_alloc(&bw.flow, FLOW_N, BWFM_ITEM_FLOW, h2d_w + BWFM_H2D_COMMON * step, h2d_r + BWFM_H2D_COMMON * step))
        return false;
    uint64_t scratch_phys, ringupd_phys;
    if (!dma_alloc(8, 64, 0, &scratch_phys) || !dma_alloc(1024, 64, 0, &ringupd_phys)) return false;
    tcm_w(s + BWFM_SHARED_SCRATCH_LEN, 8);
    tcm_w(s + BWFM_SHARED_SCRATCH_LOW, (uint32_t)scratch_phys);
    tcm_w(s + BWFM_SHARED_SCRATCH_HIGH, (uint32_t)(scratch_phys >> 32));
    tcm_w(s + BWFM_SHARED_RINGUPD_LEN, 1024);
    tcm_w(s + BWFM_SHARED_RINGUPD_LOW, (uint32_t)ringupd_phys);
    tcm_w(s + BWFM_SHARED_RINGUPD_HIGH, (uint32_t)(ringupd_phys >> 32));
    bw.rxbuf = dma_alloc((size_t)RX_N * BUF_SIZE, 4096, 0, &bw.rxbuf_phys);
    bw.txbuf = dma_alloc((size_t)TX_N * BUF_SIZE, 4096, 0, &bw.txbuf_phys);
    bw.req = dma_alloc(BWFM_IOCTL_MAX, 4096, 0, &bw.req_phys);
    bw.resp = dma_alloc(BWFM_IOCTL_MAX, 4096, 0, &bw.resp_phys);
    if (!bw.rxbuf || !bw.txbuf || !bw.req || !bw.resp) return false;
    unsigned rx_data = max_rxbufpost && max_rxbufpost < RX_DATA_N ? max_rxbufpost : RX_DATA_N;
    rmutex_lock(&bw.lock);
    bool ok = post(RESP_PKTID);
    for (unsigned i = 0; ok && i < rx_data; i++) ok = post(i);
    for (unsigned i = RX_DATA_N; ok && i < RX_N; i++) ok = post(i);
    rmutex_unlock(&bw.lock);
    return ok;
}

static int firmware_settings(void)
{
    uint8_t mask[BWFM_EVENT_MASK_LEN];
    bwfm_event_mask(mask);
    int r = get_var("cur_etheraddr", bw.drv.mac, 6);
    if (!r) r = set_var_u32("mpc", 0);                  /* the radio stays on */
    if (!r) r = set_var("event_msgs", mask, sizeof mask);
    if (!r) r = command_u32(BWFM_C_UP, 0);
    if (!r) r = command_u32(BWFM_C_SET_INFRA, 1);
    if (!r) r = set_var_u32("sup_wpa", 0);              /* the Wi-Fi core does the handshake */
    char ver[96] = { 0 };
    if (!r && !get_var("ver", ver, sizeof ver - 1)) {
        for (size_t i = 0; ver[i]; i++) if (ver[i] == '\n' || ver[i] == '\r') ver[i] = ' ';
        kprintf("[bwfm] firmware: %s\n", ver);
    }
    return r;
}

/* ---- the operations (include/wifi_drv.h) ---- */
static int op_start(struct wifi_driver *d)
{
    (void)d;
    if (bw.booted) return 0;
    if (!bw.fw) return -5;              /* an earlier start failed: the firmware is gone */
    int r = -5;
    bw.shared = boot_firmware();
    kfree(bw.fw);
    bw.fw = NULL;
    if (bw.nvram) kfree(bw.nvram);
    bw.nvram = NULL;
    if (!bw.shared || !setup_rings()) return r;
    sem_init(&bw.wake, 0);
    sem_init(&bw.answered, 0);
    if (task_create("bwfm", task, NULL, 4096, 3, NULL) < 0) {
        kprintf("[bwfm] no task\n");
        return r;
    }
    bw.irq = pci_msi_request(bw.pci, isr, NULL) == 0 || pci_irq_request(bw.pci, isr, NULL) >= 0;
    if (bw.irq) pcie_w(BWFM_PCIE2_MAILBOXMASK, BWFM_MB_FN0 | BWFM_MB_D2H_DB);
    if (bw.flags & BWFM_SHARED_HOSTRDY_DB1) pcie_w(BWFM_PCIE2_H2D_MAILBOX_1, 1);
    r = firmware_settings();
    if (r) {
        kprintf("[bwfm] the firmware refused its settings (%d)\n", r);
        return r;
    }
    bw.booted = true;
    kprintf("[bwfm] ready: %s, mac %02x:%02x:%02x:%02x:%02x:%02x\n", bw.irq ? "interrupt and poll" : "polling",
            bw.drv.mac[0], bw.drv.mac[1], bw.drv.mac[2], bw.drv.mac[3], bw.drv.mac[4], bw.drv.mac[5]);
    return 0;
}

static int op_scan(struct wifi_driver *d)
{
    (void)d;
    uint8_t p[BWFM_ESCAN_PARAMS_LEN];
    bwfm_escan_params(p, 0x1234);
    rmutex_lock(&bw.lock);
    bw.scanning = true;
    rmutex_unlock(&bw.lock);
    int r = set_var("escan", p, sizeof p);
    if (r) {
        rmutex_lock(&bw.lock);
        bw.scanning = false;
        rmutex_unlock(&bw.lock);
    }
    return r;
}

static int op_connect(struct wifi_driver *d, const uint8_t bssid[6], const uint8_t *ssid, size_t ssid_len,
                      uint16_t freq, const uint8_t *rsn, size_t rsn_len)
{
    (void)d;
    (void)freq;                         /* the firmware finds the channel of the access point itself */
    rmutex_lock(&bw.lock);
    memcpy(bw.bssid, bssid, 6);
    bw.link = BWFM_LINK_JOINING;
    rmutex_unlock(&bw.lock);
    int r = set_var("wpaie", rsn, rsn ? rsn_len : 0);
    if (!r) r = set_var_u32("wpa_auth", rsn ? BWFM_WPA_AUTH_WPA2_PSK : 0);
    if (!r) r = set_var_u32("wsec", rsn ? BWFM_WSEC_AES : 0);
    if (!r) r = command_u32(BWFM_C_SET_AUTH, 0);
    if (!r) (void)set_var_u32("mfp", 0);               /* older firmware does not know it */
    if (!r) {
        uint8_t join[BWFM_JOIN_PARAMS_LEN];
        bwfm_join_params(join, ssid, ssid_len, bssid);
        if (set_var("join", join, sizeof join)) {
            uint8_t p[BWFM_SSID_PARAMS_LEN];
            bwfm_ssid_params(p, ssid, ssid_len, bssid);
            r = command(BWFM_C_SET_SSID, p, sizeof p, NULL, 0);
        }
    }
    if (r) {
        rmutex_lock(&bw.lock);
        bw.link = BWFM_LINK_IDLE;
        rmutex_unlock(&bw.lock);
    }
    return r;
}

static int op_disconnect(struct wifi_driver *d)
{
    (void)d;
    rmutex_lock(&bw.lock);
    bool was = bw.link != BWFM_LINK_IDLE;
    bw.link = BWFM_LINK_IDLE;
    flow_delete();
    for (unsigned i = 0; i < bw.nowed; i++)             /* nothing about the old link after this */
        if (bw.owed[i] != WIFI_REPORT_SCAN_DONE) {
            memmove(bw.owed + i, bw.owed + i + 1, (bw.nowed - i - 1) * sizeof bw.owed[0]);
            bw.nowed--;
            i--;
        }
    rmutex_unlock(&bw.lock);
    if (!was) return 0;
    uint8_t scb[10] = { 3 };            /* reason 3: leaving; the access point's address */
    memcpy(scb + 4, bw.bssid, 6);
    return command(BWFM_C_DISASSOC, scb, sizeof scb, NULL, 0);
}

/* The firmware takes a key (a command) ahead of frames still queued on the flow ring. The last message of the
 * handshake, encrypted with the key that follows it, is dropped by the access point, which then leaves with
 * reason 15. So a key waits until the firmware has reported every handshake frame as sent. */
static void eapol_sent(void)
{
    for (unsigned waited = 0; waited < EAPOL_WAIT_MS; waited++) {
        bool pending = false;
        rmutex_lock(&bw.lock);
        for (unsigned i = 0; i < TX_N; i++) pending |= bw.tx_busy[i] && bw.tx_eapol[i];
        rmutex_unlock(&bw.lock);
        if (!pending) return;
        task_sleep(1);
    }
    kprintf("[bwfm] a handshake frame is still queued after %u ms: the key goes in anyway\n", EAPOL_WAIT_MS);
}

static int op_set_key(struct wifi_driver *d, const struct wifi_key *k)
{
    (void)d;
    eapol_sent();
    uint8_t key[BWFM_WSEC_KEY_LEN];
    bwfm_wsec_key(key, k, bw.bssid);
    int r = set_var("wsec_key", key, sizeof key);
    crypto_wipe(key, sizeof key);
    return r;
}

static int op_tx(struct wifi_driver *d, const uint8_t *frame, size_t len)
{
    (void)d;
    if (len < 14 || len > BUF_SIZE) return -22;
    rmutex_lock(&bw.lock);
    int r = -100;                       /* ENETDOWN: no flow ring yet */
    if (bw.flow_state == FLOW_UP) {
        r = -105;                       /* ENOBUFS */
        unsigned i = 0;
        while (i < TX_N && bw.tx_busy[i]) i++;
        uint8_t *item = i < TX_N ? submit_begin(&bw.flow) : NULL;
        if (item) {
            uint64_t phys = bw.txbuf_phys + (uint64_t)i * BUF_SIZE;
            memcpy(bw.txbuf + (size_t)i * BUF_SIZE, frame, len);
            bwfm_msg_tx(item, i, frame, len, phys);
            submit_end(&bw.flow);
            bw.tx_busy[i] = true;
            bw.tx_eapol[i] = frame[12] == 0x88 && frame[13] == 0x8e;
            r = 0;
        }
    }
    rmutex_unlock(&bw.lock);
    return r;
}

static const struct wifi_ops ops = {
    .start = op_start, .scan = op_scan, .disconnect = op_disconnect, .set_key = op_set_key, .tx = op_tx,
    .connect = op_connect,
};

/* The stop hook (pci.h): no interrupt from here on; bus mastering is switched off after it */
static bool stop(const struct pci_dev *d)
{
    (void)d;
    pcie_w(BWFM_PCIE2_MAILBOXMASK, 0);
    return true;
}

/* ---- finding the chip ---- */
static void power_on(const struct pci_dev *d)
{
    unsigned pm = pci_find_cap(d, 0x01, 0);
    if (!pm) return;
    uint16_t csr = pci_cfg_r16(d, pm + 4);
    if (csr & 3) {
        pci_cfg_w16(d, pm + 4, csr & ~0x8003);
        task_sleep(10);
    }
}

static bool load_files(void)
{
    struct firmware_request want = { "bwfm", "Wi-Fi card", FW_NAME, false };
    int r = firmware_load(&want, FW_MAX, OWNER_KERNEL, &bw.fw, &bw.fw_len);
    if (r == VE_NOENT) {
        kprintf("[bwfm] firmware " FIRMWARE_DIR "/" FW_NAME " not found: the Wi-Fi chip is left alone\n");
        return false;
    }
    if (r || bw.fw_len < 4) {
        kprintf("[bwfm] firmware " FIRMWARE_DIR "/" FW_NAME " cannot be read (%d)\n", r);
        if (!r) kfree(bw.fw);
        bw.fw = NULL;
        return false;
    }
    uint8_t *text;
    size_t len;
    want.name = NVRAM_NAME;
    want.optional = true;
    if (firmware_load(&want, NVRAM_MAX, OWNER_KERNEL, &text, &len)) return true;
    bw.nvram = kmalloc_owner(len + 8, OWNER_KERNEL);
    if (bw.nvram) bw.nvram_len = bwfm_nvram_pack(text, len, bw.nvram, len + 8);
    kfree(text);
    if (!bw.nvram_len && bw.nvram) {
        kfree(bw.nvram);
        bw.nvram = NULL;
    }
    return true;
}

static bool bwfm_start(void)
{
    static const struct pci_match match = { 0x14E4, 0x43BA, PCI_ANY, PCI_ANY, PCI_ANY };
    const struct pci_dev *d = pci_find(&match, 0);
    if (!d) return false;
    bw.pci = d;
    kprintf("[bwfm] BCM43602 (14e4:%04x) at %02x:%02x.%u\n", d->device, d->bus, PCI_DEV(d), PCI_FN(d));
    enum iommu_state iommu = iommu_translation(0, d->bus, d->devfn);    /* before anything is written */
    if (iommu != IOMMU_OFF) {
        kprintf("[bwfm] DMA is or may be remapped (IOMMU %s): the Wi-Fi chip is left alone\n",
                iommu == IOMMU_ON ? "on" : "unknown");
        return false;
    }
    if (!load_files()) return false;
    pci_set_master(d, false);           /* first: DMA that the firmware left running stops here */
    power_on(d);
    pci_enable_memory(d);
    struct pci_bar b0, b2;
    bw.regs = pci_map_bar(d, 0, IO_UNCACHED, &b0);
    bw.tcm = pci_map_bar(d, 2, IO_UNCACHED, &b2);
    bw.tcm_size = b2.size;
    if (!bw.regs || !bw.tcm || b0.size < BWFM_BAR0_PCIE2 + 0x1000 || pcie(BWFM_PCIE2_MAILBOXINT) == 0xFFFFFFFFu) {
        kprintf("[bwfm] the registers cannot be read\n");
        goto fail;
    }
    pci_set_stop(d, stop);
    pcie_w(BWFM_PCIE2_MAILBOXMASK, 0);
    if (bwfm_chip_scan(&bp, &bw.chip) || bw.chip.id != BWFM_CHIP_43602) {
        kprintf("[bwfm] not a BCM43602 or no usable cores (chip %x)\n", bw.chip.id);
        goto fail;
    }
    bwfm_chip_halt(&bp, &bw.chip);
    chip_reset();
    bwfm_chip_halt(&bp, &bw.chip);
    const struct bwfm_core *cr4 = bwfm_chip_core(&bw.chip, BWFM_CORE_ARM_CR4);
    bw.chip.rambase = BWFM_43602_RAMBASE;
    bw.chip.ramsize = bwfm_cr4_ramsize(&bp, cr4);
    uint32_t fw_ram = bwfm_fw_ramsize(bw.fw, bw.fw_len);
    if (fw_ram) bw.chip.ramsize = fw_ram;
    const struct bwfm_core *pcie2 = bwfm_chip_core(&bw.chip, BWFM_CORE_PCIE2);
    window(pcie2->base);
    pcie_w(BWFM_PCIE2_CONFIGADDR, BWFM_PCIE2_BAR2_CONFIG);
    pcie_w(BWFM_PCIE2_CONFIGDATA, pcie(BWFM_PCIE2_CONFIGDATA));
    kprintf("[bwfm] chip %x rev %u, %u cores, RAM %u KB at %x, firmware %u bytes, NVRAM %u bytes\n", bw.chip.id,
            bw.chip.rev, bw.chip.ncores, bw.chip.ramsize / 1024, bw.chip.rambase, (unsigned)bw.fw_len,
            (unsigned)bw.nvram_len);
    if (bw.chip.ramsize < 4096 || (uint64_t)bw.chip.rambase + bw.chip.ramsize > bw.tcm_size ||
        bw.fw_len + bw.nvram_len + BWFM_SEED_LEN + 12 > bw.chip.ramsize) {
        kprintf("[bwfm] the firmware does not fit the chip's RAM window (%llx bytes)\n", (unsigned long long)bw.tcm_size);
        goto fail;
    }
    pci_set_master(d, true);
    bw.drv = (struct wifi_driver){ .ops = &ops, .name = "bwfm", .kind = WIFI_FULLMAC };
    if (!wifi_service_add(&bw.drv)) {
        kprintf("[bwfm] the Wi-Fi service has an adapter already\n");
        pci_set_master(d, false);
        goto fail;
    }
    return true;
fail:
    kfree(bw.fw);
    bw.fw = NULL;
    if (bw.nvram) kfree(bw.nvram);
    bw.nvram = NULL;
    return false;
}

static const struct driver_device devices[] = { DEVICE_PCI(0x14E4, 0x43BA) };
DRIVER(bwfm, DRIVER_NET, 20, bwfm_start, devices);
