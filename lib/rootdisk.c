/* Choosing the root disk by its contents (include/rootdisk.h). No state, no heap; reads only. */
#include "rootdisk.h"
#include "ab.h"

#define BLANK_HEAD  (2u << 20)
#define BLANK_TAIL  (64u << 10)
#define FS_BLOCK    4096u

/* len bytes from byte addr; both are multiples of the sector size (at most 4096) */
static int read_at(const struct blockdev *dev, uint64_t addr, void *buf, uint32_t len)
{
    uint8_t *out = buf;
    while (len) {
        uint32_t count = len / dev->sector_size;
        if (count > dev->max_count) count = dev->max_count;
        int r = dev->read(dev, addr / dev->sector_size, out, count);
        if (r) return r;
        out += count * dev->sector_size;
        addr += (uint64_t)count * dev->sector_size;
        len -= count * dev->sector_size;
    }
    return 0;
}

int disk_is_blank(const struct blockdev *dev, void *work)
{
    const uint8_t *buf = work;
    uint64_t size = dev->sectors * dev->sector_size;
    for (int part = 0; part < 2; part++) {
        uint64_t from = part == 0 ? 0 : size > BLANK_TAIL ? (size - BLANK_TAIL) & ~(uint64_t)(FS_BLOCK - 1) : 0;
        uint64_t to = part == 0 ? (size < BLANK_HEAD ? size : BLANK_HEAD) : size;
        for (uint64_t at = from; at < to; at += ROOTDISK_BUF) {
            uint32_t n = to - at < ROOTDISK_BUF ? (uint32_t)(to - at) : ROOTDISK_BUF;
            int r = read_at(dev, at, work, n);
            if (r) return r;
            for (uint32_t i = 0; i < n; i++) if (buf[i]) return 0;
        }
    }
    return 1;
}

/* SenFS keeps superblocks in blocks 1 to 4 and again at the middle (senfs/docs/senfs-format.md); littlefs names
 * itself at byte 8 of block 0 or 1. Only the names are looked at: a damaged volume is still the system's. */
static int has_volume(const struct blockdev *dev, uint8_t *buf)
{
    uint64_t blocks = dev->sectors * dev->sector_size / FS_BLOCK;
    int r = read_at(dev, 0, buf, 5 * FS_BLOCK);
    if (r) return r;
    if (!__builtin_memcmp(buf + 8, "littlefs", 8) || !__builtin_memcmp(buf + FS_BLOCK + 8, "littlefs", 8)) return 1;
    for (int i = 1; i <= 4; i++) if (!__builtin_memcmp(buf + i * FS_BLOCK, "SenFS sb", 8)) return 1;
    if (blocks / 2 + 4 > blocks) return 0;
    r = read_at(dev, blocks / 2 * FS_BLOCK, buf, 4 * FS_BLOCK);
    if (r) return r;
    for (int i = 0; i < 4; i++) if (!__builtin_memcmp(buf + i * FS_BLOCK, "SenFS sb", 8)) return 1;
    return 0;
}

int rootdisk_kind(const struct blockdev *dev, void *work)
{
    uint8_t *buf = work;
    if (dev->sectors * dev->sector_size < 16 * FS_BLOCK) return ROOTDISK_OTHER;
    if (read_at(dev, 0, buf, 2 * FS_BLOCK)) return ROOTDISK_UNREADABLE;
    if (ab_super_present(buf)) return ROOTDISK_AB;
    /* A partition table says the disk is not one volume, whatever an earlier use left further in. Block 0 of a
     * littlefs volume can hold 55 AA here by chance: it is then not chosen, which errs on the safe side. */
    if ((buf[510] == 0x55 && buf[511] == 0xAA) || !__builtin_memcmp(buf + 512, "EFI PART", 8) ||
        !__builtin_memcmp(buf + FS_BLOCK, "EFI PART", 8))
        return ROOTDISK_OTHER;
    int r = has_volume(dev, buf);
    if (r) return r > 0 ? ROOTDISK_VOLUME : ROOTDISK_UNREADABLE;
    r = disk_is_blank(dev, work);
    return r < 0 ? ROOTDISK_UNREADABLE : r ? ROOTDISK_BLANK : ROOTDISK_OTHER;
}

int rootdisk_pick(const uint8_t *kinds, int n, bool loader)
{
    if (n == 1) return 0;
    int found = -1, count = 0;
    for (int i = 0; i < n; i++) {
        if (kinds[i] == ROOTDISK_AB || (!loader && kinds[i] == ROOTDISK_VOLUME)) { found = i; count++; }
        /* It may be the system. With the loader it is not: that one was read a moment ago. */
        if (kinds[i] == ROOTDISK_UNREADABLE && !loader) return -1;
    }
    return count == 1 ? found : -1;         /* never a blank one: zeros at both ends do not prove a disk empty */
}
