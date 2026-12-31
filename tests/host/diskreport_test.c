/* lib/diskreport.c and disk_used() of lib/diskscan.c: the warnings before a disk is erased, on disks in
 * memory. */
#include <stdlib.h>
#include <string.h>
#include "diskreport.h"
#include "test.h"

#define SECTORS 32768u

static uint8_t *disk;               /* the disk being built (ntfs_img.h) */
#include "ntfs_img.h"

struct drive { uint8_t *data; long bad; };

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    const struct drive *d = ctx;
    if (lba >= SECTORS || count > SECTORS - lba || (d->bad >= (long)lba && d->bad < (long)(lba + count))) return -5;
    memcpy(buf, d->data + lba * 512, (size_t)count * 512);
    return 0;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    memcpy(((struct drive *)ctx)->data + lba * 512, buf, (size_t)count * 512);
    return 0;
}
static int d_sync(void *ctx) { return 0; }

static struct drive drive[2];
static struct report_disk disks[2];
static struct gpt_table table;
static struct report_work work;
static struct disk_report report;

static const uint8_t esp[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
static const uint8_t basic[16] = { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 };
static const uint8_t uid[16] = { 9 };

static void put_entry(uint8_t *e, const char *name, uint8_t attr, unsigned cluster)
{
    memcpy(e, name, 11);
    e[11] = attr;
    p16(e + 26, cluster);
}

/* Disk i with an EFI partition (FAT16, a loader in EFI/<vendor>) when vendor is given, and an NTFS volume with
 * 'root' in its root when root is given */
static void build(int i, const char *vendor, const char *root)
{
    disk = drive[i].data;
    drive[i].bad = -1;
    memset(disk, 0, (size_t)SECTORS * 512);
    CHECK(!gpt_new(&disks[i].io, &table, uid));
    if (vendor) CHECK(!gpt_add(&table, esp, uid, 2048, 2048 + 8191, "e"));
    if (root) CHECK(!gpt_add(&table, basic, uid, 18432, 18432 + 8191, "d"));
    static uint8_t buf[4096];
    CHECK(!gpt_write(&disks[i].io, &table, buf));
    if (vendor) {
        uint8_t *b = disk + 2048 * 512;
        p16(b + 11, 512); b[13] = 1; p16(b + 14, 1); b[16] = 1; p16(b + 17, 512); p16(b + 19, 8192); p16(b + 22, 32);
        memcpy(b + 54, "FAT16   ", 8); p16(b + 510, 0xAA55);
        for (int c = 2; c < 5; c++) p16(b + 512 + 2 * c, 0xFFFF);
        put_entry(b + 33 * 512, "EFI        ", 0x10, 2);
        put_entry(b + 65 * 512, vendor, 0x10, 3);
        put_entry(b + 66 * 512, "LOADER  EFI", 0x20, 0);
    }
    if (root) ntfs_volume(18432, "Games", root, NULL);
}

static void ask(void) { disk_report(disks, 2, 0, false, &work, &report); }

static bool first(const char *words) { return !strcmp(report.warn[0], words); }
static bool second(const char *words) { return !strcmp(report.warn[1], words); }

/* The row whose label is 'label', or NULL */
static const struct report_row *row(const char *label)
{
    for (uint32_t i = 0; i < report.nrows; i++)
        if (!strcmp(report.row[i].label, label)) return &report.row[i];
    return 0;
}

static void show(void)
{
    printf("    %s\n    %s\n", report.warn[0], report.warn[1]);
    for (uint32_t i = 0; i < report.nrows; i++) printf("    %u %s, %s\n", report.row[i].icon, report.row[i].label, report.row[i].size);
}

/* A FAT16 volume of 'sectors' at 'at', two sectors to a cluster, with 'used' clusters in use */
static void fat16(uint64_t at, uint32_t sectors, unsigned used)
{
    uint8_t *b = drive[0].data + at * 512;
    memset(b, 0, 64 * 512);
    p16(b + 11, 512); b[13] = 2; p16(b + 14, 1); b[16] = 1; p16(b + 17, 512); p16(b + 19, sectors); p16(b + 22, 32);
    memcpy(b + 54, "FAT16   ", 8); p16(b + 510, 0xAA55);
    p16(b + 512, 0xFFF8); p16(b + 514, 0xFFFF);
    for (unsigned c = 0; c < used; c++) p16(b + 512 + 4 + 2 * c, 0xFFFF);
}

int main(void)
{
    for (int i = 0; i < 2; i++) {
        drive[i].data = calloc(SECTORS, 512);
        if (!drive[i].data) return 2;
        disks[i] = (struct report_disk){ { d_read, d_write, d_sync, &drive[i], 512, SECTORS },
                                         i ? "Other disk 0002" : "This one" };
    }

    SECTION("Windows with its boot loader");
    build(0, "MICROS~1   ", "Windows"); build(1, NULL, "Photos");
    ask();
    CHECK(report.flags == (REPORT_SYSTEM | REPORT_BOOT) && first("Windows will be deleted."));
    CHECK(report.nrows == 2 && !strcmp(report.row[0].label, "Windows") && report.row[0].icon == REPORT_ICON_SYSTEM);
    CHECK(!strcmp(report.row[1].label, "Boot files: Windows") && report.row[1].icon == REPORT_ICON_VOLUME);
    CHECK(!strcmp(report.row[1].size, "4M"));

    SECTION("data only: everything on it will be lost");
    build(0, NULL, "Photos");
    ask();
    CHECK(!report.flags && first("Everything on it will be lost.") && second("") && report.nrows == 1 && row("Games") && row("Games")->icon == REPORT_ICON_VOLUME);

    SECTION("its loader starts a system on another disk: said after what is deleted here");
    build(0, "MICROS~1   ", "Windows"); build(1, NULL, "Windows");
    ask();
    CHECK(report.flags & REPORT_OTHER_BOOT && first("Windows will be deleted."));
    CHECK(second("Windows on Other disk 0002 may stop starting."));
    disks[1].name = "A very long name of a disk that no line of the box has room for 0002";
    ask();
    CHECK(strlen(report.warn[1]) <= REPORT_LINE_CHARS && strstr(report.warn[1], " 0002 may stop starting."));
    disks[1].name = "Other disk 0002";
    build(0, "MICROS~1   ", NULL);                      /* boot files only: nothing of its own to lose */
    ask();
    CHECK(first("Windows on Other disk 0002 may stop starting.") && second(""));
    build(0, "MICROS~1   ", "Photos");                  /* boot files and data */
    ask();
    CHECK(first("Everything on it will be lost."));
    CHECK(second("Windows on Other disk 0002 may stop starting."));
    build(0, "MICROS~1   ", NULL); build(1, NULL, "Photos");
    ask();
    CHECK(!(report.flags & REPORT_OTHER_BOOT));

    SECTION("exFAT and an ext volume");
    build(0, NULL, "Photos");
    uint8_t *v = drive[0].data + 18432 * 512;
    memset(v, 0, 4096);
    memcpy(v + 3, "EXFAT   ", 8); v[510] = 0x55; v[511] = 0xAA;
    ask();
    CHECK(first("Everything on it will be lost.") && report.nrows == 1);
    memset(v, 0, 4096);
    p16(v + 1080, 0xEF53);                              /* ext: taken for a Linux system's */
    ask();
    CHECK(first("Linux will be deleted."));

    SECTION("a row that says it cannot be read is not crowded out");
    disk = drive[0].data;
    memset(disk, 0, (size_t)SECTORS * 512);
    CHECK(!gpt_new(&disks[0].io, &table, uid));
    for (unsigned i = 0; i < 14; i++) CHECK(!gpt_add(&table, basic, uid, 2048 + i * 2048, 2048 + i * 2048 + 2047, "p"));
    static uint8_t tbuf[4096];
    CHECK(!gpt_write(&disks[0].io, &table, tbuf));
    drive[0].bad = 2048;
    ask();
    CHECK(report.nrows == REPORT_ROWS && row("Cannot be read") && first("Everything on it will be lost."));
    drive[0].bad = -1;

    SECTION("encrypted, a set, unreadable");
    build(0, NULL, "Photos");
    memcpy(drive[0].data + 18432 * 512 + 3, "-FVE-FS-", 8);
    ask();
    CHECK(report.flags & REPORT_UNREADABLE && report.nrows);
    CHECK(first("Everything in it will be lost.") && report.row[0].icon == REPORT_ICON_LOCK && row("Encrypted volume"));
    build(0, NULL, "Photos");
    memset(drive[0].data + 18432 * 512, 0, 512);
    memcpy(drive[0].data + 18432 * 512, "LUKS\xba\xbe", 6);
    ask();
    CHECK(report.flags == REPORT_UNREADABLE && report.row[0].icon == REPORT_ICON_LOCK);
    CHECK(first("Everything in it will be lost."));
    build(0, NULL, "Photos");
    memcpy(drive[0].data + (SECTORS - 1) * 512, "\xde\x11\xde\x11", 4);
    ask();
    CHECK(report.flags & REPORT_SET && first("The whole set will be lost."));
    memset(drive[0].data, 0, (size_t)SECTORS * 512);      /* a member without a table: one row for it */
    memcpy(drive[0].data + 4096, "\xfc\x4e\x2b\xa9", 4);
    ask();
    CHECK(report.flags & REPORT_SET && report.nrows == 1 && row("Part of a RAID set"));
    uint8_t *md = drive[0].data + 4096;                  /* a superblock that says how large the set is */
    p32(md + 4, 1); memset(md + 16, 7, 16); p32(md + 72, 5); p64(md + 80, 1000000); p32(md + 92, 3);
    memcpy(drive[1].data, drive[0].data, (size_t)SECTORS * 512);
    ask();
    CHECK(report.nrows == 2 && row("RAID set of 3 disks") && !strcmp(report.row[0].size, "976M"));
    CHECK(!strcmp(report.row[1].label, "With Other disk 0002") && report.row[1].icon == REPORT_ICON_VOLUME);
    CHECK(report.row[0].icon == REPORT_ICON_SYSTEM);
    drive[1].data[4096 + 16] = 9;                        /* another set */
    ask();
    CHECK(report.nrows == 1);
    build(0, NULL, "Photos");
    drive[0].bad = 18432;
    ask();
    CHECK(report.flags & REPORT_UNREADABLE && first("Everything on it will be lost.") && row("Cannot be read"));
    disk_report(disks, 2, 0, true, &work, &report);
    CHECK(report.flags & REPORT_UNREADABLE);

    SECTION("nothing there");
    memset(drive[0].data, 0, (size_t)SECTORS * 512);
    drive[0].bad = -1;
    ask();
    CHECK(!report.flags && first("") && second("") && report.nrows == 1 && row("Empty"));
    CHECK(report.row[0].icon == REPORT_ICON_VOLUME && !strcmp(report.row[0].size, "16M"));

    SECTION("used size");
    static struct disk_scan s;
    static uint8_t buf[GUARD_BUF];
    uint8_t *ext = drive[0].data + 2048 * 512 + 1024;
    p32(ext + 4, 1000); p32(ext + 12, 400); p32(ext + 24, 2); p16(ext + 56, 0xEF53);    /* 4 KiB blocks */
    uint64_t used = 0;
    CHECK(disk_used(&disks[0].io, &s, FS_EXT, 2048, 8192, buf, &used) && used == 600 * 4096);
    uint8_t *x = drive[0].data + 2048 * 512;
    memset(x, 0, 4096);
    x[108] = 9; p64(x + 72, 8000); x[112] = 25;                                         /* exFAT */
    CHECK(disk_used(&disks[0].io, &s, FS_EXFAT, 2048, 8192, buf, &used) && used == 2000 * 512);
    x[112] = 255;
    CHECK(!disk_used(&disks[0].io, &s, FS_EXFAT, 2048, 8192, buf, &used));
    CHECK(!disk_used(&disks[0].io, &s, FS_LUKS, 2048, 8192, buf, &used));

    fat16(2048, 16384, 100);
    CHECK(disk_used(&disks[0].io, &s, FS_FAT, 2048, 16384, buf, &used) && used == 100 * 2 * 512);
    fat16(2048, 16384, 0);
    CHECK(disk_used(&disks[0].io, &s, FS_FAT, 2048, 16384, buf, &used) && !used);
    fat16(2048, 16384, 0);
    p16(drive[0].data + 2048 * 512 + 22, 1);                                            /* a table too short */
    CHECK(!disk_used(&disks[0].io, &s, FS_FAT, 2048, 16384, buf, &used));

    SECTION("sizes");
    char out[16];
    CHECK(!strcmp(report_size(96u << 20, out), "96M") && !strcmp(report_size(3ull << 29, out), "1.5G"));
    CHECK(!strcmp(report_size(2ull << 40, out), "2T"));
    if (test_failures) show();
    free(drive[0].data); free(drive[1].data);
    return test_end("diskreport_test");
}
