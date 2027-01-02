/* Make a whole disk into a MeoOS disk (include/installwrite.h). */
#include "installwrite.h"
#include "ab.h"

#define SECTOR     512u
#define GIB        (1ull << 30)
#define SWAP_MAX   (8 * GIB / SECTOR)
#define SWAP_MIN   (GIB / SECTOR)
#define SLOTS_LARGE_FROM (32000000000ull / SECTOR)     /* disks are sold in decimal sizes */
#define SWAP_FROM        (16000000000ull / SECTOR)

/* C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
const uint8_t install_type_esp[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
/* 281585A5-AC44-4045-90FA-511938267E38 */
const uint8_t install_type_state[16] = { 0xa5, 0x85, 0x15, 0x28, 0x44, 0xac, 0x45, 0x40, 0x90, 0xfa, 0x51, 0x19, 0x38, 0x26, 0x7e, 0x38 };
/* 955F9242-57D5-4229-BD7C-461DCB72A1FB */
const uint8_t install_type_slot[16] = { 0x42, 0x92, 0x5f, 0x95, 0xd5, 0x57, 0x29, 0x42, 0xbd, 0x7c, 0x46, 0x1d, 0xcb, 0x72, 0xa1, 0xfb };
/* AF175F0B-8E86-400D-8CF6-0B3901516B9F */
const uint8_t install_type_swap[16] = { 0x0b, 0x5f, 0x17, 0xaf, 0x86, 0x8e, 0x0d, 0x40, 0x8c, 0xf6, 0x0b, 0x39, 0x01, 0x51, 0x6b, 0x9f };
/* 18443B15-07AB-4DAE-8991-EE8E8C72FF56, the data partition of the boot stick (docs/system/stick-layout.md) */
const uint8_t install_type_data[16] = { 0x15, 0x3b, 0x44, 0x18, 0xab, 0x07, 0xae, 0x4d, 0x89, 0x91, 0xee, 0x8e, 0x8c, 0x72, 0xff, 0x56 };

/* The fixed parts in front, and the data volume's smallest size; the table's backup takes the last MiB */
static uint64_t before_data(uint64_t slot) { return INSTALL_ALIGN + INSTALL_ESP_SECTORS + INSTALL_STATE_SECTORS + 2 * slot; }

uint64_t install_min_sectors(void) { return before_data(INSTALL_SLOT_SMALL) + INSTALL_DATA_MIN + INSTALL_ALIGN; }

static struct install_range take(uint64_t *at, uint64_t sectors)
{
    struct install_range r = { sectors ? *at : 0, sectors };
    *at += sectors;
    return r;
}

int install_plan(uint64_t sectors, uint64_t ram_bytes, bool usb, struct install_layout *out)
{
    if (sectors < install_min_sectors()) return -28;
    uint64_t slot = sectors >= SLOTS_LARGE_FROM ? INSTALL_SLOT_LARGE : INSTALL_SLOT_SMALL;
    uint64_t end = (sectors & ~(uint64_t)(INSTALL_ALIGN - 1)) - INSTALL_ALIGN;     /* one past the last partition */
    uint64_t swap = 0;
    if (!usb && sectors >= SWAP_FROM) {
        swap = (ram_bytes + GIB - 1) / GIB * (GIB / SECTOR);        /* the firmware keeps a little back */
        if (swap > SWAP_MAX) swap = SWAP_MAX;
        if (swap > sectors / 10) swap = sectors / 10 & ~(uint64_t)(INSTALL_ALIGN - 1);
        if (swap < SWAP_MIN || before_data(slot) + swap + INSTALL_DATA_MIN > end) swap = 0;
    }
    uint64_t at = INSTALL_ALIGN;
    out->esp = take(&at, INSTALL_ESP_SECTORS);
    out->state = take(&at, INSTALL_STATE_SECTORS);
    out->slot[0] = take(&at, slot);
    out->slot[1] = take(&at, slot);
    out->swap = take(&at, swap);
    out->data = take(&at, end - at);
    return 0;
}

static int at_step(const struct install_source *src, enum install_step step)
{
    return src->step ? src->step(src->ctx, step) : 0;
}

static int add(struct gpt_table *t, const uint8_t type[16], const uint8_t guid[16], const struct install_range *r,
               const char *name)
{
    return r->sectors ? gpt_add(t, type, guid, r->first, r->first + r->sectors - 1, name) : 0;
}

static int table_of_the_disk(const struct gpt_io *io, const struct install_source *src,
                             const struct install_layout *l, struct gpt_table *t, void *buf)
{
    int r = gpt_new(io, t, src->guid.disk);
    if (!r) r = add(t, install_type_esp, src->guid.esp, &l->esp, "EFI system");
    if (!r) r = add(t, install_type_state, src->guid.state, &l->state, "MeoOS boot state");
    if (!r) r = add(t, install_type_slot, src->guid.slot_a, &l->slot[0], INSTALL_NAME_SLOT_A);
    if (!r) r = add(t, install_type_slot, src->guid.slot_b, &l->slot[1], INSTALL_NAME_SLOT_B);
    if (!r) r = add(t, install_type_swap, src->guid.swap, &l->swap, "MeoOS swap");
    if (!r) r = add(t, install_type_data, src->guid.data, &l->data, "MeoOS data");
    return r ? r : gpt_write(io, t, buf);
}

