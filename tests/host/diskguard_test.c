/* lib/diskguard.c on disks in memory: what an erase is warned of, the sets of several disks and the system disk. */
#include <stdlib.h>
#include <string.h>
#include "test.h"
#include "diskguard.h"

#define SECTORS 16384u                  /* 8 MB */
#define SIZE    (SECTORS * 512u)

static uint8_t disk[SIZE];
#include "ntfs_img.h"

static long bad_sector = -1;

static int rd(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    (void)ctx;
    CHECK(lba < SECTORS && count <= SECTORS - lba);
    if (bad_sector >= 0 && (uint64_t)bad_sector >= lba && (uint64_t)bad_sector < lba + count) return -5;
    memcpy(buf, disk + lba * 512, (size_t)count * 512);
    return 0;
}
static int wr(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    (void)ctx;
    memcpy(disk + lba * 512, buf, (size_t)count * 512);
    return 0;
}
static int sync_(void *ctx) { (void)ctx; return 0; }

static struct gpt_io io = { .read = rd, .write = wr, .sync = sync_, .sector_size = 512, .sectors = SECTORS };
static struct gpt_table table;
static struct disk_scan scanned;
static uint8_t work[GUARD_BUF];

static void put(uint64_t at, const void *bytes, unsigned n) { memcpy(disk + at, bytes, n); }

static void fat_at(uint64_t sector)
{
    put(sector * 512 + 82, "FAT32   ", 8);
    put(sector * 512 + 510, "\x55\xaa", 2);
}

static const uint8_t basic[16] = { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 };

/* A GPT with one partition of the given type, FAT in it */
#define FIRST 2048u
#define LAST  8191u
static void gpt_disk(const uint8_t *type)
{
    static const uint8_t guid[16] = { 1 };
    memset(disk, 0, SIZE);
    CHECK(gpt_new(&io, &table, guid) == 0);
    CHECK(gpt_add(&table, type, guid, FIRST, LAST, "data") == 0);
    CHECK(gpt_write(&io, &table, work) == 0);
    fat_at(FIRST);
}

/* What an erase is warned of */
static void test_erase(void)
{
    SECTION("what is on a drive");
    static struct disk_scan s;
    static const struct { enum scan_kind kind; unsigned locks; uint64_t sectors; bool active; enum erase_lock want; } c[] = {
        { KIND_MS_DATA, 0, 4096, false, ERASE_ALLOWED },                        /* NTFS data */
        { KIND_MS_DATA, LOCK_WINDOWS, 4096, false, ERASE_OS },                  /* a Windows installation */
        { KIND_MS_DATA, LOCK_BOOTABLE, 4096, false, ERASE_OS },
        { KIND_MEOOS, 0, 4096, false, ERASE_ALLOWED },
        { KIND_ESP, LOCK_EFI, (200u << 20) / 512, false, ERASE_ALLOWED },
        { KIND_ESP, LOCK_EFI, (513u << 20) / 512, false, ERASE_OS },
        { KIND_MS_RESERVED, 0, 4096, false, ERASE_OS },
        { KIND_LINUX, LOCK_LINUX, 4096, false, ERASE_OS },
        { KIND_OTHER, LOCK_LINUX, 4096, false, ERASE_OS },                      /* ext under an untelling type */
        { KIND_OTHER_OS, LOCK_OTHER_OS, 4096, false, ERASE_OS },
        { KIND_MEOOS_SYSTEM, 0, 4096, false, ERASE_OS },
        { KIND_MS_DATA, 0, 4096, true, ERASE_OS },                              /* an active MBR entry */
        { KIND_MS_DATA, LOCK_UNREADABLE, 4096, false, ERASE_UNREADABLE },
        { KIND_EXTENDED, LOCK_UNKNOWN, 4096, false, ERASE_NOT_UNDERSTOOD },
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        memset(&s, 0, sizeof(s));
        s.nparts = 1;
        s.locks = c[i].locks;
        s.part[0] = (struct scan_part){ .kind = c[i].kind, .sectors = c[i].sectors, .active = c[i].active };
        CHECK(guard_erase_lock(&s, 512) == c[i].want);
    }
}

static enum erase_lock erase_check(void)
{
    disk_scan(&io, &scanned, &table, work);
    return guard_erase_check(&io, &scanned, work);
}

