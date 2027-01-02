/* Private to the e1000e driver: registers, device state and what the driver's parts call in each other.
 *   e1000e.c       start, rings, receive and transmit, the task
 *   e1000e_phy.c   the PHY behind MDIC and the ownership flag that guards it
 *   e1000e_pch.c   only the chipset's MAC (I219): reset, hardware bits, PHY and link settings
 *   e1000e_diag.c  what the driver logs while there is no address
 * Register names follow Intel's manuals. docs/drivers/e1000e.md says where the values come from. */
#pragma once
#include "kernel.h"
#include "arch.h"       /* mmio_read32, mmio_write32 */
#include "pci.h"
#include "netdev.h"

/* ---- registers (offsets in BAR 0) ---- */
#define CTRL        0x0000
#define STATUS      0x0008
#define FEXTNVM6    0x0010
#define CTRL_EXT    0x0018
#define MDIC        0x0020
#define FEXTNVM4    0x0024
#define FEXTNVM     0x0028
#define KMRNCTRLSTA 0x0034              /* registers of the MAC-PHY interconnect */
#define ICR         0x00C0
#define IMS         0x00D0
#define ITR         0x00C4      /* least time between two interrupts, in units of 256 ns */
#define IAM         0x00E0      /* causes that ICR reads and writes mask by themselves */
#define IMC         0x00D8
#define RCTL        0x0100
#define TCTL        0x0400
#define TIPG        0x0410
#define EXTCNF_CTRL 0x0F00
#define EXTCNF_SIZE 0x0F08
#define PHY_CTRL    0x0F10              /* what the MAC tells the PHY about low power and gigabit */
#define RDBAL       0x2800
#define RDBAH       0x2804
#define RDLEN       0x2808
#define RDH         0x2810
#define RDT         0x2818
#define RDTR        0x2820
#define RXDCTL      0x2828
#define RADV        0x282C
#define KABGTXD     0x3004
#define TDBAL       0x3800
#define TDBAH       0x3804
#define TDLEN       0x3808
#define TDH         0x3810
#define TDT         0x3818
#define TIDV        0x3820
#define TXDCTL      0x3828
#define TADV        0x382C
#define TARC0       0x3840
#define TXDCTL1     0x3928
#define TARC1       0x3940
#define CRCERRS     0x4000              /* statistics: every one of them is cleared by reading it */
#define RXERRC      0x400C
#define MPC         0x4010
#define COLC        0x4028
#define TNCRS       0x4034
#define GPRC        0x4074
#define BPRC        0x4078
#define GPTC        0x4080
#define RNBC        0x40A0
#define TPR         0x40D0
#define TPT         0x40D4
#define RXCSUM      0x5000
#define RFCTL       0x5008
#define RAL0        0x5400
#define RAH0        0x5404
#define MRQC        0x5818
#define MANC        0x5820
#define GCR         0x5B00
#define FWSM        0x5B54              /* state of the management engine's firmware; only ever read */
#define FEXTNVM11   0x5BBC

