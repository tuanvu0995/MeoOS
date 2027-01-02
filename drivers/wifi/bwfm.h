/* Broadcom BCM43602, a full-MAC PCIe Wi-Fi chip (PCI 14E4:43BA; the MacBook Pro 13 of early 2015), driven by
 * bwfm.c. Written from OpenBSD's bwfm(4) (ISC licence, NOTICE.md). The chip runs its own firmware, which the driver
 * uploads into the chip's RAM; after that the two talk through rings in host memory ("msgbuf") and the firmware
 * does scans, joins and encryption, the host only the WPA2 handshake.
 *
 * This header has the chip's registers and the parts that only shape bytes, with no PCI in them, tested on the
 * build machine (tests/host/bwfm_test.c): bwfm_chip.c (the chip's backplane: its cores, their resets, the RAM
 * size, the NVRAM text) and bwfm_msg.c (the rings, the messages on them, firmware variables, scan results,
 * events). See docs/drivers/wifi.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "wifi_drv.h"

/* ---- PCI ---- */
#define BWFM_CFG_BAR0_WINDOW    0x80        /* config space: the 4 KB of the backplane that BAR0 0x0000 shows */
#define BWFM_CFG_LINK_CTRL      0xBC        /* PCIe link control; bits 0-1: ASPM */
#define BWFM_BAR0_WINDOW_SIZE   0x1000
#define BWFM_BAR0_PCIE2         0x2000      /* BAR0: the PCIe core's registers, whatever the window shows */
#define BWFM_PCIE2_INTMASK      0x024
#define BWFM_PCIE2_MAILBOXINT   0x048
#define BWFM_PCIE2_MAILBOXMASK  0x04C
#define   BWFM_MB_FN0             0x00000300u   /* mailbox data from the firmware */
#define   BWFM_MB_D2H_DB          0x00FF0000u   /* doorbells: a completion ring has news */
#define BWFM_PCIE2_CONFIGADDR   0x120
#define BWFM_PCIE2_CONFIGDATA   0x124
#define BWFM_PCIE2_H2D_MAILBOX_0 0x140      /* doorbell: a submission ring has news */
#define BWFM_PCIE2_H2D_MAILBOX_1 0x144      /* the host is ready (BWFM_SHARED_HOSTRDY_DB1) */
#define BWFM_PCIE2_BAR2_CONFIG  0x4E0       /* the TCM window behind BAR2, rewritten as OpenBSD does */

/* ---- backplane ---- */
#define BWFM_CHIP_BASE          0x18000000u /* chipcommon */
#define BWFM_CC_CHIPID          0x000
#define BWFM_CC_WATCHDOG        0x080
#define BWFM_CC_EROMPTR         0x0FC
#define BWFM_CHIP_43602         0xAA52      /* chip id register, low 16 bits (43602 has its own number) */
#define BWFM_CHIP_TYPE_AI       1           /* bits 28-31: an AXI backplane with an enumeration ROM */

#define BWFM_CORE_CHIPCOMMON    0x800
#define BWFM_CORE_INTERNAL_MEM  0x80E
#define BWFM_CORE_80211         0x812
#define BWFM_CORE_PMU           0x827
#define BWFM_CORE_PCIE2         0x83C
#define BWFM_CORE_ARM_CR4       0x83E
#define BWFM_CORE_GCI           0x840

/* a core's wrapper registers */
#define BWFM_AGENT_IOCTL        0x408
#define   BWFM_IOCTL_CLK          0x0001
#define   BWFM_IOCTL_FGC          0x0002
#define   BWFM_IOCTL_D11_PHYCLOCKEN 0x0004
#define   BWFM_IOCTL_D11_PHYRESET 0x0008
#define   BWFM_IOCTL_CPUHALT      0x0020
#define BWFM_AGENT_RESET_CTL    0x800
#define   BWFM_RESET_CTL_RESET    0x0001

/* the ARM Cortex-R4 core's registers: its RAM banks */
#define BWFM_CR4_CAP            0x004
#define BWFM_CR4_BANKIDX        0x040
#define BWFM_CR4_BANKINFO       0x044
#define BWFM_CR4_BANKPDA        0x04C
#define BWFM_43602_RAMBASE      0x180000u

/* the enumeration ROM */
#define BWFM_EROM_TYPE_MASK     0x0F
#define BWFM_EROM_COMPONENT     0x01
#define BWFM_EROM_MASTER_PORT   0x03
#define BWFM_EROM_ADDRESS       0x05
#define BWFM_EROM_END           0x0F
#define BWFM_EROM_ADDR_GT32     0x08        /* an address word with a high word after it */

#define BWFM_MAX_CORES          16

struct bwfm_core { uint16_t id; uint8_t rev; uint32_t base, wrap; };
struct bwfm_chip {
    uint16_t id;
    uint8_t rev;
    unsigned ncores;
    struct bwfm_core cores[BWFM_MAX_CORES];
    uint32_t rambase, ramsize;
};

