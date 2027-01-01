/* USB mass storage: bulk-only transport carrying SCSI (INQUIRY, TEST UNIT READY, REQUEST SENSE,
 * READ CAPACITY(10), MODE SENSE(6), READ(10), WRITE(10), SYNCHRONIZE CACHE(10)). Disks with 512-byte sectors,
 * up to 2 TB. A write-protected disk is read-only: no WRITE is sent to it.
 * A read or write counts only if every byte moved; a disk whose medium may have changed is retired.
 * A device with removable media (a card reader) is kept also while it is empty: its medium is looked at every
 * 2 seconds, listed as a disk when one is put in and taken off the list when it is pulled or changed.
 *
 * What the kernel may do with USB disks:
 *   - Read any of them, for the partition table (usb_disk_read_lba).
 *   - Write exactly one window of exactly one disk, the "root view": the whole disk or one partition,
 *     opened once with usb_root_open(). It is a struct blockdev (include/hal.h) for the file system; the
 *     updater's calls (struct update_port) address bytes from the start of the same view, and the A/B system
 *     area inside it is write-protected by the shared guard of include/ab.h.
 *   - Write one more extent of the same disk, given to usb_log_open(): the kernel log file on the boot
 *     stick. Nothing else of the disk is reachable through it.
 * There is no other path to a WRITE command: every write goes through disk_write() below.
 *
 * Polled, one command at a time, under the USB lock. Data moves through one bounce buffer per disk, so a
 * caller's buffer needs no alignment and never meets the controller. */
#include "kernel.h"
#include "ab.h"                 /* the write guard */
#include "usb.h"
#include "disks.h"
#include "igd_guard.h"
#include "medium.h"

#define MAX_DISK    4
#define SECTOR      512u
#define BUF_SECTORS 128u                /* 64 KB per command */
#define IO_MS       20000               /* limit for the data stage of one command */
#define STATUS_MS   5000                /* ... and for its status */
#define SYNC_MS     30000               /* a stick may take long to empty its cache */
#define MODE_BYTES  192u                /* of MODE SENSE(6): the length other systems ask for */
#define MEDIUM_POLL_MS 2000             /* a look at the medium of a removable disk */

struct msc {
    struct usb_dev *dev;                /* NULL: the slot is free or the disk was unplugged */
    uint8_t  iface, ep_in, ep_out;
    bool     no_sync;                   /* the disk refused SYNCHRONIZE CACHE: it is not sent again */
    bool     retired;                   /* its medium may have changed, or it lied about a transfer: no I/O any more */
    bool     read_only;                 /* write protected (MODE SENSE at attach): WRITE is never sent */
    bool     removable;                 /* INQUIRY: removable medium; an empty one is kept (sectors 0) */
    bool     bad_medium;                /* the medium in could not be used: not tried again until it changes */
    uint8_t  asc;                       /* additional sense code of the last REQUEST SENSE */
    char     name[25];                  /* vendor and product from INQUIRY */
    uint32_t moved, residue;            /* of the last command: bytes of its data stage, the residue in its status */
    uint32_t tag;
    uint32_t listed;                    /* its id in the disk list (include/disks.h), 0: not listed */
    uint32_t plug;                      /* counts the disks that have used this slot */
    uint64_t sectors;
    uint8_t *buf, *cbw, *csw;           /* data (BUF_SECTORS sectors), command and status blocks: usb_buf_alloc() each */
};
static struct msc disks[MAX_DISK];
static uint32_t plugs[MAX_DISK];        /* so that a list entry never reads the next disk in its slot */
/* The root view (usb_root_open), in sectors of its disk. The slot of the root disk is never given to
 * another disk, so a stick plugged in after the root disk was pulled cannot take its place. */
static struct { struct msc *m; uint64_t base, count; volatile bool shut; } root;
/* The log extent (usb_log_open), on the same terms */
static struct { struct msc *m; uint64_t base, count; } logx;
static struct blockdev root_dev;

