/* Install onto a disk (docs/system/installer-design.md): the work of one disk job (kernel/disks.c), which alone can
 * write, checks the consent and asks at the machine. What is installed is the signed system image that the
 * running system carries: SENOS/SYSTEM.UPD on the system partition it was started from. */
#include "kernel.h"
#include "ksync.h"
#include "disks.h"
#include "disk_service.h"
#include "disk_abi.h"
#include "diskreport.h"
#include "installwrite.h"
#ifdef CONFIG_SENFS
#include "installkeep.h"
#endif
#include "ab.h"
#include "sha256.h"
#include "install_key.h"                /* generated: INSTALL_SSH_KEYS, "" unless this install build was given one */

#define IMAGE_MAX  (32u << 20)
#define IMAGE_PATH "SENOS/SYSTEM.UPD"

_Static_assert(C3_REPORT_ROWS == REPORT_ROWS && C3_REPORT_WIDTH == REPORT_WIDTH &&
               sizeof(struct c3_report_row) == sizeof(struct report_row), "disk_abi.h follows diskreport.h");

static struct {
    uint32_t disk;
    bool usb;
    bool keep;                              /* the files stay: only the system is written (install_rewrite()) */
    struct install_layout layout;           /* of the disk that is reinstalled so */
    uint8_t *image;                         /* the file, read before the disk is asked for */
    uint32_t size, version;
    volatile uint8_t phase;                 /* enum install_step + 1 */
} install;
static struct rmutex start_lock = RMUTEX_INIT;

static int view_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    const struct blockdev *d = ctx;
    for (uint32_t n; count; count -= n, lba += n, buf = (uint8_t *)buf + n * d->sector_size) {
        n = count < d->max_count ? count : d->max_count;
        int r = d->read(d, lba, buf, n);
        if (r) return r;
    }
    return 0;
}

static struct gpt_io io_of(const struct blockdev *d)
{
    return (struct gpt_io){ .read = view_read, .ctx = (void *)d, .sector_size = d->sector_size, .sectors = d->sectors };
}

/* The image file from a system partition of the disk the system was started from */
static int load_file(void)
{
    struct disk_info d;
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    struct disk_scan *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    uint8_t *buf = kmalloc_owner(4096, OWNER_KERNEL);
    int r = -2;
    for (unsigned n = 0; t && s && buf && r && !disk_info_at(n, &d); n++) {
        if (!(d.flags & DISK_F_SYSTEM)) continue;
        const struct blockdev *view = disk_view(d.id);
        if (!view) continue;
        struct gpt_io io = io_of(view);
        disk_scan(&io, s, t, buf);
        for (unsigned i = 0; r && i < s->nparts; i++)
            if (s->part[i].kind == KIND_ESP)
                r = disk_file_load(&io, s, s->part[i].first, s->part[i].sectors, IMAGE_PATH, install.image,
                                   IMAGE_MAX, &install.size, buf);
    }
    kfree(buf);
    kfree(s);
    kfree(t);
    return t && s && buf ? r : -12;
}

/* A signed image for this machine, whole: nothing else is written to a disk */
static int load_image(void)
{
    int r = load_file();
    if (r) return r;
    const struct ab_image *h = (const void *)install.image;
    if (install.size < AB_IMG_HDR || ab_image_check_header(h, (uint64_t)INSTALL_SLOT_SMALL * 512) ||
        h->payload_size != install.size - AB_IMG_HDR)
        return -74;
    struct sha256 s;
    uint8_t digest[32];
    sha256_init(&s);
    sha256_update(&s, install.image + AB_IMG_HDR, h->payload_size);
    sha256_final(&s, digest);
    if (memcmp(digest, h->payload_sha256, 32)) return -74;
    install.version = h->version;
    return 0;
}

static int disk_read(void *ctx, uint64_t lba, void *buf, uint32_t count) { return view_read(ctx, lba, buf, count); }
static int disk_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    const struct blockdev *d = ctx;
    for (uint32_t n; count; count -= n, lba += n, buf = (const uint8_t *)buf + n * d->sector_size) {
        n = count < d->max_count ? count : d->max_count;
        int r = d->write(d, lba, buf, n);
        if (r) return r;
    }
    return 0;
}
static int disk_sync(void *ctx)
{
    const struct blockdev *d = ctx;
    return d->sync(d);
}

/* ctx: where the bytes start in the loaded file */
static int image_read(void *ctx, uint32_t at, void *buf, uint32_t len)
{
    memcpy(buf, (const uint8_t *)ctx + at, len);
    return 0;
}

/* Can the disk of this view be reinstalled with its files kept? *out: where its parts are. Only reads. */
static bool can_keep(const struct blockdev *view, struct install_layout *out)
{
#ifdef CONFIG_SENFS
    struct install_keep_work *w = kmalloc_owner(sizeof(*w), OWNER_KERNEL);
    bool yes = false;
    if (w && view) {
        struct gpt_io io = io_of(view);
        yes = install_can_keep(&io, IMAGE_MAX, disk_senfs_mem(), w, out);
    }
    kfree(w);
    return yes;
#else
    return false;
#endif
}

static int format(void *ctx, uint64_t first, uint64_t sectors)
{
#ifdef CONFIG_SENFS
    struct disk_part *part = kmalloc_owner(sizeof(*part), OWNER_KERNEL);
    if (!part) return -12;
    int r = disk_part_view(ctx, first, sectors, part);
    if (!r) r = disk_format_volume(&part->dev, "MeoOS", 0, 0);
    if (!r) r = disk_install_files(&part->dev, INSTALL_SSH_KEYS);
    if (!r && INSTALL_SSH_KEYS[0])
        kprintf("[disks] installing: the owner's SSH key may log in as root on the installed system\n");
    kfree(part);
    return r;
#else
    return -95;
#endif
}

