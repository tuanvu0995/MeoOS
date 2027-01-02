/* e1000e: the log. A PC without a serial port shows nothing but this, on the screen and in KERNEL.LOG on the
 * boot stick, so while there is no address the driver says what the hardware sees: registers, the PHY's view
 * of the link, the hardware's own counters and every DHCP message (docs/drivers/e1000e.md). */
#include "e1000e_hw.h"

#define FAST_PERIOD_US  (5 * 1000000ull)
#define SLOW_PERIOD_US  (30 * 1000000ull)
#define FAST_REPORTS    12              /* one minute, then twice a minute */
#define DHCP_LINES      40              /* per link */

static struct {
    uint64_t next;                      /* time of the next report; 0: none wanted */
    unsigned reports, dhcp_lines;
    /* sums of the clear-on-read statistics since the driver started */
    uint32_t crc, rxerr, missed, coll, nocrs, gprc, bprc, gptc, nobuf, tpr, tpt;
} d;

static unsigned mbps(unsigned code) { return code == 0 ? 10 : code == 1 ? 100 : 1000; }

void e1000e_diag_state(const char *when)
{
    const struct pci_dev *p = e1000e_nic.pci;
    kprintf("[e1000e] %s: CTRL %08x STATUS %08x CTRL_EXT %08x PHY_CTRL %08x\n", when, (unsigned)e1000e_rd(CTRL),
            (unsigned)e1000e_rd(STATUS), (unsigned)e1000e_rd(CTRL_EXT), (unsigned)e1000e_rd(PHY_CTRL));
    uint32_t fwsm = e1000e_rd(FWSM);
    kprintf("[e1000e] %s: FWSM %08x (%s%s) EXTCNF %08x/%08x FEXTNVM %08x MANC %08x PCI %04x/%04x rings %04x\n",
            when, (unsigned)fwsm, fwsm & FWSM_FW_VALID ? "firmware active" : "no firmware",
            fwsm & FWSM_ULP_CFG_DONE ? ", PHY in ultra low power" : "", (unsigned)e1000e_rd(EXTCNF_CTRL),
            (unsigned)e1000e_rd(EXTCNF_SIZE), (unsigned)e1000e_rd(FEXTNVM), (unsigned)e1000e_rd(MANC),
            pci_cfg_r16(p, 0x04), pci_cfg_r16(p, 0x06), pci_cfg_r16(p, PCI_DESC_RING_STATUS));
}

static uint16_t phy_or_ffff(unsigned reg)
{
    uint16_t v;
    return e1000e_phy_read(reg, &v) ? v : 0xFFFF;
}

void e1000e_diag_phy(const char *when)
{
    if (!e1000e_phy_acquire()) {
        kprintf("[e1000e] %s: the PHY is busy\n", when);
        return;
    }
    phy_or_ffff(PHY_STATUS);            /* the link bit latches low: the second read is the present */
    uint16_t ctl = phy_or_ffff(PHY_CONTROL), st = phy_or_ffff(PHY_STATUS), adv = phy_or_ffff(PHY_ADVERTISE),
             lpa = phy_or_ffff(PHY_PARTNER), gctl = phy_or_ffff(PHY_GIG_CONTROL), gst = phy_or_ffff(PHY_GIG_STATUS);
    kprintf("[e1000e] %s: PHY control %04x status %04x, we offer %04x+%04x, partner %04x+%04x\n", when, ctl, st,
            adv, gctl, lpa, gst);
    if (e1000e_nic.chip->pch) {
        uint16_t st2 = phy_or_ffff(PHY_STATUS2), oem = phy_or_ffff(PHY_OEM_BITS), pm = phy_or_ffff(PHY_PM_CTRL);
        uint32_t mac = e1000e_rd(STATUS);
        kprintf("[e1000e] %s: speed by PHY %u, by MAC %u Mb/s; status2 %04x OEM %04x PM %04x\n", when,
                mbps((st2 >> 8) & 3), mbps((mac >> 6) & 3), st2, oem, pm);
        /* say outright why a gigabit link is not one */
        if ((mac & STATUS_LU) && ((mac >> 6) & 3) < 2) {
            const char *why = !(gctl & 0x0200) ? "we do not offer 1000 Mb/s"
                            : !(gst & 0x0800) ? "the other end did not offer 1000 Mb/s to us"
                            : "both ends offer 1000 Mb/s: low power link up or the cable";
            kprintf("[e1000e] the link is below 1000 Mb/s: %s\n", why);
        }
    }
    e1000e_phy_release();
}