static void put32(uint8_t *p, uint32_t v)   { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p)     { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t get32be(const uint8_t *p)   { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int disk_write(struct msc *m, uint64_t lba, const void *buf, uint32_t count);
static int disk_sync(struct msc *m);

static int list_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    uintptr_t key = (uintptr_t)ctx;
    struct msc *m = &disks[key % MAX_DISK];
    usb_lock();
    int r = m->plug != key / MAX_DISK || !m->dev ? BLK_ENODEV
          : m == root.m || m == logx.m ? BLK_EROFS
          : !count || lba >= m->sectors || count > m->sectors - lba ? BLK_EINVAL
          : disk_write(m, lba, buf, count);
    usb_unlock();
    return r;
}

static int list_sync(void *ctx)
{
    uintptr_t key = (uintptr_t)ctx;
    struct msc *m = &disks[key % MAX_DISK];
    usb_lock();
    int r = m->plug == key / MAX_DISK ? disk_sync(m) : BLK_ENODEV;
    usb_unlock();
    return r;
}

static void list_disk(struct msc *m, const char *name);

/* Reset recovery (bulk-only transport 5.3.4): class reset, then both endpoints out of halt */
static void recover(struct msc *m)
{
    usb_control(m->dev, 0x21, 0xff, 0, m->iface, NULL, 0);
    usb_clear_halt(m->dev, m->ep_in);
    usb_clear_halt(m->dev, m->ep_out);
}

/* One command: command block out, data in or out through m->buf, status in. Locked.
 * Returns 0, 1 if the device reports that the command failed (sense data tells why), or -1.
 * m->moved and m->residue say how much of the data stage really happened: a caller that needs all of it
 * must check them, a device may end a transfer early and still report success. */
static int command(struct msc *m, const uint8_t *cb, unsigned cblen, uint32_t len, bool in, uint32_t status_ms)
{
    uint8_t *cbw = m->cbw, *csw = m->csw;
    if (!m->dev || m->dev->gone) return -1;
    memset(cbw, 0, 31);
    put32(cbw, 0x43425355);                             /* "USBC" */
    put32(cbw + 4, ++m->tag);
    put32(cbw + 8, len);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = (uint8_t)cblen;
    memcpy(cbw + 15, cb, cblen);
    m->moved = 0;
    m->residue = len;
    if (usb_bulk(m->dev, m->ep_out, cbw, 31, STATUS_MS) != 31) { recover(m); return -1; }
    if (len) {
        int r = usb_bulk(m->dev, in ? m->ep_in : m->ep_out, m->buf, len, IO_MS);
        if (r == USB_STALL) usb_clear_halt(m->dev, in ? m->ep_in : m->ep_out);     /* the status follows */
        else if (r < 0) { recover(m); return -1; }
        else m->moved = (uint32_t)r;
    }
    int r = usb_bulk(m->dev, m->ep_in, csw, 13, status_ms);
    if (r == USB_STALL) {                               /* allowed once: clear and read the status again */
        usb_clear_halt(m->dev, m->ep_in);
        r = usb_bulk(m->dev, m->ep_in, csw, 13, status_ms);
    }
    if (r != 13 || get32(csw) != 0x53425355 || get32(csw + 4) != m->tag || csw[12] > 1) { recover(m); return -1; }
    m->residue = get32(csw + 8);
    return csw[12];
}

/* Sense key of the last failed command (2 = not ready, 5 = illegal request, 6 = unit attention, ...), or -1 */
static int sense(struct msc *m)
{
    static const uint8_t cb[6] = { 0x03, 0, 0, 0, 18, 0 };
    m->buf[2] = 0xff;
    if (command(m, cb, 6, 18, true, STATUS_MS) != 0 || m->moved < 3) return -1;
    m->asc = m->moved >= 13 ? m->buf[12] : 0;
    return m->buf[2] & 15;
}

/* The WP bit of the MODE SENSE(6) header, asked once at attach: all pages first, then page 0 for a device that
 * refuses that. Without a usable answer the disk is taken as writable, and its writes fail by themselves if it
 * is not. */
static bool write_protected(struct msc *m)
{
    static const uint8_t pages[2] = { 0x3f, 0x00 };
    for (unsigned k = 0; k < 2; k++) {
        const uint8_t cb[6] = { 0x1a, 0, pages[k], 0, MODE_BYTES, 0 };
        int r = command(m, cb, 6, MODE_BYTES, true, STATUS_MS);
        /* header: data length (of what follows it), medium type, device-specific byte, block descriptor length */
        if (r == 0 && m->moved >= 3 && m->buf[0] >= 2) return m->buf[2] & 0x80;
        if (r < 0) break;                               /* reset recovery has run: nothing more is asked */
        if (r == 1) sense(m);                           /* clears the condition the refusal left */
    }
    return false;
}

/* The disk is not trusted any more: every later read, write and sync fails. Said once. */
static void retire(struct msc *m, const char *why)
{
    if (!m->retired) kprintf("[usb] disk %u: %s: taken out of use until it is plugged in again\n", (unsigned)(m - disks), why);
    m->retired = true;
}

/* What a failed transfer means for the caller. A disk that was pulled answers BLK_ENODEV from the first failed
 * request on, also before the usb task has removed it: a file system then stops instead of asking again. */
static int io_error(const struct msc *m) { return m->dev && !m->dev->gone && !m->retired ? BLK_EIO : BLK_ENODEV; }

/* Sectors to or from m->buf. Locked. Success only if the device moved every byte and says nothing was left
 * over: a short transfer would otherwise leave old contents of the buffer to be taken for disk data, or half
 * a write for a whole one. Nothing is retried:
 *   - "unit attention" after the disk was accepted means the medium may be another one now (a card reader)
 *     or the device restarted. What the kernel knows about it (size, partitions, the file system on it) no
 *     longer holds, so the disk is retired rather than written at addresses that belonged to the old medium.
 *   - any other failure is an I/O error for the caller. */
static int rw(struct msc *m, bool write, uint64_t lba, uint32_t n)
{
    if (m->retired || lba + n > m->sectors) return -1;
    uint8_t cb[10] = { write ? 0x2a : 0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
                       0, (uint8_t)(n >> 8), (uint8_t)n, 0 };
    int r = command(m, cb, 10, n * SECTOR, !write, STATUS_MS);
    if (r == 0 && (m->moved != n * SECTOR || m->residue)) {
        retire(m, "a transfer ended early but was reported as complete");
        return -1;
    }
    if (r == 1) {                                       /* the device says why, or it is not to be trusted */
        int key = sense(m);
        if (key == 6) retire(m, "medium changed or device reset");
        else if (key < 0) retire(m, "a command failed and the device does not say why");
    }
    return r ? -1 : 0;
}

/* The device is no longer this disk's. The buffers are kept for the next one, unless the controller may still
 * use them. */
static void forget(struct msc *m)
{
    if (m->dev && m->dev->stuck) m->buf = m->cbw = m->csw = NULL;
    m->dev = NULL;
}

/* TEST UNIT READY, and what it says about the medium. Locked. */
static enum medium test_ready(struct msc *m)
{
    static const uint8_t ready[6] = { 0 };
    int r = command(m, ready, 6, 0, false, STATUS_MS);
    int key = r == 1 ? sense(m) : -1;
    return medium_of(r, key, m->asc);
}

/* The medium that is in: its size and write protection, then the disk list. Locked. 0, or -1 (said why). */
static int take_medium(struct msc *m)
{
    static const uint8_t capacity[10] = { 0x25 };
    struct usb_dev *d = m->dev;
    if (command(m, capacity, 10, 8, true, STATUS_MS) != 0 || m->moved != 8) {
        kprintf("[usb] port %s: disk \"%s\" does not say its size\n", d->path, m->name);
        return -1;
    }
    uint32_t last = get32be(m->buf), bs = get32be(m->buf + 4);
    if (bs != SECTOR || last == 0xffffffffu) {
        kprintf("[usb] port %s: disk \"%s\" not supported (%u-byte sectors%s)\n", d->path, m->name, (unsigned)bs,
                last == 0xffffffffu ? ", larger than 2 TB" : "");
        return -1;
    }
    m->sectors = (uint64_t)last + 1;
    m->retired = false;
    m->read_only = write_protected(m);
    m->no_sync = m->read_only;                          /* nothing is ever written: nothing to flush */
    kprintf("[usb] port %s: disk %u \"%s\", %u MB%s\n", d->path, (unsigned)(m - disks), m->name, (unsigned)(m->sectors >> 11),
            m->read_only ? ", write protected" : "");
    list_disk(m, m->name);
    return 0;
}

/* The medium was pulled or changed: off the disk list, and a new plug number, so that nothing that still
 * holds the old disk reaches the next medium. Locked. */
static void drop_medium(struct msc *m, const char *what)
{
    kprintf("[usb-storage] %04x:%04x \"%s\": medium %s\n", m->dev->vendor, m->dev->product, m->name, what);
    if (m->listed) disk_remove(m->listed);
    m->listed = 0;
    m->sectors = 0;
    m->retired = m->read_only = m->no_sync = false;
    m->plug = ++plugs[m - disks];
}

/* usb task, locked: the media of removable disks, every MEDIUM_POLL_MS. Not the disk the system runs from or
 * logs to: a change there retires it (rw()). */
void usb_msc_service(void)
{
    static uint32_t last;
    /* a disk that appears or goes renumbers the others: not while the boot disk is chosen by number */
    if (usb_choosing_boot_disk || ticks - last < MEDIUM_POLL_MS) return;
    last = ticks;
    for (int k = 0; k < MAX_DISK; k++) {
        struct msc *m = &disks[k];
        if (!m->dev || m->dev->gone || !m->removable || m == root.m || m == logx.m) continue;
        enum medium s = test_ready(m);
        int what = medium_poll(m->sectors != 0, m->retired, s);
        if (what == MEDIUM_DROP) drop_medium(m, s == MEDIUM_NONE ? "removed" : "changed");
        else if (what == MEDIUM_TAKE && !m->bad_medium) {
            kprintf("[usb-storage] %04x:%04x \"%s\": medium in\n", m->dev->vendor, m->dev->product, m->name);
            m->bad_medium = take_medium(m) != 0;
        }
        if (s != MEDIUM_READY) m->bad_medium = false;
    }
}

bool usb_msc_match(const struct usb_iface *i)
{
    return i->class == 8 && i->subclass == 6 && i->protocol == 0x50;    /* SCSI over bulk-only transport */
}

void *usb_msc_attach(struct usb_dev *d, const struct usb_iface *i)
{
    struct msc *m = NULL;
    for (int k = MAX_DISK - 1; k >= 0; k--) if (!disks[k].dev && &disks[k] != root.m && &disks[k] != logx.m) m = &disks[k];
    if (!m) return NULL;
    if (!m->buf) m->buf = usb_buf_alloc(BUF_SECTORS * SECTOR);          /* the buffers are kept when a disk leaves */
    if (!m->cbw) m->cbw = usb_buf_alloc(32);
    if (!m->csw) m->csw = usb_buf_alloc(16);
    if (!m->buf || !m->cbw || !m->csw) return NULL;
    unsigned slot = (unsigned)(m - disks);
    *m = (struct msc){ .plug = ++plugs[slot], .dev = d, .iface = i->num, .buf = m->buf, .cbw = m->cbw, .csw = m->csw };
    for (unsigned k = 0; k < i->nep; k++)
        if (i->ep[k].type == USB_EP_BULK) *(i->ep[k].addr & 0x80 ? &m->ep_in : &m->ep_out) = i->ep[k].addr;
    if (!m->ep_in || !m->ep_out) goto fail;

    static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    if (command(m, inquiry, 6, 36, true, STATUS_MS) != 0 || m->moved < 36) {
        kprintf("[usb] port %s: disk does not answer INQUIRY\n", d->path);
        goto fail;
    }
    m->removable = m->buf[1] & 0x80;
    memcpy(m->name, m->buf + 8, 24);                    /* vendor (8) and product (16), space padded */
    for (int k = 0; k < 24; k++) if (m->name[k] < ' ' || m->name[k] > '~') m->name[k] = ' ';     /* some sticks pad with zeros */
    for (int k = 23; k >= 0 && m->name[k] == ' '; k--) m->name[k] = 0;
    /* a stick answers "not ready" or "unit attention" for a moment after power-on; an empty card reader says
     * "medium not present" at once */
    enum medium s = MEDIUM_ERROR;
    for (int tries = 0; tries < 50; tries++) {
        s = test_ready(m);
        if (s != MEDIUM_WAIT && s != MEDIUM_CHANGED) break;
        usb_msleep(100);
    }
    if (s == MEDIUM_NONE && m->removable) {             /* a disk only once a medium is put in: usb_msc_service() */
        kprintf("[usb-storage] %04x:%04x \"%s\": card reader, no card\n", d->vendor, d->product, m->name);
        return m;
    }
    if (s != MEDIUM_READY) {
        kprintf("[usb] port %s: disk \"%s\" is not ready (no medium?)\n", d->path, m->name);
        goto fail;
    }
    if (take_medium(m)) goto fail;
    return m;
fail:
    forget(m);
    return NULL;
}

void usb_msc_detach(void *priv)
{
    struct msc *m = priv;
    if (m->listed) disk_remove(m->listed);
    forget(m);                          /* the buffers stay: a reader may be between two commands */
    if (m == root.m) kprintf("[usb] THE SYSTEM DISK WAS REMOVED: every read and write fails from now on\n");
}

/* ---- sector access to a disk; BLK_* results ---- */
static int disk_read(struct msc *m, uint64_t lba, void *buf, uint32_t count)
{
    int r = 0;
    usb_lock();
    while (count && r == 0) {
        uint32_t n = count < BUF_SECTORS ? count : BUF_SECTORS;
        if (!m->dev || m->retired) r = BLK_ENODEV;
        else if (rw(m, false, lba, n)) r = io_error(m);
        else memcpy(buf, m->buf, n * SECTOR);
        buf = (uint8_t *)buf + n * SECTOR; lba += n; count -= n;
    }
    usb_unlock();
    return r;
}

/* The only function that sends WRITE. Its callers have checked the range against their own window. */
static int disk_write(struct msc *m, uint64_t lba, const void *buf, uint32_t count)
{
    int r = 0;
    usb_lock();
    while (count && r == 0) {
        uint32_t n = count < BUF_SECTORS ? count : BUF_SECTORS;
        if (!m->dev || m->retired) r = BLK_ENODEV;
        else if (m->read_only) r = BLK_EROFS;
        else {
            memcpy(m->buf, buf, n * SECTOR);
            if (rw(m, true, lba, n)) r = io_error(m);
        }
        buf = (const uint8_t *)buf + n * SECTOR; lba += n; count -= n;
    }
    usb_unlock();
    return r;
}

/* SYNCHRONIZE CACHE(10) for the whole disk. A disk that does not know the command (sense key 5) has, as
 * far as anybody can tell, no cache to empty: it is not asked again and the call succeeds. */
static int disk_sync(struct msc *m)
{
    static const uint8_t cb[10] = { 0x35 };
    int r = 0;
    usb_lock();
    if (!m->dev || m->retired) r = BLK_ENODEV;
    else if (!m->no_sync) {
        int c = command(m, cb, 10, 0, false, SYNC_MS), key = c == 1 ? sense(m) : -1;
        if (key == 5) m->no_sync = true;
        else if (key == 6) { retire(m, "medium changed or device reset"); r = BLK_ENODEV; }
        else if (c == 1 && key < 0) { retire(m, "a command failed and the device does not say why"); r = BLK_ENODEV; }
        else if (c != 0) r = io_error(m);
    }
    usb_unlock();
    return r;
}

unsigned usb_disk_count(void)
{
    unsigned n = 0;
    for (int k = 0; k < MAX_DISK; k++) n += disks[k].dev && disks[k].sectors;     /* an empty card reader is no disk */
    return n;
}

static struct msc *disk_nth(unsigned nth)
{
    for (int k = 0; k < MAX_DISK; k++) if (disks[k].dev && disks[k].sectors && !nth--) return &disks[k];
    return NULL;
}

bool usb_disk_read_only(unsigned nth)
{
    struct msc *m = disk_nth(nth);
    return m && m->read_only;
}

uint64_t usb_disk_sectors(unsigned nth)
{
    struct msc *m = disk_nth(nth);
    return m ? m->sectors : 0;
}

int usb_disk_read_lba(unsigned nth, uint64_t lba, void *buf, uint32_t sectors)
{
    struct msc *m = disk_nth(nth);
    if (!m || lba >= m->sectors || sectors > m->sectors - lba) return -1;
    return disk_read(m, lba, buf, sectors) ? -1 : 0;
}

/* ---- the disk list (include/disks.h) ----
 * The list alone calls these, and writes only inside a job's ranges or a mounted volume (kernel/disks.c), never
 * on the disk the system runs from, which is checked here too. */
static int list_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    uintptr_t key = (uintptr_t)ctx;
    struct msc *m = &disks[key % MAX_DISK];
    usb_lock();                         /* held around the check and the read; disk_read() takes it again */
    int r = m->plug == key / MAX_DISK ? disk_read(m, lba, buf, count) : BLK_ENODEV;
    usb_unlock();
    return r;
}

