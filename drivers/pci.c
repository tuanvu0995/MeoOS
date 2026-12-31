/* PCI core (include/pci.h): enumeration, configuration access, capabilities, BARs, interrupts.
 * Nothing here depends on the architecture; the machine is described by platform_pci_host(). */
#include "kernel.h"
#include "ksync.h"
#include "pci.h"

#define MAX_DEVS 64

static struct pci_host host;
static struct pci_dev devs[MAX_DEVS];
static unsigned ndevs;
static int state;                       /* 0 not scanned, 1 scanned, -1 no PCI */
static struct rmutex scan_lock = RMUTEX_INIT;   /* the first scan; later callers wait for its result */
static uint64_t next_mem;               /* next free address in the platform's window */

static uint32_t rd32(unsigned bus, unsigned devfn, unsigned off)
{
    if (host.ecam && bus >= host.bus_start)
        return *(volatile uint32_t *)(host.ecam + ((uintptr_t)(bus - host.bus_start) << 20) + (devfn << 12) + (off & 0xffc));
    if (host.cfg_read && off < 256) return host.cfg_read(bus, devfn, off & 0xfc);
    return 0xffffffffu;
}

static void wr32(unsigned bus, unsigned devfn, unsigned off, uint32_t v)
{
    if (host.ecam && bus >= host.bus_start)
        *(volatile uint32_t *)(host.ecam + ((uintptr_t)(bus - host.bus_start) << 20) + (devfn << 12) + (off & 0xffc)) = v;
    else if (host.cfg_write && off < 256) host.cfg_write(bus, devfn, off & 0xfc, v);
}

static void scan_once(void)
{
    if (state) return;
    state = -1;
    if (!platform_pci_host(&host)) return;
    state = 1;
    next_mem = host.mem_base;
    for (unsigned bus = host.bus_start; bus <= host.bus_end; bus++)
        for (unsigned devfn = 0; devfn < 256; devfn++) {
            if ((devfn & 7) && !(rd32(bus, devfn & ~7u, 0x0c) & 0x800000)) continue;    /* single-function device */
            uint32_t id = rd32(bus, devfn, 0);
            if ((id & 0xffff) == 0xffff || ndevs == MAX_DEVS) continue;
            uint32_t cls = rd32(bus, devfn, 0x08);
            struct pci_dev *d = &devs[ndevs++];
            d->bus = (uint8_t)bus;
            d->devfn = (uint8_t)devfn;
            d->vendor = (uint16_t)id;
            d->device = (uint16_t)(id >> 16);
            d->class = (uint8_t)(cls >> 24);
            d->subclass = (uint8_t)(cls >> 16);
            d->prog_if = (uint8_t)(cls >> 8);
            d->revision = (uint8_t)cls;
            d->header = (rd32(bus, devfn, 0x0c) >> 16) & 0x7f;
        }
}

/* Long (thousands of configuration reads), so a mutex and not masked interrupts */
static void scan(void)
{
    rmutex_lock(&scan_lock);
    scan_once();
    rmutex_unlock(&scan_lock);
}

unsigned pci_count(void) { scan(); return ndevs; }
const struct pci_dev *pci_get(unsigned i) { scan(); return i < ndevs ? &devs[i] : NULL; }

const struct pci_dev *pci_find(const struct pci_match *m, unsigned nth)
{
    scan();
    for (unsigned i = 0; i < ndevs; i++) {
        const struct pci_dev *d = &devs[i];
        if ((m->vendor != PCI_ANY && m->vendor != d->vendor) || (m->device != PCI_ANY && m->device != d->device) ||
            (m->class != PCI_ANY && m->class != d->class) || (m->subclass != PCI_ANY && m->subclass != d->subclass) ||
            (m->prog_if != PCI_ANY && m->prog_if != d->prog_if)) continue;
        if (!nth--) return d;
    }
    return NULL;
}

const struct pci_dev *pci_at(unsigned bus, unsigned dev, unsigned fn)
{
    scan();
    for (unsigned i = 0; i < ndevs; i++)
        if (devs[i].bus == bus && devs[i].devfn == ((dev << 3) | fn)) return &devs[i];
    return NULL;
}

