/* Host test of lib/diskscan.c: what is found on disks laid out like those of Windows, Linux and MeoOS, and
 * that what cannot be read or understood locks the disk. The disks are blocks of memory. */
#include <stdlib.h>
#include <string.h>
#include "diskscan.h"
#include "test.h"

#define SECTORS 32768u              /* 16 MiB of 512-byte sectors */

static uint8_t *disk;
static long bad = -1;               /* sector that cannot be read */

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    CHECK(lba < SECTORS && count <= SECTORS - lba);
    if (lba >= SECTORS || count > SECTORS - lba || (bad >= (long)lba && bad < (long)(lba + count))) return -5;
    memcpy(buf, disk + lba * 512, (size_t)count * 512);
    return 0;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    memcpy(disk + lba * 512, buf, (size_t)count * 512);
    return 0;
}
static int d_sync(void *ctx) { return 0; }

static struct gpt_io io = { d_read, d_write, d_sync, NULL, 512, SECTORS };
static struct gpt_table table, work_table;
static struct disk_scan scan;
static uint8_t work[4096];

static const uint8_t esp[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
static const uint8_t msr[16] = { 0x16, 0xe3, 0xc9, 0xe3, 0x5c, 0x0b, 0xb8, 0x4d, 0x81, 0x7d, 0xf9, 0x2d, 0xf0, 0x02, 0x15, 0xae };
static const uint8_t data[16] = { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 };
static const uint8_t linux_data[16] = { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 };
static const uint8_t uid[16] = { 9 };

static char listed[512];
static void note(void *ctx, const char *path, bool dir)
{
    snprintf(listed + strlen(listed), sizeof(listed) - strlen(listed), "%s%s;", path, dir ? "/" : "");
}

static void wipe(void) { memset(disk, 0, (size_t)SECTORS * 512); bad = -1; }
static void scan_now(void) { disk_scan(&io, &scan, &work_table, work); }
#include "ntfs_img.h"

static void ntfs(uint64_t at) { memcpy(disk + at * 512 + 3, "NTFS    ", 8); p16(disk + at * 512 + 510, 0xAA55); }

static void dirent(uint8_t *e, const char *name, unsigned cluster)
{
    memcpy(e, name, 11);
    e[11] = 0x10;
    p16(e + 26, cluster);
}

/* A FAT16 volume of 8192 sectors: EFI in the root directory and, inside it, 'vendor' */
static void fat16(uint64_t at, const char *vendor)
{
    uint8_t *b = disk + at * 512;
    p16(b + 11, 512); b[13] = 1; p16(b + 14, 1); b[16] = 1; p16(b + 17, 512); p16(b + 19, 8192); p16(b + 22, 32);
    memcpy(b + 54, "FAT16   ", 8);
    p16(b + 510, 0xAA55);
    p16(b + 512 + 4, 0xFFFF);                       /* FAT: cluster 2 ends */
    dirent(b + 33 * 512, "EFI        ", 2);         /* the root directory: after 1 + 32 sectors */
    dirent(b + 65 * 512, vendor, 3);                /* cluster 2: after the 32 sectors of the root */
}

static void gpt_disk(unsigned n, const uint8_t *const types[], const uint64_t firsts[])
{
    wipe();
    CHECK(!gpt_new(&io, &table, uid));
    for (unsigned i = 0; i < n; i++)
        CHECK(!gpt_add(&table, types[i], uid, firsts[i], firsts[i] + 8191, "x"));
    CHECK(!gpt_write(&io, &table, work));
}

int main(void)
{
    disk = calloc(SECTORS, 512);
    if (!disk) return 2;

    SECTION("an empty disk");
    wipe(); scan_now();
    CHECK(scan.table == SCAN_NO_TABLE && scan.whole == FS_EMPTY_START && !scan.locks && !scan.nparts);

    SECTION("a Windows system disk");
    const uint8_t *const win[] = { esp, msr, data };
    const uint64_t at[] = { 2048, 10240, 18432 };
    gpt_disk(3, win, at);
    fat16(2048, "MICROS~1   "); ntfs_volume(18432, "System", "Windows", NULL);
    scan_now();
    CHECK(scan.table == SCAN_GPT && scan.nparts == 3 && scan.locks == (LOCK_EFI | LOCK_WINDOWS));
    CHECK(scan.part[0].kind == KIND_ESP && scan.part[0].fs == FS_FAT && scan.part[0].windows_boot);
    CHECK(scan.part[1].kind == KIND_MS_RESERVED && scan.part[2].kind == KIND_MS_DATA && scan.part[2].fs == FS_NTFS);

    SECTION("an EFI partition without Windows");
    fat16(2048, "BOOT       ");
    memset(disk + 18432 * 512, 0, 512);
    const uint8_t *const efi[] = { esp };
    gpt_disk(1, efi, at); fat16(2048, "BOOT       ");
    scan_now();
    CHECK(scan.locks == LOCK_EFI && !scan.part[0].windows_boot);

    SECTION("data disks");
    const uint8_t *const basic[] = { data };
    gpt_disk(1, basic, at);
    scan_now();
    CHECK(!scan.locks && scan.part[0].fs == FS_EMPTY_START);
    ntfs_volume(2048, "Data", "Games", "Photos"); scan_now();
    CHECK(!scan.locks && scan.part[0].fs == FS_NTFS && !scan.part[0].windows_install);
    CHECK(!strcmp(scan.part[0].label, "Data"));
    const char *const system_names[] = { "Windows", "WINDOWS", "bootmgr", "Boot", "EFI", "Windows.old" };
    for (unsigned i = 0; i < sizeof(system_names) / sizeof(*system_names); i++) {
        ntfs_volume(2048, "C", system_names[i], NULL); scan_now();
        CHECK(scan.locks == LOCK_WINDOWS && scan.part[0].windows_install);
        ntfs_volume(2048, "C", "Games", system_names[i]); scan_now();
        CHECK(scan.locks == LOCK_WINDOWS && scan.part[0].windows_install);
    }
    ntfs_volume(2048, "Data", "Windows7backup", "bootmgr.bak"); scan_now();
    CHECK(!scan.locks);
    /* a second disk of a Windows installation: programs, accounts, the page file */
    const char *const second[] = { "Users", "Program Files", "Program Files (x86)", "ProgramData", "WindowsApps",
                                   "pagefile.sys", "swapfile.sys", "hiberfil.sys" };
    for (unsigned i = 0; i < sizeof(second) / sizeof(*second); i++) {
        ntfs_volume(2048, "D", second[i], NULL); scan_now();
        CHECK(scan.locks == LOCK_WINDOWS && scan.part[0].windows_install);
        ntfs_volume(2048, "D", "Games", second[i]); scan_now();
        CHECK(scan.locks == LOCK_WINDOWS);
    }
    /* a used index block that is not a good one locks, whatever it starts with; a free one is not looked at */
    uint8_t *block = disk + (2048 + 160) * 512, *bitmap;
    ntfs_volume(2048, "Data", "Games", "Windows"); memset(block, 0, 4); scan_now();
    CHECK(scan.locks == LOCK_UNKNOWN);
    ntfs_volume(2048, "Data", "Games", "Windows"); memset(block, 0, 4096); scan_now();
    CHECK(scan.locks == LOCK_UNKNOWN);
    static const uint8_t mark[] = { 0xB0, 0, 0, 0, 40, 0, 0, 0 };
    ntfs_volume(2048, "Data", "Games", "Windows");
    bitmap = disk + (2048 + 32) * 512 + 5 * 1024;
    while (memcmp(bitmap, mark, sizeof(mark))) bitmap += 8;
    bitmap[32] = 0; scan_now();                         /* a bitmap that hides the block the root points to */
    CHECK(scan.locks == LOCK_UNKNOWN);
    bitmap[32] = 2; scan_now();                         /* ... and one that marks only some other block */
    CHECK(scan.locks == LOCK_UNKNOWN);
    bitmap[0] = 0xC0; scan_now();                       /* no bitmap at all */
    CHECK(scan.locks == LOCK_UNKNOWN);
    /* what cannot be read or understood locks */
    ntfs(2048); memset(disk + 2048 * 512 + 11, 0, 60); scan_now();
    CHECK(scan.locks == LOCK_UNKNOWN);
    ntfs_volume(2048, "Data", NULL, "Photos"); disk[(2048 + 160) * 512 + 510] ^= 1; scan_now();       /* torn */
    CHECK(scan.locks == LOCK_UNKNOWN);
    ntfs_volume(2048, "Data", NULL, "Photos"); disk[(2048 + 32) * 512 + 5 * 1024] = 'B'; scan_now();
    CHECK(scan.locks == LOCK_UNKNOWN);
    ntfs_volume(2048, "Data", NULL, "Photos"); bad = 2048 + 160; scan_now(); bad = -1;
    CHECK(scan.locks & LOCK_UNREADABLE);
    for (unsigned off = 0; off < 1024; off++) {         /* damage anywhere in the root's record: never a crash */
        ntfs_volume(2048, "Data", "Games", "Photos"); disk[(2048 + 32) * 512 + 5 * 1024 + off] ^= 0xFF; scan_now();
    }
    for (unsigned off = 0; off < 128; off++) {
        ntfs_volume(2048, "Data", "Games", "Photos"); disk[(2048 + 160) * 512 + off] ^= 0xFF; scan_now();
    }
    for (unsigned off = 11; off < 72; off++) {
        ntfs_volume(2048, "Data", "Games", "Photos"); disk[2048 * 512 + off] = 0xFF; scan_now();
    }
    memcpy(disk + 2048 * 512 + 3, "ReFS\0\0\0\0", 8); scan_now();
    CHECK(scan.locks == LOCK_WINDOWS);
    memset(disk + 2048 * 512, 0, 512); disk[2048 * 512] = 0x42; scan_now();
    CHECK(scan.locks == LOCK_UNKNOWN);
    ntfs_volume(2048, "Data", "Games", NULL);
    const uint8_t *const reserved[] = { msr, data };
    const uint64_t two[] = { 10240, 2048 };
    CHECK(!gpt_new(&io, &table, uid));
    CHECK(!gpt_add(&table, reserved[0], uid, two[0], two[0] + 2047, "r"));
    CHECK(!gpt_add(&table, reserved[1], uid, two[1], two[1] + 8191, "d"));
    CHECK(!gpt_write(&io, &table, work));
    scan_now();
    CHECK(!scan.locks);                                 /* a reserved partition alone does not lock */
    memcpy(disk + 2048 * 512 + 3, "-FVE-FS-", 8); scan_now();
    CHECK(scan.locks == LOCK_WINDOWS && scan.part[1].fs == FS_BITLOCKER);

    SECTION("Linux");
    const uint8_t *const lin[] = { linux_data };
    gpt_disk(1, lin, at);
    scan_now();
    CHECK(scan.locks == LOCK_LINUX);
    gpt_disk(1, basic, at);
    p16(disk + 2048 * 512 + 1024 + 56, 0xEF53); scan_now();
    CHECK(scan.locks == LOCK_LINUX && scan.part[0].fs == FS_EXT);

    SECTION("whole disks and MBR");
    wipe(); ntfs_volume(0, "Old", "Windows", NULL); scan_now();
    CHECK(scan.table == SCAN_NO_TABLE && scan.whole == FS_NTFS && scan.locks == LOCK_WINDOWS && scan.whole_windows);
    wipe(); p16(disk + 1024 + 56, 0xEF53); scan_now();
    CHECK(scan.locks == LOCK_LINUX);
    wipe();
    p16(disk + 510, 0xAA55); disk[446 + 4] = 0x07; p32(disk + 446 + 8, 2048); p32(disk + 446 + 12, 8192);
    ntfs_volume(2048, "Data", "Games", NULL); scan_now();
    CHECK(scan.table == SCAN_MBR && scan.nparts == 1 && !scan.locks);
    disk[446] = 0x80; scan_now();
    CHECK(scan.locks == LOCK_BOOTABLE);
    disk[446] = 0;
    disk[446 + 4] = 0x05; scan_now();
    CHECK(scan.locks == LOCK_UNKNOWN);
    disk[446 + 4] = 0x07; p32(disk + 446 + 12, SECTORS); scan_now();      /* past the end of the disk */
    CHECK(scan.locks == LOCK_UNKNOWN);

    SECTION("other systems and RAID members");
    static const uint8_t apfs[16] = { 0xef, 0x57, 0x34, 0x7c, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac };
    const uint8_t *const mac[] = { apfs };
    gpt_disk(1, mac, at); scan_now();
    CHECK(scan.locks == LOCK_OTHER_OS && scan.part[0].kind == KIND_OTHER_OS);
    static const uint8_t md_magic[4] = { 0xfc, 0x4e, 0x2b, 0xa9 };
    const uint64_t md_at[] = { 0, 8, SECTORS - 16, (SECTORS & ~127u) - 128 };
    for (unsigned i = 0; i < 4; i++) {
        wipe(); memcpy(disk + md_at[i] * 512, md_magic, 4); scan_now();
        CHECK(scan.locks == LOCK_OTHER_OS && scan.whole == FS_RAID);
    }
    wipe(); memcpy(disk + (SECTORS - 2) * 512, "Intel Raid ISM Cfg Sig. ", 24); scan_now();
    CHECK(scan.locks == LOCK_OTHER_OS);

    SECTION("what cannot be read or understood");
    gpt_disk(1, basic, at);
    bad = 2048; scan_now();
    CHECK(scan.locks & LOCK_UNREADABLE);
    bad = 0; memset(disk + 512, 0, 512); scan_now();
    CHECK(scan.locks);
    gpt_disk(1, basic, at);
    disk[512 + 60] ^= 1; disk[((size_t)SECTORS - 1) * 512 + 60] ^= 1; scan_now();
    CHECK(scan.table == SCAN_BAD_TABLE && scan.locks == LOCK_UNKNOWN);

    SECTION("listing names");
    const uint8_t *const both[] = { esp, data };
    const uint64_t places[] = { 2048, 18432 };
    gpt_disk(2, both, places);
    fat16(2048, "BOOT       "); ntfs_volume(18432, "Games", "Steam", "readme.txt"); scan_now();
    uint8_t *folder = disk + (2048 + 66) * 512;             /* cluster 3: EFI/BOOT */
    memcpy(folder, "BOOTX64 EFI", 11); folder[11] = 0x20;
    memcpy(folder + 32, "BCD        ", 11); folder[32 + 11] = 0x20;
    struct scan_esp found;
    listed[0] = 0;
    CHECK(disk_list_part(&io, &scan, &scan.part[0], work, note, NULL, &found));
    CHECK(found.fallback && found.bcd && !found.bootmgfw && !found.microsoft);
    CHECK(!strcmp(listed, "EFI/;EFI/BOOT/BOOTX64.EFI;EFI/BOOT/BCD;"));
    listed[0] = 0;
    CHECK(disk_list_part(&io, &scan, &scan.part[1], work, note, NULL, &found));
    CHECK(!strcmp(listed, "Steam/;readme.txt/;") || !strcmp(listed, "Steam;readme.txt;"));
    memcpy(folder, "BOOTMGFWEFI", 11); scan_now();
    CHECK(disk_list_part(&io, &scan, &scan.part[0], work, note, NULL, &found) && found.bootmgfw);
    CHECK(scan.part[0].windows_boot);
    /* a FAT that cannot be followed is said, and locks */
    fat16(2048, "BOOT       "); disk[2048 * 512 + 13] = 3; scan_now();
    CHECK(scan.locks & LOCK_UNKNOWN);
    CHECK(!disk_list_part(&io, &scan, &scan.part[0], work, note, NULL, &found));
    fat16(2048, "BOOT       "); bad = 2048 + 65; scan_now(); bad = -1;
    CHECK(scan.locks & LOCK_UNREADABLE);

    SECTION("hostile FAT fields");
    const uint8_t *const one[] = { esp };
    for (unsigned off = 11; off < 48; off++) {
        gpt_disk(1, one, at); fat16(2048, "MICROS~1   ");
        disk[2048 * 512 + off] = 0xFF; scan_now();
        CHECK(scan.locks & LOCK_EFI);
    }
    free(disk);
    return test_end("diskscan_test");
}
