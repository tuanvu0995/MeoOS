/* The kernel log on the boot stick: new lines of the kernel log are written into the file SENOS/KERNEL.LOG
 * on the EFI system partition of the disk the system was started from, so that a boot on a machine without
 * a serial port can be read afterwards on another computer.
 *
 * The kernel never changes the FAT file system. The image tool (tools/mkesp.py) makes the file with its
 * full size in one contiguous run of clusters; usb_log_attach() reads the FAT (read-only code, FAT32 with
 * 512-byte sectors only) to find where the file's bytes are, checks that the run is contiguous and inside
 * the partition, and from then on the kernel writes sectors inside that run and nowhere else
 * (usb_log_open() in usb_msc.c holds the bounds). If any check fails nothing is ever written.
 *
 * Format of the file (docs/platforms/pc-boot.md): the text of the boot log, every kernel log line with the uptime in
 * front, from the start of the file at every boot. The text ends at the first zero byte; whatever follows is
 * left from an earlier, longer log. When the file is full, logging stops.
 *
 * Everything here runs in the usb task with the USB lock held, about once a second. */
#include "kernel.h"
#include "bootlog.h"
#include "usb.h"
#include "igd_guard.h"

#define SECTOR      512u
#define STAGE       (8 * SECTOR)        /* bytes gathered before a write is forced */
#define LOG_MIN     (64 * 1024u)        /* a file smaller than this is not used */

static struct {
    bool     on, full;
    uint64_t pos, cap;                  /* bytes of the file already written as whole sectors; its size */
    uint32_t fill;                      /* bytes waiting in stage[] */
    uint64_t lost_said;                 /* lost bytes of the source already noted in the file */
} lg;
static uint8_t stage[STAGE + SECTOR];

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

/* ---- finding the file: GPT, then FAT32, read-only ---- */
struct fat {
    unsigned disk;
    uint64_t part, part_sectors;        /* the partition, in sectors of the disk */
    uint32_t spc, fat_start, data_start, clusters, root;
    uint32_t cached;                    /* FAT sector in sec[], 0 = none */
    uint8_t  sec[SECTOR];
};