uint32_t pci_cfg_r32(const struct pci_dev *d, unsigned off) { return rd32(d->bus, d->devfn, off); }
uint16_t pci_cfg_r16(const struct pci_dev *d, unsigned off) { return (uint16_t)(pci_cfg_r32(d, off) >> (8 * (off & 2))); }
uint8_t  pci_cfg_r8(const struct pci_dev *d, unsigned off)  { return (uint8_t)(pci_cfg_r32(d, off) >> (8 * (off & 3))); }
void     pci_cfg_w32(const struct pci_dev *d, unsigned off, uint32_t v) { wr32(d->bus, d->devfn, off, v); }

/* Narrow writes are read-modify-write of the 32-bit register. Do not use them on registers whose other
 * bytes are cleared by writing 1 (the status register at 0x06): write the whole register instead. */
void pci_cfg_w16(const struct pci_dev *d, unsigned off, uint16_t v)
{
    unsigned sh = 8 * (off & 2);
    pci_cfg_w32(d, off, (pci_cfg_r32(d, off) & ~(0xffffu << sh)) | ((uint32_t)v << sh));
}
void pci_cfg_w8(const struct pci_dev *d, unsigned off, uint8_t v)
{
    unsigned sh = 8 * (off & 3);
    pci_cfg_w32(d, off, (pci_cfg_r32(d, off) & ~(0xffu << sh)) | ((uint32_t)v << sh));
}

unsigned pci_find_cap(const struct pci_dev *d, unsigned id, unsigned after)
{
    if (!(pci_cfg_r32(d, 0x04) & (1u << 20))) return 0;                 /* status: capability list */
    unsigned p = after ? pci_cfg_r8(d, after + 1) : pci_cfg_r8(d, 0x34);
    for (int n = 0; (p &= 0xfc) && n < 48; p = pci_cfg_r8(d, p + 1), n++)
        if (pci_cfg_r8(d, p) == id) return p;
    return 0;
}

unsigned pci_find_ext_cap(const struct pci_dev *d, unsigned id, unsigned after)
{
    unsigned p = after ? pci_cfg_r32(d, after) >> 20 : 0x100;
    for (int n = 0; p >= 0x100 && n < 256; n++) {
        uint32_t h = pci_cfg_r32(d, p);
        if (h == 0xffffffffu || !h) return 0;
        if ((h & 0xffff) == id) return p;
        p = h >> 20;
    }
    return 0;
}

static void command(const struct pci_dev *d, unsigned set, unsigned clear)
{
    pci_cfg_w32(d, 0x04, ((pci_cfg_r32(d, 0x04) & 0xffff) | set) & ~clear);     /* status half written as 0: unchanged */
}

static uint8_t mastered[(MAX_DEVS + 7) / 8];       /* which functions we let master the bus */
static uint8_t msi_on[(MAX_DEVS + 7) / 8];         /* which functions send messages (pci_msi_request) */

static pci_stop_fn stops[MAX_DEVS];

static void note_master(const struct pci_dev *d)
{
    size_t i = (size_t)(d - devs);
    if (i < MAX_DEVS) mastered[i / 8] |= (uint8_t)(1u << i % 8);
}

void pci_set_stop(const struct pci_dev *d, pci_stop_fn stop)
{
    size_t i = (size_t)(d - devs);
    if (i < MAX_DEVS) stops[i] = stop;
}

bool pci_in_use(const struct pci_dev *d)
{
    size_t i = (size_t)(d - devs);
    return i < MAX_DEVS && (stops[i] || (mastered[i / 8] >> i % 8 & 1));
}

bool pci_stop_all(void)
{
    bool ok = true;
    for (unsigned i = 0; i < ndevs; i++) {
        const struct pci_dev *d = &devs[i];
        if (!stops[i] && !(mastered[i / 8] >> i % 8 & 1)) continue;
        bool done = !stops[i] || stops[i](d);
        pci_msi_release(d);                             /* no message to whoever comes next */
        pci_set_master(d, false);
        if (pci_cfg_r32(d, 0x04) & 4) done = false;
        kprintf("[pci] %02x:%02x.%u %s\n", d->bus, PCI_DEV(d), PCI_FN(d), done ? "stopped" : "DID NOT STOP");
        ok = ok && done;
    }
    return ok;
}

