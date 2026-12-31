/* The pure parts of the BCM43602 driver (drivers/wifi/bwfm_chip.c, bwfm_msg.c): the backplane's enumeration ROM,
 * core resets and RAM size on a simulated chip, the NVRAM text, ring indexes, the messages on the rings, firmware
 * variables, scan results and events. */
#include "test.h"
#include "bwfm.h"
#include <string.h>

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void be32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }

/* ---- a simulated backplane: a few registers by address ---- */
#define REGS 4096
static struct { uint32_t addr, value; } regs[REGS];
static unsigned nregs, reads, bankidx;
static uint32_t bankinfo[4];
static uint32_t cr4_base;

static uint32_t *slot(uint32_t addr)
{
    for (unsigned i = 0; i < nregs; i++) if (regs[i].addr == addr) return &regs[i].value;
    if (nregs == REGS) return NULL;
    regs[nregs].addr = addr;
    regs[nregs].value = 0;
    return &regs[nregs++].value;
}

static void set(uint32_t addr, uint32_t v) { *slot(addr) = v; }
static uint32_t get(uint32_t addr) { return *slot(addr); }

static uint32_t sim_read(void *arg, uint32_t addr)
{
    (void)arg;
    reads++;
    if (cr4_base && addr == cr4_base + BWFM_CR4_BANKINFO) return bankinfo[bankidx];
    return get(addr);
}

static void sim_write(void *arg, uint32_t addr, uint32_t v)
{
    (void)arg;
    if (cr4_base && addr == cr4_base + BWFM_CR4_BANKIDX) bankidx = v & 3;
    set(addr, v);
}

static void sim_delay(void *arg, unsigned us) { (void)arg; (void)us; }
static const struct bwfm_bp sim = { sim_read, sim_write, sim_delay, NULL };

#define EROM 0x18200000u
static unsigned erom_n;
static void erom(uint32_t w) { set(EROM + 4 * erom_n++, w); }

static void component(uint16_t id, uint8_t rev, unsigned nmw, unsigned nsw)
{
    erom(BWFM_EROM_COMPONENT | (uint32_t)id << 8);
    erom(BWFM_EROM_COMPONENT | (uint32_t)rev << 24 | nsw << 19 | nmw << 14);
}

static void address(uint32_t base, unsigned stype) { erom(base | stype << 6 | BWFM_EROM_ADDRESS); }

static void simulated_chip(bool end, bool pcie2)
{
    nregs = erom_n = 0;
    cr4_base = 0;
    set(BWFM_CHIP_BASE + BWFM_CC_CHIPID, 1u << 28 | 3u << 16 | BWFM_CHIP_43602);
    set(BWFM_CHIP_BASE + BWFM_CC_EROMPTR, EROM);
    component(BWFM_CORE_CHIPCOMMON, 1, 1, 1);
    address(0x18000000, 0);
    address(0x18100000, 2);                         /* slave wrapper */
    component(BWFM_CORE_80211, 2, 1, 1);
    erom(0x18001000 | 0 << 6 | 3 << 4 | BWFM_EROM_ADDRESS | BWFM_EROM_ADDR_GT32);  /* a described size, 64-bit */
    erom(0);                                        /* the high word */
    erom(0x2000);                                   /* the size */
    address(0x18001000, 0);
    address(0x18101000, 2);
    component(0x367, 0, 0, 0);                      /* no wrappers: not a core */
    component(BWFM_CORE_ARM_CR4, 7, 1, 1);
    erom(BWFM_EROM_MASTER_PORT);
    address(0x18002000, 0);
    address(0x18102000, 3);                         /* master wrapper */
    if (pcie2) {
        component(BWFM_CORE_PCIE2, 11, 1, 1);
        address(0x18003000, 0);
        address(0x18103000, 2);
    }
    if (end) erom(BWFM_EROM_END);
}