/* The boot disk's EFI system partition (esp_guid: the partition's own GUID, or NULL for the first one) */
static bool find_esp(const uint8_t *disk_guid, const uint8_t *esp_guid, struct fat *f)
{
    static const uint8_t esp_type[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
    int nth = usb_boot_partition(disk_guid, esp_type, esp_guid, &f->part, &f->part_sectors);
    if (nth < 0) return false;
    f->disk = (unsigned)nth;
    return true;
}

static bool fat_open(struct fat *f)
{
    uint8_t *b = f->sec;
    if (usb_disk_read_lba(f->disk, f->part, b, 1) || b[510] != 0x55 || b[511] != 0xaa) return false;
    uint32_t reserved = le16(b + 14), nfats = b[16], fatsz = le32(b + 36), total = le32(b + 32);
    f->spc = b[13];
    /* FAT32 only: 512-byte sectors, no 16-bit FAT size, no root directory area */
    if (le16(b + 11) != SECTOR || !f->spc || (f->spc & (f->spc - 1)) || le16(b + 22) || le16(b + 17) || !reserved || !nfats || !fatsz) return false;
    uint64_t data = reserved + (uint64_t)nfats * fatsz;                 /* 64 bits: the fields come from the disk */
    f->root = le32(b + 44);
    if (!total || total > f->part_sectors || data >= total) return false;
    f->fat_start = reserved;
    f->data_start = (uint32_t)data;
    f->clusters = (total - f->data_start) / f->spc;
    if ((uint64_t)f->clusters + 2 > (uint64_t)fatsz * (SECTOR / 4)) return false;
    f->cached = 0;
    return f->root >= 2 && f->root < f->clusters + 2;
}

/* The FAT entry of a cluster; 0 on a read error (0 never continues a chain) */
static uint32_t fat_next(struct fat *f, uint32_t cluster)
{
    uint32_t sector = f->fat_start + cluster / (SECTOR / 4);
    if (f->cached != sector) {
        f->cached = 0;
        if (usb_disk_read_lba(f->disk, f->part + sector, f->sec, 1)) return 0;
        f->cached = sector;
    }
    return le32(f->sec + (cluster % (SECTOR / 4)) * 4) & 0x0fffffff;
}

/* Look up an 8.3 name (11 bytes, space padded, upper case) in the directory that starts at 'dir'.
 * Returns its first cluster and, for a file, its size; 0 if it is not there. Bounded. */
static uint32_t fat_lookup(struct fat *f, uint32_t dir, const char *name, bool want_dir, uint32_t *size)
{
    static uint8_t d[SECTOR];
    for (unsigned hops = 0; hops < 256 && dir >= 2 && dir < f->clusters + 2; hops++) {
        for (uint32_t s = 0; s < f->spc; s++) {
            if (usb_disk_read_lba(f->disk, f->part + f->data_start + (uint64_t)(dir - 2) * f->spc + s, d, 1)) return 0;
            for (unsigned o = 0; o < SECTOR; o += 32) {
                const uint8_t *e = d + o;
                if (e[0] == 0) return 0;                                /* end of the directory */
                if (e[0] == 0xe5 || (e[11] & 0x0f) == 0x0f || (e[11] & 0x08)) continue;    /* deleted, long name, label */
                if (memcmp(e, name, 11) || !(e[11] & 0x10) != !want_dir) continue;
                if (size) *size = le32(e + 28);
                return le16(e + 20) << 16 | le16(e + 26);
            }
        }
        dir = fat_next(f, dir);
    }
    return 0;
}

/* Find SENOS/KERNEL.LOG on the boot disk and open it for the log. disk_guid NULL: no log (nothing says
 * which disk is ours). Called once, by the platform, after usb_init(). */
bool usb_log_attach(const uint8_t *disk_guid, const uint8_t *esp_guid)
{
    static struct fat f;
    uint32_t size = 0;
    bool ok = false;
    if (!disk_guid || lg.on) return false;
    usb_lock();
    bool found = find_esp(disk_guid, esp_guid, &f);
    if (found && usb_disk_read_only(f.disk))
        kprintf("[usb] the boot disk is write protected: no kernel log is written to it\n");
    else if (found && fat_open(&f)) {
        uint32_t dir = fat_lookup(&f, f.root, "SENOS      ", true, NULL);
        uint32_t first = dir ? fat_lookup(&f, dir, "KERNEL  LOG", false, &size) : 0;
        uint32_t bytes = f.spc * SECTOR, n = size / bytes;              /* spc <= 128: no overflow */
        /* whole clusters, big enough, and one run: cluster c is followed by c + 1, the last one ends the chain */
        ok = first >= 2 && size >= LOG_MIN && size % bytes == 0 && (uint64_t)first + n <= (uint64_t)f.clusters + 2;
        for (uint32_t i = 0; ok && i < n; i++) {
            uint32_t next = fat_next(&f, first + i);
            ok = i + 1 < n ? next == first + i + 1 : next >= 0x0ffffff8;
        }
        uint64_t lba = f.part + f.data_start + (uint64_t)(first - 2) * f.spc;
        ok = ok && lba + size / SECTOR <= f.part + f.part_sectors && usb_log_open(f.disk, lba, size / SECTOR);
        if (ok) {
            lg.cap = size;
            lg.on = true;
            kprintf("[usb] kernel log goes to SENOS/KERNEL.LOG on the boot disk (%u KB at sector %llu)\n", (unsigned)(size >> 10), (unsigned long long)lba);
        } else if (first) kprintf("[usb] SENOS/KERNEL.LOG on the boot disk is not one contiguous run of the expected size: not used\n");
    }
    usb_unlock();
    return ok;
}

/* Write what is staged: the whole sectors, and the sector the text ends in, padded with zeros (when the
 * text ends on a sector boundary, a sector of zeros), then tell the disk to make it durable. */
static void commit(void)
{
    uint32_t whole = lg.fill / SECTOR, rest = lg.fill % SECTOR;
    bool mark = lg.pos + (uint64_t)(whole + 1) * SECTOR <= lg.cap;      /* room for the sector that ends the text */
    if (!whole && !mark) return;
    memset(stage + lg.fill, 0, SECTOR - rest);
    if (usb_log_write(lg.pos / SECTOR, stage, whole + (mark ? 1 : 0), true) != 0) {
        lg.on = false;                  /* a disk that fails once is not written again */
        kprintf("[usb] writing the kernel log to the boot disk failed: no more log is written there\n");
        return;
    }
    lg.pos += (uint64_t)whole * SECTOR;
    memmove(stage, stage + whole * SECTOR, rest);
    lg.fill = rest;
}

/* The one way log text reaches the file: append n bytes. Usb task, lock held. */
void usb_log_bytes(const char *text, size_t n)
{
    while (n && lg.on && !lg.full) {
        if (lg.pos + lg.fill + SECTOR >= lg.cap) {                      /* the last sector stays for the end mark */
            lg.full = true;
            commit();
            break;
        }
        size_t room = STAGE - lg.fill, k = n < room ? n : room;
        memcpy(stage + lg.fill, text, k);
        lg.fill += (uint32_t)k;
        text += k;
        n -= k;
        if (lg.fill == STAGE) commit();
    }
}

/* Where the text comes from: the boot log (include/bootlog.h), which holds every kernel log line of this
 * start with its uptime in front. A byte stream: a piece may end in the middle of a line. *lost: bytes the
 * log dropped before they were read, in total. Lock-free on the reading side. */
static size_t next_text(char *out, size_t max, uint64_t *lost)
{
    static uint64_t pos;
    return bootlog_read(&pos, out, max, lost);
}

/* Called by the usb task about once a second: move new kernel log text to the file */
void usb_log_poll(void)
{
    static char text[256];
    char note[48];
    uint64_t lost = 0;
    size_t n;
    bool any = false;
    if (igd_guard_writes_held()) return;            /* the boot log keeps the text */
    while (lg.on && !lg.full && (n = next_text(text, sizeof(text), &lost)) > 0) {
        if (lost != lg.lost_said) {
            int h = ksnprintf(note, sizeof(note), "(%u bytes of log lost)\n", (unsigned)(lost - lg.lost_said));
            usb_log_bytes(note, (size_t)h);
            lg.lost_said = lost;
        }
        usb_log_bytes(text, n);
        any = true;
    }
    if (any && lg.on) commit();
}

/* For shutting down: write what has been logged now, not at the usb task's next turn */
void usb_log_flush(void)
{
    if (!lg.on) return;                 /* also: without a log file the USB stack may never have started */
    usb_lock();
    usb_log_poll();
    usb_unlock();
}