/* Nothing of an earlier system is left where a header is looked for */
static int zero(const struct gpt_io *io, uint64_t first, uint64_t sectors, void *work)
{
    __builtin_memset(work, 0, INSTALL_WORK);
    for (uint64_t at = 0; at < sectors; ) {
        uint32_t n = sectors - at < INSTALL_WORK / SECTOR ? (uint32_t)(sectors - at) : INSTALL_WORK / SECTOR;
        int r = io->write(io->ctx, first + at, work, n);
        if (r) return r;
        at += n;
    }
    return 0;
}

/* A drive whose write() reads back instead and compares: what was written is written "again" through it */
struct compare {
    const struct gpt_io *io;
    uint8_t *got;                               /* COMPARE_BYTES */
};
#define COMPARE_BYTES (8u << 10)

static int compare_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    const struct compare *c = ctx;
    for (uint32_t n; count; count -= n, lba += n, buf = (const uint8_t *)buf + n * SECTOR) {
        n = count < COMPARE_BYTES / SECTOR ? count : COMPARE_BYTES / SECTOR;
        int r = c->io->read(c->io->ctx, lba, c->got, n);
        if (r) return r;
        if (__builtin_memcmp(buf, c->got, (size_t)n * SECTOR)) return -5;
    }
    return 0;
}

static int compare_sync(void *ctx) { return 0; }

static int compare_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    const struct compare *c = ctx;
    return c->io->read(c->io->ctx, lba, buf, count);
}

/* Nothing of an earlier system can start from here on, and nothing of its data is found where the new system
 * looks: the loader's partition loses its boot sectors first (every layout of MeoOS has it at 1 MiB), then the
 * old tables go, then every place a header of the new layout is read from: the boot state, the slots, the swap
 * area and all eight superblock slots of the data volume (at its start and in its middle, senfs_format.h). */
static int forget(const struct gpt_io *io, const struct install_layout *l, void *work)
{
    uint64_t middle = l->data.sectors / 8 / 2 * 8;      /* in sectors, at a block of 4 KiB */
    int r = zero(io, l->esp.first, INSTALL_ALIGN, work);
    if (!r && io->sync) r = io->sync(io->ctx);
    if (!r) r = gpt_clear(io, work, INSTALL_WORK / SECTOR);
    if (!r) r = zero(io, l->state.first, l->state.sectors, work);
    if (!r) r = zero(io, l->slot[0].first, INSTALL_ALIGN, work);
    if (!r) r = zero(io, l->slot[1].first, INSTALL_ALIGN, work);
    if (!r && l->swap.sectors) r = zero(io, l->swap.first, INSTALL_ALIGN, work);
    if (!r) r = zero(io, l->data.first, INSTALL_ALIGN, work);
    if (!r) r = zero(io, l->data.first + middle, INSTALL_ALIGN, work);
    if (!r && io->sync) r = io->sync(io->ctx);
    return r;
}

/* The image into its slot, or, with 'compare', read back and compared */
static int image_at(const struct gpt_io *io, const struct espfs_file *f, uint64_t first, void *work, bool compare)
{
    uint32_t half = INSTALL_WORK / 2;
    uint8_t *want = work, *got = (uint8_t *)work + half;
    for (uint32_t at = 0; at < f->size; at += half) {
        uint32_t len = f->size - at < half ? f->size - at : half;
        uint32_t n = (len + SECTOR - 1) / SECTOR;
        __builtin_memset(want, 0, half);
        int r = f->read(f->ctx, at, want, len);
        if (r) return r;
        r = compare ? io->read(io->ctx, first + at / SECTOR, got, n) : io->write(io->ctx, first + at / SECTOR, want, n);
        if (r) return r;
        if (compare && __builtin_memcmp(want, got, (size_t)n * SECTOR)) return -5;
    }
    return 0;
}

/* Both copies of the first boot state: slot A is good and active, slot B empty */
static int state_at(const struct gpt_io *io, uint32_t version, uint64_t first, void *work, bool compare)
{
    uint8_t *sector = work, *got = sector + SECTOR;
    for (unsigned copy = 0; copy < 2; copy++) {
        struct ab_state st = { .magic = AB_STATE_MAGIC, .seq = copy + 1, .active = AB_SLOT_A, .pending = AB_NONE,
                               .last_good = AB_SLOT_A, .slot_status = { AB_SLOT_GOOD, AB_SLOT_EMPTY },
                               .failed_slot = AB_NONE, .slot_version = { version, 0 } };
        st.crc = ab_crc32(&st, offsetof(struct ab_state, crc));
        __builtin_memset(sector, 0, SECTOR);
        __builtin_memcpy(sector, &st, sizeof(st));
        uint64_t at = first + AB_STATE_OFF(copy) / SECTOR;
        int r = compare ? io->read(io->ctx, at, got, 1) : io->write(io->ctx, at, sector, 1);
        if (r) return r;
        if (compare && __builtin_memcmp(sector, got, SECTOR)) return -5;
    }
    return 0;
}

