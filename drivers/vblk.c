/* virtio-blk (modern, any transport: see virtio.h) as a struct blockdev (include/hal.h). The root is chosen
 * by its contents where there are several disks (include/rootdisk.h); only the root is ever written. The others
 * are read, for the disk list (include/disks.h). One request at a time per disk; the task that asked sleeps
 * until the device's interrupt.
 * Durability: the driver accepts the device's write cache (VIRTIO_BLK_F_FLUSH), so a write may still be in
 * the host's cache when it returns; sync() sends a flush request. If the device does not offer the feature
 * it has no volatile cache and every write is durable by itself. */
#include "kernel.h"
#include "ksync.h"
#include "ab.h"
#include "rootdisk.h"
#include "disks.h"
#include "update.h"
#include "virtio.h"
#include "usb/usb.h"

#define QN 8

#define SECTOR      512u
#define MAX_COUNT   256u                /* sectors per request (128 KB) */
#define F_RO        (1u << 5)           /* VIRTIO_BLK_F_RO: the device takes no writes */
#define F_FLUSH     (1u << 9)           /* VIRTIO_BLK_F_FLUSH: the device has a write cache and takes flush requests */
enum { T_IN = 0, T_OUT = 1, T_FLUSH = 4, T_GET_ID = 8 };
#define ID_BYTES    20u                 /* what T_GET_ID answers: the serial number */
/* How long one request may stay unanswered, counted in waits the guest really made (WAIT_MS sleeps, or
 * POLL_US delays before multitasking runs), not in elapsed time: when the whole machine is paused (a busy
 * host, a sleeping laptop) no wait is made, so a pause never looks like a dead disk. */
#define IO_LIMIT_MS     10000
#define FLUSH_LIMIT_MS  30000
#define WAIT_MS         10
#define POLL_US         100

struct vblk {
    struct virtio_dev dev;
    struct virtq q;
    struct { uint32_t type, reserved; uint64_t sector; } hdr __attribute__((aligned(16)));
    volatile uint8_t status;
    bool ok, flush, ro, irq, dead;
    bool cache_lost;                    /* the device was reset: writes it had not flushed may be gone */
    unsigned resets;                    /* counts them, so a caller can tell that one happened during its request */
    volatile bool shut;                 /* block_shutdown(): no new write, no new sync */
    uint32_t want;                      /* features asked for, for the set-up after a reset */
    sem_t done;                         /* posted by the interrupt handler */
    struct rmutex lock;                 /* everything else in here; held while waiting for the device */
    struct blockdev blk;
};
static struct vblk disks[ROOTDISK_MAX];
#define vb      disks[0]                /* the root disk, and the one used while the root is looked for */
#define blk_dev vb.blk

static void vblk_isr(void *arg)
{
    struct vblk *v = arg;
    if (virtio_irq_ack(&v->dev)) sem_post(&v->done);        /* 0: the (shared) line was raised by another device */
}

/* Hand one request to the device. The caller's buffer goes to the device as it is. */
static void submit(struct vblk *v, unsigned type, uint64_t sector, void *buf, uint32_t len)
{
    v->hdr.type = type;
    v->hdr.reserved = 0;
    v->hdr.sector = sector;
    v->status = 0xFF;
    uint16_t first = (uint16_t)(len ? 1 : 2);                                  /* a flush has no data */
    v->q.desc[0] = (struct vq_desc){ virt_to_phys((const void *)&v->hdr), 16, VD_NEXT, first };
    uint16_t data = (uint16_t)(type == T_IN || type == T_GET_ID ? VD_NEXT | VD_WRITE : VD_NEXT);
    v->q.desc[1] = (struct vq_desc){ virt_to_phys(buf), len, data, 2 };
    v->q.desc[2] = (struct vq_desc){ virt_to_phys((const void *)&v->status), 1, VD_WRITE, 0 };
    /* Posts left by earlier requests (one that was answered before its task slept) would make the wait
     * below return at once, again and again: start from none. */
    irq_state_t f = arch_irq_save();
    v->done.count = 0;
    arch_irq_restore(f);
    virtq_add(&v->q, 0);
    virtq_kick(&v->q);
}

/* Wait for the answer. False if limit_ms of real waiting passed without one. */
static bool answered(struct vblk *v, uint32_t limit_ms)
{
    uint32_t waited_us = 0;
    for (unsigned polls = 0; !virtq_take(&v->q, NULL, NULL); polls++) {
        if (waited_us / 1000 >= limit_ms) return false;
        if (polls < 64) continue;                           /* most requests are answered within microseconds */
        if (v->irq && arch_irq_enabled()) {
            /* asleep until the interrupt; a wake-up by an interrupt counts a little, so that a device
             * that interrupts without ever answering cannot keep us here for ever */
            waited_us += sem_wait_timeout(&v->done, WAIT_MS) ? 100 : WAIT_MS * 1000;
        } else {                                            /* before multitasking starts, or no interrupt */
            platform_delay_us(POLL_US);
            waited_us += POLL_US;
        }
    }
    return true;
}

