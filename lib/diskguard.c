/* What is on a disk that is about to be erased, and which disk must be kept (include/diskguard.h). */
#include "diskguard.h"

#define SECTOR      512u
#define CHUNK       (GUARD_BUF / SECTOR)    /* sectors per read */
#define HEAD_BYTES  (512u << 10)            /* two ZFS labels */
#define TAIL_BYTES  (768u << 10)            /* two ZFS labels, aligned down, and md 0.90 */

static bool same(const uint8_t *a, const void *b, unsigned n) { return !__builtin_memcmp(a, b, n); }
static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* A signature that may lie at any sector looked at. s: one sector at byte 'at' of the disk. */
static const char *anywhere(const uint8_t *s, uint64_t at)
{
    static const uint8_t md[4] = { 0xfc, 0x4e, 0x2b, 0xa9 }, ddf[4] = { 0xde, 0x11, 0xde, 0x11 };
    if (same(s, md, 4)) return "a Linux RAID member";
    if (same(s, ddf, 4)) return "a RAID member (DDF)";
    if (same(s, "Intel Raid ISM Cfg Sig.", 23)) return "an Intel RST RAID member";
    if (same(s, "LABELONE", 8)) return "a Linux volume manager disk";
    if (same(s, "PRIVHEAD", 8)) return "a Windows dynamic disk";
    if (at % 1024 == 0) {                               /* a ZFS uberblock, either byte order */
        static const uint8_t le[8] = { 0x0c, 0xb1, 0xba, 0 }, be[8] = { 0, 0, 0, 0, 0, 0xba, 0xb1, 0x0c };
        if (same(s, le, 8) || same(s, be, 8)) return "a ZFS disk";
    }
    return 0;
}

#define BAD_MAX     64u                     /* bad sectors read one by one before a region is given up */

/* The sectors [first, first + count) of the disk, each given to anywhere(). What cannot be read is passed over
 * and noted: a set's description further on is still found. */
static const char *sweep(const struct gpt_io *io, uint64_t first, uint64_t count, uint8_t *buf, bool *unreadable)
{
    unsigned bad = 0;
    for (uint64_t done = 0; done < count && bad < BAD_MAX; ) {
        uint32_t n = count - done < CHUNK ? (uint32_t)(count - done) : CHUNK;
        bool whole = !io->read(io->ctx, first + done, buf, n);
        for (uint32_t i = 0; i < n && bad < BAD_MAX; i++) {
            uint8_t *s = whole ? buf + i * SECTOR : buf;
            if (!whole && io->read(io->ctx, first + done + i, s, 1)) {
                *unreadable = true;
                bad++;
                continue;
            }
            const char *why = anywhere(s, (first + done + i) * SECTOR);
            if (why) return why;
        }
        done += n;
    }
    return 0;
}

/* Metadata at both ends of a region: what it is, or that some of it cannot be read, or 0 */
static const char *ends_of(const struct gpt_io *io, uint64_t first, uint64_t count, uint8_t *buf, bool *unreadable)
{
    uint64_t head = count < HEAD_BYTES / SECTOR ? count : HEAD_BYTES / SECTOR;
    uint64_t tail = count < TAIL_BYTES / SECTOR ? count : TAIL_BYTES / SECTOR;
    const char *why = sweep(io, first, head, buf, unreadable);
    if (!why) why = sweep(io, first + count - tail, tail, buf, unreadable);
    return why ? why : *unreadable ? "a sector cannot be read" : 0;
}

bool guard_write_machine(bool removable, bool virtual_machine) { return !removable || virtual_machine; }

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* Does the root directory of the FAT volume at 'first' hold boot files: a directory EFI, BOOTMGR or a *.EFI file?
 * 1: yes; 0: no; -1: the volume cannot be read or understood. */
