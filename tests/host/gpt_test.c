/* Host test of lib/gpt.c: round trips, damaged and foreign drives, read errors, power cuts and random damage.
 * The drives are blocks of memory. With a file name as argument it also writes a 64 MiB image with a table of
 * two partitions, to be read by another program. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gpt.h"
#include "test.h"

struct drive {
    uint8_t *data;
    uint32_t ss;
    uint64_t sectors;
    long bad_read;                      /* sector that cannot be read, -1: none */
    bool all_bad;                       /* nothing can be read */
    long writes_left;                   /* writes until the power goes, -1: it stays */
    int writes, syncs;
};

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    struct drive *d = ctx;
    CHECK(lba < d->sectors && count <= d->sectors - lba);
    if (lba >= d->sectors || count > d->sectors - lba) return -22;
    if (d->all_bad || (d->bad_read >= 0 && (uint64_t)d->bad_read >= lba && (uint64_t)d->bad_read < lba + count)) return -5;
    memcpy(buf, d->data + lba * d->ss, (size_t)count * d->ss);
    return 0;
}

static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    struct drive *d = ctx;
    CHECK(lba < d->sectors && count <= d->sectors - lba);
    if (lba >= d->sectors || count > d->sectors - lba) return -22;
    if (d->writes_left == 0) return -5;
    if (d->writes_left > 0) d->writes_left--;
    d->writes++;
    memcpy(d->data + lba * d->ss, buf, (size_t)count * d->ss);
    return 0;
}

static int d_sync(void *ctx)
{
    struct drive *d = ctx;
    if (d->writes_left == 0) return -5;
    d->syncs++;
    return 0;
}

static struct drive drive;
static struct gpt_io io;
static uint8_t work[GPT_SECTOR_MAX];
static struct gpt_table table, got;
static const uint8_t guid_disk[16] = { 1, 2, 3 }, guid_a[16] = { 4, 5 }, guid_b[16] = { 6, 7 };

static void drive_new(uint32_t ss, uint64_t sectors)
{
    free(drive.data);
    drive = (struct drive){ .data = calloc(sectors, ss), .ss = ss, .sectors = sectors, .bad_read = -1, .writes_left = -1 };
    if (!drive.data) exit(2);
    io = (struct gpt_io){ .read = d_read, .write = d_write, .sync = d_sync, .ctx = &drive,
                          .sector_size = ss, .sectors = sectors };
}

static uint8_t *sector(uint64_t lba) { return drive.data + lba * drive.ss; }
static int reread(void) { return gpt_read(&io, &got, work); }

/* A drive with one SenFS partition over it */
static void formatted(uint32_t ss, uint64_t sectors, const char *name)
{
    uint64_t first = 0, last = 0;
    drive_new(ss, sectors);
    CHECK(gpt_new(&io, &table, guid_disk) == 0);
    CHECK(gpt_span(&io, &table, &first, &last) == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_a, first, last, name) == 0);
    CHECK(gpt_write(&io, &table, work) == 0);
}

static bool same_parts(const struct gpt_table *a, const struct gpt_table *b)
{
    if (a->nparts != b->nparts || memcmp(a->disk_guid, b->disk_guid, 16)) return false;
    for (unsigned i = 0; i < a->nparts; i++) {
        const struct gpt_part *p = &a->part[i], *q = &b->part[i];
        if (p->first != q->first || p->last != q->last || p->slot != q->slot || p->attrs != q->attrs ||
            memcmp(p->type, q->type, 16) || memcmp(p->guid, q->guid, 16) || memcmp(p->name, q->name, sizeof(p->name)))
            return false;
    }
    return true;
}

static uint32_t crc(const uint8_t *p, size_t n)
{
    uint32_t c = ~0u;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); }
    return ~c;
}
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
/* After a test changed a header: make its checksum right again */
static void reseal(uint64_t lba) { put32(sector(lba) + 16, 0); put32(sector(lba) + 16, crc(sector(lba), 92)); }