static void list_disk(struct msc *m, const char *name)
{
    struct disk d = { .bus = DISK_USB, .sector_size = SECTOR, .sectors = m->sectors,
                      .flags = DISK_F_REMOVABLE | (m->read_only ? DISK_F_READONLY : DISK_F_WRITE_CACHE), .read = list_read,
                      .write = list_write, .sync = list_sync,
                      .ctx = (void *)((uintptr_t)m->plug * MAX_DISK + (uintptr_t)(m - disks)) };
    ksnprintf(d.model, sizeof(d.model), "%s", name);
    m->listed = disk_add(&d);
}

/* ---- the root view ----
 * Write protection of the A/B system area: the rules are ab_write_allowed() (include/ab.h), as for every
 * block driver. The block device asks with sys = false, usb_root_sys_write(), the updater's path, with
 * sys = true. Addresses given to the guard are bytes from the start of the view. */
static struct ab_guard guard;

void usb_root_protect_system(uint64_t end) { ab_guard_protect_system(&guard, end); }
void usb_root_lock_readonly(uint64_t start, uint64_t end) { ab_guard_lock_readonly(&guard, start, end); }
uint32_t usb_root_refused_writes(void) { return guard.refused; }

static int root_check(uint64_t sector, uint32_t count)
{
    return root.m && count && count <= BUF_SECTORS && sector < root.count && count <= root.count - sector ? 0 : BLK_EINVAL;
}