void pci_enable(const struct pci_dev *d) { note_master(d); command(d, 2 | 4, 0); }     /* memory space, bus master */
void pci_enable_memory(const struct pci_dev *d) { command(d, 2, 0); }
void pci_set_master(const struct pci_dev *d, bool on)
{
    if (on) note_master(d);
    command(d, on ? 4 : 0, on ? 0 : 4);
}

/* Interrupts masked, which on several cores holds the kernel lock: see pci_bar() */
static bool bar_locked(const struct pci_dev *d, unsigned n, struct pci_bar *out)
{
    unsigned max = d->header == 0 ? 6 : d->header == 1 ? 2 : 0;
    if (n >= max) return false;
    for (unsigned i = 0; i < n; i++)                    /* n must not be the upper half of a 64-bit BAR */
        if ((pci_cfg_r32(d, 0x10 + 4 * i) & 7) == 4 && i + 1 == n) return false;
    unsigned reg = 0x10 + 4 * n;
    uint32_t lo = pci_cfg_r32(d, reg), hi = 0;
    bool io = lo & 1, wide = !io && (lo & 6) == 4;
    uint32_t mask = io ? ~3u : ~15u;
    if (wide) hi = pci_cfg_r32(d, reg + 4);

    /* size: write ones, read back, restore. The device does not decode meanwhile: the ones are no address. */
    uint32_t decode = pci_cfg_r32(d, 0x04) & 3;         /* I/O and memory space */
    if (decode) command(d, 0, decode);
    pci_cfg_w32(d, reg, 0xffffffffu);
    uint32_t slo = pci_cfg_r32(d, reg), shi = 0xffffffffu;
    pci_cfg_w32(d, reg, lo);
    if (wide) {
        pci_cfg_w32(d, reg + 4, 0xffffffffu);
        shi = pci_cfg_r32(d, reg + 4);
        pci_cfg_w32(d, reg + 4, hi);
    }
    if (decode) command(d, decode, 0);
    uint64_t size = ~(((uint64_t)shi << 32) | (slo & mask)) + 1;
    if (!wide) size &= 0xffffffffu;
    if (io) size &= 0xffff;
    if (!(slo & mask) && !(wide && shi)) return false;  /* not implemented */

    uint64_t addr = ((uint64_t)hi << 32) | (lo & mask);
    if (!addr && !io && host.mem_size) {                /* the firmware left it unassigned: place it */
        uint64_t a = (next_mem + size - 1) & ~(size - 1);
        if (a + size > host.mem_base + host.mem_size || (!wide && a + size > 0x100000000ull)) return false;
        next_mem = a + size;
        addr = a;
        pci_cfg_w32(d, reg, (uint32_t)a | (lo & 15));
        if (wide) pci_cfg_w32(d, reg + 4, (uint32_t)(a >> 32));
    }
    if (!addr) return false;
    out->addr = addr;
    out->size = size;
    out->flags = (io ? PCI_BAR_IO : 0) | (wide ? PCI_BAR_64 : 0) | (!io && (lo & 8) ? PCI_BAR_PREFETCH : 0);
    return true;
}

/* One piece: sizing must not be read by another core as an address, and two BARs must not be placed at the
 * same one. A few configuration accesses. */
bool pci_bar(const struct pci_dev *d, unsigned n, struct pci_bar *out)
{
    irq_state_t f = arch_irq_save();
    bool ok = bar_locked(d, n, out);
    arch_irq_restore(f);
    return ok;
}

void *pci_map_bar(const struct pci_dev *d, unsigned n, int cache, struct pci_bar *out)
{
    struct pci_bar b;
    if (!pci_bar(d, n, &b) || (b.flags & PCI_BAR_IO)) return NULL;
    if (out) *out = b;
    return arch_map_io(b.addr, b.size, cache);
}