#define CTRL_GIO_MASTER_DISABLE (1u << 2)
#define CTRL_SLU        (1u << 6)       /* set link up */
#define CTRL_FRCSPD     (1u << 11)
#define CTRL_FRCDPLX    (1u << 12)
#define CTRL_SPEED_SEL  (3u << 8)
#define CTRL_RST        (1u << 26)
#define CTRL_VME        (1u << 30)      /* strip VLAN tags */
#define CTRL_PHY_RST    (1u << 31)
#define STATUS_FD       (1u << 0)
#define STATUS_LU       (1u << 1)
#define STATUS_LAN_INIT_DONE (1u << 9)
#define STATUS_PHYRA    (1u << 10)      /* the PHY was reset */
#define STATUS_GIO_MASTER_ENABLE (1u << 19)
#define CTRL_EXT_FORCE_SMBUS (1u << 11)
#define CTRL_EXT_SPD_BYPS    (1u << 15)
#define CTRL_EXT_RO_DIS      (1u << 17) /* no relaxed ordering of DMA writes */
#define ITR_INTERVAL    780u            /* about 200 us: at most 5000 interrupts a second */
#define INT_LSC         (1u << 2)       /* link status change */
#define INT_RXDMT0      (1u << 4)       /* few receive descriptors left */
#define INT_RXO         (1u << 6)       /* receive overrun */
#define INT_RXT0        (1u << 7)       /* frame received */
#define RCTL_EN         (1u << 1)
#define RCTL_MPE        (1u << 4)       /* accept all multicast */
#define RCTL_BAM        (1u << 15)      /* accept broadcast */
#define RCTL_SECRC      (1u << 26)      /* strip the frame check sequence; buffer size 2048 is 0 */
#define TCTL_EN         (1u << 1)
#define TCTL_PSP        (1u << 3)       /* pad short packets */
#define TCTL_CT         (0x0Fu << 4)    /* collision threshold */
#define TCTL_COLD       (0x3Fu << 12)   /* collision distance, full duplex */
#define TCTL_RTLC       (1u << 24)      /* retransmit on a late collision */
#define TCTL_MULR       (1u << 28)
#define TIPG_COPPER     0x0060200Au
#define TIPG_IPGT       0x3FFu
#define RFCTL_NFSW_DIS  (1u << 6)
#define RFCTL_NFSR_DIS  (1u << 7)
#define RFCTL_EXSTEN    (1u << 15)      /* extended receive descriptors */
#define RAH_AV          (1u << 31)      /* address valid */
#define EXTCNF_SWFLAG   (1u << 5)       /* the driver owns the MDI interface, not firmware or hardware */
#define DCTL_WTHRESH    (0x3Fu << 16)
#define TXDCTL_PTHRESH  0x3Fu
#define TXDCTL_WB_EACH  ((1u << 24) | (1u << 22) | (1u << 16))  /* count in descriptors, write each one back */
#define PHY_CTRL_D0A_LPLU    (1u << 1)  /* low power link up: negotiate the lowest speed */
#define PHY_CTRL_GBE_DISABLE (1u << 6)
#define FWSM_RSPCIPHY   (1u << 6)       /* the PHY may be reset; clear while the firmware forbids it */
#define FWSM_ULP_CFG_DONE (1u << 10)    /* the firmware put the PHY into ultra low power */
#define FWSM_FW_VALID   (1u << 15)
#define FWSM_PCIM2PCI   (1u << 24)      /* the firmware is using the MAC: a tail write can be lost */
#define KMRN_OFFSET_SHIFT 16
#define KMRN_REN        (1u << 21)
#define KMRN_K1_CONFIG  0x7
#define KMRN_K1_ENABLE  0x2
#define PCI_DESC_RING_STATUS 0xE4       /* configuration space */
#define DESC_RING_FLUSH_REQUIRED 0x100

/* ---- PHY registers: PHY_REG(page, register) ---- */
#define PHY_REG(page, reg)  (((page) << 5) | (reg))
#define PHY_CONTROL     PHY_REG(0, 0)   /* 0 to 10: IEEE 802.3 clause 22 */
#define PHY_STATUS      PHY_REG(0, 1)
#define PHY_ID1         PHY_REG(0, 2)
#define PHY_ID2         PHY_REG(0, 3)
#define PHY_ADVERTISE   PHY_REG(0, 4)
#define PHY_PARTNER     PHY_REG(0, 5)
#define PHY_GIG_CONTROL PHY_REG(0, 9)
#define PHY_GIG_STATUS  PHY_REG(0, 10)
#define PHY_EMI_ADDR    PHY_REG(0, 0x10)
#define PHY_EMI_DATA    PHY_REG(0, 0x11)
#define PHY_STATUS2     PHY_REG(0, 26)  /* I219: the speed the PHY itself resolved */
#define PHY_OEM_BITS    PHY_REG(768, 25)
#define PHY_SMB_CTRL    PHY_REG(769, 23)
#define PHY_PORT_GEN    PHY_REG(769, 17)
#define PHY_PM_CTRL     PHY_REG(770, 17)
#define PHY_PLL_GATE    PHY_REG(772, 28)
#define PHY_PTR_GAP     PHY_REG(776, 20)
#define EMI_RX_CONFIG   0xB20C

