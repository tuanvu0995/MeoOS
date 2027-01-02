/* SATA disks on an AHCI controller, read only (include/disks.h, docs/drivers/internal-disks.md). Polled, command
 * slot 0, data through one page per port.
 *
 * Read only by construction: issue() sends nothing but IDENTIFY DEVICE and READ DMA EXT. A build with
 * DISK_INTERNAL_GRANT=1 or DISK_INTERNAL_ERASE=1 (docs/system/disks-design.md 6.2, 6.3) adds WRITE DMA EXT and FLUSH CACHE EXT, and no other
 * command that changes a disk. The controller is not reset, so the links stay as the firmware brought them up. */
#include "kernel.h"
#include "pci.h"
#include "diskdrv.h"

#define HBA_CAP   0x00
#define HBA_GHC   0x04
#define HBA_PI    0x0c
#define HBA_CAP2  0x24
#define HBA_BOHC  0x28
#define GHC_AE    (1u << 31)

#define P_CLB   0x00
#define P_CLBU  0x04
#define P_FB    0x08
#define P_FBU   0x0c
#define P_IS    0x10
#define P_IE    0x14
#define P_CMD   0x18
#define P_TFD   0x20
#define P_SIG   0x24
#define P_SSTS  0x28
#define P_SERR  0x30
#define P_CI    0x38
#define CMD_ST  (1u << 0)
#define CMD_FRE (1u << 4)
#define CMD_FR  (1u << 14)
#define CMD_CR  (1u << 15)
#define IS_TFES (1u << 30)
#define TFD_ERR 0x01u
#define TFD_DRQ 0x08u
#define TFD_BSY 0x80u

#define ATA_IDENTIFY     0xEC
#define ATA_READ_DMA_EXT 0x25
#ifdef DISK_WRITE_PATH
#define ATA_WRITE_DMA_EXT   0x35
#define ATA_FLUSH_CACHE_EXT 0xEA
#endif

/* One port's memory, in one page: command list (1 KB), received FIS (256 B), command table of slot 0 */
#define MEM_FIS    1024
#define MEM_TABLE  1280
#define PRDT       0x80

struct port {
    volatile uint32_t *regs;
    uint8_t *mem, *data;
    uint64_t mem_phys, data_phys;
    uint32_t sector_size;
    bool dead;
};

static struct port ports[DISKS_MAX];
static unsigned nports;
static struct { const struct pci_dev *d; volatile uint8_t *regs; uint32_t implemented; } hbas[2];

static uint32_t rd(volatile uint32_t *r, unsigned off) { return r[off / 4]; }
static void wr(volatile uint32_t *r, unsigned off, uint32_t v) { r[off / 4] = v; }

static bool wait_clear(volatile uint32_t *r, unsigned off, uint32_t mask, unsigned ms)
{
    for (unsigned i = 0; i <= ms; i++) {
        if (!(rd(r, off) & mask)) return true;
        platform_delay_us(1000);
    }
    return false;
}

/* Stop the command and FIS engines: after this the port moves no data */
static bool port_stop(volatile uint32_t *r)
{
    wr(r, P_CMD, rd(r, P_CMD) & ~CMD_ST);
    if (!wait_clear(r, P_CMD, CMD_CR, 600)) return false;
    wr(r, P_CMD, rd(r, P_CMD) & ~CMD_FRE);
    return wait_clear(r, P_CMD, CMD_FR, 600);
}

static bool allowed(uint8_t command)
{
#ifdef DISK_WRITE_PATH
    if (command == ATA_WRITE_DMA_EXT || command == ATA_FLUSH_CACHE_EXT) return true;
#endif
    return command == ATA_IDENTIFY || command == ATA_READ_DMA_EXT;
}

/* One command in slot 0 that moves 'bytes' between the disk and the data page, towards the disk for a write;
 * 0 bytes: no data. 0 or BLK_EIO. */
