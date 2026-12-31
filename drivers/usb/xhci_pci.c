/* Where xHCI controllers come from: PCI class 0c.03.30 (include/pci.h). This is the only file of the
 * USB stack that knows about the bus; a controller that is not on PCI needs another file like this. */
#include "kernel.h"
#include "pci.h"
#include "usb.h"

static void irq(void *arg) { xhci_irq(arg); }

/* Bus mastering: the controller's access to memory. The whole command register is written (the status half
 * as zeros, which changes nothing there); memory decoding stays on either way. */
static void bus_master(void *arg, bool on)
{
    const struct pci_dev *d = arg;
    uint32_t cmd = pci_cfg_r32(d, 0x04) & 0xffff;
    pci_cfg_w32(d, 0x04, on ? cmd | 2 | 4 : (cmd | 2) & ~4u);
}

/* Registers reachable, bus mastering left exactly as the firmware had it */
static void decode_on(const struct pci_dev *d)
{
    pci_cfg_w32(d, 0x04, (pci_cfg_r32(d, 0x04) & 0xffff) | 2);
}

static struct { const struct pci_dev *d; volatile uint8_t *mmio; } found[USB_MAX_HC];

static bool wait_bits(volatile const uint32_t *reg, uint32_t mask, uint32_t want)
{
    for (int i = 0; i < 1000; i++) {
        if ((*reg & mask) == want) return true;
        platform_delay_us(1000);
    }
    return false;
}

/* The stop hook (include/pci.h): halt the controller, then reset it, after which it remembers no ring. No
 * lock, no sleep: the machine is going down or being handed over, and the other cores are stopped. */
static bool stop(const struct pci_dev *d)
{
    for (unsigned n = 0; n < USB_MAX_HC; n++) {
        if (found[n].d != d) continue;
        volatile uint8_t *mmio = found[n].mmio;
        uint32_t caplength = *(volatile uint32_t *)mmio & 0xff;
        volatile uint32_t *cmd = (volatile uint32_t *)(mmio + caplength), *sts = cmd + 1;
        *cmd &= ~1u;                                        /* USBCMD: clear Run/Stop */
        if (!wait_bits(sts, 1u, 1u)) return false;          /* USBSTS: HCHalted */
        *cmd |= 2u;                                         /* HCRST */
        return wait_bits(cmd, 2u, 0) && wait_bits(sts, 1u << 11, 0);   /* reset over, controller ready */
    }
    return false;
}

void xhci_pci_probe(void)
{
    static const struct pci_match xhci = { PCI_ANY, PCI_ANY, 0x0c, 0x03, 0x30 };
    static char names[USB_MAX_HC][12];
    const struct pci_dev *d;
    for (unsigned n = 0; n < USB_MAX_HC && (d = pci_find(&xhci, n)) != NULL; n++) {
        struct pci_bar bar;
        /* Bus mastering is never switched on here. xhci_start() takes the controller from the firmware first,
         * then switches it off, halts and resets the controller, and only then switches it on. */
        decode_on(d);
        void *mmio = pci_map_bar(d, 0, IO_UNCACHED, &bar);
        ksnprintf(names[n], sizeof(names[n]), "%02x:%02x.%u", d->bus, PCI_DEV(d), PCI_FN(d));
        if (!mmio) { kprintf("[usb] %s: cannot map the controller's registers\n", names[n]); continue; }
        found[n].d = d;
        found[n].mmio = mmio;
        pci_set_stop(d, stop);                  /* also for one that fails to start: it may still be running */
        struct xhci *x = xhci_start(mmio, names[n], bus_master, (void *)(uintptr_t)d);
        if (!x) continue;
#ifdef USB_NO_IRQ                       /* a test build: the path of a PC that cannot route the interrupt */
        int how = -1;
        (void)irq;
#else
        int how = pci_msi_request(d, irq, x) == 0 ? PCI_IRQ_MSI : pci_irq_request(d, irq, x);
#endif
        if (how >= 0) xhci_irq_enable(x, how == PCI_IRQ_MSI);
        kprintf("[usb] %s: %s\n", names[n], how == PCI_IRQ_MSI ? "MSI interrupt" :
                how == PCI_IRQ_INTX ? "INTx interrupt" : "no interrupt, polling");
        usb_hc_add(x);
    }
}