/* Bring the device up (again). A reset ends the device's hold on every descriptor and buffer: it does not
 * return before requests in flight have ended. */
static bool setup(struct vblk *v)
{
    uint32_t got = 0;
    if (!virtio_begin(&v->dev, v->want, &got)) return false;
    if (!v->q.desc) {
        if (!virtio_queue(&v->q, &v->dev, 0, QN)) return false;
    } else {                                                /* after a reset: the same rings, empty again */
        VQ_AVAIL_IDX(&v->q) = 0;
        v->q.used[1] = 0;
        v->q.last_used = 0;
        if (!virtio_queue_attach(&v->q)) return false;
    }
    v->flush = got & F_FLUSH;
    v->ro = got & F_RO;
    VQ_AVAIL_FLAGS(&v->q) = v->irq ? 0 : 1;                 /* no interrupt on this platform: tell the device, and poll */
    virtio_ready(&v->dev);
    return true;
}

/* One request, called with the lock held. A request that gets no answer is not abandoned while the device
 * still holds it: the device is reset and the request is tried once more. If that fails too the disk is
 * retired. After a reset one sync() fails, because writes the device had accepted but not flushed may be gone
 * with its cache (QEMU keeps them, but a driver cannot know what a device does): the sync() whose flush ran
 * into the reset, else the next one. */
static int do_io(struct vblk *v, unsigned type, uint64_t sector, void *buf, uint32_t len)
{
    uint32_t limit = type == T_FLUSH ? FLUSH_LIMIT_MS : IO_LIMIT_MS;
    if (v->dead) return BLK_ENODEV;
    for (int attempt = 0; ; attempt++) {
        submit(v, type, sector, buf, len);
        if (answered(v, limit)) return v->status == 0 ? 0 : BLK_EIO;
        kprintf("[blk] virtio-blk: no answer after %u s of waiting, %s\n", (unsigned)(limit / 1000),
                attempt ? "disk taken out of service" : "resetting the device and trying again");
        bool up = setup(v);                                 /* also when giving up: the device must let go of the buffer */
        v->cache_lost = true;
        v->resets++;
        if (attempt || !up) break;
    }
    v->dead = true;
    return BLK_ENODEV;
}

/* ---- write protection (A/B system partitions, docs/system/updates.md) ----
 * The rules are not here: ab_write_allowed() (include/ab.h) decides, for this and every other block
 * driver. The generic block device asks with sys = false; vblk_sys_write(), the updater's path, with
 * sys = true. */
static struct ab_guard guard;

void vblk_protect_system(uint64_t end) { ab_guard_protect_system(&guard, end); }
void vblk_lock_readonly(uint64_t start, uint64_t end) { ab_guard_lock_readonly(&guard, start, end); }
uint32_t vblk_refused_writes(void) { return guard.refused; }

/* Called after check(): the range lies inside the device, so the byte address cannot overflow */
static bool refuse(uint64_t sector, uint32_t count, bool sys)
{
    if (ab_write_allowed(&guard, sector * SECTOR, count * SECTOR, sys)) return false;
    if (guard.refused <= 8) kprintf("[blk] REFUSED write to the read-only system area at sector %llu (%u sectors)\n", (unsigned long long)sector, (unsigned)count);
    return true;
}

static int check(const struct blockdev *dev, uint64_t sector, uint32_t count)
{
    return count && count <= MAX_COUNT && sector < dev->sectors && count <= dev->sectors - sector ? 0 : BLK_EINVAL;
}

static int dev_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    struct vblk *v = dev->ctx;
    if (check(dev, sector, count)) return BLK_EINVAL;
    rmutex_lock(&v->lock);
    int r = do_io(v, T_IN, sector, buf, count * SECTOR);
    rmutex_unlock(&v->lock);
    return r;
}

/* The one way to write the disk: the guard is asked here, below every wrapper. sys: the updater's
 * path. Neither path flushes: the caller decides when a write must be durable and calls sync(). */
static int do_write(uint64_t sector, const void *buf, uint32_t count, bool sys)
{
    if (check(&blk_dev, sector, count)) return BLK_EINVAL;
    if (vb.ro) return BLK_EROFS;            /* the device would only answer with an I/O error */
    if (refuse(sector, count, sys)) return BLK_EROFS;
    if (vb.shut) return BLK_ESHUTDOWN;
    rmutex_lock(&vb.lock);
    int r = vb.shut ? BLK_ESHUTDOWN                 /* it began while this write waited for its turn */
                    : do_io(&vb, T_OUT, sector, (void *)(uintptr_t)buf, count * SECTOR);
    rmutex_unlock(&vb.lock);
    return r;
}

