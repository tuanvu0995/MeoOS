/* Host test of lib/espfs.c: the volume is read back with the FAT walk of lib/diskscan.c and by hand. With a file
 * name as argument the volume is also written there, for fsck.fat or a firmware. */
#include <stdlib.h>
#include <string.h>
#include "espfs.h"
#include "diskscan.h"
#include "test.h"

#define SECTORS 135000u             /* a 64 MB partition at sector 2048 */
#define FIRST   2048u
#define PART    131072u

static uint8_t *disk;
static long writes_left = -1;

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    if (lba >= SECTORS || count > SECTORS - lba) return -5;
    memcpy(buf, disk + lba * 512, (size_t)count * 512);
    return 0;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    CHECK(lba >= FIRST && lba + count <= FIRST + PART);          /* nothing outside the partition */
    if (lba < FIRST || lba + count > FIRST + PART || !writes_left) return -5;
    if (writes_left > 0) writes_left--;
    memcpy(disk + lba * 512, buf, (size_t)count * 512);
    return 0;
}
static struct gpt_io io = { d_read, d_write, NULL, NULL, 512, SECTORS };

static int pattern(void *ctx, uint32_t at, void *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) ((uint8_t *)buf)[i] = (uint8_t)((at + i) * 7 + (at + i) / 511);
    return 0;
}

static char listed[512];
static void note(void *ctx, const char *path, bool dir)
{
    snprintf(listed + strlen(listed), sizeof(listed) - strlen(listed), "%s%s;", path, dir ? "/" : "");
}

int main(int argc, char **argv)
{
    static uint8_t work[2 * ESPFS_BUF];
    disk = malloc((size_t)SECTORS * 512);
    if (!disk) return 2;
    memset(disk, 0xA5, (size_t)SECTORS * 512);              /* what an earlier volume left */
    const struct espfs_file files[] = {
        { "EFI/BOOT/BOOTX64.EFI", 10000001, pattern, NULL },
        { "SENOS/KERNEL.LOG", 4096 * 1024, NULL, NULL },
        { "SENOS/BOOT.LOG", 0, NULL, NULL },
    };
    SECTION("write and read back");
    CHECK(!espfs_write(&io, FIRST, PART, files, 3, 0x12345678, work));
    static struct disk_scan s;
    struct scan_part part = { .first = FIRST, .sectors = PART, .kind = KIND_ESP, .fs = FS_FAT };
    struct scan_esp esp;
    CHECK(disk_list_part(&io, &s, &part, work, note, NULL, &esp));
    CHECK(esp.fallback && !esp.bootmgfw && !esp.bcd && !esp.microsoft);
    CHECK(!strcmp(listed, "EFI/;EFI/BOOT/BOOTX64.EFI;SENOS/;"));
    /* the file's bytes: find its first cluster in EFI/BOOT and compare the run */
    const uint8_t *b = disk + FIRST * 512;
    uint32_t fat = b[36] | b[37] << 8, data = 32 + 2 * fat, found = 0;
    CHECK(b[13] == 1 && b[510] == 0x55);
    for (uint32_t c = 2; c < 8 && !found; c++) {
        const uint8_t *d = b + (size_t)(data + c - 2) * 512;
        for (int e = 0; e < 16; e++)
            if (!memcmp(d + 32 * e, "BOOTX64 EFI", 11)) found = d[32 * e + 26] | d[32 * e + 27] << 8 | (uint32_t)d[32 * e + 20] << 16;
    }
    CHECK(found);
    static uint8_t want[512];
    for (uint32_t at = 0; at < 10000001; at += 512) {
        uint32_t len = 10000001 - at < 512 ? 10000001 - at : 512;
        memset(want, 0, sizeof(want));
        pattern(NULL, at, want, len);
        CHECK(!memcmp(b + (size_t)(data + found - 2 + at / 512) * 512, want, 512));
    }
    CHECK(!memcmp(b + 32 * 512, b + (32 + fat) * 512, (size_t)fat * 512));
    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");
        CHECK(f && fwrite(b, 512, PART, f) == PART);
        if (f) fclose(f);
    }

    SECTION("the check sees every sector that was written");
    CHECK(!espfs_check(&io, FIRST, PART, files, 3, 0x12345678, work));
    /* the boot sector and its copy, a reserved sector, both tables, a folder, a file */
    const uint32_t changed[] = { 0, 1, 6, 9, 32, 32 + fat + 1, data, data + found - 2 };
    for (unsigned i = 0; i < sizeof(changed) / sizeof(changed[0]); i++) {
        uint8_t *at = disk + (size_t)(FIRST + changed[i]) * 512 + 100;
        *at ^= 1;
        CHECK(espfs_check(&io, FIRST, PART, files, 3, 0x12345678, work) == -5);
        *at ^= 1;
    }

    SECTION("refusals and errors");
    CHECK(espfs_write(&io, FIRST, 1000, files, 3, 1, work) == -22);
    CHECK(espfs_write(&io, FIRST, PART, files, 0, 1, work) == -22);
    const struct espfs_file bad[] = { { "EFI/too-long-name.efi", 1, NULL, NULL } };
    CHECK(espfs_write(&io, FIRST, PART, bad, 1, 1, work) == -22);
    const struct espfs_file big[] = { { "BIG", 80u << 20, NULL, NULL } };
    CHECK(espfs_write(&io, FIRST, PART, big, 1, 1, work) == -28);
    for (long n = 0; n < 60; n += 7) {                      /* a drive that stops: an error, and no volume */
        writes_left = n;
        CHECK(espfs_write(&io, FIRST, PART, files, 3, 1, work) == -5);
        CHECK(disk[FIRST * 512 + 510] != 0x55 || n == 0);
        writes_left = -1;
    }
    free(disk);
    return test_end("espfs_test");
}
