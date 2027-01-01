/* lib/fatread.c against volumes built here: names, folders, files in scattered clusters, and broken volumes */
#include <stdlib.h>
#include <string.h>
#include "fatread.h"
#include "test.h"

#define SS      512u
#define SPC     2u
#define CSIZE   (SS * SPC)
#define RESERVED 32u
#define FATSIZE  8u
#define DATA    (RESERVED + 2 * FATSIZE)
#define SECTORS (DATA + 400 * SPC)

static uint8_t disk[SECTORS * SS];
static uint32_t calls, fail_at;

static int rd(void *ctx, uint64_t at, void *buf, uint32_t n)
{
    (void)ctx;
    calls++;
    if (at + n > SECTORS || (fail_at && calls >= fail_at)) return FATREAD_EIO;
    memcpy(buf, disk + at * SS, n * SS);
    return 0;
}

static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }
static uint8_t *cluster(uint32_t c) { return disk + (DATA + (c - 2) * SPC) * SS; }
static void link_to(uint32_t c, uint32_t next) { w32(disk + RESERVED * SS + c * 4, next); }
#define END 0x0FFFFFFFu

/* Appends an entry at slot *at of the folder in cluster c: long-name pieces when `longname` is given */
static void entry(uint32_t c, unsigned *at, const char *shortname, const uint16_t *longname, unsigned units,
                  uint8_t attr, uint32_t first, uint32_t size)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11; i++) sum = (uint8_t)((sum >> 1 | sum << 7) + (uint8_t)shortname[i]);
    unsigned parts = longname ? (units + 12) / 13 : 0;
    static const uint8_t pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    for (unsigned p = parts; p; p--) {
        uint8_t *e = cluster(c) + 32 * (*at)++;
        e[0] = (uint8_t)(p | (p == parts ? 0x40 : 0));
        e[11] = 0x0F;
        e[13] = sum;
        for (unsigned i = 0; i < 13; i++) {
            unsigned n = (p - 1) * 13 + i;
            w16(e + pos[i], n < units ? longname[n] : n == units ? 0 : 0xFFFF);
        }
    }
    uint8_t *e = cluster(c) + 32 * (*at)++;
    memcpy(e, shortname, 11);
    e[11] = attr;
    w16(e + 20, first >> 16);
    w16(e + 26, first);
    w16(e + 22, 13 << 11 | 30 << 5);            /* 13:30:00 */
    w16(e + 24, 46 << 9 | 12 << 5 | 31);        /* 2026-12-31 */
    w32(e + 28, size);
}

static unsigned ascii(const char *s, uint16_t *out)
{
    unsigned n = 0;
    while (s[n]) { out[n] = (uint8_t)s[n]; n++; }
    return n;
}

static uint8_t body[5000];