static int issue(struct port *p, uint8_t command, uint64_t lba, uint16_t count, uint32_t bytes)
{
    if (p->dead || !allowed(command)) return BLK_EIO;
    uint32_t direction = 0, limit = 10000000;
#ifdef DISK_WRITE_PATH
    if (command == ATA_WRITE_DMA_EXT) direction = 1u << 6;
    if (command == ATA_FLUSH_CACHE_EXT) limit = 30000000;      /* a disk may take long to empty its cache */
#endif
    uint32_t *header = (uint32_t *)p->mem;
    uint8_t *fis = p->mem + MEM_TABLE;
    uint32_t *prd = (uint32_t *)(fis + PRDT);
    memset(fis, 0, PRDT + 16);
    fis[0] = 0x27;                              /* register FIS, host to device */
    fis[1] = 0x80;                              /* ... a command */
    fis[2] = command;
    fis[4] = (uint8_t)lba;
    fis[5] = (uint8_t)(lba >> 8);
    fis[6] = (uint8_t)(lba >> 16);
    fis[7] = 0x40;                              /* LBA */
    fis[8] = (uint8_t)(lba >> 24);
    fis[9] = (uint8_t)(lba >> 32);
    fis[10] = (uint8_t)(lba >> 40);
    fis[12] = (uint8_t)count;
    fis[13] = (uint8_t)(count >> 8);
    if (bytes) {
        prd[0] = (uint32_t)p->data_phys;
        prd[1] = (uint32_t)(p->data_phys >> 32);
        prd[3] = bytes - 1;
    }
    uint64_t table = p->mem_phys + MEM_TABLE;
    header[0] = 5 | direction | (bytes ? 1u << 16 : 0);    /* FIS of 5 words, the direction, the data blocks */
    header[1] = 0;
    header[2] = (uint32_t)table;
    header[3] = (uint32_t)(table >> 32);
    __sync_synchronize();
    wr(p->regs, P_IS, 0xffffffffu);
    wr(p->regs, P_CI, 1);
    for (uint32_t us = 0; us < limit; us += 10) {
        uint32_t is = rd(p->regs, P_IS);
        if (is & IS_TFES) break;
        if (!(rd(p->regs, P_CI) & 1)) {
            __sync_synchronize();
            return rd(p->regs, P_TFD) & TFD_ERR ? BLK_EIO : 0;
        }
        platform_delay_us(10);
    }
    /* A failed or hung command leaves the port stopped for good: recovery needs a port reset, which a
     * listing does not need. */
    p->dead = true;
    port_stop(p->regs);
    return BLK_EIO;
}

static int port_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    struct port *p = ctx;
    uint8_t *out = buf;
    while (count) {
        uint32_t some = DISK_IO_BYTES / p->sector_size;
        if (some > count) some = count;
        if (issue(p, ATA_READ_DMA_EXT, lba, (uint16_t)some, some * p->sector_size)) return BLK_EIO;
        memcpy(out, p->data, some * p->sector_size);
        out += some * p->sector_size;
        lba += some;
        count -= some;
    }
    return 0;
}

/* IDENTIFY DEVICE into the port's data page, as a disk's identity; false: no disk answers */
static bool port_identity(struct port *p, struct disk_identity *out)
{
    if ((rd(p->regs, P_SSTS) & 15) != 3 || issue(p, ATA_IDENTIFY, 0, 0, 512)) return false;
    const uint16_t *id = (const uint16_t *)p->data;
    out->sectors = (uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    out->sector_size = 512;
    if ((id[106] & 0xd000) == 0x5000) out->sector_size = (id[117] | (uint32_t)id[118] << 16) * 2;
    disk_text(out->serial, p->data + 20, 20, true);
    disk_text(out->model, p->data + 54, 40, true);
    return true;
}

static int port_identify(void *ctx, struct disk_identity *out) { return port_identity(ctx, out) ? 0 : BLK_EIO; }

#ifdef DISK_WRITE_PATH
static int port_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    struct port *p = ctx;
    const uint8_t *in = buf;
    while (count) {
        uint32_t some = DISK_IO_BYTES / p->sector_size;
        if (some > count) some = count;
        memcpy(p->data, in, some * p->sector_size);
        if (issue(p, ATA_WRITE_DMA_EXT, lba, (uint16_t)some, some * p->sector_size)) return BLK_EIO;
        in += some * p->sector_size;
        lba += some;
        count -= some;
    }
    return 0;
}

static int port_flush(void *ctx) { return issue(ctx, ATA_FLUSH_CACHE_EXT, 0, 0, 0); }
#endif

/* The stop hook (include/pci.h) */
static bool stop(const struct pci_dev *d)
{
    for (unsigned h = 0; h < 2; h++) {
        if (hbas[h].d != d) continue;
        bool ok = true;
        for (unsigned n = 0; n < 32; n++)
            if (hbas[h].implemented >> n & 1) ok &= port_stop((volatile uint32_t *)(hbas[h].regs + 0x100 + 0x80 * n));
        return ok;
    }
    return false;
}