static void count(void)
{
    d.crc += e1000e_rd(CRCERRS);
    d.rxerr += e1000e_rd(RXERRC);
    d.missed += e1000e_rd(MPC);
    d.coll += e1000e_rd(COLC);
    d.nocrs += e1000e_rd(TNCRS);
    d.gprc += e1000e_rd(GPRC);
    d.bprc += e1000e_rd(BPRC);
    d.gptc += e1000e_rd(GPTC);
    d.nobuf += e1000e_rd(RNBC);
    d.tpr += e1000e_rd(TPR);
    d.tpt += e1000e_rd(TPT);
}

static void report(void)
{
    struct netdev *dev = &e1000e_nic.dev;
    count();
    kprintf("[e1000e] wire: sent %u (%u good), received %u (%u good, %u broadcast); CRC %u, rx errors %u, "
            "missed %u, no buffer %u, collisions %u, no carrier %u\n", (unsigned)d.tpt, (unsigned)d.gptc,
            (unsigned)d.tpr, (unsigned)d.gprc, (unsigned)d.bprc, (unsigned)d.crc, (unsigned)d.rxerr,
            (unsigned)d.missed, (unsigned)d.nobuf, (unsigned)d.coll, (unsigned)d.nocrs);
    kprintf("[e1000e] driver: queued %u, delivered %u, dropped %u/%u; TDH %u TDT %u RDH %u RDT %u, tx status %02x, "
            "tail retries %u\n", (unsigned)dev->counters.tx_packets, (unsigned)dev->counters.rx_packets,
            (unsigned)dev->counters.tx_dropped, (unsigned)dev->counters.rx_dropped, (unsigned)e1000e_rd(TDH),
            (unsigned)e1000e_rd(TDT), (unsigned)e1000e_rd(RDH), (unsigned)e1000e_rd(RDT),
            e1000e_nic.tx[0].status, e1000e_nic.tail_retries);
    e1000e_diag_state("now");
    if (!e1000e_nic.setup_retry.wait_ms && !e1000e_nic.tune_retry.wait_ms)
        e1000e_diag_phy("now");         /* not while the PHY is known to be held */
}


void e1000e_diag_link(bool up)
{
    uint32_t status = e1000e_rd(STATUS);
    if (up)
        kprintf("[e1000e] link up, %u Mb/s %s duplex (MAC STATUS %08x)\n", mbps((status >> 6) & 3),
                status & STATUS_FD ? "full" : "half", (unsigned)status);
    else
        kprintf("[e1000e] link down (is the cable connected?) (MAC STATUS %08x)\n", (unsigned)status);
    d.next = platform_time_us() + FAST_PERIOD_US;
    d.reports = 0;
    d.dhcp_lines = 0;
}

void e1000e_diag_poll(void)
{
    if (!d.next || platform_time_us() < d.next) return;
    if (netdev_ipv4(&e1000e_nic.dev)) {
        kprintf("[e1000e] %s has an address: no further reports\n", e1000e_nic.dev.name);
        d.next = 0;
        return;
    }
    kprintf("[e1000e] no address yet on %s\n", e1000e_nic.dev.name);
    report();
    d.next = platform_time_us() + (++d.reports < FAST_REPORTS ? FAST_PERIOD_US : SLOW_PERIOD_US);
}

/* Ethernet, IPv4, UDP between the DHCP ports: the message type is option 53 */
void e1000e_diag_frame(bool sent, const void *frame, size_t len)
{
    static const char *const names[] = { "?", "DISCOVER", "OFFER", "REQUEST", "DECLINE", "ACK", "NAK", "RELEASE" };
    const uint8_t *f = frame;
    if (d.dhcp_lines >= DHCP_LINES || len < 14 + 20 + 8 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 17) return;
    size_t udp = 14 + (size_t)(f[14] & 0x0F) * 4;
    if (udp + 8 + 240 > len) return;
    unsigned sport = (unsigned)f[udp] << 8 | f[udp + 1], dport = (unsigned)f[udp + 2] << 8 | f[udp + 3];
    if (!((sport == 68 && dport == 67) || (sport == 67 && dport == 68))) return;
    for (size_t o = udp + 8 + 240; o + 2 < len && f[o] != 255; o += f[o] ? (size_t)f[o + 1] + 2 : 1) {
        if (f[o] != 53) continue;
        unsigned type = f[o + 2];
        d.dhcp_lines++;
        kprintf("[e1000e] %s DHCP %s, %s %u.%u.%u.%u\n", sent ? "sent" : "received",
                type < sizeof(names) / sizeof(names[0]) ? names[type] : "?", sent ? "to" : "from",
                f[sent ? 30 : 26], f[sent ? 31 : 27], f[sent ? 32 : 28], f[sent ? 33 : 29]);
        return;
    }
}