#define BMCR_ANRESTART  (1u << 9)
#define BMCR_POWERDOWN  (1u << 11)
#define BMCR_ANENABLE   (1u << 12)
#define OEM_LPLU        (1u << 2)
#define OEM_GBE_DIS     (1u << 6)
#define OEM_RESTART_AN  (1u << 10)

/* ---- descriptors (legacy format) ---- */
struct rx_desc { uint64_t addr; uint16_t len, csum; uint8_t status, errors; uint16_t special; };
struct tx_desc { uint64_t addr; uint16_t len; uint8_t cso, cmd, status, css; uint16_t special; };
_Static_assert(sizeof(struct rx_desc) == 16 && sizeof(struct tx_desc) == 16, "descriptor layout");

struct chip {
    uint16_t device;
    uint8_t  phy_addr;                  /* MDIO address of the PHY's page 0 */
    bool     pch;                       /* the MAC is part of the chipset: e1000e_pch.c applies */
    const char *name;
};

/* PHY work that waits because the PHY could not be had */
struct e1000e_retry {
    unsigned wait_ms;                   /* 0: nothing waits */
    uint64_t at_us;                     /* when to try again */
};

struct e1000e {
    const struct pci_dev *pci;
    const struct chip *chip;
    uintptr_t regs;
    volatile struct rx_desc *rx;
    volatile struct tx_desc *tx;
    uint8_t *rx_buf, *tx_buf;
    uint64_t rx_phys, tx_phys;
    unsigned rx_next, tx_next;
    bool rx_skip;                       /* inside a frame that spans descriptors: dropped */
    volatile bool irq_seen;             /* interrupts arrive: false until one does, and again once one is missed */
    volatile uint32_t irqs;             /* how many arrived */
    bool msi;                           /* they are messages: not shared, and edge triggered */
    volatile uint64_t last_frame_us;    /* sent or received: the poll is fast for a while after it */
    sem_t wake;
    unsigned tail_retries;              /* tail writes that did not read back */
    struct e1000e_retry setup_retry;    /* the PHY's set-up at start */
    struct e1000e_retry tune_retry;     /* its settings for the current link */
    struct netdev dev;
};
extern struct e1000e e1000e_nic;

static inline uint32_t e1000e_rd(unsigned reg)             { return mmio_read32(e1000e_nic.regs + reg); }
static inline void     e1000e_wr(unsigned reg, uint32_t v) { mmio_write32(e1000e_nic.regs + reg, v); }
static inline void     e1000e_set(unsigned reg, uint32_t bits) { e1000e_wr(reg, e1000e_rd(reg) | bits); }

/* e1000e_phy.c: read and write need the ownership flag, taken with acquire */
bool e1000e_phy_acquire(void);
void e1000e_phy_release(void);
bool e1000e_phy_read(unsigned phy_reg, uint16_t *val);
bool e1000e_phy_write(unsigned phy_reg, uint16_t val);
bool e1000e_phy_wake(void);             /* false: the PHY could not be had */
void e1000e_phy_later(struct e1000e_retry *r, const char *what);   /* it could not: try again after a wait */
void e1000e_phy_done(struct e1000e_retry *r, const char *what);    /* it was done, perhaps after waits */
static inline bool e1000e_phy_due(const struct e1000e_retry *r)
{
    return r->wait_ms && platform_time_us() >= r->at_us;
}

/* e1000e_pch.c */
void e1000e_pch_reset(void);            /* the device is stopped and bus mastering is off */
void e1000e_pch_init_mac(void);         /* after the rings are set up, before they start */
bool e1000e_pch_init_phy(void);         /* clear low power link up, restart negotiation; false: PHY busy */
void e1000e_pch_link_up(void);          /* settings that depend on the speed; waits in tune_retry if the PHY is busy */

/* e1000e_diag.c */
void e1000e_diag_state(const char *when);       /* MAC, firmware and PCI registers */
void e1000e_diag_phy(const char *when);         /* PHY registers, when the flag can be taken */
void e1000e_diag_link(bool up);                 /* a link change: log it and restart the reports */
void e1000e_diag_frame(bool sent, const void *frame, size_t len);  /* logs DHCP messages */
void e1000e_diag_poll(void);                    /* periodic report until there is an address */
