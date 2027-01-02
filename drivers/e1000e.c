/* Intel gigabit Ethernet, e1000e family: an Ethernet interface for the network device layer (include/netdev.h).
 * Supported: the 82574L (QEMU: -netdev user,id=n1 -device e1000e,netdev=n1) and the I219-V, whose MAC is part
 * of the PC chipset. See docs/drivers/e1000e.md for what has and has not run on hardware, and e1000e_hw.h for the
 * driver's parts.
 *
 * Receive and link changes are picked up by the "e1000e" task. The INTx interrupt wakes it where the platform
 * delivers one; it polls as well, because a PC may grant the line and never raise it, or stop raising it. A
 * poll that finds frames no interrupt announced means the latter: until the next interrupt the task polls as
 * if there were none. Without an interrupt the poll slows down the longer the card has had nothing to do
 * (poll_ms).
 *
 * Safety: this driver never accesses the non-volatile memory. On the I219 it is part of the SPI flash that holds
 * the machine's firmware, so no EEPROM or flash register is defined anywhere in it. The MAC address is read
 * from the receive address registers, which the hardware loads itself. */
#include "e1000e_hw.h"
#include "netinfo.h"
#include "driver.h"

#define DESC_DD         (1u << 0)       /* status: done */
#define DESC_EOP        (1u << 1)       /* receive status: end of packet */
#define RX_BAD          0x97u           /* receive errors: CRC, symbol, sequence, carrier, data */
#define TX_CMD          0x0Bu           /* end of packet, insert the frame check sequence, report status */

#define RX_N            256             /* ring lengths: multiples of 8 */
#define TX_N            128
#define BUF_SIZE        2048
#define FRAME_MAX       1514
/* The poll while no interrupt has been seen, by how long ago the last frame for this machine moved. The times
 * between polls are the most that a received frame waits (docs/drivers/e1000e.md, "How often the task looks"). */
#define POLL_BUSY_MS    1               /* frames are moving (the tick is 1 ms) */
#define POLL_BUSY_US    100000          /* ... for this long after the last one */
#define POLL_QUIET_MS   10              /* a pause: between key presses, between requests */
#define POLL_QUIET_US   5000000         /* ... up to this long */
#define POLL_REST_MS    40              /* at rest */
#define POLL_SLOW_MS    1000            /* interrupts work: the poll only finds out that one was missed */
#define RX_BURST        (RX_N / 4)      /* this many frames found at once is traffic, whoever it is for */

/* ---- supported devices ---- */
/* device, MDIO address of the PHY, part of the chipset, name */
#define CHIPS(X) \
    X(0x10D3, 1, false, "82574L")     /* QEMU's e1000e */ \
    X(0x0D4F, 2, true,  "I219-V")     /* read from the target PC (MSI MAG B560 TORPEDO) */
#define X(device, phy, pch, name) { device, phy, pch, name },
static const struct chip chips[] = { CHIPS(X) };
#undef X
#define X(device, phy, pch, name) DEVICE_PCI(0x8086, device),
static const struct driver_device devices[] = { CHIPS(X) };
#undef X

struct e1000e e1000e_nic;
#define nic e1000e_nic

#define rd e1000e_rd
#define wr e1000e_wr

/* Wait up to 100 ms for the management engine to stop using the MAC. The callers cannot sleep or be made to
 * wait again and again (every frame writes a tail), so once a wait has run out there is none until the engine
 * has been seen to let go. */
static void wait_for_engine(void)
{
    static bool held, logged;
    for (unsigned i = 0; i < 2000; i++) {
        if (!(rd(FWSM) & FWSM_PCIM2PCI)) {
            held = false;
            return;
        }
        if (held) return;
        platform_delay_us(50);
    }
    held = true;
    if (!logged) kprintf("[e1000e] the management engine keeps the MAC busy: tail writes are not waited for\n");
    logged = true;
}

/* A tail write can be lost while the management engine is using the chipset's MAC: wait for it to finish,
 * and check that the value arrived */
