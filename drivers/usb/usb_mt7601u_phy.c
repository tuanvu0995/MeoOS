/* The MT7601U from power-on to a radio that receives: the MAC, baseband (BBP) and RF registers, the calibrations
 * the MCU runs, and the switch to a channel. 20 MHz channels only; no temperature compensation while running
 * (the baseband is set up for normal temperature). The register values are the chip's, as its vendor driver and
 * Linux's mt7601u set them. */
#include "kernel.h"
#include "usb_mt7601u_dev.h"
#include <string.h>

#define RF_KICK         (1u << 31)
#define RF_WRITE        (1u << 30)
#define BBP_READ        (1u << 16)
#define BBP_BUSY        (1u << 17)
#define BBP_RW_MODE     (1u << 19)

/* ---- the MAC: (register, value) ---- */
static const struct mtu_pair mac_init[] = {
    { 0x1408, 0x0000013f }, { 0x140c, 0x00008003 }, { 0x1004, 0x00000000 }, { 0x1400, 0x00017f97 },
    { 0x1104, 0x00000209 }, { 0x1330, 0x00000000 }, { 0x1334, 0x00080606 }, { 0x1350, 0x00001020 },
    { 0x1348, 0x000a2090 }, { 0x1018, 0x00003fff }, { 0x0408, 0x1fbf1f1f }, { 0x040c, 0x0000009f },
    { 0x134c, 0x47d01f0f }, { 0x1404, 0x00000013 }, { 0x1364, 0x05740003 }, { 0x1368, 0x05740003 },
    { 0x1370, 0x03f44084 }, { 0x1374, 0x01744004 }, { 0x1378, 0x03f44084 }, { 0x136c, 0x01744004 },
    { 0x1340, 0x0000583f }, { 0x1344, 0x01092b20 }, { 0x1380, 0x002400ca }, { 0x1608, 0x00000002 },
    { 0x1100, 0x33a41010 }, { 0x1204, 0x00000000 }, { 0x150c, 0x00000001 },
    /* this chip */
    { 0x0250, 0x00006050 }, { 0x041c, 0x18100800 }, { 0x0420, 0x38302820 }, { 0x0424, 0x58504840 },
    { 0x0428, 0x78706860 }, { 0x0400, 0x00080c00 }, { 0x0404, 0x7f723c1f }, { 0x0800, 0x00000001 },
    { 0x0a38, 0x00000000 }, { 0x13a0, 0x003b0005 }, { 0x13a8, 0x00006900 }, { 0x13c0, 0x00000400 },
    { 0x13c8, 0x00060006 }, { 0x1330, 0x00000402 }, { 0x1334, 0x00000000 }, { 0x1338, 0x00000000 },
    { 0x0260, 0x00000000 }, { 0x0808, 0x0000030f }, { 0x0804, 0x00256f0f },
    /* rate fallback for legacy rates, for the hardware's retries */
    { 0x1354, 0x65432100 }, { 0x1358, 0xedcba980 }, { 0x135c, 0xedcba988 }, { 0x1360, 0x00002100 },
};

