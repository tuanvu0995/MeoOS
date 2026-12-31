/* Host test of lib/installwrite.c and of the loader of an installed disk: finding the slots
 * (arch/x86_64/slotload.c), the image checks (lib/ab.c) and the choice of a slot with its tries and rollback
 * (lib/abboot.c), on sparse disk files. With two arguments, a signed system image (tools/c3update.py image) and an image name, it
 * makes a disk that UEFI firmware should start (tools/installed-boot-test.py). */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "installwrite.h"
#include "diskscan.h"
#include "sha256.h"
#include "abboot.h"
#include "monocypher-ed25519.h"
#include "../../arch/x86_64/slotload.h"
#include "test.h"

#define GB(n)   ((uint64_t)(n) * 1000000000 / 512)
#define GIB     (1ull << 30)

static FILE *disk;
static uint64_t sectors;
static long writes_left = -1;
static void (*after_write)(void);
static uint64_t formatted_first, formatted_sectors;

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    if (lba >= sectors || count > sectors - lba || fseeko(disk, (off_t)lba * 512, SEEK_SET)) return -5;
    size_t got = fread(buf, 512, count, disk);
    memset((uint8_t *)buf + got * 512, 0, (size_t)(count - got) * 512);      /* past the end of the sparse file */
    return 0;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    if (lba >= sectors || count > sectors - lba || !writes_left) return -5;
    if (writes_left > 0) writes_left--;
    if (fseeko(disk, (off_t)lba * 512, SEEK_SET) || fwrite(buf, 512, count, disk) != count) return -5;
    if (after_write) after_write();
    return 0;
}
static int d_sync(void *ctx) { return fflush(disk) ? -5 : 0; }
static struct gpt_io io = { d_read, d_write, d_sync, NULL, 512, 0 };

/* Sign a header as tools/c3update.py does, with the key whose public half is in stubs/ab/update_pubkey.h */
static void sign(struct ab_image *h)
{
    uint8_t seed[32] = { 0x54, 0x45, 0x53, 0x54 }, secret[64], public[32], msg[sizeof(AB_SIG_PURPOSE) + 32];
    crypto_ed25519_key_pair(secret, public, seed);
    struct sha256 s;
    memcpy(msg, AB_SIG_PURPOSE, sizeof(AB_SIG_PURPOSE));
    sha256_init(&s);
    sha256_update(&s, h, AB_IMG_SIGNED_LEN);
    sha256_final(&s, msg + sizeof(AB_SIG_PURPOSE));
    crypto_ed25519_sign(h->signature, secret, msg, sizeof(msg));
}

/* the image: a header and a payload that looks like a PE file */
#define PAYLOAD 3000001u
static uint8_t image[AB_IMG_HDR + PAYLOAD];
static uint32_t image_size = sizeof(image);

static void make_image(void)
{
    uint8_t *p = image + AB_IMG_HDR;
    for (uint32_t i = 0; i < PAYLOAD; i++) p[i] = (uint8_t)(i * 11);
    memcpy(p, "MZ", 2);
    memset(p + 0x3c, 0, 4);
    p[0x3c] = 0x80;
    memcpy(p + 0x80, "PE\0\0", 4);
    memset(p + 0x80 + 40, 0, 4);
    p[0x80 + 41] = 0x30;                                /* entry point 0x3000 */
    struct ab_image h = { .format = 1, .header_size = AB_IMG_HDR, .version = 7,
                          .payload_size = PAYLOAD, .load_addr = AB_LOAD_ADDR, .entry = AB_LOAD_ADDR,
                          .target = AB_IMG_TARGET };
    memcpy(h.magic, AB_IMG_MAGIC, sizeof(h.magic));
    struct sha256 s;
    sha256_init(&s);
    sha256_update(&s, p, PAYLOAD);
    sha256_final(&s, h.payload_sha256);
    sign(&h);
    memcpy(image, &h, sizeof(h));
}

static int bytes_read(void *ctx, uint32_t at, void *buf, uint32_t len)
{
    memcpy(buf, (const uint8_t *)ctx + at, len);
    return 0;
}
static int format(void *ctx, uint64_t first, uint64_t n)
{
    formatted_first = first;
    formatted_sectors = n;
    return 0;
}

static bool slot_read(void *ctx, uint64_t lba, void *buf, uint32_t len) { return !d_read(NULL, lba, buf, len / 512); }