/* How bwfm_chip.c reaches the backplane: 32-bit reads and writes of backplane addresses, and a pause */
struct bwfm_bp {
    uint32_t (*read)(void *arg, uint32_t addr);
    void (*write)(void *arg, uint32_t addr, uint32_t value);
    void (*delay_us)(void *arg, unsigned us);
    void *arg;
};

/* The chip id and its cores from the enumeration ROM: 0, or -1 (not an AXI chip, a broken ROM, no ARM CR4 or no
 * PCIe core). */
int bwfm_chip_scan(const struct bwfm_bp *bp, struct bwfm_chip *c);
const struct bwfm_core *bwfm_chip_core(const struct bwfm_chip *c, uint16_t id);
bool bwfm_core_is_up(const struct bwfm_bp *bp, const struct bwfm_core *core);
void bwfm_core_disable(const struct bwfm_bp *bp, const struct bwfm_core *core, uint32_t prereset, uint32_t reset);
void bwfm_core_reset(const struct bwfm_bp *bp, const struct bwfm_core *core, uint32_t prereset, uint32_t reset,
                     uint32_t postreset);
/* The size of the CR4's RAM, from its banks; for the 43602 also powers banks 5 and 7 as OpenBSD does */
uint32_t bwfm_cr4_ramsize(const struct bwfm_bp *bp, const struct bwfm_core *cr4);
/* The CPU held (BWFM_IOCTL_CPUHALT) and the radio cores off, before the firmware is written */
void bwfm_chip_halt(const struct bwfm_bp *bp, const struct bwfm_chip *c);
/* A RAM size the firmware file states for itself (a word "RAMS" at 0x6C, the size after it), or 0 */
uint32_t bwfm_fw_ramsize(const uint8_t *fw, size_t len);
/* The NVRAM text file as the firmware reads it: lines without comments, each ended with 0, padded to 4 bytes,
 * then the length token. out needs len + 8 bytes: its length, or 0 when nothing is left. */
size_t bwfm_nvram_pack(const uint8_t *text, size_t len, uint8_t *out, size_t max);

/* ---- the shared structure the firmware puts in its RAM ---- */
#define BWFM_SHARED_INFO            0x00
#define   BWFM_SHARED_VERSION_MASK    0x00FF
#define   BWFM_SHARED_VERSION_MIN     5
#define   BWFM_SHARED_VERSION_MAX     7
#define   BWFM_SHARED_DMA_INDEX       0x10000u
#define   BWFM_SHARED_DMA_2B_IDX      0x100000u
#define   BWFM_SHARED_HOSTRDY_DB1     0x10000000u
#define   BWFM_SHARED_DAR             0x80000000u
#define BWFM_SHARED_CONSOLE_ADDR    0x14
#define BWFM_SHARED_MAX_RXBUFPOST   0x22
#define BWFM_SHARED_RX_DATAOFFSET   0x24
#define BWFM_SHARED_RING_INFO_ADDR  0x30
#define BWFM_SHARED_SCRATCH_LEN     0x34
#define BWFM_SHARED_SCRATCH_LOW     0x38
#define BWFM_SHARED_SCRATCH_HIGH    0x3C
#define BWFM_SHARED_RINGUPD_LEN     0x40
#define BWFM_SHARED_RINGUPD_LOW     0x44
#define BWFM_SHARED_RINGUPD_HIGH    0x48
#define BWFM_SHARED_HOST_CAP        0x54
#define   BWFM_HOST_CAP_HOSTRDY       0x400
#define   BWFM_HOST_CAP_DS_NO_OOB_DW  0x1000
#define BWFM_SHARED_HOST_CAP2       0x70
#define BWFM_RAMSIZE_OFFSET         0x6C
#define BWFM_RAMSIZE_MAGIC          0x534D4152u     /* "RAMS" */
#define BWFM_SEED_MAGIC             0xFEEDC0DEu
#define BWFM_SEED_LEN               256

/* the ring information block: offsets of its words */
#define BWFM_RI_RINGMEM         0
#define BWFM_RI_H2D_W_PTR       4
#define BWFM_RI_H2D_R_PTR       8
#define BWFM_RI_D2H_W_PTR       12
#define BWFM_RI_D2H_R_PTR       16
#define BWFM_RI_H2D_W_HOST      20          /* low, high */
#define BWFM_RI_H2D_R_HOST      28
#define BWFM_RI_D2H_W_HOST      36
#define BWFM_RI_D2H_R_HOST      44
#define BWFM_RI_MAX_FLOWRINGS   52          /* 16 bits each from here */
#define BWFM_RI_MAX_SUBMISSION  54
#define BWFM_RI_MAX_COMPLETION  56
#define BWFM_RI_SIZE            58
/* a ring's entry in ringmem: 16 bytes */
#define BWFM_RINGMEM_MAX_ITEM   0x04
#define BWFM_RINGMEM_LEN_ITEMS  0x06
#define BWFM_RINGMEM_BASE_LOW   0x08
#define BWFM_RINGMEM_BASE_HIGH  0x0C
#define BWFM_RINGMEM_SIZE       16