static void write_tail(unsigned reg, uint32_t v)
{
    if (!nic.chip->pch || !(rd(FWSM) & FWSM_FW_VALID)) {
        wr(reg, v);
        return;
    }
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        wait_for_engine();
        wr(reg, v);
        if (rd(reg) == v) return;
        nic.tail_retries++;
    }
}

/* Since a frame was sent, or one for this machine alone was received. A network's broadcasts do not count, or
 * the poll would never slow down on one that is not perfectly silent. */
static uint64_t quiet_us(void) { return platform_time_us() - nic.last_frame_us; }

static uint32_t poll_ms(void)
{
    if (nic.irq_seen) return POLL_SLOW_MS;
    uint64_t quiet = quiet_us();
    return quiet < POLL_BUSY_US ? POLL_BUSY_MS : quiet < POLL_QUIET_US ? POLL_QUIET_MS : POLL_REST_MS;
}

/* ---- transmit ---- */
static int e1000e_send(struct netdev *d, const void *frame, size_t len)
{
    unsigned i = nic.tx_next, after = (i + 1) % TX_N;
    if (len > FRAME_MAX || !d->link) return -1;
    /* one descriptor stays free: head == tail means "empty" to the hardware */
    if (!(nic.tx[i].status & DESC_DD) || !(nic.tx[after].status & DESC_DD)) return -1;
    memcpy(nic.tx_buf + (size_t)i * BUF_SIZE, frame, len);
    nic.tx[i].len = (uint16_t)len;
    nic.tx[i].cmd = TX_CMD;
    nic.tx[i].status = 0;
    __sync_synchronize();
    nic.tx_next = after;
    e1000e_diag_frame(true, frame, len);
    write_tail(TDT, after);
    /* an answer may come soon: a task in a longer sleep is woken to poll fast */
    bool was_busy = quiet_us() < POLL_BUSY_US;
    nic.last_frame_us = platform_time_us();
    if (!was_busy && !nic.irq_seen && nic.wake.count < 1) sem_post(&nic.wake);
    return 0;
}

/* ---- receive ---- */
static unsigned receive(void)
{
    /* at most one ring per call, so that a flood cannot keep the link check from running */
    unsigned n;
    for (n = 0; n < RX_N; n++) {
        unsigned i = nic.rx_next;
        uint8_t status = nic.rx[i].status;
        if (!(status & DESC_DD)) break;
        __sync_synchronize();
        /* bit 0 of the first byte: a group address (broadcast or multicast) */
        if (!(nic.rx_buf[(size_t)i * BUF_SIZE] & 1) || n >= RX_BURST) nic.last_frame_us = platform_time_us();
        uint16_t len = nic.rx[i].len;
        bool last = status & DESC_EOP;
        if (last && !nic.rx_skip && !(nic.rx[i].errors & RX_BAD) && len <= BUF_SIZE) {
            e1000e_diag_frame(false, nic.rx_buf + (size_t)i * BUF_SIZE, len);
            netdev_rx(&nic.dev, nic.rx_buf + (size_t)i * BUF_SIZE, len);
        } else {
            nic.dev.counters.rx_dropped++;
        }
        nic.rx_skip = !last;
        nic.rx[i].status = 0;
        __sync_synchronize();
        write_tail(RDT, i);             /* the tail is the last descriptor the hardware may fill */
        nic.rx_next = (i + 1) % RX_N;
    }
    return n;
}

/* ---- link ---- */
static bool link_now(void) { return rd(STATUS) & STATUS_LU; }

static unsigned link_mbps(void)
{
    static const uint16_t mbps[4] = { 10, 100, 1000, 1000 };
    return mbps[(rd(STATUS) >> 6) & 3];
}

/* Before the stack hears of a new link: the chipset's MAC needs settings that depend on the speed */
static void link_changed(bool up)
{
    e1000e_diag_link(up);
    nic.tune_retry.wait_ms = 0;
    if (up && nic.chip->pch) e1000e_pch_link_up();
}

/* Wake the PHY and, on the chipset's MAC, set it up and negotiate again. If it cannot be had, the task tries
 * again: a skipped set-up can leave the link at 10 Mb/s. */
static void setup_phy(void)
{
    if (e1000e_phy_wake() && (!nic.chip->pch || e1000e_pch_init_phy())) e1000e_phy_done(&nic.setup_retry, "set-up");
    else e1000e_phy_later(&nic.setup_retry, "set-up");
}