/* Each phase of the job starts by asking whether this is still the disk; once the table is there, that one */
static int step(void *ctx, enum install_step s)
{
    static const char *const name[] = { "clearing", "partition table", "loader", "system slot", "data volume",
                                        "checking" };
    install.phase = (uint8_t)(s + 1);
    kprintf("[disks] installing: %s\n", name[s]);
    if (s <= INSTALL_TABLE) return 0;           /* the check before the first write covers these */
    int r = s == INSTALL_BOOT && !install.keep ? disk_job_table_written() : 0;
    return r ? r : disk_job_phase();
}

static int install_job(const struct blockdev *disk, void *arg)
{
    (void)arg;
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    void *work = kmalloc_owner(INSTALL_WORK, OWNER_KERNEL);
    struct gpt_io io = { .read = disk_read, .write = disk_write, .sync = disk_sync, .ctx = (void *)disk,
                         .sector_size = disk->sector_size, .sectors = disk->sectors };
    /* the loader on the system partition is the image's own payload */
    struct install_source src = { .loader = { .size = install.size - AB_IMG_HDR, .read = image_read,
                                              .ctx = install.image + AB_IMG_HDR },
                                  .image = { .size = install.size, .read = image_read, .ctx = install.image },
                                  .version = install.version, .ram_bytes = platform_ram_bytes(), .usb = install.usb,
                                  .format = format, .step = step, .ctx = (void *)disk };
    int r = -12;
    if (t && work) {
        random_bytes(&src.guid, sizeof(src.guid));
        random_bytes(&src.serial, sizeof(src.serial));
        if (!install.keep) {
            r = install_write(&io, &src, t, work);
        } else {                            /* still the layout the grant was made for? */
            struct install_layout now;
            r = can_keep(disk, &now) && !memcmp(&now, &install.layout, sizeof(now)) ?
                install_rewrite(&io, &src, &install.layout, work) : -116;
        }
    }
    kfree(work);
    kfree(t);
    kfree(install.image);
    install.image = NULL;
    if (r) kprintf("[disks] installing failed in step %u (%d)\n", install.phase, r);
    else kprintf("[disks] MeoOS is installed\n");
    return r;
}

int disk_install_check(uint32_t id, struct c3_install *out)
{
    struct disk_info d;
    if (disk_info_get(id, &d)) return -19;
    *out = (struct c3_install){ .refused = disk_refusal(id, DISK_INSTALL), .change = d.change,
                                .min_bytes = install_min_sectors() * 512 };
    return 0;
}

int disk_install_report(uint32_t id, struct c3_disk_report *out)
{
    struct disk_report *r = kmalloc_owner(sizeof(*r), OWNER_KERNEL);
    if (!r) return -12;
    int err = disk_report_of(id, r);
    if (!err) {
        *out = (struct c3_disk_report){ .flags = r->flags, .nrows = r->nrows };
        memcpy(out->warn, r->warn, sizeof(out->warn));
        memcpy(out->row, r->row, sizeof(out->row));
        struct install_layout l;
        if (can_keep(disk_view(id), &l)) {
            out->flags |= REPORT_KEEP;
            kprintf("[disks] disk %u can be reinstalled with its files kept\n", (unsigned)id);
        }
    }
    kfree(r);
    return err;
}

int disk_install_start(uint32_t id, uint32_t change, bool keep)
{
    struct disk_info d;
    if (disk_info_get(id, &d)) return -19;
    struct disk_range range[4] = { { 0, d.sectors } };
    unsigned nranges = 1;
    rmutex_lock(&start_lock);
    int r = -16;
    if (disk_job_state(NULL, NULL, NULL, NULL) != 1) {
        install.image = kmalloc_owner(IMAGE_MAX, OWNER_KERNEL);
        r = install.image ? load_image() : -12;
        if (!r && keep && !can_keep(disk_view(id), &install.layout)) r = -1;
        if (!r) {
            /* what may be written: with the files kept, not one sector of the table, the swap area or the data */
            if (keep) {
                const struct install_range *part[4] = { &install.layout.esp, &install.layout.state,
                                                        &install.layout.slot[0], &install.layout.slot[1] };
                for (nranges = 0; nranges < 4; nranges++)
                    range[nranges] = (struct disk_range){ part[nranges]->first, part[nranges]->sectors };
            }
            install.keep = keep;
            install.disk = id;
            install.usb = d.bus == DISK_USB;
            install.phase = 0;
            r = disk_job_start(id, change, DISK_INSTALL, range, nranges, install_job, NULL);
        }
        if (r) {
            kfree(install.image);
            install.image = NULL;
        }
    }
    rmutex_unlock(&start_lock);
    return r;
}

int disk_install_state(struct c3_disk_job *out)
{
    uint32_t id;
    enum disk_purpose what;
    bool wrote;
    int result = 0, r = disk_job_state(&id, &result, &what, &wrote);
    if (r < 0 || what != DISK_INSTALL || id != install.disk) return -2;
    *out = (struct c3_disk_job){ .disk = id, .running = r == 1, .phase = install.phase, .error = r == 1 ? 0 : result,
                                 .wrote = wrote };
    return 0;
}