/* ---- the baseband: (register, value), written in this order ---- */
static const uint8_t bbp_init[][2] = {
    { 65, 0x2c }, { 66, 0x38 }, { 68, 0x0b }, { 69, 0x12 }, { 70, 0x0a }, { 73, 0x10 }, { 81, 0x37 }, { 82, 0x62 },
    { 83, 0x6a }, { 84, 0x99 }, { 86, 0x00 }, { 91, 0x04 }, { 92, 0x00 }, { 103, 0x00 }, { 105, 0x05 }, { 106, 0x35 },
    /* this chip */
    { 1, 0x04 }, { 4, 0x40 }, { 20, 0x06 }, { 31, 0x08 }, { 178, 0xff },
    { 66, 0x14 }, { 68, 0x8b }, { 69, 0x12 }, { 70, 0x09 }, { 73, 0x11 }, { 75, 0x60 }, { 76, 0x44 }, { 84, 0x9a },
    { 86, 0x38 }, { 91, 0x07 }, { 92, 0x02 },
    { 99, 0x50 }, { 101, 0x00 }, { 103, 0xc0 }, { 104, 0x92 }, { 105, 0x3c }, { 106, 0x03 }, { 128, 0x12 },
    { 142, 0x04 }, { 143, 0x37 }, { 142, 0x03 }, { 143, 0x99 },
    { 160, 0xeb }, { 161, 0xc4 }, { 162, 0x77 }, { 163, 0xf9 }, { 164, 0x88 }, { 165, 0x80 }, { 166, 0xff }, { 167, 0xe4 },
    /* the AGC registers behind 195 (index) and 196 (value) */
    { 195, 0x00 }, { 196, 0x00 }, { 195, 0x01 }, { 196, 0x04 }, { 195, 0x02 }, { 196, 0x20 }, { 195, 0x03 }, { 196, 0x0a },
    { 195, 0x06 }, { 196, 0x16 }, { 195, 0x07 }, { 196, 0x05 }, { 195, 0x08 }, { 196, 0x37 }, { 195, 0x0a }, { 196, 0x15 },
    { 195, 0x0b }, { 196, 0x17 }, { 195, 0x0c }, { 196, 0x06 }, { 195, 0x0d }, { 196, 0x09 }, { 195, 0x0e }, { 196, 0x05 },
    { 195, 0x0f }, { 196, 0x09 }, { 195, 0x10 }, { 196, 0x20 }, { 195, 0x20 }, { 196, 0x17 }, { 195, 0x21 }, { 196, 0x06 },
    { 195, 0x22 }, { 196, 0x09 }, { 195, 0x23 }, { 196, 0x17 }, { 195, 0x24 }, { 196, 0x06 }, { 195, 0x25 }, { 196, 0x09 },
    { 195, 0x26 }, { 196, 0x17 }, { 195, 0x27 }, { 196, 0x06 }, { 195, 0x28 }, { 196, 0x09 }, { 195, 0x29 }, { 196, 0x05 },
    { 195, 0x2a }, { 196, 0x09 }, { 195, 0x80 }, { 196, 0x8b }, { 195, 0x81 }, { 196, 0x12 }, { 195, 0x82 }, { 196, 0x09 },
    { 195, 0x83 }, { 196, 0x17 }, { 195, 0x84 }, { 196, 0x11 }, { 195, 0x85 }, { 196, 0x00 }, { 195, 0x86 }, { 196, 0x00 },
    { 195, 0x87 }, { 196, 0x18 }, { 195, 0x88 }, { 196, 0x60 }, { 195, 0x89 }, { 196, 0x44 }, { 195, 0x8a }, { 196, 0x8b },
    { 195, 0x8b }, { 196, 0x8b }, { 195, 0x8c }, { 196, 0x8b }, { 195, 0x8d }, { 196, 0x8b }, { 195, 0x8e }, { 196, 0x09 },
    { 195, 0x8f }, { 196, 0x09 }, { 195, 0x90 }, { 196, 0x09 }, { 195, 0x91 }, { 196, 0x09 }, { 195, 0x92 }, { 196, 0x11 },
    { 195, 0x93 }, { 196, 0x11 }, { 195, 0x94 }, { 196, 0x11 }, { 195, 0x95 }, { 196, 0x11 },
    { 47, 0x80 }, { 60, 0x80 }, { 150, 0xd2 }, { 151, 0x32 }, { 152, 0x23 }, { 153, 0x41 }, { 154, 0x00 }, { 155, 0x4f },
    { 253, 0x7e }, { 195, 0x30 }, { 196, 0x32 }, { 195, 0x31 }, { 196, 0x23 }, { 195, 0x32 }, { 196, 0x45 },
    { 195, 0x35 }, { 196, 0x4a }, { 195, 0x36 }, { 196, 0x5a }, { 195, 0x37 }, { 196, 0x5a },
    /* normal temperature, 20 MHz */
    { 75, 0x60 }, { 92, 0x02 }, { 178, 0xff }, { 195, 0x88 }, { 196, 0x60 },
    { 69, 0x12 }, { 91, 0x07 }, { 195, 0x23 }, { 196, 0x17 }, { 195, 0x24 }, { 196, 0x06 }, { 195, 0x81 }, { 196, 0x12 },
    { 195, 0x83 }, { 196, 0x17 },
};