static void chip(void)
{
    SECTION("enumeration ROM");
    struct bwfm_chip c;
    simulated_chip(true, true);
    CHECK(bwfm_chip_scan(&sim, &c) == 0);
    CHECK(c.id == BWFM_CHIP_43602 && c.rev == 3 && c.ncores == 4);
    const struct bwfm_core *cc = bwfm_chip_core(&c, BWFM_CORE_CHIPCOMMON);
    const struct bwfm_core *d11 = bwfm_chip_core(&c, BWFM_CORE_80211);
    const struct bwfm_core *cr4 = bwfm_chip_core(&c, BWFM_CORE_ARM_CR4);
    const struct bwfm_core *pcie = bwfm_chip_core(&c, BWFM_CORE_PCIE2);
    CHECK(cc && cc->base == 0x18000000 && cc->wrap == 0x18100000 && cc->rev == 1);
    CHECK(d11 && d11->base == 0x18001000 && d11->wrap == 0x18101000);
    CHECK(cr4 && cr4->base == 0x18002000 && cr4->wrap == 0x18102000 && cr4->rev == 7);
    CHECK(pcie && pcie->base == 0x18003000 && pcie->wrap == 0x18103000 && pcie->rev == 11);
    CHECK(!bwfm_chip_core(&c, 0x367));

    simulated_chip(true, false);
    CHECK(bwfm_chip_scan(&sim, &c) < 0);            /* no PCIe core */
    simulated_chip(false, true);
    for (unsigned i = 0; i < 2000; i++) erom(0);    /* no end mark: the walk ends anyway */
    reads = 0;
    CHECK(bwfm_chip_scan(&sim, &c) < 0);
    CHECK(reads < 1100);
    simulated_chip(true, true);
    set(BWFM_CHIP_BASE + BWFM_CC_CHIPID, BWFM_CHIP_43602);         /* not an AXI chip */
    CHECK(bwfm_chip_scan(&sim, &c) < 0);

    SECTION("core resets");
    simulated_chip(true, true);
    CHECK(bwfm_chip_scan(&sim, &c) == 0);
    cr4 = bwfm_chip_core(&c, BWFM_CORE_ARM_CR4);
    d11 = bwfm_chip_core(&c, BWFM_CORE_80211);
    set(cr4->wrap + BWFM_AGENT_RESET_CTL, 0);
    set(cr4->wrap + BWFM_AGENT_IOCTL, BWFM_IOCTL_CLK);
    CHECK(bwfm_core_is_up(&sim, cr4));
    bwfm_chip_halt(&sim, &c);
    CHECK(get(cr4->wrap + BWFM_AGENT_IOCTL) == (BWFM_IOCTL_CPUHALT | BWFM_IOCTL_CLK));
    CHECK(get(cr4->wrap + BWFM_AGENT_RESET_CTL) == 0);
    CHECK(get(d11->wrap + BWFM_AGENT_IOCTL) == (BWFM_IOCTL_D11_PHYCLOCKEN | BWFM_IOCTL_FGC | BWFM_IOCTL_CLK));
    CHECK(get(d11->wrap + BWFM_AGENT_RESET_CTL) == BWFM_RESET_CTL_RESET);
    CHECK(!bwfm_core_is_up(&sim, d11));
    bwfm_core_reset(&sim, cr4, BWFM_IOCTL_CPUHALT, 0, 0);          /* how the firmware is started */
    CHECK(get(cr4->wrap + BWFM_AGENT_IOCTL) == BWFM_IOCTL_CLK && bwfm_core_is_up(&sim, cr4));

    SECTION("RAM size");
    cr4_base = cr4->base;
    set(cr4->base + BWFM_CR4_CAP, 2 | 1 << 4);      /* two A banks, one B bank */
    bankinfo[0] = 0x0F;                             /* 16 blocks of 8 KB */
    bankinfo[1] = 0x200 | 0x3F;                     /* 64 of 1 KB */
    bankinfo[2] = 0x07;
    CHECK(bwfm_cr4_ramsize(&sim, cr4) == 128 * 1024 + 64 * 1024 + 64 * 1024);

    SECTION("firmware file");
    static uint8_t fw[0x80];
    CHECK(bwfm_fw_ramsize(fw, sizeof fw) == 0);
    put32(fw + BWFM_RAMSIZE_OFFSET, BWFM_RAMSIZE_MAGIC);
    put32(fw + BWFM_RAMSIZE_OFFSET + 4, 0xC0000);
    CHECK(bwfm_fw_ramsize(fw, sizeof fw) == 0xC0000);
    CHECK(bwfm_fw_ramsize(fw, BWFM_RAMSIZE_OFFSET + 4) == 0);
}

