/* e1000e: what only the chipset's MAC (I219) needs. Every write here is to a volatile MAC or PHY register: it
 * is gone after a power cycle. No non-volatile memory is accessed, and nothing is asked of the management
 * engine: its state register is only read, to see what it permits. */
#include "e1000e_hw.h"

/* The firmware forbids a PHY reset by clearing RSPCIPHY; it may do so only for a moment */
static bool phy_reset_blocked(void)
{
    for (unsigned i = 0; i < 30; i++) {
        if (e1000e_rd(FWSM) & FWSM_RSPCIPHY) return false;
        platform_delay_us(10000);
    }
    return true;
}

/* A global reset puts the MAC, the PHY and the interconnect between them into a known state, whatever ran
 * before. MAC and PHY are reset together; if the PHY may not be reset, the MAC alone is. */
void e1000e_pch_reset(void)
{
    uint16_t rings = pci_cfg_r16(e1000e_nic.pci, PCI_DESC_RING_STATUS);
    if ((rings & DESC_RING_FLUSH_REQUIRED) && e1000e_rd(TDLEN)) {
        /* resetting now would hang the unit until the next PCI reset */
        kprintf("[e1000e] descriptors are pending (%04x): the MAC is not reset\n", rings);
        return;
    }
    e1000e_set(CTRL, CTRL_GIO_MASTER_DISABLE);
    for (unsigned i = 0; i < 800 && (e1000e_rd(STATUS) & STATUS_GIO_MASTER_ENABLE); i++) platform_delay_us(100);

    bool blocked = phy_reset_blocked();
    if (!e1000e_phy_acquire()) {
        kprintf("[e1000e] the PHY is held by firmware or hardware: the MAC is not reset\n");
        e1000e_wr(CTRL, e1000e_rd(CTRL) & ~CTRL_GIO_MASTER_DISABLE);
        return;
    }
    uint32_t ctrl = e1000e_rd(CTRL) | CTRL_RST | (blocked ? 0 : CTRL_PHY_RST);
    kprintf("[e1000e] reset of the MAC%s\n", blocked ? " only: the firmware blocks a PHY reset" : " and the PHY");
    e1000e_wr(CTRL, ctrl);
    platform_delay_us(20000);           /* nothing is read here: a read during the reset can hang the machine */
    e1000e_phy_release();

    if (!blocked) {
        platform_delay_us(10000);
        unsigned i = 0;
        while (i < 1500 && !(e1000e_rd(STATUS) & STATUS_LAN_INIT_DONE)) { platform_delay_us(150); i++; }
        if (i == 1500) kprintf("[e1000e] the hardware did not report its set-up as done\n");
        e1000e_wr(STATUS, e1000e_rd(STATUS) & ~(STATUS_LAN_INIT_DONE | STATUS_PHYRA));
    }
    e1000e_wr(IMC, 0xFFFFFFFFu);
    e1000e_rd(ICR);
    e1000e_set(KABGTXD, 0x00050000);
}

/* Bits that Intel's own drivers set on every chipset MAC before they start the rings */
void e1000e_pch_init_mac(void)
{
    e1000e_set(CTRL_EXT, (1u << 22) | CTRL_EXT_RO_DIS);
    e1000e_wr(TXDCTL, (e1000e_rd(TXDCTL) & ~(DCTL_WTHRESH | TXDCTL_PTHRESH)) | TXDCTL_WB_EACH | 0x1Fu);
    e1000e_wr(TXDCTL1, e1000e_rd(TXDCTL));
    e1000e_set(TARC0, (1u << 23) | (1u << 24) | (1u << 26) | (1u << 27));
    uint32_t tarc1 = e1000e_rd(TARC1);
    tarc1 = (e1000e_rd(TCTL) & TCTL_MULR) ? tarc1 & ~(1u << 28) : tarc1 | (1u << 28);
    e1000e_wr(TARC1, tarc1 | (1u << 24) | (1u << 26) | (1u << 30));
    e1000e_set(RFCTL, RFCTL_NFSW_DIS | RFCTL_NFSR_DIS);
    e1000e_wr(GCR, e1000e_rd(GCR) & ~0x3Fu);            /* DMA snoops the processor's caches */
    e1000e_set(FEXTNVM11, 1u << 13);
}

/* With the management engine absent nothing else takes the interconnect out of SMBus mode */
static void leave_smbus_mode(void)
{
    uint16_t v;
    if (e1000e_rd(FWSM) & FWSM_FW_VALID) return;
    if (e1000e_phy_read(PHY_SMB_CTRL, &v) && v != 0xFFFF) e1000e_phy_write(PHY_SMB_CTRL, v & ~1u);
    e1000e_wr(CTRL_EXT, e1000e_rd(CTRL_EXT) & ~CTRL_EXT_FORCE_SMBUS);
}

/* Offer every speed, as after a reset: whatever ran before may have left the advertisement short */
static void advertise_all(bool gigabit)
{
    uint16_t v;
    if (e1000e_phy_read(PHY_ADVERTISE, &v) && v != 0xFFFF)          /* 10 and 100, both duplexes, pause */
        e1000e_phy_write(PHY_ADVERTISE, v | 0x0DE0);
    if (e1000e_phy_read(PHY_GIG_CONTROL, &v) && v != 0xFFFF) {      /* 1000 full duplex; no forced master */
        v &= (uint16_t)~((3u << 11) | (3u << 8));
        e1000e_phy_write(PHY_GIG_CONTROL, gigabit ? v | (1u << 9) : v);
    }
}