/* The task is woken once, however many reasons there are */
static void wake_task(void) { if (nic.wake.count < 1) sem_post(&nic.wake); }

static void e1000e_isr(void *arg)
{
    uint32_t cause = rd(ICR);           /* reading clears it and releases the line */
    /* A line is shared. A message is always this card's, also when the poll has read its cause first. */
    if (!nic.msi && (!cause || cause == 0xFFFFFFFFu)) return;
    nic.irqs++;
    nic.irq_seen = true;
#ifdef E1000E_IRQ_DIES     /* test builds: the line stops delivering after a while */
    if (nic.irqs == E1000E_IRQ_DIES) wr(IMC, 0xFFFFFFFFu);
#endif
    wake_task();
}

/* A sleep ran out, no interrupt came during it, and there are frames: one was missed. A look that was woken says
 * nothing, since wake-ups can lag behind the frames. Without this a line that stops delivering leaves every
 * received frame to wait for the slow poll, a second each. */
static void interrupt_missed(void)
{
    static bool logged;
    nic.irq_seen = false;
    if (!logged) kprintf("[e1000e] frames arrived without an interrupt: polling\n");
    logged = true;
}

/* Test builds (-DE1000E_POLL_LOG): how often the task ran, so that the wake-ups at rest can be counted */
static void log_polls(void)
{
#ifdef E1000E_POLL_LOG
    static uint64_t since;
    static unsigned polls;
    uint64_t now = platform_time_us();
    polls++;
    if (now - since < 10000000) return;
    if (since) kprintf("[e1000e] polls per second: %u\n", (unsigned)(polls * 1000000ull / (now - since)));
    since = now;
    polls = 0;
#endif
}

static void e1000e_task(void *arg)
{
    for (;;) {
        uint32_t irqs = nic.irqs;
        bool woken = sem_wait_timeout(&nic.wake, poll_ms());
        /* While polling, clear the causes: nothing else does it for a message that was lost, and no other is
         * sent while they stand. Before receive(), so that a frame which comes later raises its own. */
        if (!nic.irq_seen) rd(ICR);
        if (receive() && !woken && nic.irq_seen && nic.irqs == irqs) interrupt_missed();
        if (e1000e_phy_due(&nic.setup_retry)) setup_phy();
        bool link = link_now();
        if (link != nic.dev.link) {
            link_changed(link);
            netdev_set_link(&nic.dev, link);
        } else if (link && e1000e_phy_due(&nic.tune_retry)) {
            e1000e_pch_link_up();
        }
        e1000e_diag_poll();
        log_polls();
    }
}

static void e1000e_status(struct netdev *d, struct net_info *info) { info->link_mbps = d->link ? link_mbps() : 0; }

static const struct netdev_ops e1000e_ops = { e1000e_send, e1000e_status };

/* ---- start ---- */
static const struct chip *chip_of(uint16_t device)
{
    for (unsigned i = 0; i < sizeof(chips) / sizeof(chips[0]); i++)
        if (chips[i].device == device) return &chips[i];
    return NULL;
}

/* The first supported controller. Other Intel Ethernet controllers are named in the log, so that the id of an
 * unsupported one can be read without a shell. */
static const struct pci_dev *find(const struct chip **chip)
{
    static const struct pci_match intel_ethernet = { 0x8086, PCI_ANY, 0x02, 0x00, PCI_ANY };
    const struct pci_dev *d;
    for (unsigned n = 0; (d = pci_find(&intel_ethernet, n)); n++) {
        if ((*chip = chip_of(d->device))) return d;
        kprintf("[e1000e] unsupported Intel Ethernet controller 8086:%04x at %02x:%02x.%u\n",
                d->device, d->bus, PCI_DEV(d), PCI_FN(d));
    }
    return NULL;
}