/* ---- the RF: runs of consecutive registers as bank, first register, count, values ---- */
static const uint8_t rf_init[] = {
    0, 0, 12, 0x02, 0x01, 0x11, 0xff, 0x0a, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21,
    0, 13, 32, 0x00, 0x7c, 0x22, 0x80, 0x99, 0x99, 0x09, 0x50, 0xb0, 0x00, 0xc5, 0xfc, 0x40, 0x4d, 0x02, 0x72, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x23, 0x01, 0x00, 0x00, 0x00, 0x20, 0x00, 0xd0, 0x1b, 0x02, 0x00,
    4, 0, 50, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x5b, 0x52, 0xb6, 0x57, 0x33, 0x22, 0x3d, 0x3e, 0x13, 0x22,
    0x23, 0x02, 0xa4, 0x01, 0x12, 0x80, 0xb3, 0x00, 0x00, 0x00, 0x00, 0x18, 0xee, 0x6b, 0x31, 0x5d, 0x00, 0x96, 0x55,
    0x08, 0xbb, 0xb3, 0xb3, 0x03, 0x00, 0x00, 0xc5, 0xc5, 0xc5, 0x07, 0xa8, 0xef, 0x1a,
    4, 54, 10, 0x07, 0xa7, 0xcc, 0x14, 0x07, 0xa8, 0xd7, 0x10, 0x1c, 0x00,
    5, 0, 36, 0x47, 0x00, 0x00, 0x08, 0x04, 0x20, 0x3a, 0x3a, 0x00, 0x00, 0x10, 0x10, 0x10, 0x10, 0x10, 0x20, 0x22,
    0x7c, 0x00, 0x00, 0x00, 0xf1, 0x11, 0x02, 0x41, 0x20, 0x00, 0xd7, 0xa2, 0x20, 0x49, 0x20, 0x04, 0xf1, 0xa1, 0x01,
    5, 41, 23, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x31, 0x31, 0x0a, 0x02, 0x00, 0x00,
};

/* RF bank 0 registers 17 to 20 for channels 1 to 14 (the synthesizer) */
static const uint8_t freq_plan[14][4] = {
    { 0x99, 0x99, 0x09, 0x50 }, { 0x46, 0x44, 0x0a, 0x50 }, { 0xec, 0xee, 0x0a, 0x50 }, { 0x99, 0x99, 0x0b, 0x50 },
    { 0x46, 0x44, 0x08, 0x51 }, { 0xec, 0xee, 0x08, 0x51 }, { 0x99, 0x99, 0x09, 0x51 }, { 0x46, 0x44, 0x0a, 0x51 },
    { 0xec, 0xee, 0x0a, 0x51 }, { 0x99, 0x99, 0x0b, 0x51 }, { 0x46, 0x44, 0x08, 0x52 }, { 0xec, 0xee, 0x08, 0x52 },
    { 0x99, 0x99, 0x09, 0x52 }, { 0x33, 0x33, 0x0b, 0x52 },
};

#define TEMP_SLOPE      39

/* ---- RF and baseband registers, through the MAC's indirect ones ---- */
static int rf_wr(unsigned bank, unsigned reg, uint8_t v)
{
    if (mtu_poll(MT_RF_CSR_CFG, RF_KICK, 0, 10)) return -1;
    return mtu_wr(MT_RF_CSR_CFG, v | reg << 8 | bank << 14 | RF_WRITE | RF_KICK);
}

