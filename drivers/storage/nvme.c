/* NVMe, read only (include/disks.h, docs/drivers/internal-disks.md). Polled: one command at a time on one queue pair
 * of each kind, data through one page.
 *
 * Read only by construction: command() sends nothing but the opcodes in admin_allowed and NVM_READ. A build with
 * DISK_INTERNAL_GRANT=1 or DISK_INTERNAL_ERASE=1 (docs/system/disks-design.md 6.2, 6.3) adds Write and Flush, and no other command that changes a
 * disk. */
#include "kernel.h"
#include "ksync.h"
#include "pci.h"
#include "diskdrv.h"

#define NVME_MAX      4         /* controllers */
#define NS_MAX        4         /* namespaces of one controller */
#define QDEPTH        8         /* entries of every queue; a page holds far more */
#define CMD_TIMEOUT_US 5000000u
#define SHUT_MIN_MS    2000u     /* waited for a shutdown unless the controller asks for longer (RTD3E) */
#define SHUT_MAX_MS    10000u

#define REG_CAP   0x00
#define REG_INTMS 0x0c
#define REG_CC    0x14
#define REG_CSTS  0x1c
#define REG_AQA   0x24
#define REG_ASQ   0x28
#define REG_ACQ   0x30
#define DOORBELLS 0x1000

#define CC_EN        1u
#define CC_SHN       (3u << 14)
#define CC_SHN_STOP  (1u << 14)
#define CC_SIZES     ((6u << 16) | (4u << 20))     /* 64-byte commands, 16-byte completions */
#define CSTS_RDY     1u
#define CSTS_CFS     2u
#define CSTS_SHST    (3u << 2)
#define CSTS_SHUT    (2u << 2)

/* Admin opcodes. None of them touches what a namespace holds. */
enum { ADM_CREATE_SQ = 0x01, ADM_CREATE_CQ = 0x05, ADM_IDENTIFY = 0x06, ADM_SET_FEATURES = 0x09 };
#define FEAT_QUEUES 0x07u       /* the only feature this driver sets, and never saved */
#define NVM_READ 0x02           /* the only I/O command of this driver without the two below */
#ifdef DISK_WRITE_PATH
#define NVM_FLUSH 0x00
#define NVM_WRITE 0x01
#define FLUSH_TIMEOUT_US 30000000u
#endif

struct sqe { uint32_t cdw0, nsid, r2, r3; uint64_t mptr, prp1, prp2; uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15; };
struct cqe { uint32_t dw0, dw1; uint16_t sq_head, sq_id, cid, status; };
_Static_assert(sizeof(struct sqe) == 64 && sizeof(struct cqe) == 16, "NVMe queue entries");

struct queue { struct sqe *sq; volatile struct cqe *cq; uint64_t sq_phys, cq_phys; unsigned id, tail, head, phase; };

struct nvme;
struct ns { struct nvme *c; uint32_t id, sector_size; };

struct nvme {
    const struct pci_dev *d;
    volatile uint8_t *regs;
    struct queue admin, io;
    uint8_t *page;              /* all data of all commands */
    uint64_t page_phys;
    unsigned stride;            /* bytes between doorbells */
    uint16_t cid;
    bool dead;                  /* a command did not finish: nothing more is sent */
    uint32_t shutdown_ms;
    struct ns ns[NS_MAX];
    struct rmutex lock;         /* the namespaces share the queues and the page */
};

static struct nvme controllers[NVME_MAX];
static unsigned ncontrollers;

static uint32_t rd(struct nvme *c, unsigned off) { return *(volatile uint32_t *)(c->regs + off); }
static void wr(struct nvme *c, unsigned off, uint32_t v) { *(volatile uint32_t *)(c->regs + off) = v; }
static void wr64(struct nvme *c, unsigned off, uint64_t v) { wr(c, off, (uint32_t)v); wr(c, off + 4, (uint32_t)(v >> 32)); }

static bool wait_csts(struct nvme *c, uint32_t mask, uint32_t want, uint32_t ms)
{
    for (uint32_t i = 0; i <= ms; i++) {
        uint32_t v = rd(c, REG_CSTS);
        if (v != 0xffffffffu && (v & mask) == want) return true;
        platform_delay_us(1000);
    }
    return false;
}