static void nvram(void)
{
    SECTION("NVRAM text");
    const char *text = "# board file\nboardtype=0x62a\r\n\nmacaddr=00:90:4c:0d:f4:3e\nlast=1";
    uint8_t out[128];
    size_t n = bwfm_nvram_pack((const uint8_t *)text, strlen(text), out, sizeof out);
    const char want[] = "boardtype=0x62a\0macaddr=00:90:4c:0d:f4:3e\0last=1";     /* 49 bytes with its 0 */
    CHECK(n == 52 + 4);
    CHECK(!memcmp(out, want, sizeof want));
    CHECK(out[49] == 0 && out[50] == 0 && out[51] == 0);
    CHECK(le32(out + 52) == (13u | (uint32_t)(~13u << 16)));
    CHECK(bwfm_nvram_pack((const uint8_t *)text, strlen(text), out, strlen(text) + 7) == 0);
    CHECK(bwfm_nvram_pack((const uint8_t *)"# only\n", 7, out, sizeof out) == 0);
    n = bwfm_nvram_pack((const uint8_t *)"abc\n", 4, out, sizeof out);   /* "abc\0" is 4: one more word of 0 */
    CHECK(n == 12 && !memcmp(out, "abc\0\0\0\0\0", 8));
}

static void rings(void)
{
    SECTION("ring indexes");
    uint8_t buf[4 * 8];
    struct bwfm_ring r = { .buf = buf, .nitem = 4, .itemsz = 8 };
    CHECK(bwfm_ring_reserve(&r) == buf && bwfm_ring_reserve(&r) == buf + 8 && bwfm_ring_reserve(&r) == buf + 16);
    CHECK(bwfm_ring_reserve(&r) == NULL);           /* one stays empty */
    CHECK(r.w == 3);
    r.r = 2;                                        /* the firmware read two */
    CHECK(bwfm_ring_reserve(&r) == buf + 24 && r.w == 0);
    CHECK(bwfm_ring_reserve(&r) == buf && r.w == 1);
    CHECK(bwfm_ring_reserve(&r) == NULL);

    struct bwfm_ring c = { .buf = buf, .nitem = 4, .itemsz = 8, .r = 3, .w = 1 };
    CHECK(bwfm_ring_ready(&c) == 1);                /* up to the end of the ring */
    bwfm_ring_consume(&c, 1);
    CHECK(c.r == 0 && bwfm_ring_ready(&c) == 1);
    bwfm_ring_consume(&c, 1);
    CHECK(bwfm_ring_ready(&c) == 0);
    c.w = 9;                                        /* broken by the firmware */
    CHECK(bwfm_ring_ready(&c) == 0);
}