static int rf_rr(unsigned bank, unsigned reg)
{
    uint32_t v;
    if (mtu_poll(MT_RF_CSR_CFG, RF_KICK, 0, 10) || mtu_wr(MT_RF_CSR_CFG, reg << 8 | bank << 14 | RF_KICK) ||
        mtu_poll(MT_RF_CSR_CFG, RF_KICK, 0, 10) || mtu_rr(MT_RF_CSR_CFG, &v))
        return -1;
    return ((v >> 8) & 0x3f) == reg && ((v >> 14) & 0xf) == bank ? (int)(v & 0xff) : -1;
}

static int bbp_wr(unsigned reg, uint8_t v)
{
    if (mtu_poll(MT_BBP_CSR_CFG, BBP_BUSY, 0, 10)) return -1;
    return mtu_wr(MT_BBP_CSR_CFG, v | reg << 8 | BBP_RW_MODE | BBP_BUSY);
}

static int bbp_rr(unsigned reg)
{
    uint32_t v;
    if (mtu_poll(MT_BBP_CSR_CFG, BBP_BUSY, 0, 10) || mtu_wr(MT_BBP_CSR_CFG, reg << 8 | BBP_RW_MODE | BBP_BUSY | BBP_READ) ||
        mtu_poll(MT_BBP_CSR_CFG, BBP_BUSY, 0, 10) || mtu_rr(MT_BBP_CSR_CFG, &v))
        return -1;
    return ((v >> 8) & 0xff) == reg ? (int)(v & 0xff) : -1;
}

static int bbp_rmw(unsigned reg, uint8_t mask, uint8_t v)
{
    int old = bbp_rr(reg);
    return old < 0 ? -1 : bbp_wr(reg, (uint8_t)((old & ~mask) | v));
}

/* (register, value) pairs of the baseband, or one RF bank: the MCU writes up to 24 at a time */
static int pairs8(uint32_t space, const uint8_t (*p)[2], unsigned n)
{
    struct mtu_pair buf[24];
    for (unsigned i = 0; i < n; ) {
        unsigned k = 0;
        for (; k < 24 && i < n; k++, i++) buf[k] = (struct mtu_pair){ p[i][0], p[i][1] };
        if (mtu_pairs(space, buf, k)) return -1;
    }
    return 0;
}

static int rf_tables(void)
{
    for (size_t i = 0; i < sizeof(rf_init); ) {
        unsigned bank = rf_init[i], first = rf_init[i + 1], n = rf_init[i + 2];
        uint8_t pairs[64][2];
        for (unsigned k = 0; k < n; k++) {
            pairs[k][0] = (uint8_t)(first + k);
            pairs[k][1] = rf_init[i + 3 + k];
        }
        if (pairs8(MT_MEM_RF | bank << 16, (const uint8_t (*)[2])pairs, n)) return -1;
        i += 3 + n;
    }
    return 0;
}

/* ---- calibration ---- */
static int read_temperature(int8_t *out)
{
    uint32_t setting, bypass;
    if (mtu_rr(MT_RF_SETTING_0, &setting) || mtu_rr(MT_RF_BYPASS_0, &bypass)) return -1;
    mtu_wr(MT_RF_BYPASS_0, 0);
    mtu_wr(MT_RF_SETTING_0, 0x10);
    mtu_wr(MT_RF_BYPASS_0, 0x10);
    int r47 = bbp_rr(47);
    if (r47 < 0) return -1;
    bbp_wr(47, (uint8_t)(r47 | 0x10));
    bbp_wr(22, 0x40);
    for (int i = 0; i < 100 && (r47 = bbp_rr(47)) >= 0 && (r47 & 0x10); i++) {}
    bbp_wr(47, (uint8_t)((r47 & ~7) | 4));         /* what register 49 shows: the temperature */
    platform_delay_us(600);
    int t = bbp_rr(49);
    bbp_wr(22, 0);
    int r21 = bbp_rr(21);
    if (r21 >= 0) {
        bbp_wr(21, (uint8_t)(r21 | 2));
        bbp_wr(21, (uint8_t)(r21 & ~2));
    }
    mtu_wr(MT_RF_BYPASS_0, 0);
    mtu_wr(MT_RF_SETTING_0, setting);
    mtu_wr(MT_RF_BYPASS_0, bypass);
    if (t < 0) return -1;
    *out = (int8_t)t;
    return 0;
}