/* A device left in a low power state does not decode its registers */
static void power_on(const struct pci_dev *d)
{
    unsigned cap = pci_find_cap(d, 0x01, 0);
    if (!cap) return;
    uint16_t pmcsr = pci_cfg_r16(d, cap + 4);
    if (!(pmcsr & 3)) return;
    pci_cfg_w16(d, cap + 4, (uint16_t)(pmcsr & ~0x8003u));     /* D0; do not clear the wake status */
    platform_delay_us(10000);
}

static bool read_mac(uint8_t mac[6])
{
    uint32_t lo = rd(RAL0), hi = rd(RAH0);
    for (unsigned i = 0; i < 4; i++) mac[i] = (uint8_t)(lo >> (8 * i));
    mac[4] = (uint8_t)hi;
    mac[5] = (uint8_t)(hi >> 8);
    return (hi & RAH_AV) && !(mac[0] & 1) && (lo || (hi & 0xFFFF));
}

/* Stop whatever the firmware's own driver left running, before the rings move. Bus mastering is off. */
static void quiesce(void)
{
    wr(IMC, 0xFFFFFFFFu);
    wr(RCTL, 0);
    wr(TCTL, TCTL_PSP);
    rd(STATUS);                         /* the writes have reached the device */
    platform_delay_us(10000);
    rd(ICR);
}

/* The stop hook (pci.h): engines off, the PHY semaphore given back (a task may have held it when the machine was
 * taken from it), then "master disable" until the chip says no request is outstanding. */
static bool stop(const struct pci_dev *d)
{
    (void)d;
    quiesce();
    if (nic.chip->pch) e1000e_phy_release();
    wr(CTRL, rd(CTRL) | CTRL_GIO_MASTER_DISABLE);
    for (unsigned i = 0; i < 1000; i++) {
        if (!(rd(STATUS) & STATUS_GIO_MASTER_ENABLE)) return true;
        platform_delay_us(1000);
    }
    return false;
}

static bool setup_rings(void)
{
    uint64_t rxb_phys, txb_phys;
    nic.rx = dma_alloc(RX_N * sizeof(*nic.rx), 128, 0, &nic.rx_phys);
    nic.tx = dma_alloc(TX_N * sizeof(*nic.tx), 128, 0, &nic.tx_phys);
    nic.rx_buf = dma_alloc((size_t)RX_N * BUF_SIZE, BUF_SIZE, 0, &rxb_phys);
    nic.tx_buf = dma_alloc((size_t)TX_N * BUF_SIZE, BUF_SIZE, 0, &txb_phys);
    if (!nic.rx || !nic.tx || !nic.rx_buf || !nic.tx_buf) {
        dma_free((void *)nic.rx);
        dma_free((void *)nic.tx);
        dma_free(nic.rx_buf);
        dma_free(nic.tx_buf);
        return false;
    }
    for (unsigned i = 0; i < RX_N; i++) nic.rx[i].addr = rxb_phys + (uint64_t)i * BUF_SIZE;
    for (unsigned i = 0; i < TX_N; i++) {
        nic.tx[i].addr = txb_phys + (uint64_t)i * BUF_SIZE;
        nic.tx[i].status = DESC_DD;     /* free */
    }
    __sync_synchronize();

    /* one queue, legacy descriptors, no offloads, no interrupt delay: undo what a firmware driver may set */
    wr(MRQC, 0);
    wr(RXCSUM, 0);
    wr(RFCTL, rd(RFCTL) & ~RFCTL_EXSTEN);
    wr(RDTR, 0);
    wr(RADV, 0);
    wr(TIDV, 0);
    wr(TADV, 0);

    wr(RDBAL, (uint32_t)nic.rx_phys);
    wr(RDBAH, (uint32_t)(nic.rx_phys >> 32));
    wr(RDLEN, RX_N * sizeof(*nic.rx));
    wr(RDH, 0);
    wr(RDT, 0);
    wr(RXDCTL, rd(RXDCTL) & ~DCTL_WTHRESH);
    wr(TDBAL, (uint32_t)nic.tx_phys);
    wr(TDBAH, (uint32_t)(nic.tx_phys >> 32));
    wr(TDLEN, TX_N * sizeof(*nic.tx));
    wr(TDH, 0);
    wr(TDT, 0);
    wr(TXDCTL, (rd(TXDCTL) & ~DCTL_WTHRESH) | TXDCTL_WB_EACH);
    if (!rd(TIPG)) wr(TIPG, TIPG_COPPER);
    return true;
}