static void test_round_trip(uint32_t ss)
{
    SECTION(ss == 512 ? "round trip, 512-byte sectors" : "round trip, 4096-byte sectors");
    uint64_t sectors = (64u << 20) / ss;
    formatted(ss, sectors, "Data");
    CHECK(reread() == GPT_OK);
    CHECK(got.flags == 0);
    CHECK(same_parts(&table, &got));
    CHECK(got.part[0].first * ss == GPT_ALIGN_BYTES);
    CHECK((got.part[0].last + 1) * ss % GPT_ALIGN_BYTES == 0);
    CHECK(drive.syncs == 2);
    char name[64];
    gpt_name(&got.part[0], name, sizeof(name));
    CHECK(!strcmp(name, "Data"));
    /* protective MBR */
    const uint8_t *m = sector(0);
    CHECK(m[510] == 0x55 && m[511] == 0xAA && m[450] == 0xEE && m[454] == 1);
    CHECK(!memcmp(sector(1), "EFI PART", 8) && !memcmp(sector(sectors - 1), "EFI PART", 8));
}

static void test_names_and_slots(void)
{
    SECTION("names, slots, refused partitions");
    drive_new(512, 1u << 17);
    CHECK(gpt_new(&io, &table, guid_disk) == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_a, 2048, 4095, "D\xE1\xBB\xAF li\xE1\xBB\x87u \xF0\x9F\x92\xBE") == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 4096, 8191, "0123456789012345678901234567890123456789") == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 4000, 4200, "overlap") == GPT_E_INVAL);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 10, 20, "before the usable area") == GPT_E_INVAL);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 9000, 1u << 17, "past the end") == GPT_E_INVAL);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 9000, 8999, "backwards") == GPT_E_INVAL);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 9000, 9999, "bad \xC0 bytes") == GPT_E_INVAL);
    CHECK(table.nparts == 2);
    CHECK(gpt_write(&io, &table, work) == 0);
    CHECK(reread() == GPT_OK && same_parts(&table, &got));
    char name[64], cut[6];
    gpt_name(&got.part[0], name, sizeof(name));
    CHECK(!strcmp(name, "D\xE1\xBB\xAF li\xE1\xBB\x87u \xF0\x9F\x92\xBE"));
    gpt_name(&got.part[0], cut, sizeof(cut));
    CHECK(!strcmp(cut, "D\xE1\xBB\xAF "));              /* never half a character */
    gpt_name(&got.part[1], name, sizeof(name));
    CHECK(strlen(name) == GPT_NAME_CHARS);

    table.part[1].slot = 5;                              /* a gap keeps its partition number */
    CHECK(gpt_write(&io, &table, work) == 0);
    CHECK(reread() == GPT_OK && got.part[1].slot == 5);
    CHECK(gpt_add(&got, gpt_type_senfs, guid_a, 9000, 9999, "lowest free") == 0 && got.part[1].slot == 1);

    drive_new(512, 1u << 17);
    CHECK(gpt_new(&io, &table, guid_disk) == 0);
    for (int i = 0; i < GPT_MAX_PARTS; i++)
        CHECK(gpt_add(&table, gpt_type_senfs, guid_a, 2048 + i * 8, 2048 + i * 8 + 7, "p") == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_a, 9000, 9999, "one too many") == GPT_E_NOSPC);
    CHECK(gpt_write(&io, &table, work) == 0 && reread() == GPT_OK && got.nparts == GPT_MAX_PARTS);
}

static void test_refused_writes(void)
{
    SECTION("gpt_write refuses a wrong table and writes nothing");
    formatted(512, 1u << 17, "x");
    struct gpt_table bad[6];
    for (int i = 0; i < 6; i++) bad[i] = table;
    bad[0].part[0].last = 1u << 17;
    bad[1].first_usable = 2;
    bad[2].last_usable = (1u << 17) - 1;
    bad[3].part[0].slot = GPT_ENTRIES;
    bad[4].nparts = 2;                                   /* the second is all zero */
    bad[5].nparts = 2; bad[5].part[1] = bad[5].part[0];   /* twice the same */
    drive.writes = 0;
    for (int i = 0; i < 6; i++) CHECK(gpt_write(&io, &bad[i], work) == GPT_E_INVAL);
    CHECK(drive.writes == 0);
    drive_new(512, 40);
    CHECK(gpt_new(&io, &table, guid_disk) == GPT_E_NOSPC);
    drive_new(512, 100);                                 /* a table fits, an aligned partition does not */
    uint64_t first, last;
    CHECK(gpt_new(&io, &table, guid_disk) == 0 && gpt_span(&io, &table, &first, &last) == GPT_E_NOSPC);
}