/* the receiver's DC offset */
static void rxdc_calibrate(void)
{
    static const uint8_t intro[][2] = { { 158, 0x8d }, { 159, 0xfc }, { 158, 0x8c }, { 159, 0x4c } };
    static const uint8_t outro[][2] = { { 158, 0x8d }, { 159, 0xe0 } };
    uint32_t ctrl;
    if (mtu_rr(MT_MAC_SYS_CTRL, &ctrl)) return;
    mtu_wr(MT_MAC_SYS_CTRL, MT_MAC_ENABLE_RX);
    pairs8(MT_MEM_BBP, intro, 4);
    for (int i = 0; i < 20; i++) {
        platform_delay_us(400);
        bbp_wr(158, 0x8c);
        if (bbp_rr(159) == 0x0c) break;
    }
    mtu_wr(MT_MAC_SYS_CTRL, 0);
    pairs8(MT_MEM_BBP, outro, 2);
    mtu_wr(MT_MAC_SYS_CTRL, ctrl);
}

/* the 20 MHz filter: cal for the start-up calibration, otherwise for a channel */
static int bw_filter(bool cal)
{
    uint32_t filter = cal ? 0 : 0x10000;
    return mtu_calibrate(MT_CAL_BW, filter | 1) || mtu_calibrate(MT_CAL_BW, filter) ? -1 : 0;
}

static int vco_calibrate(void)
{
    int r4;
    if (rf_wr(0, 4, 0x0a) || rf_wr(0, 5, 0x20) || (r4 = rf_rr(0, 4)) < 0 || rf_wr(0, 4, (uint8_t)(r4 | 0x80))) return -1;
    task_sleep(2);
    return 0;
}

static int calibrate(void)
{
    int8_t raw;
    uint32_t ctrl;
    if (read_temperature(&raw) || mtu_rr(MT_MAC_SYS_CTRL, &ctrl)) return -1;
    int temp = (raw - (int8_t)mtu.cal.ref_temp) * TEMP_SLOPE;
    int r4;
    if (mtu_calibrate(MT_CAL_R, 0) || (r4 = rf_rr(0, 4)) < 0 || rf_wr(0, 4, (uint8_t)(r4 | 0x80))) return -1;
    task_sleep(2);
    if (mtu_calibrate(MT_CAL_TXDCOC, 0)) return -1;
    rxdc_calibrate();
    if (bw_filter(true) || mtu_calibrate(MT_CAL_LOFT, 0) || mtu_calibrate(MT_CAL_TXIQ, 0) ||
        mtu_calibrate(MT_CAL_RXIQ, 0) || mtu_calibrate(MT_CAL_DPD, (uint32_t)temp))
        return -1;
    rxdc_calibrate();
    return mtu_wr(MT_MAC_SYS_CTRL, ctrl);
}

/* ---- the eFuse ---- */
static int efuse_read(unsigned addr, uint8_t *out)
{
    uint32_t v;
    if (mtu_rr(MT_EFUSE_CTRL, &v)) return -1;
    v = (v & ~(0x3ffu << 16 | 3u << 6)) | (addr & ~15u) << 16 | 1u << 30;
    if (mtu_wr(MT_EFUSE_CTRL, v) || mtu_poll(MT_EFUSE_CTRL, 1u << 30, 0, 1000) || mtu_rr(MT_EFUSE_CTRL, &v)) return -1;
    if ((v & 0x3f) == 0x3f) {                           /* not in the usage map: unwritten */
        memset(out, 0xff, 16);
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        if (mtu_rr(MT_EFUSE_DATA0 + 4 * i, &v)) return -1;
        out[4 * i] = (uint8_t)v;
        out[4 * i + 1] = (uint8_t)(v >> 8);
        out[4 * i + 2] = (uint8_t)(v >> 16);
        out[4 * i + 3] = (uint8_t)(v >> 24);
    }
    return 0;
}

