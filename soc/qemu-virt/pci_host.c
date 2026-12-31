/* QEMU virt (ARM64): the platform hook of include/pci.h. The machine's PCIe host ("pci-host-ecam-generic")
 * is read from the device tree that QEMU leaves at the start of RAM: the ECAM area, the bus range, the
 * 32-bit memory window for BARs (nothing assigns them when the kernel is started without firmware) and the
 * interrupt map of the four legacy INTx lines, which arrive as level-triggered GIC interrupts.
 *
 * Limits: arch_map_io() reaches the first gigabyte only, so QEMU must place the ECAM area there
 * (-M virt,highmem-ecam=off; the 32-bit memory window is always below 1 GB). No MSI: the GICv2m frame is
 * not driven, INTx is enough for the devices used here. */
#include "kernel.h"
#include "soc.h"
#include "pci.h"

/* ---- flattened device tree, read-only, just enough to find a node and its properties ---- */
#define FDT_BEGIN_NODE 1
#define FDT_END_NODE   2
#define FDT_PROP       3
#define FDT_NOP        4

static const uint8_t *fdt;                      /* NULL: no device tree */
static uint32_t fdt_struct, fdt_strings, fdt_end;

static uint32_t be32(const void *p) { return __builtin_bswap32(*(const uint32_t *)p); }
static uint64_t cells(const uint8_t *p, unsigned n) { return n == 2 ? (uint64_t)be32(p) << 32 | be32(p + 4) : be32(p); }

static bool fdt_open(void)
{
    const uint8_t *p = phys_to_virt(DTB_ADDR);
    if (be32(p) != 0xd00dfeedu) return false;
    fdt = p;
    fdt_struct = be32(p + 8);
    fdt_strings = be32(p + 12);
    fdt_end = fdt_struct + be32(p + 36);
    return true;
}

/* A property of the node whose FDT_BEGIN_NODE token is at 'node'; NULL if it has none of that name */
static const uint8_t *fdt_prop(uint32_t node, const char *name, uint32_t *len)
{
    uint32_t o = node + 4;
    o += ((uint32_t)strlen((const char *)fdt + o) + 4) & ~3u;          /* the node's name */
    while (o + 12 <= fdt_end) {
        uint32_t t = be32(fdt + o);
        if (t == FDT_NOP) { o += 4; continue; }
        if (t != FDT_PROP) break;                                       /* properties come before child nodes */
        uint32_t n = be32(fdt + o + 4);
        if (!strcmp((const char *)fdt + fdt_strings + be32(fdt + o + 8), name)) { if (len) *len = n; return fdt + o + 12; }
        o += 12 + ((n + 3) & ~3u);
    }
    return NULL;
}

/* The first node that has property 'name' whose value starts with the 'n' bytes at 'value'; 0 if none */
static uint32_t fdt_find(const char *name, const void *value, uint32_t n)
{
    for (uint32_t o = fdt_struct; o + 4 <= fdt_end; ) {
        uint32_t t = be32(fdt + o), len;
        if (t == FDT_BEGIN_NODE) {
            const uint8_t *v = fdt_prop(o, name, &len);
            if (v && len >= n && !memcmp(v, value, n)) return o;
            o += 4 + (((uint32_t)strlen((const char *)fdt + o + 4) + 4) & ~3u);
        } else if (t == FDT_PROP) o += 12 + ((be32(fdt + o + 4) + 3) & ~3u);
        else if (t == FDT_END_NODE || t == FDT_NOP) o += 4;
        else break;
    }
    return 0;
}

static unsigned fdt_cell_prop(uint32_t node, const char *name, unsigned fallback)
{
    uint32_t len;
    const uint8_t *v = fdt_prop(node, name, &len);
    return v && len == 4 ? be32(v) : fallback;
}

/* ---- the host bridge ---- */
static uint32_t pcie;                           /* its node, 0 if the machine has none */