/* A FAT16 volume of 4096 sectors at sector 'at' with one entry in its root directory */
static void fat_volume(uint64_t at, const char *name, uint8_t attr)
{
    uint8_t *b = disk + at * 512;
    memcpy(b + 54, "FAT16   ", 8);
    p16(b + 11, 512); b[13] = 1; p16(b + 14, 1); b[16] = 1; p16(b + 17, 512); p16(b + 19, 4096); p16(b + 22, 16);
    p16(b + 510, 0xAA55);
    uint8_t *e = b + 17 * 512;                      /* the root directory: after 1 + 16 sectors */
    memset(e, 0, 64);
    memcpy(e, name, 11);
    e[11] = attr;
}

static void test_boot_files(void)
{
    SECTION("a drive with boot files");
    static const struct { const char *name; uint8_t attr; enum erase_lock want; } c[] = {
        { "EFI        ", 0x10, ERASE_OS },
        { "BOOTMGR    ", 0x20, ERASE_OS },
        { "SHELLX64EFI", 0x20, ERASE_OS },
        { "NOTES   TXT", 0x20, ERASE_ALLOWED },
        { "EFI        ", 0x20, ERASE_ALLOWED },         /* a file of that name */
    };
    static const uint8_t esp[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        gpt_disk(esp);                                  /* an EFI system partition */
        fat_volume(FIRST, c[i].name, c[i].attr);
        CHECK(erase_check() == c[i].want);
        gpt_disk(basic);                                /* a data partition */
        fat_volume(FIRST, c[i].name, c[i].attr);
        CHECK(erase_check() == c[i].want);
        memset(disk, 0, SIZE);                          /* a volume without a table */
        fat_volume(0, c[i].name, c[i].attr);
        CHECK(erase_check() == c[i].want);
    }
    gpt_disk(esp);
    fat_volume(FIRST, "NOTES   TXT", 0x20);
    p16(disk + FIRST * 512 + 11, 0);                    /* fields that make no sense */
    CHECK(erase_check() != ERASE_ALLOWED);
}

static void test_no_table(void)
{
    SECTION("a disk without a partition table");
    memset(disk, 0, SIZE);
    CHECK(erase_check() == ERASE_ALLOWED);              /* blank */
    put(3 * 512, "data", 4);
    CHECK(erase_check() == ERASE_NOT_UNDERSTOOD);       /* unknown data */
    memset(disk, 0, SIZE);
    put(SIZE - 4096, "data", 4);
    CHECK(erase_check() == ERASE_NOT_UNDERSTOOD);
    memset(disk, 0, SIZE);
    put(512, "LABELONE", 8);
    CHECK(erase_check() == ERASE_OS);                   /* LVM */
    memset(disk, 0, SIZE);
    put(128 * 1024, "\x0c\xb1\xba\0\0\0\0\0", 8);
    CHECK(erase_check() == ERASE_OS);                   /* ZFS */
    memset(disk, 0, SIZE);
    put(4096, "SenFS sb", 8);
    put(64 * 1024, "data", 4);
    CHECK(erase_check() == ERASE_ALLOWED);              /* a SenFS volume */
    static const struct { const char *bytes; unsigned n; uint64_t at; } sig[] = {
        { "\xfc\x4e\x2b\xa9", 4, 4096 },                    /* md 1.2 */
        { "\xfc\x4e\x2b\xa9", 4, SIZE - 8192 },             /* md 1.0 */
        { "\xde\x11\xde\x11", 4, SIZE - 512 },              /* DDF */
        { "Intel Raid ISM Cfg Sig.", 23, SIZE - 1024 },
        { "PRIVHEAD", 8, 6 * 512 },
        { "\x0c\xb1\xba\0\0\0\0\0", 8, SIZE - 128 * 1024 }, /* ZFS, label 3 */
    };
    for (unsigned i = 0; i < sizeof(sig) / sizeof(sig[0]); i++) {
        memset(disk, 0, SIZE);
        put(sig[i].at, sig[i].bytes, sig[i].n);
        CHECK(erase_check() == ERASE_OS);
    }
    memset(disk, 0, SIZE);
    bad_sector = 100;
    CHECK(erase_check() == ERASE_UNREADABLE);
    bad_sector = -1;
}