static int read_calibration(void)
{
    uint8_t ee[MT_EEPROM_SIZE];
    uint32_t alc;
    for (unsigned a = 0; a < MT_EEPROM_SIZE; a += 16)
        if (efuse_read(a, ee + a)) return -1;
    if (mtu_rr(MT_TX_ALC_CFG_0, &alc)) return -1;
    mtu_cal_parse(ee, (uint8_t)((alc >> 16) & 0x3f), &mtu.cal);
    const uint8_t *m = mtu.cal.mac;
    if (mtu_wr(MT_MAC_ADDR_DW0, (uint32_t)m[0] | m[1] << 8 | m[2] << 16 | (uint32_t)m[3] << 24) ||
        mtu_wr(MT_MAC_ADDR_DW0 + 4, m[4] | m[5] << 8 | 0xffu << 16))
        return -1;
    uint32_t cfg[5];
    for (int i = 0; i < 5; i++) {
        if (mtu.cal.power_by_rate[i] != 0xffffffffu) mtu_wr(MT_TX_PWR_CFG_0 + 4 * i, mtu.cal.power_by_rate[i]);
        if (mtu_rr(MT_TX_PWR_CFG_0 + 4 * i, &cfg[i])) return -1;
    }
    /* the power of the highest rates goes into two more registers */
    mtu_wr(0x13d4, (cfg[1] & 0xff00) >> 8 | (cfg[2] & 0xff00) << 8);
    return mtu_wr(0x13dc, (cfg[4] & 0xff00) >> 8);
}

/* ---- start-up ---- */
static int asic_ready(void)
{
    for (int i = 0; i < 100; i++) {
        uint32_t v;
        if (!mtu_rr(MT_MAC_CSR0, &v) && v && v != 0xffffffffu) return 0;
        task_sleep(10);
    }
    return -1;
}

static int step(const char *what, int r)
{
    if (r) kprintf("[mt7601u] start failed at %s\n", what);
    return r;
}