/* What the system partition of an installed disk holds */
#define INSTALL_ESP_FILES 5
static void system_files(const struct install_source *src, struct espfs_file files[INSTALL_ESP_FILES])
{
    files[0] = (struct espfs_file){ "EFI/BOOT/BOOTX64.EFI", src->loader.size, src->loader.read, src->loader.ctx };
    files[1] = (struct espfs_file){ "SENOS/KERNEL.LOG", 4096u << 10, 0, 0 };
    files[2] = (struct espfs_file){ "SENOS/LAST.LOG", 4096u << 10, 0, 0 };
    files[3] = (struct espfs_file){ "SENOS/RAM.LOG", 256u << 10, 0, 0 };
    files[4] = (struct espfs_file){ "SENOS/BOOT.LOG", 64u << 10, 0, 0 };
}

int install_write(const struct gpt_io *io, const struct install_source *src, struct gpt_table *t, void *work)
{
    if (io->sector_size != SECTOR || !src->format || !src->image.read) return -22;
    struct install_layout l;
    int r = install_plan(io->sectors, src->ram_bytes, src->usb, &l);
    if (r) return r;
    if (src->image.size > l.slot[0].sectors * SECTOR) return -28;
    struct espfs_file files[INSTALL_ESP_FILES];
    system_files(src, files);
    const unsigned nfiles = INSTALL_ESP_FILES;

    r = at_step(src, INSTALL_CLEAR);
    if (!r) r = forget(io, &l, work);
    if (!r) r = at_step(src, INSTALL_TABLE);
    if (!r) r = table_of_the_disk(io, src, &l, t, work);
    if (!r) r = at_step(src, INSTALL_BOOT);
    if (!r) r = espfs_write(io, l.esp.first, l.esp.sectors, files, nfiles, src->serial, work);
    if (!r) r = at_step(src, INSTALL_IMAGE);
    if (!r) r = image_at(io, &src->image, l.slot[0].first, work, false);
    if (!r && io->sync) r = io->sync(io->ctx);      /* the state names the slot only once the slot is there */
    if (!r) r = state_at(io, src->version, l.state.first, work, false);
    if (!r) r = at_step(src, INSTALL_DATA);
    if (!r) r = src->format(src->ctx, l.data.first, l.data.sectors);
    if (!r) r = at_step(src, INSTALL_CHECK);
    if (!r && io->sync) r = io->sync(io->ctx);
    if (r) return r;
    /* read back: the table, every sector of the system partition that was written, the slot and the state */
    struct compare c = { io, (uint8_t *)work + INSTALL_WORK - COMPARE_BYTES };
    struct gpt_io again = { .read = compare_read, .write = compare_write, .sync = compare_sync, .ctx = &c,
                            .sector_size = io->sector_size, .sectors = io->sectors };
    r = gpt_write(&again, t, work);
    if (!r) r = espfs_check(io, l.esp.first, l.esp.sectors, files, nfiles, src->serial, work);
    if (!r) r = image_at(io, &src->image, l.slot[0].first, work, true);
    return r ? r : state_at(io, src->version, l.state.first, work, true);
}

int install_rewrite(const struct gpt_io *io, const struct install_source *src, const struct install_layout *l,
                    void *work)
{
    if (io->sector_size != SECTOR || !src->image.read) return -22;
    if (l->esp.sectors != INSTALL_ESP_SECTORS || src->image.size > l->slot[0].sectors * SECTOR) return -28;
    struct espfs_file files[INSTALL_ESP_FILES];
    system_files(src, files);
    int r = at_step(src, INSTALL_CLEAR);
    if (!r) r = zero(io, l->state.first, l->state.sectors, work);
    if (!r) r = zero(io, l->esp.first, INSTALL_ALIGN, work);
    if (!r) r = zero(io, l->slot[0].first, INSTALL_ALIGN, work);
    if (!r) r = zero(io, l->slot[1].first, INSTALL_ALIGN, work);
    if (!r && io->sync) r = io->sync(io->ctx);
    if (!r) r = at_step(src, INSTALL_BOOT);
    if (!r) r = espfs_write(io, l->esp.first, l->esp.sectors, files, INSTALL_ESP_FILES, src->serial, work);
    if (!r) r = at_step(src, INSTALL_IMAGE);
    if (!r) r = image_at(io, &src->image, l->slot[0].first, work, false);
    if (!r && io->sync) r = io->sync(io->ctx);
    if (!r) r = state_at(io, src->version, l->state.first, work, false);
    if (!r) r = at_step(src, INSTALL_CHECK);
    if (!r && io->sync) r = io->sync(io->ctx);
    if (!r) r = espfs_check(io, l->esp.first, l->esp.sectors, files, INSTALL_ESP_FILES, src->serial, work);
    if (!r) r = image_at(io, &src->image, l->slot[0].first, work, true);
    return r ? r : state_at(io, src->version, l->state.first, work, true);
}