static void messages(void)
{
    SECTION("messages to the firmware");
    uint8_t m[48];
    memset(m, 0xAA, sizeof m);
    bwfm_msg_ioctl(m, 7, BWFM_C_SET_VAR, 12, 300, 0x123456789ull);
    CHECK(m[0] == BWFM_MSG_IOCTLPTR_REQ && m[1] == 0 && le32(m + 4) == BWFM_IOCTL_PKTID);
    CHECK(le32(m + 8) == BWFM_C_SET_VAR && le16(m + 12) == 7 && le16(m + 14) == 12 && le16(m + 16) == 300);
    CHECK(le64(m + 24) == 0x123456789ull && le64(m + 32) == 0 && m[40] == 0xAA);

    bwfm_msg_rx_buffer(m, BWFM_MSG_RXBUF_POST, 5, 2048, 0x1000);
    CHECK(m[0] == BWFM_MSG_RXBUF_POST && le32(m + 4) == 5 && le16(m + 8) == 0 && le16(m + 10) == 2048);
    CHECK(le64(m + 16) == 0 && le64(m + 24) == 0x1000);
    bwfm_msg_rx_buffer(m, BWFM_MSG_EVENT_BUF_POST, 64, 2048, 0x2000);
    CHECK(m[0] == BWFM_MSG_EVENT_BUF_POST && le32(m + 4) == 64 && le16(m + 8) == 2048 && le64(m + 16) == 0x2000);

    uint8_t da[6] = { 1, 2, 3, 4, 5, 6 }, sa[6] = { 7, 8, 9, 10, 11, 12 };
    bwfm_msg_flow_create(m, 0, da, sa, 64, 0xABC000);
    CHECK(m[0] == BWFM_MSG_FLOW_CREATE && !memcmp(m + 8, da, 6) && !memcmp(m + 14, sa, 6) && m[20] == 0);
    CHECK(le16(m + 22) == 2 && le16(m + 28) == 64 && le16(m + 30) == BWFM_ITEM_FLOW && le64(m + 32) == 0xABC000);
    bwfm_msg_flow_delete(m, 0);
    CHECK(m[0] == BWFM_MSG_FLOW_DELETE && le16(m + 8) == 2);

    uint8_t frame[60];
    for (unsigned i = 0; i < sizeof frame; i++) frame[i] = (uint8_t)i;
    memset(m, 0xAA, sizeof m);
    bwfm_msg_tx(m, 4, frame, sizeof frame, 0x5000);
    CHECK(m[0] == BWFM_MSG_TX_POST && le32(m + 4) == 5 && !memcmp(m + 8, frame, 14) && m[22] == 1 && m[23] == 1);
    CHECK(le64(m + 24) == 0 && le64(m + 32) == 0x5000 + 14 && le16(m + 40) == 0 && le16(m + 42) == 46);

    SECTION("completions");
    uint8_t c[32] = { 0 };
    struct bwfm_cmpl k;
    c[0] = BWFM_MSG_IOCTL_CMPLT;
    put32(c + 4, 71);
    put16(c + 8, (uint16_t)-23);
    put16(c + 12, 300);
    put16(c + 14, 9);
    CHECK(bwfm_msg_parse(c, 24, &k) && k.type == BWFM_MSG_IOCTL_CMPLT && k.request_id == 71 && k.status == -23);
    CHECK(k.len == 300 && k.trans_id == 9);
    c[0] = BWFM_MSG_WL_EVENT;
    CHECK(bwfm_msg_parse(c, 24, &k) && k.len == 300);
    c[0] = BWFM_MSG_FLOW_CREATE_CMPLT;
    put16(c + 8, 0);
    put16(c + 10, 2);
    CHECK(bwfm_msg_parse(c, 24, &k) && k.status == 0 && k.ring == 2);
    c[0] = BWFM_MSG_FLOW_DELETE_CMPLT;
    CHECK(bwfm_msg_parse(c, 24, &k) && k.ring == 2);
    c[0] = BWFM_MSG_RX_CMPLT;
    put16(c + 14, 1500);
    put16(c + 16, 8);
    CHECK(bwfm_msg_parse(c, 32, &k) && k.len == 1500 && k.offset == 8);
    CHECK(!bwfm_msg_parse(c, 16, &k));              /* too short for its type */
    c[0] = BWFM_MSG_TX_STATUS;
    put32(c + 4, 5);
    CHECK(bwfm_msg_parse(c, 16, &k) && k.request_id == 5);
    c[0] = BWFM_MSG_D2H_MAILBOX_DATA;
    put32(c + 12, BWFM_D2H_FWHALT);
    CHECK(bwfm_msg_parse(c, 24, &k) && k.data == BWFM_D2H_FWHALT);
    c[0] = 0x7F;
    CHECK(!bwfm_msg_parse(c, 24, &k));
    CHECK(!bwfm_msg_parse(c, 8, &k));
}