static bool admin_allowed(uint8_t op, uint32_t cdw10)
{
    if (op == ADM_SET_FEATURES) return cdw10 == FEAT_QUEUES;
    return op == ADM_CREATE_SQ || op == ADM_CREATE_CQ || op == ADM_IDENTIFY;
}

static bool io_allowed(uint8_t op)
{
#ifdef DISK_WRITE_PATH
    if (op == NVM_WRITE || op == NVM_FLUSH) return true;
#endif
    return op == NVM_READ;
}

/* Send one command and wait for it. 0 or BLK_EIO. */
static int command(struct nvme *c, struct queue *q, struct sqe *e)
{
    uint8_t op = (uint8_t)e->cdw0;
    if (c->dead || (q->id == 0 ? !admin_allowed(op, e->cdw10) : !io_allowed(op))) return BLK_EIO;
    e->cdw0 = op | (uint32_t)++c->cid << 16;
    q->sq[q->tail] = *e;
    q->tail = (q->tail + 1) % QDEPTH;
    __sync_synchronize();
    wr(c, DOORBELLS + 2 * q->id * c->stride, q->tail);
    uint32_t limit = CMD_TIMEOUT_US;
#ifdef DISK_WRITE_PATH
    if (q->id && op != NVM_READ) limit = FLUSH_TIMEOUT_US;     /* a disk may take long to empty its cache */
#endif
    for (uint32_t us = 0; us < limit; us += 10) {
        volatile struct cqe *done = &q->cq[q->head];
        uint16_t status = done->status;
        if ((status & 1) == q->phase) {
            __sync_synchronize();
            bool mine = done->cid == c->cid;
            q->head = (q->head + 1) % QDEPTH;
            if (!q->head) q->phase ^= 1;
            wr(c, DOORBELLS + (2 * q->id + 1) * c->stride, q->head);
            if (!mine) break;
            return status >> 1 ? BLK_EIO : 0;
        }
        platform_delay_us(10);
    }
    c->dead = true;             /* the page may still be written to: it is never given to another command */
    kprintf("[nvme] %02x:%02x.%u: command %02x did not finish\n", c->d->bus, PCI_DEV(c->d), PCI_FN(c->d), op);
    return BLK_EIO;
}

static int identify(struct nvme *c, uint32_t cns, uint32_t nsid)
{
    struct sqe e = { .cdw0 = ADM_IDENTIFY, .nsid = nsid, .prp1 = c->page_phys, .cdw10 = cns };
    return command(c, &c->admin, &e);
}

static int ns_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    struct ns *n = ctx;
    struct nvme *c = n->c;
    uint8_t *out = buf;
    int result = 0;
    rmutex_lock(&c->lock);
    while (count && !result) {
        uint32_t some = DISK_IO_BYTES / n->sector_size;
        if (some > count) some = count;
        struct sqe e = { .cdw0 = NVM_READ, .nsid = n->id, .prp1 = c->page_phys, .cdw10 = (uint32_t)lba,
                         .cdw11 = (uint32_t)(lba >> 32), .cdw12 = some - 1 };
        if (command(c, &c->io, &e)) { result = BLK_EIO; break; }
        memcpy(out, c->page, some * n->sector_size);
        out += some * n->sector_size;
        lba += some;
        count -= some;
    }
    rmutex_unlock(&c->lock);
    return result;
}

/* What the drive says it is now (include/disks.h). A drive that left does not answer. */
static int ns_identify(void *ctx, struct disk_identity *out)
{
    struct ns *n = ctx;
    struct nvme *c = n->c;
    rmutex_lock(&c->lock);
    int r = identify(c, 1, 0);
    if (!r) {
        disk_text(out->serial, c->page + 4, 20, false);
        disk_text(out->model, c->page + 24, 40, false);
        r = identify(c, 0, n->id);
    }
    if (!r) {
        uint32_t format;
        memcpy(&out->sectors, c->page, 8);
        memcpy(&format, c->page + 128 + 4 * (c->page[26] & 15), 4);
        unsigned shift = (format >> 16) & 255;
        out->sector_size = shift >= 9 && shift <= 12 ? 1u << shift : 0;
        out->nsid = n->id;
        memcpy(out->nguid, c->page + 104, sizeof(out->nguid));
        memcpy(out->eui64, c->page + 120, sizeof(out->eui64));
    }
    rmutex_unlock(&c->lock);
    return r ? BLK_EIO : 0;
}