bool platform_pci_host(struct pci_host *h)
{
    static const char compat[] = "pci-host-ecam-generic";
    uint32_t len;
    if (!fdt_open() || !(pcie = fdt_find("compatible", compat, sizeof(compat)))) return false;
    /* the root node has #address-cells = #size-cells = 2 on this machine */
    const uint8_t *reg = fdt_prop(pcie, "reg", &len), *bus = fdt_prop(pcie, "bus-range", NULL);
    if (!reg || len < 16) return false;
    uint64_t ecam = cells(reg, 2), ecam_size = cells(reg + 8, 2);
    h->ecam = (uintptr_t)arch_map_io(ecam, ecam_size, IO_UNCACHED);
    if (!h->ecam) {
        kprintf("[pci] configuration space at 0x%llx is out of reach: start QEMU with -M virt,highmem-ecam=off\n",
                (unsigned long long)ecam);
        return false;
    }
    h->bus_start = bus ? (uint8_t)be32(bus) : 0;
    h->bus_end = (uint8_t)(h->bus_start + (ecam_size >> 20) - 1);
    if (bus && be32(bus + 4) < h->bus_end) h->bus_end = (uint8_t)be32(bus + 4);
    /* ranges: (flags, PCI address 2 cells) (CPU address 2 cells) (size 2 cells). Take the 32-bit memory
     * space where PCI and CPU addresses are the same. */
    const uint8_t *r = fdt_prop(pcie, "ranges", &len);
    for (; r && len >= 28; r += 28, len -= 28)
        if ((be32(r) >> 24 & 3) == 2 && cells(r + 4, 2) == cells(r + 12, 2)) {
            h->mem_base = cells(r + 12, 2);
            h->mem_size = cells(r + 20, 2);
            break;
        }
    return true;
}

/* ---- INTx: four shared lines ---- */
#define INTX_LINES    4
#define INTX_HANDLERS 4
static struct { unsigned irq; struct { void (*fn)(void *); void *arg; } h[INTX_HANDLERS]; } intx[INTX_LINES];

/* The GIC interrupt of the device's INTx pin, from the bridge's interrupt-map; 0 if it has none */
static unsigned intx_irq(const struct pci_dev *d, unsigned pin)
{
    uint32_t len, mlen;
    const uint8_t *map = fdt_prop(pcie, "interrupt-map", &len), *mask = fdt_prop(pcie, "interrupt-map-mask", &mlen);
    if (!map || !mask || mlen != 16) return 0;
    uint32_t addr = ((uint32_t)d->bus << 16 | (uint32_t)d->devfn << 8) & be32(mask);
    pin &= be32(mask + 12);
    while (len >= 20) {
        /* child: address (3 cells), pin (1); then the parent's phandle, unit address and interrupt specifier */
        uint32_t phandle = __builtin_bswap32(be32(map + 16)), parent = fdt_find("phandle", &phandle, 4);
        if (!parent) return 0;
        unsigned pa = fdt_cell_prop(parent, "#address-cells", 0), pi = fdt_cell_prop(parent, "#interrupt-cells", 3);
        uint32_t entry = (5 + pa + pi) * 4;
        if (len < entry || pi < 2) return 0;
        const uint8_t *spec = map + (5 + pa) * 4;       /* GIC: type (0 = SPI), number, flags */
        if (be32(map) == addr && be32(map + 12) == pin) return be32(spec) == 0 ? 32 + be32(spec + 4) : 0;
        map += entry;
        len -= entry;
    }
    return 0;
}

int platform_pci_intx(const struct pci_dev *d, void (*handler)(void *arg), void *arg)
{
    unsigned irq = pcie ? intx_irq(d, pci_cfg_r8(d, 0x3d)) : 0;
    if (!irq) return -1;
    for (int l = 0; l < INTX_LINES; l++) {
        if (intx[l].irq && intx[l].irq != irq) continue;
        for (int k = 0; k < INTX_HANDLERS; k++) {
            if (intx[l].h[k].fn) continue;
            irq_state_t f = arch_irq_save();
            intx[l].h[k].arg = arg;
            intx[l].h[k].fn = handler;
            intx[l].irq = irq;
            arch_irq_restore(f);
            gic_enable(irq);
            return 0;
        }
        return -1;
    }
    return -1;
}

/* Called by platform_irq() for interrupts it does not know. The lines are level-triggered and shared:
 * every handler on the line looks at its own device. */
void pci_intx_dispatch(unsigned irq)
{
    for (int l = 0; l < INTX_LINES; l++)
        if (intx[l].irq == irq)
            for (int k = 0; k < INTX_HANDLERS && intx[l].h[k].fn; k++) intx[l].h[k].fn(intx[l].h[k].arg);
}

int platform_pci_msi(void (*handler)(void *arg), void *arg, uint64_t *addr, uint32_t *data) { return -1; }
void platform_pci_msi_free(uint32_t data) { }