static int dev_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    (void)dev;
    return do_write(sector, buf, count, false);
}

static int dev_sync(const struct blockdev *dev)
{
    (void)dev;
    if (vb.shut) return BLK_ESHUTDOWN;
    rmutex_lock(&vb.lock);
    int r = 0;
    if (vb.shut) r = BLK_ESHUTDOWN;
    else if (vb.cache_lost) { vb.cache_lost = false; r = BLK_EIO; }      /* once: what was written before the reset is not known to be safe */
    else if (vb.flush) {                                             /* no write cache: every write is durable by itself */
        r = do_io(&vb, T_FLUSH, 0, NULL, 0);
        if (r == 0 && vb.cache_lost) { vb.cache_lost = false; r = BLK_EIO; }    /* reset during this flush */
    }
    if (vb.dead) r = BLK_ENODEV;
    rmutex_unlock(&vb.lock);
    return r;
}

/* See include/hal.h. The flag is set before the lock is asked for, so that everybody who queues for the lock
 * gives up. The time is bounded by the limits of do_io(): the request in progress, then the flush. */
int block_shutdown(void)
{
    if (!vb.ok) return usb_root_shutdown(); /* no virtio disk: the system disk, if any, is a USB disk (0 if there is none) */
    vb.shut = true;
    rmutex_lock(&vb.lock);
    int r = vb.flush ? do_io(&vb, T_FLUSH, 0, NULL, 0) : 0;
    if (r == 0 && vb.cache_lost) r = BLK_EIO;       /* reset since the last sync: unflushed writes may be gone */
    if (vb.dead) r = BLK_ENODEV;
    rmutex_unlock(&vb.lock);
    return r;
}

/* The updater's door into the system area (boot state and the inactive slot only), in byte addresses.
 * Writes must cover whole sectors. */
int vblk_sys_write(uint64_t addr, const void *buf, uint32_t len)
{
    if (!vb.ok) return BLK_ENODEV;
    if (addr % SECTOR || len % SECTOR) return BLK_EINVAL;
    int r = 0;
    for (uint32_t done = 0; done < len && r == 0; ) {
        uint32_t count = (len - done) / SECTOR < MAX_COUNT ? (len - done) / SECTOR : MAX_COUNT;
        r = do_write((addr + done) / SECTOR, (const uint8_t *)buf + done, count, true);
        done += count * SECTOR;
    }
    return r;
}
int vblk_raw_read(uint64_t addr, void *buf, uint32_t len) { return vb.ok ? blk_read_bytes(&blk_dev, addr, buf, len) : BLK_ENODEV; }

/* Bring up the device in v->dev as v->blk, polled or with its interrupt. The rings are reused from one device
 * to the next. False: it does not come up. */
static bool open_disk(struct vblk *v, bool with_irq)
{
    /* VBLK_TEST_NO_FLUSH (make VBLK_DEFS=-DVBLK_TEST_NO_FLUSH): behave like a disk with a write cache that
     * cannot be flushed, to exercise the warnings of the file system and the updater. The feature is not
     * accepted, so QEMU in fact makes every write durable: nothing is at risk in such a build. */
#ifdef VBLK_TEST_NO_FLUSH
    v->want = F_RO;
#else
    v->want = F_RO | F_FLUSH;
#endif
    v->dead = v->cache_lost = false;
    v->irq = with_irq && virtio_irq_request(&v->dev, vblk_isr, v);
    if (!setup(v)) return false;
    v->blk = (struct blockdev){
        .read = dev_read, .write = dev_write, .sync = dev_sync,
        .sector_size = SECTOR, .max_count = MAX_COUNT, .ctx = v,
        .sectors = (uint64_t)virtio_cfg_r32(&v->dev, 0) | ((uint64_t)virtio_cfg_r32(&v->dev, 4) << 32),
#ifdef VBLK_TEST_NO_FLUSH
        .flags = BLK_WRITE_CACHE | BLK_NO_FLUSH,
#else
        .flags = v->flush ? BLK_WRITE_CACHE : 0,
#endif
    };
    if (v->ro) v->blk.flags |= BLK_READONLY;
    return true;
}

static bool undecided;                  /* there are disks, but which is the system cannot be told */
bool vblk_undecided(void) { return undecided; }

/* Where there are several disks: which one (its number for virtio_find) holds the system, or -1. Each is looked
 * at in turn, polled, and reset again; nothing is written to any of them. */