static void build(void)
{
    memset(disk, 0, sizeof(disk));
    disk[0] = 0xEB;
    w16(disk + 11, SS);
    disk[13] = SPC;
    w16(disk + 14, RESERVED);
    disk[16] = 2;
    w32(disk + 32, SECTORS);
    w32(disk + 36, FATSIZE);
    w32(disk + 44, 2);
    disk[66] = 0x29;
    memcpy(disk + 71, "NO NAME    ", 11);
    w16(disk + 510, 0xAA55);
    link_to(2, END);                            /* the root folder */
    link_to(3, END);                            /* folder "drivers" */
    uint16_t u[300];
    unsigned at = 0, sub = 0;
    entry(2, &at, "MY STICK   ", NULL, 0, 0x08, 0, 0);
    entry(2, &at, "DRIVERS    ", u, ascii("drivers", u), 0x10, 3, 0);
    /* a file in the clusters 4, 5, 9, 7: two in a row, then scattered */
    link_to(4, 5); link_to(5, 9); link_to(9, 7); link_to(7, 8); link_to(8, END);
    entry(3, &sub, "RTL816~1KMO", u, ascii("rtl8168-network-driver.kmod", u), 0x20, 4, sizeof(body));
    static const uint32_t order[] = { 4, 5, 9, 7, 8 };
    for (unsigned i = 0; i < sizeof(body); i++) body[i] = (uint8_t)(i * 7 + i / 251);
    for (unsigned i = 0; i < 5; i++) {
        unsigned from = i * CSIZE, n = sizeof(body) - from < CSIZE ? (unsigned)sizeof(body) - from : CSIZE;
        memcpy(cluster(order[i]), body + from, n);
    }
    /* "Trình điều.txt", and an emoji as a surrogate pair */
    static const uint16_t vi[] = { 'T', 'r', 0x00EC, 'n', 'h', ' ', 0x0111, 'i', 0x1EC1, 'u', '.', 't', 'x', 't' };
    entry(2, &at, "TRNHIU~1TXT", vi, 14, 0x20, 0, 0);
    static const uint16_t pair[] = { 0xD83D, 0xDC31 };
    entry(2, &at, "CAT~1      ", pair, 2, 0x20, 0, 0);
    uint16_t slash[] = { 'a', '/', 'b' };
    entry(2, &at, "AB~1       ", slash, 3, 0x20, 0, 0);
    entry(2, &at, "README  TXT", NULL, 0, 0x20, 0, 0);
    cluster(2)[32 * (at - 1) + 12] = 0x08;      /* the base in lower case */
    entry(2, &at, "GONE    TXT", NULL, 0, 0x20, 0, 0);
    cluster(2)[32 * (at - 1)] = 0xE5;
}

static struct fatread vol;
static uint8_t buf[FATREAD_BUFFER];

static int open_vol(void)
{
    struct fatread_io io = { .read = rd, .sector_size = SS, .sectors = SECTORS, .max_count = 64 };
    calls = 0;
    return fatread_open(&vol, &io, buf);
}

static void names(void)
{
    build();
    CHECK(open_vol() == 0);
    CHECK(!strcmp(vol.label, "MY STICK"));
    CHECK(vol.free == ~0u);
    w16(disk + 48, 1);
    w32(disk + SS, 0x41615252);
    w32(disk + SS + 484, 0x61417272);
    w32(disk + SS + 488, 77);
    CHECK(open_vol() == 0 && vol.free == 77);
    struct fatread_node root, n;
    fatread_root(&vol, &root);
    struct fatread_dir d;
    fatread_rewind(&d, &root);
    char name[FATREAD_NAME_CAP], all[512] = "";
    int r;
    while ((r = fatread_next(&vol, &d, name, &n)) == 1) {
        strcat(all, name);
        strcat(all, "|");
        CHECK(n.id > 1);
    }
    CHECK(r == 0);
    CHECK(!strcmp(all, "drivers|Tr\xC3\xACnh \xC4\x91i\xE1\xBB\x81u.txt|\xF0\x9F\x90\xB1|readme.TXT|"));
    CHECK(fatread_lookup(&vol, "/", &n) == 0 && n.dir);
    CHECK(fatread_lookup(&vol, "/DRIVERS/RTL8168-network-driver.KMOD", &n) == 0 && n.size == sizeof(body));
    CHECK(n.mtime == 1798723800);               /* 2026-12-31 13:30:00 */
    CHECK(fatread_lookup(&vol, "/drivers/none", &n) == FATREAD_ENOENT);
    CHECK(fatread_lookup(&vol, "/readme.txt/x", &n) == FATREAD_ENOTDIR);
    CHECK(fatread_lookup(&vol, "/gone.txt", &n) == FATREAD_ENOENT);
}