static void test_damage(void)
{
    SECTION("one copy damaged");
    uint64_t n = 1u << 17;
    formatted(512, n, "x");
    sector(1)[40] ^= 1;
    CHECK(reread() == GPT_OK && got.flags == GPT_F_PRIMARY_BAD && same_parts(&table, &got));
    formatted(512, n, "x");
    sector(2)[56] ^= 1;                                  /* primary entries */
    CHECK(reread() == GPT_OK && got.flags == GPT_F_PRIMARY_BAD && same_parts(&table, &got));
    formatted(512, n, "x");
    memset(sector(1), 0, 512);                           /* wiped primary header, MBR still announces GPT */
    CHECK(reread() == GPT_OK && got.flags == GPT_F_PRIMARY_BAD);
    formatted(512, n, "x");
    sector(n - 1)[40] ^= 1;
    CHECK(reread() == GPT_OK && got.flags == GPT_F_BACKUP_BAD);
    formatted(512, n, "x");
    sector(n - 33)[56] ^= 1;                             /* backup entries */
    CHECK(reread() == GPT_OK && got.flags == GPT_F_BACKUP_BAD);
    formatted(512, n, "x");
    memset(sector(0), 0, 512);
    CHECK(reread() == GPT_OK && got.flags == GPT_F_NO_PMBR);

    SECTION("copies that differ");
    formatted(512, n, "x");
    uint8_t old[512];
    memcpy(old, sector(1), 512);
    uint8_t entries[512];
    memcpy(entries, sector(2), 512);
    table.part[0].last -= 2048;
    CHECK(gpt_write(&io, &table, work) == 0);
    memcpy(sector(1), old, 512);
    memcpy(sector(2), entries, 512);
    CHECK(reread() == GPT_OK && got.flags == GPT_F_MISMATCH && got.part[0].last == table.part[0].last + 2048);

    SECTION("a grown drive: the backup is not at the end");
    formatted(512, n, "x");
    drive.data = realloc(drive.data, (size_t)(2 * n) * 512);
    memset(drive.data + n * 512, 0, (size_t)n * 512);
    drive.sectors = io.sectors = 2 * n;
    CHECK(reread() == GPT_OK && got.flags == 0);
    sector(1)[40] ^= 1;                                  /* the backup is looked for at the end only */
    CHECK(reread() == GPT_DAMAGED);

    SECTION("both copies damaged");
    formatted(512, n, "x");
    sector(1)[40] ^= 1;
    sector(n - 1)[40] ^= 1;
    CHECK(reread() == GPT_DAMAGED && got.nparts == 0);
    formatted(512, n, "x");
    memset(sector(1), 0, 512);
    memset(sector(n - 1), 0, 512);
    CHECK(reread() == GPT_DAMAGED);                      /* only the protective MBR is left */
    formatted(512, n, "x");
    memset(sector(0), 0, 512);
    memset(sector(1), 0, 512);
    CHECK(reread() == GPT_DAMAGED);                      /* only the backup, unannounced: not believed, not "none" */

    SECTION("entries that break the rules, checksums right");
    formatted(512, n, "x");
    for (int copy = 0; copy < 2; copy++) {
        uint64_t array = copy ? n - 33 : 2, header = copy ? n - 1 : 1;
        memcpy(sector(array) + 128, sector(array), 128);  /* a second partition on top of the first */
        put32(sector(header) + 88, crc(sector(array), 128 * 128));
        reseal(header);
    }
    CHECK(reread() == GPT_DAMAGED);

    SECTION("headers that lie");
    static const struct { int off; uint64_t value; } lies[] = {
        { 24, 7 }, { 40, 1u << 20 }, { 48, 1u << 20 }, { 72, 1u << 20 }, { 72, 0 }, { 72, 100 }, { 80, 0xFFFFFF }, { 84, 100 },
    };
    for (unsigned i = 0; i < sizeof(lies) / sizeof(lies[0]); i++) {
        formatted(512, n, "x");
        for (int copy = 0; copy < 2; copy++) {
            uint64_t header = copy ? n - 1 : 1;
            put32(sector(header) + lies[i].off, (uint32_t)lies[i].value);
            if (lies[i].off != 80 && lies[i].off != 84) put32(sector(header) + lies[i].off + 4, 0);
            reseal(header);
        }
        int r = reread();
        CHECK(r == GPT_DAMAGED || r == GPT_UNSUPPORTED);
    }

    SECTION("newer revision, larger entries, more partitions than fit");
    formatted(512, n, "x");
    put32(sector(1) + 8, 0x00020000);
    reseal(1);
    CHECK(reread() == GPT_UNSUPPORTED);                  /* the older backup is not used instead */
    formatted(512, n, "x");
    for (int i = 1; i <= GPT_MAX_PARTS; i++) {           /* 33 small partitions */
        uint8_t *e = sector(2) + i * 128;
        memcpy(e, sector(2), 128);
        put32(e + 32, 64 + 8 * i); put32(e + 40, 64 + 8 * i + 7);
    }
    put32(sector(1) + 88, crc(sector(2), 128 * 128));
    reseal(1);
    CHECK(reread() == GPT_UNSUPPORTED);
    formatted(512, n, "x");
    for (int copy = 0; copy < 2; copy++) {               /* the same table with 64 entries of 256 bytes */
        uint64_t array = copy ? n - 33 : 2, header = copy ? n - 1 : 1;
        put32(sector(header) + 80, 64);
        put32(sector(header) + 84, 256);
        put32(sector(header) + 88, crc(sector(array), 64 * 256));
        reseal(header);
    }
    CHECK(reread() == GPT_OK && got.flags == 0 && same_parts(&table, &got));
}