static void variables(void)
{
    SECTION("firmware variables");
    uint8_t b[16];
    CHECK(bwfm_var_pack_u32(b, sizeof b, "mpc", 0x01020304) == 8);
    CHECK(!memcmp(b, "mpc\0\x04\x03\x02\x01", 8));
    CHECK(bwfm_var_pack(b, sizeof b, "cur_etheraddr", NULL, 0) == 14 && !memcmp(b, "cur_etheraddr", 14));
    CHECK(bwfm_var_pack(b, sizeof b, "cur_etheraddr", "abc", 3) == 0);

    uint8_t mask[BWFM_EVENT_MASK_LEN];
    bwfm_event_mask(mask);
    CHECK(mask[0] == (1 | 1 << 3 | 1 << 5 | 1 << 6 | 1 << 7));      /* SET_SSID, AUTH, DEAUTH(_IND), ASSOC */
    CHECK(mask[1] == (1 << 3 | 1 << 4) && mask[2] == 1 && mask[3] == 1 << 1 && mask[8] == 1 << 5 && mask[17] == 0);

    uint8_t e[BWFM_ESCAN_PARAMS_LEN];
    bwfm_escan_params(e, 0x1234);
    CHECK(le32(e) == 1 && le16(e + 4) == 1 && le16(e + 6) == 0x1234 && le32(e + 8) == 0);
    CHECK(e[44] == 0xFF && e[49] == 0xFF && e[50] == 2 && e[51] == 0);
    CHECK(le32(e + 52) == 0xFFFFFFFF && le32(e + 64) == 0xFFFFFFFF && le32(e + 68) == 0);

    const uint8_t ssid[] = "home", bssid[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    uint8_t j[BWFM_JOIN_PARAMS_LEN];
    bwfm_join_params(j, ssid, 4, bssid);
    CHECK(le32(j) == 4 && !memcmp(j + 4, "home", 4) && j[8] == 0 && j[36] == 0xFF && j[37] == 0);
    CHECK(le32(j + 40) == 0xFFFFFFFF && le32(j + 52) == 0xFFFFFFFF && !memcmp(j + 56, bssid, 6) && le32(j + 64) == 0);
    uint8_t s[BWFM_SSID_PARAMS_LEN];
    uint8_t long_ssid[40];
    memset(long_ssid, 'x', sizeof long_ssid);
    bwfm_ssid_params(s, long_ssid, sizeof long_ssid, bssid);
    CHECK(le32(s) == 32 && s[35] == 'x' && !memcmp(s + 36, bssid, 6) && le32(s + 44) == 0);

    SECTION("keys");
    struct wifi_key key = { .group = false, .index = 0 };
    for (int i = 0; i < 16; i++) key.key[i] = (uint8_t)(0xA0 + i);
    uint8_t w[BWFM_WSEC_KEY_LEN];
    bwfm_wsec_key(w, &key, bssid);
    CHECK(le32(w) == 0 && le32(w + 4) == 16 && !memcmp(w + 8, key.key, 16) && w[24] == 0);
    CHECK(le32(w + 112) == 4 && le32(w + 116) == 0 && !memcmp(w + 156, bssid, 6));
    key.group = true;
    key.index = 1;
    bwfm_wsec_key(w, &key, bssid);
    CHECK(le32(w) == 1 && le32(w + 116) == 2 && w[156] == 0 && w[161] == 0);
}

static void channels(void)
{
    SECTION("channels");
    CHECK(bwfm_chanspec_freq(0x1006) == 2437);      /* 2.4 GHz, 20 MHz, channel 6 */
    CHECK(bwfm_chanspec_freq(0x100E) == 2484);
    CHECK(bwfm_chanspec_freq(0xD024) == 5180);      /* 5 GHz, 20 MHz, 36 */
    CHECK(bwfm_chanspec_freq(0xD926) == 5200);      /* 40 MHz around 38, upper half: 40 */
    CHECK(bwfm_chanspec_freq(0xD826) == 5180);      /* lower half: 36 */
    CHECK(bwfm_chanspec_freq(0xE22A) == 5220);      /* 80 MHz around 42, third 20: 44 */
    CHECK(bwfm_chanspec_freq(0xE32A) == 5240);
    CHECK(bwfm_chanspec_freq(0xE02A) == 5180);
    CHECK(bwfm_chanspec_freq(0x0006) == 0);         /* no bandwidth */
    CHECK(bwfm_chanspec_freq(0x1110) == 0);         /* a sideband on 20 MHz */
    CHECK(bwfm_chanspec_freq(0x100F) == 0);         /* no such 2.4 GHz channel */
    CHECK(bwfm_chanspec_freq(0x5024) == 0);         /* no such band */
}

/* An event frame as the firmware sends it */
static size_t event_frame(uint8_t *f, uint32_t type, uint32_t status, uint16_t flags, const uint8_t *data, uint32_t len)
{
    memset(f, 0, BWFM_EVENT_HEADER);
    be16(f + 12, 0x886C);
    f[19] = 0x00; f[20] = 0x10; f[21] = 0x18;
    be16(f + 22, 1);
    be16(f + 26, flags);
    be32(f + 28, type);
    be32(f + 32, status);
    be32(f + 36, 15);
    be32(f + 44, len);
    if (len) memcpy(f + BWFM_EVENT_HEADER, data, len);
    return BWFM_EVENT_HEADER + len;
}

static void events(void)
{
    SECTION("events");
    uint8_t f[256];
    struct bwfm_event ev;
    size_t n = event_frame(f, BWFM_E_LINK, 0, BWFM_EVENT_LINK_UP, (const uint8_t *)"abc", 3);
    CHECK(bwfm_event_parse(f, n, &ev) && ev.type == BWFM_E_LINK && ev.status == 0 && ev.reason == 15);
    CHECK(ev.flags == BWFM_EVENT_LINK_UP && ev.len == 3 && ev.data == f + BWFM_EVENT_HEADER);
    CHECK(bwfm_event_step(&ev, BWFM_LINK_JOINING) == BWFM_STEP_JOINED);
    CHECK(bwfm_event_step(&ev, BWFM_LINK_IDLE) == BWFM_STEP_NONE);
    CHECK(!bwfm_event_parse(f, n - 1, &ev));       /* data cut short */
    CHECK(!bwfm_event_parse(f, 40, &ev));
    f[13] = 0x6D;
    CHECK(!bwfm_event_parse(f, n, &ev));           /* another Ethernet type */
    n = event_frame(f, 200, 0, 0, NULL, 0);
    CHECK(!bwfm_event_parse(f, n, &ev));           /* no such event */
    n = event_frame(f, BWFM_E_LINK, 0, 0, NULL, 0);
    f[20] = 0x11;
    CHECK(!bwfm_event_parse(f, n, &ev));           /* another OUI */

    n = event_frame(f, BWFM_E_LINK, 0, 0, NULL, 0);                /* link down */
    CHECK(bwfm_event_parse(f, n, &ev));
    CHECK(bwfm_event_step(&ev, BWFM_LINK_UP) == BWFM_STEP_LINK_LOST);
    CHECK(bwfm_event_step(&ev, BWFM_LINK_JOINING) == BWFM_STEP_JOIN_FAILED);
    CHECK(bwfm_event_step(&ev, BWFM_LINK_IDLE) == BWFM_STEP_NONE);
    n = event_frame(f, BWFM_E_SET_SSID, 1, 0, NULL, 0);            /* join failed */
    CHECK(bwfm_event_parse(f, n, &ev) && bwfm_event_step(&ev, BWFM_LINK_JOINING) == BWFM_STEP_JOIN_FAILED);
    n = event_frame(f, BWFM_E_SET_SSID, 0, 0, NULL, 0);
    CHECK(bwfm_event_parse(f, n, &ev) && bwfm_event_step(&ev, BWFM_LINK_JOINING) == BWFM_STEP_NONE);
    n = event_frame(f, BWFM_E_DEAUTH_IND, 0, 0, NULL, 0);
    CHECK(bwfm_event_parse(f, n, &ev) && bwfm_event_step(&ev, BWFM_LINK_UP) == BWFM_STEP_LINK_LOST);
    n = event_frame(f, BWFM_E_ESCAN_RESULT, BWFM_E_STATUS_PARTIAL, 0, NULL, 0);
    CHECK(bwfm_event_parse(f, n, &ev) && bwfm_event_step(&ev, BWFM_LINK_IDLE) == BWFM_STEP_RESULTS);
    n = event_frame(f, BWFM_E_ESCAN_RESULT, BWFM_E_STATUS_SUCCESS, 0, NULL, 0);
    CHECK(bwfm_event_parse(f, n, &ev) && bwfm_event_step(&ev, BWFM_LINK_UP) == BWFM_STEP_SCAN_DONE);
}

static struct wifi_bss seen[4];
static unsigned nseen;
static void found(void *arg, const struct wifi_bss *b)
{
    (void)arg;
    if (nseen < 4) seen[nseen++] = *b;
}

static size_t bss_info(uint8_t *b, uint8_t last, uint16_t chanspec, int16_t rssi, size_t ies, uint32_t length)
{
    memset(b, 0, 128 + ies);
    put32(b, 109);
    put32(b + 4, length ? length : (uint32_t)(128 + ies));
    for (int i = 0; i < 6; i++) b[8 + i] = (uint8_t)(0x10 + i);
    b[13] = last;
    put16(b + 16, 0x0411);
    put16(b + 72, chanspec);
    put16(b + 78, (uint16_t)rssi);
    put16(b + 116, 128);
    put32(b + 120, (uint32_t)ies);
    for (size_t i = 0; i < ies; i++) b[128 + i] = (uint8_t)(0xE0 + i);
    return 128 + ies;
}

static void scan_results(void)
{
    SECTION("scan results");
    static uint8_t d[1024];
    size_t at = 12;
    at += bss_info(d + at, 1, 0x1006, -50, 10, 0);
    at += bss_info(d + at, 2, 0x0006, -60, 0, 0);                  /* no channel: left out */
    at += bss_info(d + at, 3, 0xD024, -300, 4, 0);
    at += bss_info(d + at, 4, 0xD024, 7, 0, 0);
    put32(d, (uint32_t)at);
    put16(d + 10, 4);
    nseen = 0;
    CHECK(bwfm_escan_results(d, at, found, NULL) == 3);
    CHECK(nseen == 3);
    CHECK(seen[0].bssid[0] == 0x10 && seen[0].bssid[5] == 1 && seen[0].freq == 2437 && seen[0].rssi == -50);
    CHECK(seen[0].capability == 0x0411 && seen[0].ies_len == 10 && seen[0].ies == d + 12 + 128 && seen[0].ies[9] == 0xE9);
    CHECK(seen[1].bssid[5] == 3 && seen[1].freq == 5180 && seen[1].rssi == -128 && seen[1].ies_len == 4);
    CHECK(seen[2].rssi == 0 && seen[2].ies_len == 0);

    put16(d + 10, 2);                               /* the count ends the walk */
    nseen = 0;
    CHECK(bwfm_escan_results(d, at, found, NULL) == 1 && nseen == 1);

    at = 12;
    at += bss_info(d + at, 1, 0x1006, -50, 0, 900);                /* longer than the data */
    put16(d + 10, 1);
    nseen = 0;
    CHECK(bwfm_escan_results(d, at, found, NULL) < 0 && nseen == 0);
    at = 12;
    at += bss_info(d + at, 1, 0x1006, -50, 0, 64);                 /* shorter than a bss_info */
    CHECK(bwfm_escan_results(d, at + 64, found, NULL) < 0);
    at = 12;
    at += bss_info(d + at, 1, 0x1006, -50, 8, 0);
    put32(d + 12 + 120, 200);                       /* elements past the end of their bss_info */
    nseen = 0;
    CHECK(bwfm_escan_results(d, at, found, NULL) == 0 && nseen == 0);
    CHECK(bwfm_escan_results(d, 8, found, NULL) < 0);
}

int main(void)
{
    chip();
    nvram();
    rings();
    messages();
    variables();
    channels();
    events();
    scan_results();
    return test_end("bwfm_test");
}