/* The hardware loads "low power link up" for the states in which no driver runs: the PHY then negotiates the
 * lowest speed. A driver has to clear it and restart the negotiation. */
bool e1000e_pch_init_phy(void)
{
    uint32_t phy_ctrl = e1000e_rd(PHY_CTRL);
    e1000e_wr(PHY_CTRL, phy_ctrl & ~PHY_CTRL_D0A_LPLU);
    if (!e1000e_phy_acquire()) return false;
    leave_smbus_mode();
    uint16_t v;
    if (e1000e_phy_read(PHY_PORT_GEN, &v) && v != 0xFFFF) e1000e_phy_write(PHY_PORT_GEN, v & ~(1u << 4));
    if (e1000e_phy_read(PHY_OEM_BITS, &v) && v != 0xFFFF) {
        uint16_t was = v;
        v &= (uint16_t)~(OEM_LPLU | OEM_GBE_DIS);
        if (phy_ctrl & PHY_CTRL_GBE_DISABLE) v |= OEM_GBE_DIS;      /* the board's own choice */
        if (e1000e_rd(FWSM) & FWSM_RSPCIPHY) v |= OEM_RESTART_AN;
        bool ok = e1000e_phy_write(PHY_OEM_BITS, v);
        kprintf("[e1000e] PHY OEM bits %04x -> %04x%s, PHY_CTRL was %08x\n", was, v, ok ? "" : " (write failed)",
                (unsigned)phy_ctrl);
    } else {
        kprintf("[e1000e] the PHY OEM bits cannot be read\n");
    }
    advertise_all(!(phy_ctrl & PHY_CTRL_GBE_DISABLE));
    /* a full negotiation even where the OEM bits could not restart it */
    if (e1000e_phy_read(PHY_CONTROL, &v) && v != 0xFFFF)
        e1000e_phy_write(PHY_CONTROL, (uint16_t)((v & ~BMCR_POWERDOWN) | BMCR_ANENABLE | BMCR_ANRESTART));
    e1000e_phy_release();
    return true;
}

/* K1 is a power saving state of the interconnect. Packets are lost when it misbehaves, and the saving is not
 * worth that, so it stays off. The speed bits are toggled for the MAC to take the change. */
static void k1_disable(void)
{
    e1000e_wr(KMRNCTRLSTA, (KMRN_K1_CONFIG << KMRN_OFFSET_SHIFT) | KMRN_REN);
    e1000e_rd(STATUS);
    platform_delay_us(2);
    uint16_t k = (uint16_t)e1000e_rd(KMRNCTRLSTA);
    e1000e_wr(KMRNCTRLSTA, (KMRN_K1_CONFIG << KMRN_OFFSET_SHIFT) | (k & ~KMRN_K1_ENABLE));
    e1000e_rd(STATUS);
    platform_delay_us(40);
    uint32_t ctrl = e1000e_rd(CTRL), ext = e1000e_rd(CTRL_EXT);
    e1000e_wr(CTRL, (ctrl & ~CTRL_SPEED_SEL) | CTRL_FRCSPD);
    e1000e_wr(CTRL_EXT, ext | CTRL_EXT_SPD_BYPS);
    e1000e_rd(STATUS);
    platform_delay_us(40);
    e1000e_wr(CTRL, ctrl);
    e1000e_wr(CTRL_EXT, ext);
    e1000e_rd(STATUS);
    platform_delay_us(40);
}

void e1000e_pch_link_up(void)
{
    uint32_t status = e1000e_rd(STATUS);
    unsigned speed = (status >> 6) & 3;                 /* 0: 10, 1: 100, else 1000 Mb/s */
    bool full = status & STATUS_FD, gig = speed >= 2;
    uint32_t ipgt = !full && speed == 0 ? 0xFF : full && !gig ? 0x0C : 0x08;
    e1000e_wr(TIPG, (e1000e_rd(TIPG) & ~TIPG_IPGT) | ipgt);
    e1000e_wr(FEXTNVM4, e1000e_rd(FEXTNVM4) | 0x7);     /* beacon duration 8 us */

    if (!e1000e_phy_acquire()) {
        e1000e_phy_later(&e1000e_nic.tune_retry, "link settings");
        return;
    }
    e1000e_phy_done(&e1000e_nic.tune_retry, "link settings");
    k1_disable();
    uint16_t v;
    bool ok = e1000e_phy_write(PHY_EMI_ADDR, EMI_RX_CONFIG) && e1000e_phy_write(PHY_EMI_DATA, ipgt == 0xFF ? 0 : 1);
    if (e1000e_phy_read(PHY_PLL_GATE, &v) && v != 0xFFFF)
        ok = e1000e_phy_write(PHY_PLL_GATE, (uint16_t)((v & ~0x7FFu) | (gig ? 0xFA : 0x3E8))) && ok;
    else
        ok = false;
    if (gig) {
        if (e1000e_phy_read(PHY_PM_CTRL, &v) && v != 0xFFFF) ok = e1000e_phy_write(PHY_PM_CTRL, v | 0x200) && ok;
        if (e1000e_phy_read(PHY_PTR_GAP, &v) && v != 0xFFFF && ((v >> 2) & 0x3FF) < 0x18)
            ok = e1000e_phy_write(PHY_PTR_GAP, (uint16_t)((v & ~(0x3FFu << 2)) | (0x18u << 2))) && ok;
    } else {
        ok = e1000e_phy_write(PHY_PTR_GAP, 0xC023) && ok;
    }
    e1000e_phy_release();
    if (!ok) kprintf("[e1000e] some PHY link settings could not be written\n");
}