/* ---- the rings: the five common ones, then the flow rings for data to send ---- */
enum { BWFM_RING_CTRL_SUBMIT, BWFM_RING_RXPOST, BWFM_RING_CTRL_COMPLETE, BWFM_RING_TX_COMPLETE,
       BWFM_RING_RX_COMPLETE, BWFM_RING_COMMON };
#define BWFM_H2D_COMMON         2           /* control submit and rx post: flow ring i has number i + 2 */

/* One ring. The driver reads the other side's index into r (submission) or w (completion) before the calls
 * below, and writes its own after them. */
struct bwfm_ring {
    uint8_t *buf;
    uint64_t phys;
    uint16_t nitem, itemsz;
    uint16_t r, w;
    uint32_t w_idx, r_idx;                  /* where the indexes are: TCM addresses or host buffer offsets */
};
/* The next free item to fill, w moved past it; NULL when the ring is full (one item always stays empty) */
uint8_t *bwfm_ring_reserve(struct bwfm_ring *r);
/* Items written by the other side, in one piece up to the end of the ring, from r */
unsigned bwfm_ring_ready(const struct bwfm_ring *r);
void bwfm_ring_consume(struct bwfm_ring *r, unsigned n);

/* ---- messages ---- */
#define BWFM_MSG_GEN_STATUS         0x01
#define BWFM_MSG_RING_STATUS        0x02
#define BWFM_MSG_FLOW_CREATE        0x03
#define BWFM_MSG_FLOW_CREATE_CMPLT  0x04
#define BWFM_MSG_FLOW_DELETE        0x05
#define BWFM_MSG_FLOW_DELETE_CMPLT  0x06
#define BWFM_MSG_IOCTLPTR_REQ       0x09
#define BWFM_MSG_IOCTLPTR_REQ_ACK   0x0A
#define BWFM_MSG_IOCTLRESP_BUF_POST 0x0B
#define BWFM_MSG_IOCTL_CMPLT        0x0C
#define BWFM_MSG_EVENT_BUF_POST     0x0D
#define BWFM_MSG_WL_EVENT           0x0E
#define BWFM_MSG_TX_POST            0x0F
#define BWFM_MSG_TX_STATUS          0x10
#define BWFM_MSG_RXBUF_POST         0x11
#define BWFM_MSG_RX_CMPLT           0x12
#define BWFM_MSG_D2H_MAILBOX_DATA   0x24
#define   BWFM_D2H_FWHALT             0x10000000u   /* its data: the firmware stopped */

#define BWFM_ITEM_CTRL_SUBMIT       40
#define BWFM_ITEM_RXPOST            32
#define BWFM_ITEM_CTRL_COMPLETE     24
#define BWFM_ITEM_TX_COMPLETE       16
#define BWFM_ITEM_RX_COMPLETE       32
#define BWFM_ITEM_FLOW              48
#define BWFM_IOCTL_PKTID            0xFFFE
#define BWFM_IOCTL_MAX              8192    /* the firmware's answer to a command, and the command itself */

void bwfm_msg_ioctl(uint8_t *item, uint16_t trans_id, uint32_t cmd, uint16_t in_len, uint16_t out_len,
                    uint64_t buf);
/* A receive buffer: type BWFM_MSG_RXBUF_POST (data), BWFM_MSG_IOCTLRESP_BUF_POST or BWFM_MSG_EVENT_BUF_POST */
void bwfm_msg_rx_buffer(uint8_t *item, uint8_t type, uint32_t pktid, uint16_t len, uint64_t buf);
void bwfm_msg_flow_create(uint8_t *item, unsigned flow, const uint8_t da[6], const uint8_t sa[6], uint16_t nitem,
                          uint64_t ring);
void bwfm_msg_flow_delete(uint8_t *item, unsigned flow);
/* An Ethernet frame to send: its 14-byte header goes in the message, the rest stays at buf + 14 */
void bwfm_msg_tx(uint8_t *item, uint32_t pktid, const uint8_t *frame, size_t len, uint64_t buf);

