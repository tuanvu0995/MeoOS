/* lib/diskseen.c: a disk that is swapped, removed or changed between the question and the writes of a job. */
#include <stdlib.h>
#include <string.h>
#include "diskseen.h"
#include "test.h"

#define SECTORS 32768u

static uint8_t *disk;
static struct disk_identity hardware;       /* what the drive in the machine says it is */
static bool gone;

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    if (gone || lba >= SECTORS || count > SECTORS - lba) return -5;
    memcpy(buf, disk + lba * 512, (size_t)count * 512);
    return 0;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    memcpy(disk + lba * 512, buf, (size_t)count * 512);
    return 0;
}
static int d_sync(void *ctx) { return 0; }
static int identify(void *ctx, struct disk_identity *out)
{
    if (gone) return -19;
    *out = hardware;
    return 0;
}

static struct gpt_io io = { d_read, d_write, d_sync, NULL, 512, SECTORS };
static const struct disk_probe probe = { identify, NULL };
static struct disk_seen seen;
static struct disk_seen_work work;
static struct gpt_table table;
static const uint8_t type[16] = { 1 }, guid[16] = { 2 };

static void make_disk(void)
{
    static uint8_t buf[4096];
    memset(disk, 0, (size_t)SECTORS * 512);
    CHECK(!gpt_new(&io, &table, guid));
    CHECK(!gpt_add(&table, type, guid, 4096, 8191, "a"));
    CHECK(!gpt_write(&io, &table, buf));
    hardware = (struct disk_identity){ .model = "Model", .serial = "SERIAL1234", .nsid = 1, .sector_size = 512,
                                       .sectors = SECTORS };
    gone = false;
}

/* The disk is chosen and asked about */
static void take(void)
{
    make_disk();
    CHECK(disk_seen_take(&seen, &hardware, &probe, &io, &work));
}

static bool writes(void) { return disk_seen_write(&seen, &probe, &io, &work); }

int main(void)
{
    disk = malloc((size_t)SECTORS * 512);
    if (!disk) return 2;

    SECTION("the same disk");
    take();
    CHECK(writes() && writes());

    SECTION("swapped between the choice and the question");
    make_disk();
    struct disk_identity listed = hardware;
    hardware.serial[0] = 'X';
    CHECK(!disk_seen_take(&seen, &listed, &probe, &io, &work) && !writes());

    SECTION("swapped or removed between the question and the first write");
    take(); hardware.serial[9] = '5';
    CHECK(!writes());
    hardware.serial[9] = '4';
    CHECK(!writes());                                   /* refused once, refused for good */
    take(); hardware.sectors++;
    CHECK(!writes());
    take(); hardware.nguid[3] = 1;
    CHECK(!writes());
    take(); gone = true;
    CHECK(!writes());

    SECTION("removed or swapped between two writes");
    take();
    CHECK(writes());
    gone = true;
    CHECK(!writes());
    take();
    CHECK(writes());
    hardware.model[0] = 'm';
    CHECK(!writes());

    SECTION("changed between the question and the first write");
    static const uint64_t at[] = { 0, 1, 2, 1000, 4096, 4096 + 100, SECTORS - 100, SECTORS - 1 };
    for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        take();
        disk[at[i] * 512 + 20] ^= 1;
        CHECK(!writes());
    }
    take();                                             /* a new table, the same identity */
    static uint8_t buf[4096];
    CHECK(!gpt_add(&table, type, guid, 8192, 9000, "b") && !gpt_write(&io, &table, buf));
    CHECK(!writes());

    SECTION("the partition table is checked again in each later phase");
    take();
    CHECK(writes());
    CHECK(!gpt_new(&io, &table, guid) && !gpt_add(&table, type, guid, 2048, 20000, "new") &&
          !gpt_write(&io, &table, buf));                /* what the job writes */
    CHECK(disk_seen_table_written(&seen, &io, &work));
    disk[2048 * 512] = 1;                               /* what it writes into its partitions changes nothing */
    CHECK(disk_seen_phase(&seen, &probe, &io, &work) && writes());
    CHECK(!gpt_add(&table, type, guid, 24000, 25000, "other") && !gpt_write(&io, &table, buf));
    CHECK(!disk_seen_phase(&seen, &probe, &io, &work) && !writes());

    free(disk);
    return test_end("diskseen_test");
}