static void test_machine(void)
{
    SECTION("writing an external disk needs a virtual machine");
    CHECK(!guard_write_machine(true, false));
    CHECK(guard_write_machine(true, true));
    CHECK(guard_write_machine(false, false));           /* internal disks: the build flag decides */
}

static int set_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    memcpy(buf, (const uint8_t *)ctx + lba * 512, (size_t)count * 512);
    return 0;
}

static void system_disk(void)
{
    static const uint8_t a[16] = { 1 }, b[16] = { 2 };
    struct guard_disk_id d[3] = { { .system = true, .has_guid = true }, { .has_guid = true }, { 0 } };
    memcpy(d[0].guid, a, 16);
    memcpy(d[1].guid, b, 16);
    CHECK(guard_system_disk(d, 3, NULL) == 0);
    CHECK(guard_system_disk(d, 3, a) == 0);
    CHECK(guard_system_disk(d, 3, b) == -1);            /* the loader named another disk */
    memcpy(d[1].guid, a, 16);
    CHECK(guard_system_disk(d, 3, a) == -1);            /* two disks carry it */
    CHECK(guard_system_disk(d + 1, 2, a) == -1);        /* the system disk is gone */
    d[1].system = true;
    CHECK(guard_system_disk(d, 3, NULL) == -1);         /* two marked */
    d[0].system = d[1].system = false;
    CHECK(guard_system_disk(d, 3, NULL) == -1);         /* none marked */
    d[2].system = true;
    CHECK(guard_system_disk(d, 3, NULL) == 2);          /* a system disk without a table */
    CHECK(guard_system_disk(d, 3, a) == -1);
    CHECK(guard_system_disk(d, 0, NULL) == -1);
}

static long bad_at;
static int bad_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    if (bad_at >= (long)lba && bad_at < (long)(lba + count)) return -5;
    return set_read(ctx, lba, buf, count);
}

/* A set signature at the last sector of an otherwise empty disk */
static void set_members(void)
{
    static uint8_t img[4096 * 512], buf[GUARD_BUF];
    static const struct { const char *mark; unsigned len; const char *set; } sets[] = {
        { "\xfc\x4e\x2b\xa9", 4, "a RAID set" }, { "PRIVHEAD", 8, "a dynamic disk set" },
        { "LABELONE", 8, "a volume group" },
    };
    struct gpt_io io = { .read = set_read, .ctx = img, .sector_size = 512, .sectors = 4096 };
    static struct disk_scan s;
    memset(&s, 0, sizeof(s));
    CHECK(!guard_set_member(&io, &s, buf));
    for (unsigned i = 0; i < 3; i++) {
        memset(img, 0, sizeof(img));
        memcpy(img + 4095 * 512, sets[i].mark, sets[i].len);
        const char *set = guard_set_member(&io, &s, buf);
        CHECK(set && !strcmp(set, sets[i].set));
    }
    memset(img, 0, sizeof(img));                        /* a bad sector before the description of the set */
    memcpy(img + 4095 * 512, sets[0].mark, sets[0].len);
    static const long bad[] = { 0, 100, 3000 };
    for (unsigned i = 0; i < 3; i++) {
        struct gpt_io broken = io;
        broken.read = bad_read;
        bad_at = bad[i];
        const char *set = guard_set_member(&broken, &s, buf);
        CHECK(set && !strcmp(set, sets[0].set));
    }
    memset(img, 0, sizeof(img));
    s.nparts = 1;
    s.part[0] = (struct scan_part){ .first = 2048, .sectors = 1024, .kind = KIND_MS_DYNAMIC };
    CHECK(guard_set_member(&io, &s, buf));
    memset(img, 0, sizeof(img));                        /* btrfs on two devices */
    memcpy(img + (2048 + 128) * 512 + 64, "_BHRfS_M", 8);
    img[(2048 + 128) * 512 + 136] = 2;
    s.part[0] = (struct scan_part){ .first = 2048, .sectors = 1024, .fs = FS_BTRFS };
    const char *pool = guard_set_member(&io, &s, buf);
    CHECK(pool && !strcmp(pool, "a btrfs pool"));
    img[(2048 + 128) * 512 + 136] = 1;
    CHECK(!guard_set_member(&io, &s, buf));
}

int main(void)
{
    system_disk();
    set_members();
    test_erase();
    test_boot_files();
    test_no_table();
    test_machine();
    return test_end("diskguard");
}