/* ---- the loader, as arch/x86_64/efi.c runs it ---- */
static struct slot_layout found;
static struct ab_super slots;
static uint8_t loaded[PAYLOAD + 4096], scratch[1u << 16];

static uint64_t unreadable_from = UINT64_MAX, unreadable_to;      /* reads that reach in there fail */
static bool state_unwritable;

static int ab_read(uint64_t addr, void *buf, uint32_t len)
{
    if (addr < unreadable_to && addr + len > unreadable_from) return -1;
    memset(buf, 0, len);
    if (fseeko(disk, (off_t)addr, SEEK_SET)) return -1;
    size_t got = fread(buf, 1, len, disk);
    (void)got;                                          /* past the end of the sparse file: zeros */
    return 0;
}
static int ab_put(uint64_t addr, const void *buf, uint32_t len)
{
    if (state_unwritable && addr >= found.state_off && addr < found.state_off + found.state_size) return -1;
    return fseeko(disk, (off_t)addr, SEEK_SET) || fwrite(buf, 1, len, disk) != len ? -1 : 0;
}
static int ab_sync(void) { return fflush(disk) ? -1 : 0; }
static struct ab_io aio = { ab_read, ab_put, ab_sync, 0 };

static enum slot_result find(void)
{
    static uint8_t work[4096];
    struct slot_disk d = { slot_read, NULL, 512, sectors };
    enum slot_result r = slot_find(&d, &found, work);
    if (r != SLOT_OK) return r;
    aio.state_base = found.state_off;
    memset(&slots, 0, sizeof(slots));
    slots.slot_off[0] = found.slot_off[0];
    slots.slot_off[1] = found.slot_off[1];
    slots.slot_size = found.slot_size;
    return r;
}

/* ---- a reinstallation cut off after any write ---- */
#define OLD "old data"

/* The sectors of the eight superblock slots of a volume in the data partition (senfs_format.h) */
static uint64_t slot_sector(uint64_t first, uint64_t n, unsigned i)
{
    uint64_t block = i < 4 ? 1 + i : n / 8 / 2 + (i - 4);
    return first + block * 8;
}

static unsigned cut_points, bad_points;

/* Would the disk, as it lies now, start a system that finds the old data? It needs a boot sector on the system
 * partition and a table with a data partition whose superblock slots hold them. */
static void cut_here(void)
{
    static struct gpt_table t;
    static uint8_t buf[4096], sector[512];
    cut_points++;
    void (*hook)(void) = after_write;
    after_write = NULL;
    if (!d_read(NULL, INSTALL_ALIGN, sector, 1) && sector[510] == 0x55 && sector[511] == 0xAA &&
        gpt_read(&io, &t, buf) == GPT_OK)
        for (unsigned p = 0; p < t.nparts; p++) {
            if (memcmp(t.part[p].type, install_type_data, 16)) continue;
            for (unsigned i = 0; i < 8; i++)
                if (!d_read(NULL, slot_sector(t.part[p].first, t.part[p].last - t.part[p].first + 1, i), sector, 1) &&
                    !memcmp(sector, OLD, sizeof(OLD))) {
                    bad_points++;
                    p = t.nparts - 1;
                    break;
                }
        }
    after_write = hook;
}

static void reinstall(struct install_source *src, struct gpt_table *table, void *work, uint64_t old_ram)
{
    struct install_layout old;
    uint64_t ram = src->ram_bytes;
    src->ram_bytes = old_ram;
    CHECK(!install_write(&io, src, table, work));
    CHECK(!install_plan(sectors, old_ram, false, &old));
    static const uint8_t mark[512] = OLD;
    for (unsigned i = 0; i < 8; i++) CHECK(!d_write(NULL, slot_sector(old.data.first, old.data.sectors, i), mark, 1));
    src->ram_bytes = ram;
    cut_points = bad_points = 0;
    after_write = cut_here;
    CHECK(!install_write(&io, src, table, work));
    after_write = NULL;
    CHECK(cut_points > 100);
    /* the old system is untouched until the first write is made; from then on it must not come back */
    CHECK(!bad_points);
}

static int stop_at_data(void *ctx, enum install_step s) { return s == INSTALL_DATA ? -116 : 0; }

