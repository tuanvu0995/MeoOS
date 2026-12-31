/* Which part of which USB disk the kernel lives on (the root view of usb_msc.c).
 *
 * A boot stick has a GUID partition table: the firmware reads the EFI system partition, MeoOS owns one
 * partition of type USB_C3OS_PART_TYPE, which holds the A/B disk layout of include/ab.h (superblock, boot
 * state, system slots, data) exactly as a whole virtio disk does. The loader passes the GUID of the disk
 * it booted from; only that disk is considered, so an internal drive or a second stick is never touched.
 * If two disks carry that GUID (a copy of the stick), none is used. Without a GUID (QEMU development) the
 * first disk with a MeoOS partition is taken, else the first disk without any partition table, whole. A disk
 * with a partition table but no MeoOS partition is never used.
 * A boot disk with more than one MeoOS partition is not used either: nothing says which holds the data. Its
 * partition is formatted when blank only if the table says so (USB_C3OS_ATTR_FORMAT_BLANK). */
#include "kernel.h"
#include "ab.h"                 /* ab_crc32 */
#include "usb.h"

static const uint8_t c3os_type[16] = USB_C3OS_PART_TYPE;
static uint8_t root_guid[16];           /* GPT disk GUID of the disk the root view was opened on */
static bool root_has_guid;

const uint8_t *usb_root_guid(void) { return root_has_guid ? root_guid : NULL; }

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* Does the disk carry any sign of a partition table (a GPT signature, valid or not, or an MBR signature)?
 * Such a disk is never taken whole, even when its table cannot be used. A read error counts as yes. */
static bool has_table(unsigned nth)
{
    uint8_t s[512];
    if (usb_disk_read_lba(nth, 1, s, 1) || !memcmp(s, "EFI PART", 8)) return true;
    if (usb_disk_read_lba(nth, 0, s, 1)) return true;
    return s[510] == 0x55 && s[511] == 0xaa;
}

/* ---- the partition table, read-only and distrusted ----
 * A table is used only if the header and the entry array both pass their checksums (the usual 128 entries
 * of 128 bytes). A partition is used only if it lies inside the disk's usable area and no other entry of
 * the table overlaps it: a table that is damaged or was written to mislead cannot widen what is written. */
#define GPT_ENTRIES 128
#define GPT_ESIZE   128
static uint8_t entries[GPT_ENTRIES * GPT_ESIZE];        /* callers hold the USB lock or run before multitasking */

/* 1: the disk has a valid GPT (its GUID in guid[], the table in entries[]), 0: none or not valid, -1: read error */
static int gpt_load(unsigned nth, uint8_t guid[16])
{
    uint8_t s[512];
    if (usb_disk_read_lba(nth, 1, s, 1)) return -1;
    uint32_t hsize = le32(s + 12), crc = le32(s + 16);
    if (memcmp(s, "EFI PART", 8) || hsize < 92 || hsize > 512) return 0;
    memset(s + 16, 0, 4);                               /* the checksum is computed with its own field zero */
    if (ab_crc32(s, hsize) != crc) return 0;
    uint64_t lba = le64(s + 72), disk = usb_disk_sectors(nth);
    if (le32(s + 80) != GPT_ENTRIES || le32(s + 84) != GPT_ESIZE || lba < 2 || lba >= disk || sizeof(entries) / 512 > disk - lba) return 0;
    memcpy(guid, s + 56, 16);
    uint32_t ecrc = le32(s + 88);
    for (unsigned i = 0; i < sizeof(entries) / 512; i += 16)
        if (usb_disk_read_lba(nth, lba + i, entries + i * 512, 16)) return -1;
    return ab_crc32(entries, sizeof(entries)) == ecrc ? 1 : 0;
}

/* In the table loaded by gpt_load(): how many partitions have this type */
static unsigned gpt_count(const uint8_t type[16])
{
    unsigned n = 0;
    for (unsigned i = 0; i < GPT_ENTRIES; i++) n += !memcmp(entries + i * GPT_ESIZE, type, 16);
    return n;
}

/* In the same table: the attributes of the partition that starts at 'first' */
static uint64_t gpt_attributes(const uint8_t type[16], uint64_t first)
{
    for (unsigned i = 0; i < GPT_ENTRIES; i++) {
        const uint8_t *e = entries + i * GPT_ESIZE;
        if (!memcmp(e, type, 16) && le64(e + 32) == first) return le64(e + 48);
    }
    return 0;
}

/* In the table loaded by gpt_load(): the first partition of this type (and, if unique is given, with this
 * partition GUID). False if there is none, or if it is outside the disk or overlapped by another entry. */