static int choose_disk(void)
{
    static const char *const names[] = { "A/B system disk", "file system", "blank", "other contents", "unreadable" };
    unsigned nth[ROOTDISK_MAX];
    uint8_t kinds[ROOTDISK_MAX];
    int n = 0;
    unsigned i = 0;
    for (; n < ROOTDISK_MAX && virtio_find(V_ID_BLOCK, i, &vb.dev); i++) nth[n++] = i;
    if (virtio_find(V_ID_BLOCK, i, &vb.dev)) {             /* a choice from some of the disks could be the wrong one */
        undecided = true;
        kprintf("[blk] CANNOT TELL which disk holds the system among more than %d: none of them is used\n", n);
        return -1;
    }
    if (n <= 1) return n ? (int)nth[0] : -1;

    void *buf = kmalloc_owner(ROOTDISK_BUF, OWNER_KERNEL);
    if (!buf) { undecided = true; return -1; }
    for (int d = 0; d < n; d++) {
        if (!virtio_find(V_ID_BLOCK, nth[d], &vb.dev) || !open_disk(&vb, false)) {
            kinds[d] = ROOTDISK_UNREADABLE;                 /* it counts: it may be the system */
            kprintf("[blk] disk %u: does not come up\n", nth[d]);
        } else {
            kinds[d] = (uint8_t)rootdisk_kind(&blk_dev, buf);
            kprintf("[blk] disk %u: %u MB, %s\n", nth[d], (unsigned)(blk_dev.sectors >> 11), names[kinds[d]]);
        }
        virtio_begin(&vb.dev, 0, NULL);                     /* a reset: it lets go of the rings */
    }
    kfree(buf);
    int root = rootdisk_pick(kinds, n, update_loader_booted());
    if (root < 0) {
        undecided = true;
        kprintf("[blk] CANNOT TELL which of %d disks holds the system: none of them is used. Start with the system disk alone\n", n);
        return -1;
    }
    kprintf("[blk] disk %u is the root\n", nth[root]);
    return (int)nth[root];
}

/* ---- the disk list (include/disks.h): no write function, so none of these can be granted ---- */
static int list_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    struct vblk *v = ctx;
    while (count) {
        uint32_t n = count < MAX_COUNT ? count : MAX_COUNT;
        int r = dev_read(&v->blk, lba, buf, n);
        if (r) return r;
        lba += n;
        buf = (uint8_t *)buf + n * SECTOR;
        count -= n;
    }
    return 0;
}

static void list_disk(struct vblk *v, uint32_t flags)
{
    static uint8_t id[ID_BYTES] __attribute__((aligned(16)));       /* one caller: the boot task */
    struct disk d = { .bus = DISK_VIRTIO, .model = "virtio-blk", .sector_size = SECTOR, .sectors = v->blk.sectors,
                      .flags = flags | (v->ro ? DISK_F_READONLY : 0) | (v->flush ? DISK_F_WRITE_CACHE : 0),
                      .read = list_read, .ctx = v };
    memset(id, 0, sizeof(id));
    rmutex_lock(&v->lock);
    if (!do_io(v, T_GET_ID, 0, id, ID_BYTES)) disk_text(d.serial, id, ID_BYTES, false);
    rmutex_unlock(&v->lock);
    disk_add(&d);
}

/* Every virtio disk but the root one (its number for virtio_find, or -1) */
static void list_others(int root)
{
    unsigned next = 1;                  /* disks[0] is the root's */
    for (unsigned nth = 0; next < ROOTDISK_MAX; nth++) {
        struct vblk *v = &disks[next];
        if (!virtio_find(V_ID_BLOCK, nth, &v->dev)) break;
        if ((int)nth == root) continue;
        rmutex_init(&v->lock);
        sem_init(&v->done, 0);
        if (!open_disk(v, true)) continue;
        list_disk(v, 0);
        next++;
    }
}

/* Returns the root disk, or NULL if QEMU was started without a virtio-blk device or the root cannot be told */
const struct blockdev *vblk_init(void)
{
    rmutex_init(&vb.lock);
    sem_init(&vb.done, 0);
    memset(&vb.q, 0, sizeof(vb.q));
    vb.ok = false;
    int nth = choose_disk();
    list_others(nth);
    if (nth < 0 || !virtio_find(V_ID_BLOCK, (unsigned)nth, &vb.dev) || !open_disk(&vb, true)) return NULL;
    if (blk_dev.sectors < 128) return NULL;                 /* too small to be a disk */
    vb.ok = true;
    kprintf("[blk] virtio-blk disk, %u MB%s%s, %s\n", (unsigned)(blk_dev.sectors >> 11), vb.ro ? ", read-only" : "",
            vb.flush ? ", write cache with flush" : "",
            vb.irq ? "interrupt" : "polled");
    list_disk(&vb, DISK_F_SYSTEM);
    return &blk_dev;
}