static void files(void)
{
    build();
    CHECK(open_vol() == 0);
    struct fatread_node n;
    CHECK(fatread_lookup(&vol, "/drivers/rtl8168-network-driver.kmod", &n) == 0);
    struct fatread_file h;
    fatread_start(&h, &n);
    static uint8_t out[8192];
    CHECK(fatread_read(&vol, &h, 0, out, sizeof(out)) == (int)sizeof(body));
    CHECK(!memcmp(out, body, sizeof(body)));
    /* pieces of every kind: unaligned, across clusters, backwards */
    for (int from = 4900; from >= 0; from -= 777) {
        unsigned off = (unsigned)from;
        int got = fatread_read(&vol, &h, off, out, 1300);
        CHECK(got == (int)(sizeof(body) - off < 1300 ? sizeof(body) - off : 1300));
        CHECK(!memcmp(out, body + off, (size_t)got));
    }
    CHECK(fatread_read(&vol, &h, sizeof(body), out, 10) == 0);
    link_to(9, END);                            /* shorter than the size says */
    open_vol();
    fatread_start(&h, &n);
    CHECK(fatread_read(&vol, &h, 0, out, sizeof(out)) == FATREAD_EIO);
    link_to(9, 4);                              /* a loop: ends with the size */
    open_vol();
    fatread_start(&h, &n);
    CHECK(fatread_read(&vol, &h, 0, out, sizeof(out)) == (int)sizeof(body));
    link_to(9, 100000);                         /* outside the volume */
    open_vol();
    fatread_start(&h, &n);
    CHECK(fatread_read(&vol, &h, 0, out, sizeof(out)) == FATREAD_EIO);
}

static void broken(void)
{
    static const struct { unsigned at, bytes; uint32_t v; } bad[] = {
        { 510, 2, 0 }, { 0, 1, 0 }, { 11, 2, 4096 }, { 13, 1, 0 }, { 13, 1, 3 }, { 14, 2, 0 }, { 16, 1, 0 },
        { 16, 1, 5 }, { 17, 2, 512 }, { 22, 2, 8 }, { 32, 4, SECTORS + 1 }, { 32, 4, 40 }, { 36, 4, 0 },
        { 36, 4, 0xFFFFFFFF }, { 44, 4, 0 }, { 44, 4, 5000 },
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        build();
        for (unsigned k = 0; k < bad[i].bytes; k++) disk[bad[i].at + k] = (uint8_t)(bad[i].v >> (8 * k));
        CHECK(open_vol() == FATREAD_EINVAL);
    }
    build();
    link_to(2, 2);                              /* a root folder that loops and has no end mark */
    for (unsigned i = 0; i < CSIZE / 32; i++)
        if (!cluster(2)[32 * i]) cluster(2)[32 * i] = 0xE5;
    CHECK(open_vol() == 0);
    struct fatread_node n;
    CHECK(fatread_lookup(&vol, "/nothing", &n) == FATREAD_EIO);
    build();
    fail_at = 1;
    CHECK(open_vol() == FATREAD_EIO);
    fail_at = 0;
    /* random damage must never read or write outside the buffers (the sanitizer watches) */
    srand(1);
    for (unsigned round = 0; round < 3000; round++) {
        build();
        for (unsigned k = 0; k < 40; k++) disk[(unsigned)rand() % ((DATA + 12 * SPC) * SS)] ^= (uint8_t)rand();
        if (open_vol()) continue;
        struct fatread_dir d;
        char name[FATREAD_NAME_CAP];
        fatread_root(&vol, &n);
        fatread_rewind(&d, &n);
        while (fatread_next(&vol, &d, name, &n) == 1) {
            if (n.dir) continue;
            struct fatread_file h;
            uint8_t out[3000];
            fatread_start(&h, &n);
            fatread_read(&vol, &h, (unsigned)rand() % 6000, out, sizeof(out));
        }
        if (!fatread_lookup(&vol, "/drivers/rtl8168-network-driver.kmod", &n)) {
            struct fatread_file h;
            uint8_t out[6000];
            fatread_start(&h, &n);
            fatread_read(&vol, &h, 0, out, sizeof(out));
        }
    }
}

int main(void)
{
    names();
    files();
    broken();
    return test_end("fatread");
}