static int root_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    (void)dev;
    if (root_check(sector, count)) return BLK_EINVAL;
    return disk_read(root.m, root.base + sector, buf, count);
}

static int root_write_guarded(uint64_t sector, const void *buf, uint32_t count, bool sys)
{
    if (root_check(sector, count)) return BLK_EINVAL;
    if (!ab_write_allowed(&guard, sector * SECTOR, count * SECTOR, sys)) {
        if (guard.refused <= 8) kprintf("[usb] REFUSED write to the read-only system area at sector %llu (%u sectors)\n", (unsigned long long)sector, (unsigned)count);
        return BLK_EROFS;
    }
    if (root.shut) return BLK_ESHUTDOWN;
    usb_lock();                 /* the hold is looked at under it (igd_guard_quiesce()) */
    while (igd_guard_writes_held()) {
        usb_unlock();
        igd_guard_wait_writes();
        usb_lock();
    }
    int r = disk_write(root.m, root.base + sector, buf, count);
    usb_unlock();
    return r;
}

static int root_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    (void)dev;
    return root_write_guarded(sector, buf, count, false);
}

static int root_sync(const struct blockdev *dev)
{
    (void)dev;
    if (!root.m) return BLK_EINVAL;
    return root.shut ? BLK_ESHUTDOWN : disk_sync(root.m);
}

