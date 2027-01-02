/* MediaTek (Ralink) MT7601U, a USB 2.0 Wi-Fi adapter for 2.4 GHz, 802.11n with one stream (driver:
 * usb_mt7601u.c). This header has the chip's registers, the shared state of the driver's files, and the parts
 * that only shape bytes (usb_mt7601u_frame.c): what goes out on the bulk endpoints, what comes in, the firmware
 * file and the calibration in the chip's eFuse. Those have no USB in them and are tested on the build machine
 * (tests/host/mt7601u_test.c). See docs/drivers/wifi.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- registers (32 bits, little-endian) ---- */
#define MT_ASIC_VERSION         0x0000
#define MT_CMB_CTRL             0x0020
#define   MT_CMB_XTAL_RDY         (1u << 22)
#define   MT_CMB_PLL_LD           (1u << 23)
#define MT_EFUSE_CTRL           0x0024
#define MT_EFUSE_DATA0          0x0028
#define MT_WLAN_FUN_CTRL        0x0080
#define MT_WPDMA_GLO_CFG        0x0208
#define MT_FCE_DMA_ADDR         0x0230
#define MT_FCE_DMA_LEN          0x0234
#define MT_USB_DMA_CFG          0x0238
#define   MT_USB_AGG_EN           (1u << 21)
#define   MT_USB_RX_BULK_EN       (1u << 22)
#define   MT_USB_TX_BULK_EN       (1u << 23)
#define   MT_USB_TX_CLR           (1u << 19)
#define   MT_USB_RX_WL_DROP       (1u << 25)
#define MT_US_CYC_CFG           0x02a4
#define MT_PBF_SYS_CTRL         0x0400
#define MT_PBF_CFG              0x0404
#define MT_RF_CSR_CFG           0x0500
#define MT_RF_BYPASS_0          0x0504
#define MT_RF_SETTING_0         0x050c
#define MT_MCU_COM_REG0         0x0730
#define MT_MCU_COM_REG1         0x0734
#define MT_FCE_PSE_CTRL         0x0800
#define MT_FCE_CPU_DESC_IDX     0x09a8
#define MT_MAC_CSR0             0x1000
#define MT_MAC_SYS_CTRL         0x1004
#define   MT_MAC_ENABLE_TX        (1u << 2)
#define   MT_MAC_ENABLE_RX        (1u << 3)
#define MT_MAC_ADDR_DW0         0x1008
#define MT_MAC_BSSID_DW0        0x1010
#define MT_BBP_CSR_CFG          0x101c
#define MT_WCID_DROP            0x106c
#define MT_BEACON_TIME_CFG      0x1114
#define MT_MAC_STATUS           0x1200
#define MT_AUX_CLK_CFG          0x120c
#define MT_TX_PWR_CFG_0         0x1314
#define MT_TX_BAND_CFG          0x132c
#define MT_TXOP_CTRL_CFG        0x1340
#define MT_TX_ALC_CFG_0         0x13b0
#define MT_RX_FILTR_CFG         0x1400
#define MT_LEGACY_BASIC_RATE    0x1408
#define MT_HT_FBK_CFG0          0x1354
#define MT_LG_FBK_CFG0          0x135c
#define MT_RX_STA_CNT0          0x1700
#define MT_TX_STA_CNT0          0x170c
#define MT_WCID_ADDR(n)         (0x1800 + (n) * 8)
#define MT_WCID_KEY(n)          (0x8000 + (n) * 32)
#define MT_WCID_IV(n)           (0xa000 + (n) * 8)
#define MT_WCID_ATTR(n)         (0xa800 + (n) * 4)
#define MT_SKEY(i)              (0xac00 + (i) * 32)         /* the group keys of the first BSS */
#define MT_SKEY_MODE            0xb000

#define MT_WCIDS                128
#define MT_WCID_AP              1       /* the access point; 0 is never used */
#define MT_WCID_NONE            0xff    /* frames sent without a key */
#define MT_CIPHER_CCMP          4

/* ---- what the MCU is told (vendor requests on endpoint 0, and commands on the first bulk OUT endpoint) ---- */
enum { MT_VEND_DEV_MODE = 1, MT_VEND_WRITE = 2, MT_VEND_MULTI_READ = 7, MT_VEND_WRITE_FCE = 0x42 };
enum { MT_CMD_FUN_SET = 1, MT_CMD_BURST_WRITE = 8, MT_CMD_RANDOM_WRITE = 12, MT_CMD_CALIBRATE = 31 };
enum { MT_CAL_R = 1, MT_CAL_LOFT = 4, MT_CAL_TXIQ = 5, MT_CAL_BW = 6, MT_CAL_DPD = 7, MT_CAL_RXIQ = 8,
       MT_CAL_TXDCOC = 9 };