static enum ab_load load_slot(void *ctx, int slot, struct ab_image *h)
{
    int err = ab_slot_verify(&aio, &slots, slot, h, scratch, sizeof(scratch), loaded);
    return !err ? AB_LOAD_OK : err == AB_E_IO ? AB_LOAD_UNAVAILABLE : AB_LOAD_REJECTED;
}
static bool check_slot(void *ctx, int slot, struct ab_image *h)
{
    return !ab_slot_verify(&aio, &slots, slot, h, scratch, sizeof(scratch), NULL);
}
static void erase_slot(void *ctx, int slot)
{
    static const uint8_t zeros[AB_BLOCK];
    ab_put(slots.slot_off[slot], zeros, sizeof(zeros));
}
static void event(void *ctx, enum ab_boot_event e, int slot, const struct ab_state *st) { }
static const struct ab_boot_ops ops = { load_slot, check_slot, erase_slot, event, NULL };

static int boot(struct ab_boot *out) { return ab_boot_select(&aio, &ops, out); }

static struct ab_state state(void)
{
    struct ab_state st = { 0 };
    CHECK(!ab_state_load(&aio, &st, NULL));
    return st;
}

/* What the updater leaves: the image in slot B with this version, pending */
static void update_b(uint32_t version)
{
    static uint8_t next[sizeof(image)];
    memcpy(next, image, sizeof(image));
    struct ab_image h;
    memcpy(&h, next, sizeof(h));
    h.version = version;
    sign(&h);
    memcpy(next, &h, sizeof(h));
    CHECK(!ab_put(slots.slot_off[1], next, sizeof(next)));
    struct ab_state st = state();
    st.slot_status[1] = AB_SLOT_PENDING;
    st.slot_version[1] = version;
    st.pending = AB_SLOT_B;
    st.tries = AB_TRIES;
    CHECK(!ab_state_save(&aio, &st));
}

static void damage(int slot)
{
    uint8_t b;
    uint64_t at = slots.slot_off[slot] + AB_IMG_HDR + 100000;
    CHECK(!ab_read(at, &b, 1));
    b ^= 1;
    CHECK(!ab_put(at, &b, 1));
}

/* Slot A as installed again, and the state on it, with B as it is */
static int install_slot_a_back(void)
{
    if (ab_put(slots.slot_off[0], image, sizeof(image))) return -1;
    struct ab_state st = state();
    st.active = st.last_good = AB_SLOT_A;
    st.pending = AB_NONE;
    st.tries = 0;
    st.slot_status[0] = AB_SLOT_GOOD;
    return ab_state_save(&aio, &st);
}

/* Move one partition of the table to [first, last] and make both checksums good again */
static void move_partition(unsigned i, uint64_t first, uint64_t last)
{
    static uint8_t h[512], entries[128 * 128];
    uint32_t size, crc;
    CHECK(!d_read(NULL, 1, h, 1) && !d_read(NULL, 2, entries, sizeof(entries) / 512));
    memcpy(entries + i * 128 + 32, &first, 8);
    memcpy(entries + i * 128 + 40, &last, 8);
    CHECK(!d_write(NULL, 2, entries, sizeof(entries) / 512));
    crc = ab_crc32(entries, sizeof(entries));
    memcpy(h + 88, &crc, 4);
    memcpy(&size, h + 12, 4);
    memset(h + 16, 0, 4);
    crc = ab_crc32(h, size);
    memcpy(h + 16, &crc, 4);
    CHECK(!d_write(NULL, 1, h, 1));
}