void *pci_map_firmware_bar(const struct pci_dev *d, unsigned n, size_t size)
{
    if (d->header != 0 || n >= 6 || !size) return NULL;
    uint32_t lo = pci_cfg_r32(d, 0x10 + 4 * n), hi = 0;
    if (!(pci_cfg_r16(d, 0x04) & 2) || (lo & 1)) return NULL;       /* memory decoding off, or an I/O range */
    if ((lo & 6) == 4) {
        if (n == 5) return NULL;
        hi = pci_cfg_r32(d, 0x10 + 4 * n + 4);
    }
    uint64_t addr = (uint64_t)hi << 32 | (lo & ~15u);
    return addr ? arch_map_io(addr, size, IO_UNCACHED) : NULL;
}

int pci_irq_request(const struct pci_dev *d, void (*handler)(void *arg), void *arg)
{
    if (pci_cfg_r8(d, 0x3d) && platform_pci_intx(d, handler, arg) == 0) {
        command(d, 0, 1u << 10);
        return PCI_IRQ_INTX;
    }
    return -1;
}

/* The MSI capability: control in the upper half of the first word (bit 16 enable, 20-22 how many vectors,
 * 23 64-bit address, 24 per-vector masking), then address, upper address if 64-bit, data, mask */
#define MSI_CTL_ENABLE  (1u << 16)
#define MSI_CTL_MME     (7u << 20)
#define MSI_CTL_64      (1u << 23)
#define MSI_CTL_MASKING (1u << 24)

int pci_msi_request(const struct pci_dev *d, void (*handler)(void *arg), void *arg)
{
    uint64_t addr;
    uint32_t data;
    unsigned cap = pci_find_cap(d, 0x05, 0);
    if (!cap || platform_pci_msi(handler, arg, &addr, &data) != 0) return -1;
    uint32_t ctl = pci_cfg_r32(d, cap);
    bool wide = ctl & MSI_CTL_64;
    pci_cfg_w32(d, cap, ctl & ~(MSI_CTL_ENABLE | MSI_CTL_MME));       /* off while it is filled in */
    pci_cfg_w32(d, cap + 4, (uint32_t)addr);
    if (wide) pci_cfg_w32(d, cap + 8, (uint32_t)(addr >> 32));
    pci_cfg_w32(d, cap + (wide ? 12 : 8), data);
    if (ctl & MSI_CTL_MASKING) pci_cfg_w32(d, cap + (wide ? 16 : 12), 0);
    pci_cfg_w32(d, cap, (ctl & ~MSI_CTL_MME) | MSI_CTL_ENABLE);        /* one vector */
    command(d, 1u << 10, 0);                                            /* INTx off */
    irq_state_t f = arch_irq_save();
    unsigned i = (unsigned)(d - devs);                                  /* every pci_dev is one of devs[] */
    msi_on[i / 8] |= (uint8_t)(1u << i % 8);
    arch_irq_restore(f);
    return 0;
}

void pci_msi_release(const struct pci_dev *d)
{
    unsigned i = (unsigned)(d - devs);
    irq_state_t f = arch_irq_save();
    if (msi_on[i / 8] >> i % 8 & 1) {
        unsigned cap = pci_find_cap(d, 0x05, 0);
        uint32_t ctl = pci_cfg_r32(d, cap);
        pci_cfg_w32(d, cap, ctl & ~MSI_CTL_ENABLE);
        platform_pci_msi_free(pci_cfg_r32(d, cap + (ctl & MSI_CTL_64 ? 12 : 8)) & 0xffff);
        msi_on[i / 8] &= (uint8_t)~(1u << i % 8);
    }
    arch_irq_restore(f);
}

#include "c3os.h"
APP(lspci, "", "list PCI devices")
{
    if (!pci_count()) { printf("no PCI devices\n"); return 0; }
    for (unsigned i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        printf("%02x:%02x.%u %04x:%04x class %02x%02x%02x\n", d->bus, PCI_DEV(d), PCI_FN(d), d->vendor, d->device,
               d->class, d->subclass, d->prog_if);
    }
    return 0;
}