#define MT_MEM_WLAN             0x00410000u     /* address spaces of RANDOM_WRITE and BURST_WRITE */
#define MT_MEM_BBP              0x40000000u
#define MT_MEM_RF               0x80000000u
#define MT_CMD_MAX              192             /* the payload of one command */

/* ---- the firmware file: a header, then the instruction memory (its first 64 bytes are the vector block
 * the MCU starts from, sent last) and the data memory ---- */
#define MT_FW_HEADER            32
#define MT_FW_IVB               64
#define MT_FW_DLM_ADDR          0x80000
#define MT_FW_CHUNK             0x3800
struct mtu_fw {
    const uint8_t *ivb, *ilm, *dlm;     /* ilm: after the vector block, loaded at MT_FW_IVB */
    uint32_t ilm_len, dlm_len;
    uint16_t version, build;
};
bool mtu_fw_parse(const uint8_t *file, size_t len, struct mtu_fw *out);
/* the firmware file itself (usb_mt7601u_fw.c) */
extern const uint8_t mtu_firmware[], mtu_firmware_end[];

/* ---- what the eFuse holds (256 bytes of it are read) ---- */
#define MT_EEPROM_SIZE          256
struct mtu_cal {
    uint8_t mac[6];
    uint8_t freq_offset;                /* RF bank 0 register 12 */
    int8_t  lna_gain, rssi_offset;
    uint8_t ref_temp;
    uint8_t chan_power[14];             /* TX_ALC_CFG_0 for channels 1 to 14 */
    int8_t  cck_power[2], ofdm_power[2];    /* TX_PWR_CFG_0, in steps of 0.5 dB */
    uint32_t power_by_rate[5];          /* TX_PWR_CFG_0..4; ~0: leave the register */
};
/* max_power: the limit in TX_ALC_CFG_0 */
void mtu_cal_parse(const uint8_t ee[MT_EEPROM_SIZE], uint8_t max_power, struct mtu_cal *out);
/* the signal of a received frame in dBm, from the gain and antenna bytes of its RX descriptor */
int8_t mtu_rssi(const struct mtu_cal *c, uint8_t gain, uint8_t ant, uint16_t rate);
/* TX_PWR_CFG_0 for a channel (14 needs less on CCK) */
uint32_t mtu_power_cfg0(const struct mtu_cal *c, unsigned channel);

/* ---- sending ---- */
#define MT_TXINFO               4
#define MT_TXWI                 20
#define MT_TX_TAIL              4       /* zeros after the padded frame */
#define MT_TX_MAX               (MT_TXINFO + MT_TXWI + 2346 + 3 + MT_TX_TAIL)
#define MT_RATE_CCK_1M          0x0000
#define MT_RATE_OFDM(i)         (0x4000 | (i))      /* 6, 9, 12, 18, 24, 36, 48, 54 Mbit/s */
/* One 802.11 frame for the air, as the bulk transfer that carries it; returns its length. key: the hardware
 * encrypts it with the key of this WCID (the frame has its Protected bit); otherwise it goes out as it is. */
size_t mtu_tx_frame(uint8_t *out, const uint8_t *frame, size_t len, uint8_t wcid, bool key, uint16_t rate);
/* A command to the MCU; returns the transfer's length. seq: 1 to 15 when an answer is wanted, otherwise 0. */
size_t mtu_tx_command(uint8_t *out, uint8_t cmd, uint8_t seq, const uint8_t *payload, size_t len);
/* The firmware piece at data as the transfer that carries it to the MCU's memory */
size_t mtu_tx_firmware(uint8_t *out, const uint8_t *data, size_t len);
/* The answer to command seq, read from the second bulk IN endpoint: true if it says done */
bool mtu_command_done(const uint8_t *in, size_t len, uint8_t seq);

/* ---- receiving: one bulk transfer holds one or more frames ---- */
#define MT_RX_BUF               (32 * 1024)
#define MT_RX_AGG_KB            28      /* the chip ends a transfer before it would pass this size */
struct mtu_rx {
    uint8_t *frame;                     /* the 802.11 frame, without FCS; the CCMP header removed if decrypted */
    size_t   len;
    int8_t   rssi;
};
/* The PN replay counters (IEEE 802.11-2020 12.5.3.4.4): the last packet number taken with each key */
struct mtu_replay {
    uint64_t pairwise, group[4];
};
/* The length of the segment at p, 0 if there is none (the rest of the transfer is not looked at) */
size_t mtu_rx_segment(const uint8_t *p, size_t left);
/* The frame in one segment, rearranged in place. False: drop it (damaged, failed decryption, a replay, or
 * protected and not decrypted). */
bool mtu_rx_frame(uint8_t *seg, size_t len, const struct mtu_cal *c, struct mtu_replay *r, struct mtu_rx *out);