static void test_foreign(void)
{
    SECTION("drives without GPT");
    drive_new(512, 1u << 16);
    CHECK(reread() == GPT_NONE);
    memset(sector(2), 0x5a, 512);
    CHECK(reread() == GPT_NONE);                         /* "none" says nothing about data */
    sector(0)[510] = 0x55; sector(0)[511] = 0xAA;
    CHECK(reread() == GPT_MBR);                          /* a boot sector with an empty table */
    sector(0)[446 + 4] = 0x07;
    CHECK(reread() == GPT_MBR);

    SECTION("GPT left under a later MBR table, and hybrid MBR");
    formatted(512, 1u << 17, "x");
    sector(0)[446 + 4] = 0x83;
    CHECK(reread() == GPT_MBR && got.nparts == 0);
    formatted(512, 1u << 17, "x");
    sector(0)[446 + 16 + 4] = 0x07;
    CHECK(reread() == GPT_OK && got.flags == GPT_F_HYBRID);

    SECTION("tiny drives");
    for (uint64_t s = 1; s < 8; s++) {
        drive_new(512, s);
        CHECK(reread() == GPT_NONE);
    }
}

static void test_read_errors(void)
{
    SECTION("read errors are never 'none'");
    uint64_t n = 1u << 17;
    drive_new(512, n);
    drive.all_bad = true;
    CHECK(reread() == -5);
    static const long where[] = { 0, 1, -2 };            /* -2: the last sector */
    for (int i = 0; i < 3; i++) {
        drive_new(512, n);
        drive.bad_read = where[i] == -2 ? (long)n - 1 : where[i];
        CHECK(reread() == -5);
    }
    formatted(512, n, "x");
    drive.bad_read = 1;
    CHECK(reread() == GPT_OK && got.flags == GPT_F_PRIMARY_BAD);
    drive.bad_read = 5;                                  /* inside the primary entries */
    CHECK(reread() == GPT_OK && got.flags == GPT_F_PRIMARY_BAD);
    drive.bad_read = (long)n - 1;
    CHECK(reread() == GPT_OK && got.flags == GPT_F_BACKUP_BAD);
    drive.bad_read = 0;
    CHECK(reread() == GPT_OK && got.flags == GPT_F_NO_PMBR);
}