#ifdef DISK_WRITE_PATH
static int ns_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    struct ns *n = ctx;
    struct nvme *c = n->c;
    const uint8_t *in = buf;
    int result = 0;
    rmutex_lock(&c->lock);
    while (count && !result) {
        uint32_t some = DISK_IO_BYTES / n->sector_size;
        if (some > count) some = count;
        memcpy(c->page, in, some * n->sector_size);
        struct sqe e = { .cdw0 = NVM_WRITE, .nsid = n->id, .prp1 = c->page_phys, .cdw10 = (uint32_t)lba,
                         .cdw11 = (uint32_t)(lba >> 32), .cdw12 = some - 1 };
        if (command(c, &c->io, &e)) { result = BLK_EIO; break; }
        in += some * n->sector_size;
        lba += some;
        count -= some;
    }
    rmutex_unlock(&c->lock);
    return result;
}

static int ns_flush(void *ctx)
{
    struct ns *n = ctx;
    struct nvme *c = n->c;
    struct sqe e = { .cdw0 = NVM_FLUSH, .nsid = n->id };
    rmutex_lock(&c->lock);
    int r = command(c, &c->io, &e);
    rmutex_unlock(&c->lock);
    return r;
}
#endif

static bool queue_alloc(struct queue *q, unsigned id)
{
    q->id = id;
    q->phase = 1;
    q->sq = dma_alloc(4096, 4096, 0, &q->sq_phys);
    q->cq = dma_alloc(4096, 4096, 0, &q->cq_phys);
    return q->sq && q->cq;
}

/* Take the controller from the firmware: off, our queues, on */
static const char *start(struct nvme *c)
{
    uint32_t cap_lo = rd(c, REG_CAP), cap_hi = rd(c, REG_CAP + 4);
    if (cap_lo == 0xffffffffu && cap_hi == 0xffffffffu) return "registers do not answer";
    uint32_t timeout_ms = ((cap_lo >> 24) + 1) * 500;
    c->stride = 4u << (cap_hi & 15);
    if ((cap_hi >> 16) & 15) return "needs pages larger than 4 KB";
    if ((cap_lo & 0xffff) + 1 < QDEPTH) return "queues too small";
    if (DOORBELLS + 4 * c->stride > 0x2000) return "doorbells too far apart";

    if (rd(c, REG_CC) & CC_EN) {
        wait_csts(c, CSTS_RDY, CSTS_RDY, timeout_ms);       /* it may still be coming up */
        wr(c, REG_CC, rd(c, REG_CC) & ~CC_EN);
    }
    if (!wait_csts(c, CSTS_RDY, 0, timeout_ms)) return "does not stop";

    if (!queue_alloc(&c->admin, 0) || !queue_alloc(&c->io, 1) || !(c->page = dma_alloc(4096, 4096, 0, &c->page_phys)))
        return "out of memory";
    wr(c, REG_AQA, (QDEPTH - 1) | (QDEPTH - 1) << 16);
    wr64(c, REG_ASQ, c->admin.sq_phys);
    wr64(c, REG_ACQ, c->admin.cq_phys);
    pci_set_master(c->d, true);                             /* only now: every address it has is ours */
    wr(c, REG_CC, CC_SIZES | CC_EN);
    wr(c, REG_INTMS, 0xffffffffu);                          /* polled: it must not raise a shared INTx line */
    if (!wait_csts(c, CSTS_RDY, CSTS_RDY, timeout_ms) || (rd(c, REG_CSTS) & CSTS_CFS)) return "does not start";

    struct sqe queues = { .cdw0 = ADM_SET_FEATURES, .cdw10 = FEAT_QUEUES, .cdw11 = 0 };      /* one I/O queue pair */
    struct sqe cq = { .cdw0 = ADM_CREATE_CQ, .prp1 = c->io.cq_phys, .cdw10 = 1 | (QDEPTH - 1) << 16, .cdw11 = 1 };
    struct sqe sq = { .cdw0 = ADM_CREATE_SQ, .prp1 = c->io.sq_phys, .cdw10 = 1 | (QDEPTH - 1) << 16,
                      .cdw11 = 1 | 1 << 16 };
    if (command(c, &c->admin, &queues) || command(c, &c->admin, &cq) || command(c, &c->admin, &sq))
        return "gives no I/O queue";
    return NULL;
}

