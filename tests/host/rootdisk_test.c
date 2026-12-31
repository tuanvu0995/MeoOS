/* Host test of lib/rootdisk.c: what kind of disk, and which of several is the root. The disks are blocks of memory. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "rootdisk.h"
#include "ab.h"
#include "test.h"

#define SIZE (8u << 20)
static uint8_t disk[SIZE], work[ROOTDISK_BUF];
static long bad_sector = -1;
static int writes;

static int d_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    CHECK(sector + count <= dev->sectors && count && count <= dev->max_count);
    if (bad_sector >= 0 && (uint64_t)bad_sector >= sector && (uint64_t)bad_sector < sector + count) return BLK_EIO;
    memcpy(buf, disk + sector * dev->sector_size, (size_t)count * dev->sector_size);
    return 0;
}
static int d_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    (void)dev; (void)sector; (void)buf; (void)count;
    writes++;
    return BLK_EIO;
}
static const struct blockdev dev = { .read = d_read, .write = d_write, .sector_size = 512, .max_count = 256, .sectors = SIZE / 512 };

static int kind_with(size_t at, const char *bytes)
{
    memset(disk, 0, SIZE);
    bad_sector = -1;
    if (bytes) memcpy(disk + at, bytes, strlen(bytes));
    return rootdisk_kind(&dev, work);
}

static void test_kinds(void)
{
    SECTION("kinds of disk");
    CHECK(kind_with(0, NULL) == ROOTDISK_BLANK);
    CHECK(kind_with(0, "C3OSDSK2") == ROOTDISK_AB);
    CHECK(kind_with(0, "C3OSDISK") == ROOTDISK_AB);
    CHECK(kind_with(4096, "SenFS sb") == ROOTDISK_VOLUME);
    CHECK(kind_with(4 * 4096, "SenFS sb") == ROOTDISK_VOLUME);       /* only the last slot of the start left */
    CHECK(kind_with(SIZE / 2 + 3 * 4096, "SenFS sb") == ROOTDISK_VOLUME);    /* only one at the middle */
    CHECK(kind_with(8, "littlefs") == ROOTDISK_VOLUME);
    CHECK(kind_with(4096 + 8, "littlefs") == ROOTDISK_VOLUME);
    CHECK(kind_with(510, "\x55\xaa") == ROOTDISK_OTHER);
    CHECK(kind_with(512, "EFI PART") == ROOTDISK_OTHER);
    CHECK(kind_with(4096, "EFI PART") == ROOTDISK_OTHER);
    CHECK(kind_with(1024, "x") == ROOTDISK_OTHER);
    CHECK(kind_with(SIZE - 1, "x") == ROOTDISK_OTHER);
    CHECK(kind_with(3u << 20, "x") == ROOTDISK_BLANK);                /* only the ends are looked at */
    memset(disk, 0, SIZE);                                            /* a GPT disk with an old SenFS further in */
    memcpy(disk + 512, "EFI PART", 8);
    memcpy(disk + SIZE / 2, "SenFS sb", 8);
    CHECK(rootdisk_kind(&dev, work) == ROOTDISK_OTHER);
    static const long bad[] = { 0, 100, SIZE / 1024, SIZE / 512 - 1 };
    for (int i = 0; i < 4; i++) {
        memset(disk, 0, SIZE);
        bad_sector = bad[i];
        CHECK(rootdisk_kind(&dev, work) == ROOTDISK_UNREADABLE);
    }
    bad_sector = -1;
    CHECK(writes == 0);
}

static int pick(bool loader, int n, const uint8_t *k) { return rootdisk_pick(k, n, loader); }
#define PICK(loader, ...) pick(loader, sizeof((uint8_t[]){ __VA_ARGS__ }), (uint8_t[]){ __VA_ARGS__ })

static void test_pick(void)
{
    SECTION("which disk is the root");
    enum { AB = ROOTDISK_AB, VOL = ROOTDISK_VOLUME, BLANK = ROOTDISK_BLANK, OTHER = ROOTDISK_OTHER, BAD = ROOTDISK_UNREADABLE };
    CHECK(PICK(false, OTHER) == 0 && PICK(false, BAD) == 0 && PICK(false, BLANK) == 0);   /* one disk: as ever */
    CHECK(PICK(false, AB, BLANK) == 0 && PICK(false, BLANK, AB) == 1);                    /* either order */
    CHECK(PICK(false, VOL, BLANK) == 0 && PICK(false, BLANK, VOL) == 1);
    CHECK(PICK(false, OTHER, VOL, BLANK) == 1);
    CHECK(PICK(false, VOL, VOL) == -1 && PICK(false, AB, AB) == -1 && PICK(false, AB, VOL) == -1);
    CHECK(PICK(true, AB, VOL) == 0 && PICK(true, VOL, AB) == 1);                          /* the loader started it */
    CHECK(PICK(true, AB, AB) == -1 && PICK(true, VOL, BLANK) == -1);
    CHECK(PICK(false, BLANK, OTHER) == -1 && PICK(false, BLANK, BLANK) == -1 && PICK(false, OTHER, OTHER) == -1);
    CHECK(PICK(false, BAD, VOL) == -1 && PICK(false, AB, BAD) == -1 && PICK(false, BAD, BLANK) == -1);
    CHECK(PICK(true, AB, BAD) == 0 && PICK(true, BAD, VOL) == -1);
}

int main(void)
{
    test_kinds();
    test_pick();
    return test_end("rootdisk");
}