static void test_power_cut(void)
{
    SECTION("power cut after every write");
    uint64_t n = 1u << 17;
    struct gpt_table before, after;
    for (int had_table = 0; had_table < 2; had_table++) {
        for (long cut = 0;; cut++) {
            if (had_table) formatted(512, n, "old"); else drive_new(512, n);
            before = table;
            CHECK(gpt_new(&io, &after, guid_disk) == 0);
            CHECK(gpt_add(&after, gpt_type_senfs, guid_b, 4096, 8191, "new") == 0);
            drive.writes_left = cut;
            int w = gpt_write(&io, &after, work);
            drive.writes_left = -1;
            int r = reread();
            if (had_table) CHECK(r == GPT_OK && (same_parts(&got, &before) || same_parts(&got, &after)));
            else CHECK((r == GPT_OK && same_parts(&got, &after)) || r == GPT_DAMAGED || r == GPT_NONE);
            if (!w) { CHECK(r == GPT_OK && got.flags == 0 && same_parts(&got, &after)); break; }
            CHECK(cut < 100);
            if (cut >= 100) break;
        }
    }
}

static void test_clear(void)
{
    SECTION("gpt_clear");
    uint64_t n = (8u << 20) / 512;
    drive_new(512, n);
    memset(drive.data, 0xff, (size_t)n * 512);
    static uint8_t buf[64 * 512];
    CHECK(gpt_clear(&io, buf, 64) == 0 && drive.syncs == 1);
    uint64_t edge = GPT_ALIGN_BYTES / 512;
    for (uint64_t s = 0; s < n; s++) {
        uint8_t want = s < edge || s >= n - edge ? 0 : 0xff;
        if (sector(s)[0] != want || sector(s)[511] != want) { CHECK(!"wrong sector cleared"); break; }
    }
    for (uint64_t small = 1; small < 5000; small += 977) {   /* smaller than the two edges together */
        drive_new(512, small);
        memset(drive.data, 0xff, (size_t)small * 512);
        CHECK(gpt_clear(&io, buf, 64) == 0);
        CHECK(sector(0)[0] == 0 && sector(small - 1)[511] == 0);
    }
    formatted(512, n, "x");
    CHECK(gpt_clear(&io, buf, 64) == 0 && reread() == GPT_NONE);
}

static void test_random_damage(void)
{
    SECTION("random damage");
    uint64_t n = 1u << 16;
    formatted(512, n, "x");
    uint8_t *clean = malloc((size_t)n * 512);
    memcpy(clean, drive.data, (size_t)n * 512);
    srand(1);
    for (int round = 0; round < 3000; round++) {
        uint64_t touched[8];
        int hits = 1 + rand() % 8;
        for (int i = 0; i < hits; i++) {
            static const int where[] = { 0, 1, 2, -1, -33 };
            int w = where[rand() % 5];
            touched[i] = w < 0 ? n + w : (uint64_t)w;
            int off = rand() % 4 ? rand() % 128 : rand() % 512;
            sector(touched[i])[off] = (uint8_t)rand();
            if ((touched[i] == 1 || touched[i] == n - 1) && rand() % 2) reseal(touched[i]);
        }
        if (reread() == GPT_OK) {
            CHECK(got.nparts <= GPT_MAX_PARTS);
            for (unsigned i = 0; i < got.nparts; i++)
                CHECK(got.part[i].first <= got.part[i].last && got.part[i].last < n);
        }
        for (int i = 0; i < hits; i++) memcpy(sector(touched[i]), clean + touched[i] * 512, 512);
    }
    free(clean);
}

static void write_image(const char *path)
{
    uint64_t n = (64u << 20) / 512;
    drive_new(512, n);
    CHECK(gpt_new(&io, &table, guid_disk) == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_a, 2048, 34815, "Photos") == 0);
    CHECK(gpt_add(&table, gpt_type_senfs, guid_b, 34816, 67583, "Backup") == 0);
    CHECK(gpt_write(&io, &table, work) == 0);
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(drive.data, 512, n, f) == n);
    if (f) fclose(f);
}

int main(int argc, char **argv)
{
    test_round_trip(512);
    test_round_trip(4096);
    test_names_and_slots();
    test_refused_writes();
    test_damage();
    test_foreign();
    test_read_errors();
    test_power_cut();
    test_clear();
    test_random_damage();
    if (argc > 1) write_image(argv[1]);
    free(drive.data);
    return test_end("gpt");
}