/* The stop hook (include/pci.h): tell it to shut down, then switch it off */
static bool stop(const struct pci_dev *d)
{
    for (unsigned i = 0; i < ncontrollers; i++) {
        struct nvme *c = &controllers[i];
        if (c->d != d) continue;
        wr(c, REG_CC, (rd(c, REG_CC) & ~CC_SHN) | CC_SHN_STOP);
        wait_csts(c, CSTS_SHST, CSTS_SHUT, c->shutdown_ms);
        wr(c, REG_CC, rd(c, REG_CC) & ~(CC_EN | CC_SHN));
        return wait_csts(c, CSTS_RDY, 0, 2000);
    }
    return false;
}

static void namespaces(struct nvme *c)
{
    char model[41], serial[41];
    if (identify(c, 1, 0)) return;
    disk_text(serial, c->page + 4, 20, false);
    disk_text(model, c->page + 24, 40, false);
    uint32_t rtd3e;                                         /* how long a shutdown takes, microseconds */
    memcpy(&rtd3e, c->page + 88, 4);
    uint32_t ms = rtd3e / 1000;
    c->shutdown_ms = ms < SHUT_MIN_MS ? SHUT_MIN_MS : ms > SHUT_MAX_MS ? SHUT_MAX_MS : ms;

    uint32_t ids[NS_MAX];
    if (identify(c, 2, 0)) return;                          /* the active namespaces */
    memcpy(ids, c->page, sizeof(ids));
    for (unsigned i = 0; i < NS_MAX && ids[i]; i++) {
        if (identify(c, 0, ids[i])) continue;
        uint64_t sectors;
        uint32_t format;
        memcpy(&sectors, c->page, 8);
        unsigned n = c->page[26] & 15;
        memcpy(&format, c->page + 128 + 4 * n, 4);
        unsigned shift = (format >> 16) & 255;
        if (!sectors || shift < 9 || shift > 12 || (format & 0xffff)) {
            kprintf("[nvme] \"%s\": namespace %u has a format this driver cannot read\n", model, (unsigned)ids[i]);
            continue;
        }
        c->ns[i] = (struct ns){ .c = c, .id = ids[i], .sector_size = 1u << shift };
        struct disk d = { .bus = DISK_NVME, .pci_bus = c->d->bus, .pci_dev = PCI_DEV(c->d), .pci_fn = PCI_FN(c->d),
                          .nsid = ids[i], .sector_size = 1u << shift, .sectors = sectors, .read = ns_read,
                          .identify = ns_identify, .ctx = &c->ns[i] };
        memcpy(d.nguid, c->page + 104, sizeof(d.nguid));    /* still the answer about this namespace */
        memcpy(d.eui64, c->page + 120, sizeof(d.eui64));
        memcpy(d.model, model, sizeof(model));
        memcpy(d.serial, serial, sizeof(serial));
#ifdef DISK_WRITE_PATH
        d.write = ns_write;
        d.sync = ns_flush;
        d.flags |= DISK_F_WRITE_CACHE;
#endif
        disk_add(&d);
    }
}

void nvme_probe(void)
{
    static const struct pci_match nvme = { PCI_ANY, PCI_ANY, 0x01, 0x08, 0x02 };
    const struct pci_dev *d;
    for (unsigned n = 0; ncontrollers < NVME_MAX && (d = pci_find(&nvme, n)) != NULL; n++) {
        struct nvme *c = &controllers[ncontrollers];
        struct pci_bar bar;
        pci_enable_memory(d);
        pci_set_master(d, false);
        void *regs = pci_map_bar(d, 0, IO_UNCACHED, &bar);
        if (!regs || bar.size < 0x2000) {
            kprintf("[nvme] %02x:%02x.%u: cannot map the registers\n", d->bus, PCI_DEV(d), PCI_FN(d));
            continue;
        }
        c->d = d;
        c->regs = regs;
        rmutex_init(&c->lock);
        c->shutdown_ms = SHUT_MIN_MS;
        ncontrollers++;
        const char *why = start(c);
        pci_set_stop(d, stop);
        if (why) {
            kprintf("[nvme] %02x:%02x.%u: %s\n", d->bus, PCI_DEV(d), PCI_FN(d), why);
            c->dead = true;
            continue;
        }
        namespaces(c);
    }
}