/* The disk on a port that has a link */
static void port_start(const struct pci_dev *d, volatile uint32_t *r, unsigned n, bool wide)
{
    if (nports == DISKS_MAX) return;
    struct port *p = &ports[nports];
    unsigned flags = wide ? 0 : DMA_BELOW_4G;
    p->regs = r;
    p->mem = dma_alloc(4096, 4096, flags, &p->mem_phys);
    p->data = dma_alloc(DISK_IO_BYTES, 4096, flags, &p->data_phys);
    if (!p->mem || !p->data) return;
    nports++;
    wr(r, P_CLB, (uint32_t)p->mem_phys);
    wr(r, P_CLBU, (uint32_t)(p->mem_phys >> 32));
    wr(r, P_FB, (uint32_t)(p->mem_phys + MEM_FIS));
    wr(r, P_FBU, (uint32_t)((p->mem_phys + MEM_FIS) >> 32));
    wr(r, P_IE, 0);
    wr(r, P_SERR, 0xffffffffu);
    wr(r, P_IS, 0xffffffffu);
    pci_set_master(d, true);                    /* every running port now has only our addresses */
    wr(r, P_CMD, rd(r, P_CMD) | CMD_FRE);
    if (!wait_clear(r, P_TFD, TFD_BSY | TFD_DRQ, 5000)) {
        kprintf("[ahci] port %u: the disk stays busy\n", n);
        return;
    }
    wr(r, P_CMD, rd(r, P_CMD) | CMD_ST);

    if (issue(p, ATA_IDENTIFY, 0, 0, 512)) { kprintf("[ahci] port %u: no answer to IDENTIFY\n", n); return; }
    const uint16_t *id = (const uint16_t *)p->data;
    uint64_t sectors = (uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    uint32_t sector_size = 512;
    if ((id[106] & 0xd000) == 0x5000) sector_size = (id[117] | (uint32_t)id[118] << 16) * 2;
    if (!(id[83] & 1u << 10) || !sectors || sector_size < 512 || sector_size > DISK_IO_BYTES ||
        (sector_size & (sector_size - 1))) {
        kprintf("[ahci] port %u: a disk this driver cannot read\n", n);
        return;
    }
    p->sector_size = sector_size;
    struct disk disk = { .bus = DISK_SATA, .pci_bus = d->bus, .pci_dev = PCI_DEV(d), .pci_fn = PCI_FN(d),
                         .sector_size = sector_size, .sectors = sectors, .read = port_read,
                         .identify = port_identify, .ctx = p };
    if (id[128] & 4) disk.flags |= DISK_F_LOCKED;       /* ATA security: the disk is locked */
    disk_text(disk.serial, p->data + 20, 20, true);
    disk_text(disk.model, p->data + 54, 40, true);
#ifdef DISK_WRITE_PATH
    if (id[83] & 1u << 13) {                        /* without FLUSH CACHE EXT the disk is never written */
        disk.write = port_write;
        disk.sync = port_flush;
        disk.flags |= DISK_F_WRITE_CACHE;
    }
#endif
    disk_add(&disk);
}

void ahci_probe(void)
{
    static const struct pci_match ahci = { PCI_ANY, PCI_ANY, 0x01, 0x06, 0x01 };
    static const struct pci_match raid = { PCI_ANY, PCI_ANY, 0x01, 0x04, PCI_ANY };
    const struct pci_dev *d;
    for (unsigned n = 0; (d = pci_find(&raid, n)) != NULL; n++)
        kprintf("[ahci] %02x:%02x.%u: a storage controller in RAID mode: set the firmware to AHCI to see its disks\n",
                d->bus, PCI_DEV(d), PCI_FN(d));
    for (unsigned h = 0; h < 2 && (d = pci_find(&ahci, h)) != NULL; h++) {
        struct pci_bar bar;
        pci_enable_memory(d);
        volatile uint8_t *regs = pci_map_bar(d, 5, IO_UNCACHED, &bar);
        if (!regs || bar.size < 0x180) {
            kprintf("[ahci] %02x:%02x.%u: cannot map the registers\n", d->bus, PCI_DEV(d), PCI_FN(d));
            continue;
        }
        volatile uint32_t *r = (volatile uint32_t *)regs;
        if (rd(r, HBA_CAP2) & 1) {                      /* ask the firmware to let go */
            wr(r, HBA_BOHC, rd(r, HBA_BOHC) | 2);
            platform_delay_us(25000);                   /* the firmware's time to say that it is busy */
            if (!wait_clear(r, HBA_BOHC, 1 | 1u << 4, 2000)) {
                kprintf("[ahci] %02x:%02x.%u: the firmware does not release the controller: it is left alone\n",
                        d->bus, PCI_DEV(d), PCI_FN(d));
                continue;
            }
        }
        wr(r, HBA_GHC, rd(r, HBA_GHC) | GHC_AE);
        uint32_t implemented = rd(r, HBA_PI), usable = 0;
        for (unsigned n = 0; n < 32; n++)               /* ports that would reach past the BAR do not exist */
            if (implemented >> n & 1 && 0x100 + 0x80 * (n + 1) <= bar.size) usable |= 1u << n;
        hbas[h].d = d;
        hbas[h].regs = regs;
        hbas[h].implemented = usable;
        /* Stop every port first: bus mastering goes on only when none has an address of the firmware */
        bool stopped = true;
        for (unsigned n = 0; n < 32; n++)
            if (usable >> n & 1) stopped &= port_stop((volatile uint32_t *)(regs + 0x100 + 0x80 * n));
        if (!stopped) {
            kprintf("[ahci] %02x:%02x.%u: a port does not stop: the controller is left alone\n",
                    d->bus, PCI_DEV(d), PCI_FN(d));
            continue;
        }
        pci_set_stop(d, stop);
        bool wide = rd(r, HBA_CAP) >> 31;
        for (unsigned n = 0; n < 32; n++) {
            if (!(usable >> n & 1)) continue;
            volatile uint32_t *port = (volatile uint32_t *)(regs + 0x100 + 0x80 * n);
            uint32_t sig = rd(port, P_SIG);
            if ((rd(port, P_SSTS) & 15) != 3) continue;                      /* nothing connected */
            if (sig == 0xEB140101 || sig == 0x96690101 || sig == 0xC33C0101) continue;   /* not a disk */
            port_start(d, port, n, wide);
        }
    }
}