static void loader(void)
{
    struct ab_boot b;
    struct ab_state st;
    SECTION("the loader finds the slots and starts A");
    CHECK(find() == SLOT_OK && found.slot_size == INSTALL_SLOT_SMALL * 512ull);
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && !b.trial && b.result == AB_RES_OK);
    CHECK(!memcmp(loaded, image + AB_IMG_HDR, PAYLOAD) && slot_entry(loaded, PAYLOAD) == 0x3000);

    SECTION("an update that is never confirmed gets three starts");
    update_b(8);
    for (int i = AB_TRIES - 1; i >= 0; i--) {
        CHECK(!boot(&b) && b.slot == AB_SLOT_B && b.trial && b.image.version == 8);
        CHECK(state().tries == i);
    }
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && !b.trial);
    CHECK(b.result == AB_RES_ROLLBACK_NO_CONFIRM && b.failed == AB_SLOT_B);
    st = state();
    CHECK(st.pending == AB_NONE && st.slot_status[1] == AB_SLOT_BAD && st.active == AB_SLOT_A);

    SECTION("an update that does not verify is left at once");
    update_b(9);
    damage(AB_SLOT_B);
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && b.result == AB_RES_ROLLBACK_VERIFY && b.failed == AB_SLOT_B);
    CHECK(!memcmp(loaded, image + AB_IMG_HDR, PAYLOAD) && state().pending == AB_NONE);

    SECTION("a header signed by nobody we know is refused");
    update_b(10);
    uint8_t byte = 0x55;
    CHECK(!ab_put(slots.slot_off[1] + offsetof(struct ab_image, signature), &byte, 1));
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && b.result == AB_RES_ROLLBACK_VERIFY);

    SECTION("a damaged active slot: the other one");
    update_b(11);
    st = state();
    st.pending = AB_NONE;
    st.tries = 0;
    st.slot_status[1] = AB_SLOT_GOOD;
    CHECK(!ab_state_save(&aio, &st));
    damage(AB_SLOT_A);
    CHECK(!boot(&b) && b.slot == AB_SLOT_B && b.result == AB_RES_FALLBACK_ACTIVE_BAD && state().active == AB_SLOT_B);

    SECTION("both copies of the state lost: rebuilt from the slots");
    static const uint8_t zeros[AB_BLOCK];
    for (int i = 0; i < 2; i++) CHECK(!ab_put(found.state_off + AB_STATE_OFF(i), zeros, sizeof(zeros)));
    CHECK(!boot(&b) && b.slot == AB_SLOT_B && b.result == AB_RES_STATE_REBUILT);

    SECTION("a try that cannot be counted is not made");
    CHECK(!install_slot_a_back());
    update_b(12);
    state_unwritable = true;
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && !b.trial && b.unsaved && state().tries == AB_TRIES);
    state_unwritable = false;

    SECTION("a trial slot that cannot be read now is not given up");
    unreadable_from = slots.slot_off[1] + AB_IMG_HDR;
    unreadable_to = unreadable_from + slots.slot_size - AB_IMG_HDR;
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && !b.trial);
    unreadable_to = 0;
    st = state();
    CHECK(st.pending == AB_SLOT_B && st.slot_status[1] == AB_SLOT_PENDING && st.tries == AB_TRIES - 1);
    CHECK(!boot(&b) && b.slot == AB_SLOT_B && b.trial);

    SECTION("a slot the state does not call good is never fallen back to");
    st = state();
    st.pending = AB_NONE;
    st.tries = 0;
    st.slot_status[1] = AB_SLOT_BAD;
    CHECK(!ab_state_save(&aio, &st));
    damage(AB_SLOT_A);
    CHECK(boot(&b) == AB_BOOT_NO_SLOT);
    st.slot_status[1] = AB_SLOT_GOOD;
    st.active = AB_SLOT_B;
    CHECK(!ab_state_save(&aio, &st));

    SECTION("state lost with two systems: the older is good, the newer is tried again");
    CHECK(!ab_put(slots.slot_off[0], image, sizeof(image)));                /* version 7; B holds version 12 */
    for (int i = 0; i < 2; i++) CHECK(!ab_put(found.state_off + AB_STATE_OFF(i), zeros, sizeof(zeros)));
    CHECK(!boot(&b) && b.slot == AB_SLOT_B && b.trial && b.result == AB_RES_STATE_REBUILT && !b.unsaved);
    st = state();
    CHECK(st.active == AB_SLOT_A && st.last_good == AB_SLOT_A && st.pending == AB_SLOT_B && st.tries == AB_TRIES - 1);
    CHECK(st.slot_status[0] == AB_SLOT_GOOD && st.slot_status[1] == AB_SLOT_PENDING);
    for (int i = 1; i < AB_TRIES; i++) CHECK(!boot(&b) && b.slot == AB_SLOT_B);
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && b.result == AB_RES_ROLLBACK_NO_CONFIRM);

    SECTION("state lost with the same system twice: nothing to try");
    CHECK(!ab_put(slots.slot_off[1], image, sizeof(image)));
    for (int i = 0; i < 2; i++) CHECK(!ab_put(found.state_off + AB_STATE_OFF(i), zeros, sizeof(zeros)));
    CHECK(!boot(&b) && b.slot == AB_SLOT_A && !b.trial && state().pending == AB_NONE);
    damage(AB_SLOT_A);

    SECTION("nothing that can be started");
    damage(AB_SLOT_B);
    CHECK(boot(&b) == AB_BOOT_NO_SLOT);
}