int usb_root_read(uint64_t addr, void *buf, uint32_t len) { return root.m ? blk_read_bytes(&root_dev, addr, buf, len) : BLK_ENODEV; }

/* The updater's door into the system area, in byte addresses; whole sectors only */
int usb_root_sys_write(uint64_t addr, const void *buf, uint32_t len)
{
    if (!root.m) return BLK_ENODEV;
    if (addr % SECTOR || len % SECTOR) return BLK_EINVAL;
    int r = 0;
    for (uint32_t done = 0; done < len && r == 0; ) {
        uint32_t count = (len - done) / SECTOR < BUF_SECTORS ? (len - done) / SECTOR : BUF_SECTORS;
        r = root_write_guarded((addr + done) / SECTOR, (const uint8_t *)buf + done, count, true);
        done += count * SECTOR;
    }
    return r;
}

/* For block_shutdown(): no more writes and syncs, then one last flush. 0 also when there is no root view. */
int usb_root_shutdown(void)
{
    if (!root.m) return 0;
    root.shut = true;
    return disk_sync(root.m);
}

const struct blockdev *usb_root_open(unsigned nth, uint64_t first_lba, uint64_t sectors)
{
    struct msc *m = disk_nth(nth);
    if (!m || root.m || first_lba >= m->sectors) return NULL;
    /* With a log extent: the same disk and a separate part of it */
    if (logx.m && (m != logx.m || (first_lba < logx.base + logx.count && logx.base < first_lba + (sectors ? sectors : m->sectors - first_lba)))) return NULL;
    if (!sectors || sectors > m->sectors - first_lba) sectors = m->sectors - first_lba;
    if (sectors < 128) return NULL;
    root.base = first_lba;
    root.count = sectors;
    root.m = m;
    disk_set_flags(m->listed, DISK_F_SYSTEM);
    /* A stick may keep written data in a cache of its own for a while: say so, and flush on sync() */
    root_dev = (struct blockdev){ .read = root_read, .write = root_write, .sync = root_sync,
                                  .sector_size = SECTOR, .max_count = BUF_SECTORS, .sectors = sectors,
                                  .flags = BLK_REMOVABLE | (m->read_only ? BLK_READONLY : BLK_WRITE_CACHE) };
    return &root_dev;
}

void usb_root_keep_blank(void) { root_dev.flags |= BLK_KEEP_BLANK; }

/* ---- the log extent: sectors [first_lba, first_lba + sectors) of disk nth ---- */
bool usb_log_open(unsigned nth, uint64_t first_lba, uint64_t sectors)
{
    struct msc *m = disk_nth(nth);
    if (!m || logx.m || !sectors || first_lba >= m->sectors || sectors > m->sectors - first_lba) return false;
    /* With a root view: the same disk (the kernel writes one disk only) and a separate part of it */
    if (root.m && (m != root.m || (first_lba < root.base + root.count && root.base < first_lba + sectors))) return false;
    logx.base = first_lba;
    logx.count = sectors;
    logx.m = m;
    disk_set_flags(m->listed, DISK_F_LOG);
    return true;
}

int usb_log_write(uint64_t sector, const void *buf, uint32_t count, bool flush)
{
    if (!logx.m || !count || sector >= logx.count || count > logx.count - sector) return BLK_EINVAL;
    if (root.shut) return BLK_ESHUTDOWN;
    int r = disk_write(logx.m, logx.base + sector, buf, count);
    return r == 0 && flush ? disk_sync(logx.m) : r;
}