static bool gpt_part(unsigned nth, const uint8_t type[16], const uint8_t *unique, uint64_t *first, uint64_t *count)
{
    static const uint8_t unused[16];
    uint64_t disk = usb_disk_sectors(nth);
    for (unsigned i = 0; i < GPT_ENTRIES; i++) {
        const uint8_t *e = entries + i * GPT_ESIZE;
        uint64_t a = le64(e + 32), b = le64(e + 40);
        if (memcmp(e, type, 16) || (unique && memcmp(e + 16, unique, 16))) continue;
        if (a < 34 || b < a || b >= disk - 33) return false;           /* not between the two copies of the table */
        for (unsigned k = 0; k < GPT_ENTRIES; k++) {
            const uint8_t *o = entries + k * GPT_ESIZE;
            if (k != i && memcmp(o, unused, 16) && le64(o + 32) <= b && le64(o + 40) >= a) return false;
        }
        *first = a;
        *count = b - a + 1;
        return true;
    }
    return false;
}

/* The one disk whose GPT disk GUID is 'guid', with its table loaded: its number, -1 if there is none,
 * -2 if more than one disk carries the GUID (a copy of the stick is plugged in: nothing may be chosen by
 * the order in which disks happened to answer). */
static int disk_by_guid(const uint8_t *guid)
{
    uint8_t g[16];
    int found = -1;
    for (unsigned nth = 0; nth < usb_disk_count(); nth++)
        if (gpt_load(nth, g) == 1 && !memcmp(g, guid, 16)) {
            if (found >= 0) return -2;
            found = (int)nth;
        }
    if (found >= 0 && gpt_load((unsigned)found, g) != 1) return -1;     /* entries[] holds the last disk looked at */
    return found;
}

static void say_copies(void)
{
    static bool said;
    if (!said) kprintf("[usb] more than one USB disk has the GPT disk GUID of the boot disk (a copy of the stick?): none is used, nothing is written\n");
    said = true;
}

/* For the log file (usb_log.c): a partition of the boot disk by type. The disk number, or -1. */
int usb_boot_partition(const uint8_t *disk_guid, const uint8_t type[16], const uint8_t *unique, uint64_t *first, uint64_t *count)
{
    int nth = disk_by_guid(disk_guid);
    if (nth == -2) say_copies();
    return nth >= 0 && gpt_part((unsigned)nth, type, unique, first, count) ? nth : -1;
}

void usb_root_explain(const uint8_t *disk_guid)
{
    int nth = disk_by_guid(disk_guid);
    if (nth == -2) return;                              /* said when it was seen */
    if (nth < 0) {
        kprintf("[usb] no USB disk with the boot disk's GUID has a partition table that passes its checks\n");
        return;
    }
    unsigned n = gpt_count(c3os_type);
    kprintf("[usb] disk %d: the boot disk %s: no data disk is used, nothing is written to it\n", nth,
            !n ? "has no MeoOS data partition" : n > 1 ? "has more than one MeoOS data partition"
               : "has a MeoOS data partition that is outside the disk or overlaps another");
}

const struct blockdev *usb_root_find(const uint8_t *disk_guid)
{
    uint8_t guid[16];
    uint64_t first = 0, count = 0;
    int nth = -1, whole = -1;
    bool keep_blank = false;
    if (disk_guid) {                                    /* the boot disk and nothing else */
        nth = disk_by_guid(disk_guid);
        if (nth == -2) say_copies();
        if (nth < 0 || gpt_count(c3os_type) != 1 || !gpt_part((unsigned)nth, c3os_type, NULL, &first, &count)) return NULL;
        keep_blank = !(gpt_attributes(c3os_type, first) & USB_C3OS_ATTR_FORMAT_BLANK);
        memcpy(guid, disk_guid, 16);
    } else {                                            /* development: the first disk with a MeoOS partition, else a blank one */
        for (unsigned k = 0; k < usb_disk_count() && nth < 0; k++) {
            int r = gpt_load(k, guid);
            if (r == 1 && gpt_part(k, c3os_type, NULL, &first, &count)) nth = (int)k;
            else if (r == 0 && whole < 0 && !has_table(k)) whole = (int)k;
        }
        if (nth < 0) return whole >= 0 ? usb_root_open((unsigned)whole, 0, 0) : NULL;
    }
    kprintf("[usb] disk %d: MeoOS partition at sector %llu, %u MB\n", nth, (unsigned long long)first, (unsigned)(count >> 11));
    const struct blockdev *dev = usb_root_open((unsigned)nth, first, count);
    if (dev) { memcpy(root_guid, guid, 16); root_has_guid = true; }
    if (dev && keep_blank) usb_root_keep_blank();
    return dev;
}