int mtu_hw_start(void)
{
    uint32_t v;
    if (step("version", asic_ready() || mtu_rr(MT_ASIC_VERSION, &v) || (v >> 16) != 0x7601)) return -1;
    /* power and clock for the radio */
    if (mtu_rr(MT_WLAN_FUN_CTRL, &v)) return -1;
    if (mtu_wr(MT_WLAN_FUN_CTRL, v | 3)) return -1;
    if (step("PLL", mtu_poll(MT_CMB_CTRL, MT_CMB_XTAL_RDY | MT_CMB_PLL_LD, MT_CMB_XTAL_RDY | MT_CMB_PLL_LD, 20)))
        return -1;
    if (step("firmware", asic_ready() || mtu_load_firmware())) return -1;
    if (step("DMA idle", mtu_poll(MT_WPDMA_GLO_CFG, 0xa, 0, 100) || asic_ready())) return -1;
    mtu_wr(MT_MAC_SYS_CTRL, 3);                         /* reset the MAC registers and the baseband */
    mtu_wr(MT_USB_DMA_CFG, 0);
    task_sleep(1);
    mtu_wr(MT_MAC_SYS_CTRL, 0);
    /* frames come in aggregated: one transfer holds several of them */
    v = 0x80 | MT_RX_AGG_KB << 8 | MT_USB_AGG_EN | MT_USB_RX_BULK_EN | MT_USB_TX_BULK_EN;
    mtu_wr(MT_USB_DMA_CFG, v);
    mtu_wr(MT_USB_DMA_CFG, v | MT_USB_RX_WL_DROP);
    mtu_wr(MT_USB_DMA_CFG, v);
    static const uint8_t queues[8] = { 1, 0, 0, 0, 1, 0, 0, 0 };     /* answers to commands on the second IN */
    if (step("commands", mtu_command(MT_CMD_FUN_SET, queues, 8, false))) return -1;
    if (step("MAC", mtu_pairs(MT_MEM_WLAN, mac_init, sizeof(mac_init) / sizeof(mac_init[0])) ||
                    mtu_wr(MT_AUX_CLK_CFG, 0) || mtu_poll(MT_MAC_STATUS, 3, 0, 100)))
        return -1;
    int r = -1;
    for (int i = 0; i < 20 && (r = bbp_rr(0)) >= 0 && (r == 0 || r == 0xff); i++) {}
    if (step("baseband", r <= 0 || r == 0xff || pairs8(MT_MEM_BBP, bbp_init, sizeof(bbp_init) / 2))) return -1;
    /* no station, no keys: every WCID matches nothing */
    static uint32_t words[2 * MT_WCIDS];
    for (int i = 0; i < MT_WCIDS; i++) { words[2 * i] = 0xffffffffu; words[2 * i + 1] = 0x00ffffffu; }
    if (step("WCID", mtu_burst(MT_WCID_ADDR(0), words, 2 * MT_WCIDS))) return -1;
    memset(words, 0, 16);
    if (mtu_burst(MT_SKEY_MODE, words, 4)) return -1;
    for (int i = 0; i < 2 * MT_WCIDS; i++) words[i] = 1;
    if (mtu_burst(MT_WCID_ATTR(0), words, 2 * MT_WCIDS)) return -1;
    mtu_rmw(MT_BEACON_TIME_CFG, 0x1f0000, 0);           /* no beacons, no TSF sync */
    mtu_rmw(MT_US_CYC_CFG, 0xff, 0x1e);
    if (step("eFuse", read_calibration())) return -1;
    if (step("RF", rf_wr(0, 12, mtu.cal.freq_offset) || rf_tables())) return -1;
    if (step("calibration", calibrate())) return -1;
    /* one antenna, one DAC, the control channel alone */
    bbp_rmw(3, 0x18, 0);
    bbp_rmw(1, 0x18, 0);
    mtu_rmw(MT_TX_BAND_CFG, 1, 0);
    bbp_rmw(3, 0x20, 0);
    bbp_rmw(4, 0x18, 0);
    if (step("channel", mtu_set_channel(1))) return -1;
    mtu_wr(MT_MAC_SYS_CTRL, MT_MAC_ENABLE_TX);
    mtu_poll(MT_WPDMA_GLO_CFG, 0xa, 0, 200);
    return mtu_wr(MT_MAC_SYS_CTRL, MT_MAC_ENABLE_TX | MT_MAC_ENABLE_RX);
}

int mtu_set_channel(unsigned ch)
{
    if (ch < 1 || ch > 14) return -1;
    if (ch == mtu.channel) return 0;
    const struct mtu_cal *c = &mtu.cal;
    uint8_t rf[4][2], lna = (uint8_t)(0x37 - c->lna_gain);
    for (int i = 0; i < 4; i++) { rf[i][0] = (uint8_t)(17 + i); rf[i][1] = freq_plan[ch - 1][i]; }
    const uint8_t gain[3][2] = { { 62, lna }, { 63, lna }, { 64, lna } };
    if (pairs8(MT_MEM_RF, (const uint8_t (*)[2])rf, 4) || mtu_rmw(MT_TX_ALC_CFG_0, 0x3f3f, c->chan_power[ch - 1] & 0x3f) ||
        pairs8(MT_MEM_BBP, gain, 3) || vco_calibrate() || bbp_rmw(4, 0x18, 0) || bw_filter(false))
        return -1;
    if (ch == 14) { bbp_wr(4, 0x60); bbp_wr(178, 0); }
    else { bbp_rmw(4, 0x20, 0); bbp_wr(178, 0xff); }
    mtu_wr(MT_TX_PWR_CFG_0, mtu_power_cfg0(c, ch));
    bbp_wr(66, (uint8_t)((c->lna_gain - 8) * 2 + 0x34));    /* the receiver's gain starts from its default */
    mtu.channel = (uint8_t)ch;
    return 0;
}