static int boot_files(const struct gpt_io *io, uint64_t first, uint64_t sectors, uint8_t *buf)
{
    uint8_t *dir = buf, *table = buf + SECTOR;
    if (io->read(io->ctx, first, dir, 1)) return -1;
    uint32_t spc = dir[13], reserved_secs = le16(dir + 14), nfats = dir[16], entries = le16(dir + 17);
    uint32_t fat_size = le16(dir + 22) ? le16(dir + 22) : le32(dir + 36);
    uint64_t total = le16(dir + 19) ? le16(dir + 19) : le32(dir + 32);
    if (le16(dir + 11) != SECTOR || !spc || (spc & (spc - 1)) || !reserved_secs || !nfats || nfats > 2 ||
        !fat_size || fat_size > (1u << 22) || total > sectors) return -1;
    uint64_t root = reserved_secs + (uint64_t)nfats * fat_size;
    uint32_t root_secs = (entries * 32 + SECTOR - 1) / SECTOR;
    uint64_t data = root + root_secs;
    if (data >= total) return -1;
    uint64_t clusters = (total - data) / spc;
    uint32_t cluster = entries ? 0 : le32(dir + 44);        /* FAT32: the root is a chain of clusters */
    for (unsigned steps = 0; steps < 1024; steps++) {
        uint64_t at = root;
        uint32_t n = root_secs;
        if (!entries) {
            if (cluster < 2 || cluster - 2 >= clusters) return -1;
            at = data + (uint64_t)(cluster - 2) * spc;
            n = spc;
        }
        for (uint32_t i = 0; i < n; i++) {
            if (io->read(io->ctx, first + at + i, dir, 1)) return -1;
            for (const uint8_t *e = dir; e < dir + SECTOR; e += 32) {
                if (!e[0]) return 0;
                if (e[0] == 0xE5 || e[11] & 0x08) continue;     /* deleted, a label or part of a long name */
                if (e[11] & 0x10 ? same(e, "EFI        ", 11) : same(e, "BOOTMGR    ", 11) || same(e + 8, "EFI", 3))
                    return 1;
            }
        }
        if (entries) return 0;
        uint64_t off = (uint64_t)cluster * 4;
        if (reserved_secs + off / SECTOR >= total || io->read(io->ctx, first + reserved_secs + off / SECTOR, table, 1))
            return -1;
        cluster = le32(table + off % SECTOR) & 0x0FFFFFFF;
        if (cluster >= 0x0FFFFFF8) return 0;
    }
    return -1;
}

/* A SenFS superblock in one of the slots at the start (blocks 1 to 4 of 4 KiB, senfs/src/senfs_format.h) */
static bool senfs_volume_at_start(const struct gpt_io *io, uint8_t *buf)
{
    for (uint64_t at = 8; at <= 32 && at < io->sectors; at += 8)
        if (!io->read(io->ctx, at, buf, 1) && same(buf, "SenFS sb", 8)) return true;
    return false;
}

#define BLANK_SECTORS ((1u << 20) / SECTOR)    /* at each end of a disk without a table */

/* Is there nothing from sector 'skip' on in the first MiB, and nothing in the last? 1: yes; 0: no; -1: unreadable */
static int blank_ends(const struct gpt_io *io, uint64_t skip, uint8_t *buf)
{
    uint64_t n = io->sectors < BLANK_SECTORS ? io->sectors : BLANK_SECTORS;
    const uint64_t from[2] = { skip, io->sectors - n };
    for (unsigned end = 0; end < 2; end++) {
        for (uint64_t at = from[end]; at < (end ? io->sectors : n); ) {
            uint64_t left = (end ? io->sectors : n) - at;
            uint32_t count = left < CHUNK ? (uint32_t)left : CHUNK;
            if (io->read(io->ctx, at, buf, count)) return -1;
            for (uint32_t i = 0; i < count * SECTOR; i++) if (buf[i]) return 0;
            at += count;
        }
    }
    return 1;
}

static enum erase_lock of_boot_files(int found)
{
    return !found ? ERASE_ALLOWED : found > 0 ? ERASE_OS : ERASE_NOT_UNDERSTOOD;
}

enum erase_lock guard_erase_check(const struct gpt_io *io, const struct disk_scan *s, void *work)
{
    uint8_t *buf = work;
    enum erase_lock r = guard_erase_lock(s, io->sector_size);
    if (r != ERASE_ALLOWED || io->sector_size != SECTOR) return r;
    for (unsigned i = 0; i < s->nparts && r == ERASE_ALLOWED; i++)
        if (s->part[i].fs == FS_FAT)
            r = of_boot_files(boot_files(io, s->part[i].first, s->part[i].sectors, buf));
    bool mbr_without_parts = s->table == SCAN_MBR && !s->nparts;
    if (r != ERASE_ALLOWED || (s->table != SCAN_NO_TABLE && !mbr_without_parts)) return r;

    bool unreadable = false;
    if (ends_of(io, 0, io->sectors, buf, &unreadable)) return unreadable ? ERASE_UNREADABLE : ERASE_OS;
    if (!mbr_without_parts) {
        if (s->whole == FS_FAT) return of_boot_files(boot_files(io, 0, io->sectors, buf));
        if (s->whole == FS_NTFS || s->whole == FS_EXFAT || senfs_volume_at_start(io, buf)) return ERASE_ALLOWED;
    }
    int blank = blank_ends(io, mbr_without_parts ? 1 : 0, buf);
    return blank > 0 ? ERASE_ALLOWED : blank ? ERASE_UNREADABLE : ERASE_NOT_UNDERSTOOD;
}