static void layouts(void)
{
    SECTION("the layout by size of disk, RAM and bus");
    struct install_layout l;
    CHECK(install_plan(install_min_sectors() - 1, 4 * GIB, false, &l) == -28);
    CHECK(!install_plan(install_min_sectors(), 4 * GIB, false, &l));
    CHECK(l.slot[0].sectors == INSTALL_SLOT_SMALL && !l.swap.sectors && l.data.sectors >= INSTALL_DATA_MIN);
    CHECK(!install_plan(GB(15), 4 * GIB, false, &l) && !l.swap.sectors);                /* under 16 GB */
    CHECK(!install_plan(GB(31), 4 * GIB, false, &l) && l.slot[0].sectors == INSTALL_SLOT_SMALL);
    CHECK(l.swap.sectors && l.swap.sectors <= GB(31) / 10);                            /* a tenth of the disk */
    CHECK(!install_plan(GB(64), 4 * GIB - 12345678, false, &l));
    CHECK(l.slot[0].sectors == INSTALL_SLOT_LARGE && l.slot[1].sectors == INSTALL_SLOT_LARGE);
    CHECK(l.swap.sectors == 4 * GIB / 512);                                            /* RAM, in whole GiB */
    CHECK(!install_plan(GB(1000), 64 * GIB, false, &l) && l.swap.sectors == 8 * GIB / 512);
    CHECK(!install_plan(GB(64), 512ull << 20, false, &l) && l.swap.sectors == GIB / 512);
    CHECK(!install_plan(GB(64), 0, false, &l) && !l.swap.sectors);
    CHECK(!install_plan(GB(64), 4 * GIB, true, &l) && !l.swap.sectors);                 /* USB */
    CHECK(!install_plan(GB(64), 4 * GIB, false, &l));
    const struct install_range *r[] = { &l.esp, &l.state, &l.slot[0], &l.slot[1], &l.swap, &l.data };
    uint64_t at = INSTALL_ALIGN;
    for (unsigned i = 0; i < 6; i++) {                                                 /* in order, 1 MiB */
        CHECK(r[i]->first == at && !(r[i]->first % INSTALL_ALIGN) && !(r[i]->sectors % INSTALL_ALIGN));
        at += r[i]->sectors;
    }
    CHECK(at <= GB(64) - 33);
}

