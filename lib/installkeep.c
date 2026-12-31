/* Which disks can be reinstalled with their files kept (include/installkeep.h). */
#ifdef CONFIG_SENFS
#include "installkeep.h"

#define BLOCK_SECTORS 8u                        /* 4 KiB */

static bool name_is(const char *a, const char *b)     /* FAT names: case does not count */
{
    for (;; a++, b++) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a, y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;
        if (x != y) return false;
        if (!x) return true;
    }
}

/* Every name disk_list_part() gives of a system partition that only the installer and MeoOS wrote */
static void ours(void *ctx, const char *path, bool dir)
{
    bool known = dir ? name_is(path, "EFI") || name_is(path, "SENOS") : name_is(path, "EFI/BOOT/BOOTX64.EFI");
    if (!known) *(bool *)ctx = true;
}

/* Is there nothing on the system partition that a reinstallation would take from the person? */
static bool esp_is_ours(const struct gpt_io *io, const struct install_range *r, struct install_keep_work *w)
{
    if (io->read(io->ctx, r->first, w->buf, 1)) return false;
    unsigned used = 0;
    for (unsigned i = 0; i < 512; i++) used |= w->buf[i];
    if (!used) return true;                             /* cleared by a run that was cut off */
    struct scan_part p = { .first = r->first, .sectors = r->sectors, .kind = KIND_ESP, .fs = FS_FAT };
    struct scan_esp esp;
    bool foreign = false;
    return disk_list_part(io, &w->scan, &p, w->buf, ours, &foreign, &esp) && !foreign && !esp.bootmgfw && !esp.bcd &&
           !esp.microsoft;
}

/* ---- the data volume, read only ---- */
struct volume { const struct gpt_io *io; uint64_t first, sectors; };

static int v_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    const struct volume *v = ctx;
    return v->io->read(v->io->ctx, v->first + block * BLOCK_SECTORS, buf, count * BLOCK_SECTORS) ? SENFS_ERR_IO : 0;
}
static int v_write(void *ctx, uint64_t block, uint32_t count, const void *buf) { return SENFS_ERR_ROFS; }
static int v_flush(void *ctx) { return 0; }
static uint64_t v_size(void *ctx) { return ((const struct volume *)ctx)->sectors / BLOCK_SECTORS; }

static bool mounts(const struct gpt_io *io, const struct install_range *r, const struct senfs_mem *mem)
{
    struct volume v = { io, r->first, r->sectors };
    struct senfs_bdev b = { .read = v_read, .write = v_write, .flush = v_flush, .size = v_size, .ctx = &v,
                            .max_blocks = 1 };
    struct senfs_mount_opts o = { .flags = SENFS_MOUNT_RDONLY, .cache_bytes = 256u << 10 };
    struct senfs *fs;
    if (senfs_mount(&b, mem, &o, &fs)) return false;
    senfs_unmount(fs);
    return true;
}

/* One partition of this type and name, its place into *r */
static bool take(const struct gpt_table *t, const uint8_t type[16], const char *name, struct install_range *r)
{
    unsigned found = 0;
    for (unsigned i = 0; i < t->nparts; i++) {
        char have[GPT_NAME_CHARS * 3 + 1];
        gpt_name(&t->part[i], have, sizeof(have));
        if (__builtin_memcmp(t->part[i].type, type, 16) || __builtin_strcmp(have, name)) continue;
        r->first = t->part[i].first;
        r->sectors = t->part[i].last - t->part[i].first + 1;
        found++;
    }
    return found == 1;
}

bool install_can_keep(const struct gpt_io *io, uint64_t image_size, const struct senfs_mem *mem,
                      struct install_keep_work *w, struct install_layout *l)
{
    struct gpt_table *t = &w->table;
    if (io->sector_size != 512 || gpt_read(io, t, w->buf) != GPT_OK || t->flags) return false;
    __builtin_memset(l, 0, sizeof(*l));
    bool swap = take(t, install_type_swap, "MeoOS swap", &l->swap);
    if (t->nparts != 5u + swap) return false;
    if (!take(t, install_type_esp, "EFI system", &l->esp) || !take(t, install_type_state, "MeoOS boot state", &l->state) ||
        !take(t, install_type_slot, INSTALL_NAME_SLOT_A, &l->slot[0]) ||
        !take(t, install_type_slot, INSTALL_NAME_SLOT_B, &l->slot[1]) ||
        !take(t, install_type_data, "MeoOS data", &l->data))
        return false;
    if (l->esp.first != INSTALL_ALIGN || l->esp.sectors != INSTALL_ESP_SECTORS ||
        l->state.sectors != INSTALL_STATE_SECTORS || l->slot[0].sectors != l->slot[1].sectors ||
        image_size > l->slot[0].sectors * 512)
        return false;
    return esp_is_ours(io, &l->esp, w) && mounts(io, &l->data, mem);
}
#endif