/* Only now may the device use the bus: it is stopped, and both rings point at this driver's memory */
static void start_rings(void)
{
    wr(CTRL, rd(CTRL) & ~CTRL_GIO_MASTER_DISABLE);
    pci_set_master(nic.pci, true);
    wr(RCTL, RCTL_EN | RCTL_BAM | RCTL_MPE | RCTL_SECRC);
    write_tail(RDT, RX_N - 1);          /* after the receiver is on */
    wr(TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD | TCTL_RTLC);
}

/* Find a supported controller on PCI, register it as a network interface and start its task. False if there is
 * none or it cannot be used; the reason is in the kernel log. */
static bool e1000e_start(void)
{
    const struct pci_dev *d = find(&nic.chip);
    if (!d) return false;
    nic.pci = d;
    kprintf("[e1000e] %s (8086:%04x) at %02x:%02x.%u\n", nic.chip->name, d->device, d->bus, PCI_DEV(d), PCI_FN(d));
    pci_set_master(d, false);           /* first: DMA that the firmware left running stops here */
    power_on(d);
    pci_enable_memory(d);
    struct pci_bar bar;
    nic.regs = (uintptr_t)pci_map_bar(d, 0, IO_UNCACHED, &bar);
    if (!nic.regs || rd(STATUS) == 0xFFFFFFFFu) {
        kprintf("[e1000e] the registers cannot be read\n");
        return false;
    }
    pci_set_stop(d, stop);
    quiesce();
    e1000e_diag_state("as found");
    if (nic.chip->pch) {
        e1000e_diag_phy("as found");
        e1000e_pch_reset();
    }
    if (!read_mac(nic.dev.mac)) {
        kprintf("[e1000e] no valid MAC address in the receive address register\n");
        return false;
    }
    if (!setup_rings()) {
        kprintf("[e1000e] out of memory\n");
        return false;
    }
    if (nic.chip->pch) e1000e_pch_init_mac();
    start_rings();
    wr(CTRL, (rd(CTRL) | CTRL_SLU) & ~(CTRL_FRCSPD | CTRL_FRCDPLX | CTRL_VME));
    setup_phy();
    kprintf("[e1000e] rings at %llx and %llx\n", (unsigned long long)nic.rx_phys, (unsigned long long)nic.tx_phys);
    e1000e_diag_state("set up");
    e1000e_diag_phy("set up");

    sem_init(&nic.wake, 0);
    nic.dev.driver = "e1000e";
    nic.dev.type = NET_TYPE_ETHERNET;
    nic.dev.link = link_now();
    nic.dev.ops = &e1000e_ops;
    if (nic.dev.link && nic.chip->pch) e1000e_pch_link_up();
    if (netdev_register(&nic.dev) != 0) {
        quiesce();                      /* the rings stay allocated: nothing may write to freed memory */
        pci_set_master(d, false);
        return false;
    }
    e1000e_diag_link(nic.dev.link);
    task_create("e1000e", e1000e_task, NULL, 4096, 3, NULL);
#ifdef E1000E_NO_IRQ    /* test builds: the polling path, as on a PC whose interrupt line never fires */
    int irq = -1;
#else
    int irq = pci_msi_request(d, e1000e_isr, NULL) == 0 ? PCI_IRQ_MSI : pci_irq_request(d, e1000e_isr, NULL);
#endif
    if (irq >= 0) {
        nic.msi = irq == PCI_IRQ_MSI;   /* set before IMS: nothing is raised until then */
        wr(IAM, 0);                     /* reading ICR clears every cause and masks nothing */
        wr(ITR, ITR_INTERVAL);
        wr(IMS, INT_LSC | INT_RXDMT0 | INT_RXO | INT_RXT0);
    }
    kprintf("[e1000e] %s\n", irq == PCI_IRQ_MSI ? "MSI interrupt and poll" : irq >= 0 ? "interrupt and poll" : "no interrupt: polling");
    return true;
}

DRIVER(e1000e, DRIVER_NET, 20, e1000e_start, devices);