enum erase_lock guard_erase_lock(const struct disk_scan *s, uint32_t sector_size)
{
    if (s->locks & LOCK_UNREADABLE) return ERASE_UNREADABLE;
    for (unsigned i = 0; i < s->nparts; i++) {
        const struct scan_part *p = &s->part[i];
        switch (p->kind) {
        case KIND_MS_RESERVED: case KIND_MS_RECOVERY: case KIND_MS_DYNAMIC: case KIND_LINUX: case KIND_LINUX_SWAP:
        case KIND_OTHER_OS: case KIND_MEOOS_SYSTEM:
            return ERASE_OS;
        default: break;
        }
        if (p->kind == KIND_ESP && p->sectors > GUARD_ESP_MAX_BYTES / sector_size) return ERASE_OS;
        if (p->active) return ERASE_OS;
    }
    /* a Linux file system or a RAID member, with or without a table: nothing says it is only data */
    /* so does a Windows installation, BitLocker, ReFS or a partition marked to start from */
    if (s->locks & (LOCK_LINUX | LOCK_OTHER_OS | LOCK_WINDOWS | LOCK_BOOTABLE)) return ERASE_OS;
    return s->locks & LOCK_UNKNOWN ? ERASE_NOT_UNDERSTOOD : ERASE_ALLOWED;
}

int guard_system_disk(const struct guard_disk_id *d, unsigned n, const uint8_t *boot_guid)
{
    int at = -1;
    unsigned marked = 0, named = 0;
    for (unsigned i = 0; i < n; i++) {
        if (d[i].system) { at = (int)i; marked++; }
        if (boot_guid && d[i].has_guid && same(d[i].guid, boot_guid, 16)) named++;
    }
    if (marked != 1) return -1;
    if (boot_guid && (named != 1 || !d[at].has_guid || !same(d[at].guid, boot_guid, 16))) return -1;
    return at;
}

static const char *const set_raid = "a RAID set", *const set_dynamic = "a dynamic disk set",
                  *const set_lvm = "a volume group", *const set_zfs = "a ZFS pool",
                  *const set_pool = "a btrfs pool";

/* anywhere()'s answer as the kind of set */
static const char *set_of(const char *why)
{
    if (!why) return 0;
    if (__builtin_strstr(why, "RAID")) return set_raid;
    if (__builtin_strstr(why, "dynamic")) return set_dynamic;
    if (__builtin_strstr(why, "volume manager")) return set_lvm;
    if (__builtin_strstr(why, "ZFS")) return set_zfs;
    return 0;
}

/* A btrfs file system over several devices: its superblock says how many */
static bool btrfs_pool(const struct gpt_io *io, uint64_t first, uint64_t count, uint8_t *buf)
{
    if (count <= 128 || first >= io->sectors || count > io->sectors - first || io->read(io->ctx, first + 128, buf, 1))
        return false;
    return same(buf + 64, "_BHRfS_M", 8) && (le32(buf + 136) > 1 || le32(buf + 140));
}

const char *guard_set_member(const struct gpt_io *io, const struct disk_scan *s, void *work)
{
    bool unreadable = false;
    if (s->whole == FS_RAID) return set_raid;
    for (unsigned i = 0; i < s->nparts; i++) {
        if (s->part[i].kind == KIND_MS_DYNAMIC) return set_dynamic;
        if (s->part[i].fs == FS_RAID) return set_raid;
    }
    if (io->sector_size != SECTOR) return 0;
    if (s->whole == FS_BTRFS && btrfs_pool(io, 0, io->sectors, work)) return set_pool;
    for (unsigned i = 0; i < s->nparts; i++)
        if (s->part[i].fs == FS_BTRFS && btrfs_pool(io, s->part[i].first, s->part[i].sectors, work)) return set_pool;
    const char *set = set_of(ends_of(io, 0, io->sectors, work, &unreadable));
    for (unsigned i = 0; i < s->nparts && !set; i++)
        if (s->part[i].first < io->sectors && s->part[i].sectors <= io->sectors - s->part[i].first)
            set = set_of(ends_of(io, s->part[i].first, s->part[i].sectors, work, &unreadable));
    return set;
}