int main(int argc, char **argv)
{
    static struct gpt_table table;
    static uint8_t work[INSTALL_WORK];
    struct install_source src = { .guid = { { 1 }, { 2 }, { 3 }, { 4 }, { 5 }, { 6 }, { 7 } }, .serial = 7,
                                  .format = format, .ram_bytes = 4 * GIB };
    char name[] = "/tmp/installwrite.XXXXXX";
    uint8_t *bytes = image;
    sectors = io.sectors = GB(17);
    make_image();
    if (argc > 2) {
        FILE *f = fopen(argv[1], "rb");
        disk = fopen(argv[2], "w+b");
        if (!f || !disk || fseek(f, 0, SEEK_END)) return 2;
        image_size = (uint32_t)ftell(f);
        bytes = malloc(image_size);
        rewind(f);
        if (!bytes || image_size <= AB_IMG_HDR || fread(bytes, 1, image_size, f) != image_size) return 2;
        fclose(f);
    } else {
        int fd = mkstemp(name);
        disk = fd < 0 ? NULL : fdopen(fd, "w+b");
        if (!disk) return 2;
    }
    if (ftruncate(fileno(disk), (off_t)sectors * 512)) return 2;
    src.image = (struct espfs_file){ .size = image_size, .read = bytes_read, .ctx = bytes };
    src.loader = (struct espfs_file){ .size = image_size - AB_IMG_HDR, .read = bytes_read, .ctx = bytes + AB_IMG_HDR };
    src.version = ((const struct ab_image *)bytes)->version;

    SECTION("a whole disk");
    CHECK(!install_write(&io, &src, &table, work));
    CHECK(table.nparts == 6);
    if (argc <= 2) {
        layouts();
        SECTION("the partitions");
        struct install_layout l;
        CHECK(!install_plan(sectors, src.ram_bytes, false, &l));
        CHECK(formatted_first == l.data.first && formatted_sectors == l.data.sectors);
        CHECK(gpt_read(&io, &table, work) == GPT_OK && !table.flags);
        CHECK(!memcmp(table.part[0].type, install_type_esp, 16) && !memcmp(table.part[1].type, install_type_state, 16));
        CHECK(!memcmp(table.part[2].type, install_type_slot, 16) && !memcmp(table.part[3].type, install_type_slot, 16));
        CHECK(!memcmp(table.part[4].type, install_type_swap, 16) && !memcmp(table.part[5].type, install_type_data, 16));
        static struct disk_scan scan;
        disk_scan(&io, &scan, &table, work);
        CHECK(scan.table == SCAN_GPT && scan.part[0].kind == KIND_ESP && !scan.part[0].windows_boot);
        for (unsigned i = 1; i < 6; i++) CHECK(scan.part[i].kind == KIND_MEOOS_SYSTEM);

        uint32_t size = 0;
        CHECK(!disk_file_load(&io, &scan, l.esp.first, l.esp.sectors, "efi/boot/bootx64.efi", loaded, sizeof(loaded),
                              &size, work));
        CHECK(size == PAYLOAD && !memcmp(loaded, image + AB_IMG_HDR, size));

        SECTION("the boot state");
        for (unsigned copy = 0; copy < 2; copy++) {
            struct ab_state st;
            CHECK(!d_read(NULL, l.state.first + AB_STATE_OFF(copy) / 512, work, 1));
            memcpy(&st, work, sizeof(st));
            CHECK(st.magic == AB_STATE_MAGIC && st.crc == ab_crc32(&st, offsetof(struct ab_state, crc)));
            CHECK(st.seq == copy + 1 && st.active == AB_SLOT_A && st.pending == AB_NONE && st.slot_version[0] == 7);
            CHECK(st.slot_status[0] == AB_SLOT_GOOD && st.slot_status[1] == AB_SLOT_EMPTY);
        }

        SECTION("a reinstallation cut off after any write never starts with the old data");
        reinstall(&src, &table, work, src.ram_bytes);
        reinstall(&src, &table, work, 8 * GIB);                             /* a swap area of another size */
        src.step = stop_at_data;                                            /* what step() says stops it */
        CHECK(install_write(&io, &src, &table, work) == -116);
        src.step = NULL;
        CHECK(!install_write(&io, &src, &table, work));

        loader();
        SECTION("a slot that shares sectors with another partition, or lies outside the usable area: no slots");
        const struct install_range *esp = &l.esp, *data = &l.data;
        move_partition(0, esp->first, l.slot[0].first + 10);                /* the system partition into slot A */
        CHECK(find() == SLOT_NONE);
        move_partition(0, esp->first, esp->first + esp->sectors - 1);
        CHECK(find() == SLOT_OK);
        move_partition(5, l.slot[1].first + 8, data->first + data->sectors - 1);        /* data over slot B */
        CHECK(find() == SLOT_NONE);
        move_partition(5, data->first, data->first + data->sectors - 1);
        move_partition(1, 2, 33);                                           /* the boot state on the table */
        CHECK(find() == SLOT_NONE);
        move_partition(1, l.state.first, l.state.first + l.state.sectors - 1);
        CHECK(find() == SLOT_OK);

        SECTION("a damaged partition table: no slots");
        uint8_t sector[512];
        CHECK(!d_read(NULL, 1, sector, 1));                                 /* the GPT header */
        sector[40] ^= 1; d_write(NULL, 1, sector, 1);
        CHECK(find() == SLOT_NONE);

        SECTION("a disk of the old layout has no slot");
        static const uint8_t guid[16] = { 9 };
        CHECK(!gpt_new(&io, &table, guid));
        CHECK(!gpt_add(&table, install_type_esp, guid, 2048, 2048 + INSTALL_ESP_SECTORS - 1, "EFI system"));
        CHECK(!gpt_write(&io, &table, work));
        CHECK(find() == SLOT_NONE);
        CHECK(!gpt_clear(&io, work, INSTALL_WORK / 512));
        CHECK(find() == SLOT_NONE);

        SECTION("refusals and failures");
        struct gpt_io small = io;
        small.sectors = install_min_sectors() - 1;
        CHECK(install_write(&small, &src, &table, work) == -28);
        src.loader.size = 60u << 20;
        CHECK(install_write(&io, &src, &table, work) == -28);
        src.loader.size = PAYLOAD;
        writes_left = 40;
        CHECK(install_write(&io, &src, &table, work) == -5);
        writes_left = -1;
        unlink(name);
    }
    if (bytes != image) free(bytes);
    fclose(disk);
    return test_end("installwrite_test");
}