/* What came back on a completion ring */
struct bwfm_cmpl {
    uint8_t type;
    uint32_t request_id;                    /* the pktid of the buffer, or (TX_STATUS) the pktid + 1 */
    int16_t status;
    uint16_t ring;                          /* FLOW_CREATE_CMPLT, FLOW_DELETE_CMPLT: the flow ring's number */
    uint16_t len;                           /* the data in the buffer */
    uint16_t offset;                        /* RX_CMPLT: where it starts in the buffer (0: the default) */
    uint16_t trans_id;                      /* IOCTL_CMPLT */
    uint32_t data;                          /* D2H_MAILBOX_DATA */
};
/* false: too short for its type, or a type the driver does not know */
bool bwfm_msg_parse(const uint8_t *item, size_t itemsz, struct bwfm_cmpl *c);

/* ---- firmware commands and variables ---- */
#define BWFM_C_UP               2
#define BWFM_C_DOWN             3
#define BWFM_C_SET_INFRA        20
#define BWFM_C_SET_AUTH         22
#define BWFM_C_SET_SSID         26
#define BWFM_C_DISASSOC         52
#define BWFM_C_SET_PM           86
#define BWFM_C_SET_WSEC         134
#define BWFM_C_GET_VAR          262
#define BWFM_C_SET_VAR          263
#define BWFM_WSEC_AES           4
#define BWFM_WPA_AUTH_WPA2_PSK  0x80

/* "name\0" and value in out: its length, or 0 when it does not fit */
size_t bwfm_var_pack(uint8_t *out, size_t max, const char *name, const void *value, size_t len);
size_t bwfm_var_pack_u32(uint8_t *out, size_t max, const char *name, uint32_t value);

#define BWFM_EVENT_MASK_LEN     18
#define BWFM_ESCAN_PARAMS_LEN   72
#define BWFM_JOIN_PARAMS_LEN    68          /* the "join" variable */
#define BWFM_SSID_PARAMS_LEN    48          /* BWFM_C_SET_SSID, for firmware without "join" */
#define BWFM_WSEC_KEY_LEN       164

/* The events the driver asks for (event_msgs) */
void bwfm_event_mask(uint8_t mask[BWFM_EVENT_MASK_LEN]);
/* An active scan of every channel for every network ("escan") */
void bwfm_escan_params(uint8_t out[BWFM_ESCAN_PARAMS_LEN], uint16_t sync_id);
void bwfm_join_params(uint8_t out[BWFM_JOIN_PARAMS_LEN], const uint8_t *ssid, size_t ssid_len, const uint8_t bssid[6]);
void bwfm_ssid_params(uint8_t out[BWFM_SSID_PARAMS_LEN], const uint8_t *ssid, size_t ssid_len, const uint8_t bssid[6]);
/* A CCMP key; a pairwise one is bound to the access point */
void bwfm_wsec_key(uint8_t out[BWFM_WSEC_KEY_LEN], const struct wifi_key *k, const uint8_t ap[6]);

/* The channel in a chanspec as its centre frequency of 20 MHz in MHz, or 0 */
unsigned bwfm_chanspec_freq(uint16_t chanspec);

/* ---- events ---- */
#define BWFM_E_SET_SSID         0
#define BWFM_E_AUTH             3
#define BWFM_E_DEAUTH           5
#define BWFM_E_DEAUTH_IND       6
#define BWFM_E_ASSOC            7
#define BWFM_E_DISASSOC         11
#define BWFM_E_DISASSOC_IND     12
#define BWFM_E_LINK             16
#define BWFM_E_EAPOL_MSG        25
#define BWFM_EVENT_ADDR         48          /* the peer's address in an event frame */
#define BWFM_E_ESCAN_RESULT     69
#define BWFM_E_LAST             139
#define BWFM_E_STATUS_SUCCESS   0
#define BWFM_E_STATUS_PARTIAL   8
#define BWFM_EVENT_LINK_UP      0x01        /* flags of BWFM_E_LINK */
#define BWFM_EVENT_HEADER       72          /* Ethernet, Broadcom header, event message */

struct bwfm_event {
    uint32_t type, status, reason;
    uint16_t flags;
    const uint8_t *data;
    size_t len;
};
/* An event frame (Ethernet type 0x886C with Broadcom's OUI): false for anything else */
bool bwfm_event_parse(const uint8_t *frame, size_t len, struct bwfm_event *ev);

/* What an event means for the Wi-Fi core */
enum bwfm_step { BWFM_STEP_NONE, BWFM_STEP_RESULTS, BWFM_STEP_SCAN_DONE, BWFM_STEP_JOINED, BWFM_STEP_JOIN_FAILED,
                 BWFM_STEP_LINK_LOST };
enum bwfm_link { BWFM_LINK_IDLE, BWFM_LINK_JOINING, BWFM_LINK_UP };
enum bwfm_step bwfm_event_step(const struct bwfm_event *ev, enum bwfm_link link);

/* The networks in the data of an escan event with results, one call each; the number, or -1 when the data is
 * broken. The elements given to found point into data. */
int bwfm_escan_results(const uint8_t *data, size_t len,
                       void (*found)(void *arg, const struct wifi_bss *b), void *arg);
