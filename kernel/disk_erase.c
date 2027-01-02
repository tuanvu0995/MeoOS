/* Erase an external disk into a GPT with one SenFS volume (docs/system/disks-design.md 4.5): the work of one disk job
 * (kernel/disks.c), which alone can write, checks the consent and the lock rule, and ends the grant. */
#include "kernel.h"
#include "ksync.h"
#include "clock.h"
#include "disks.h"
#include "disk_service.h"
#include "gpt.h"
#include "volname.h"
#ifdef CONFIG_SENFS
#include "senfs.h"
#include "installfiles.h"
#endif

#define IO_BYTES    (64u << 10)
#define BLOCK       4096u

static struct {
    char label[32];
    uint16_t uid, gid;
    uint32_t disk;
    volatile uint8_t phase;
} erase;
static struct rmutex start_lock = RMUTEX_INIT;

#ifdef CONFIG_SENFS
static int gio_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    const struct blockdev *d = ctx;
    return d->read(d, lba, buf, count);
}
static int gio_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    const struct blockdev *d = ctx;
    return d->write(d, lba, buf, count);
}
static int gio_sync(void *ctx)
{
    const struct blockdev *d = ctx;
    return d->sync(d);
}

/* The library's device over a partition view; sectors are 512 bytes, which the guard has checked */
#define SPB (BLOCK / 512u)
static int sb_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    return gio_read(ctx, block * SPB, buf, count * SPB) ? SENFS_ERR_IO : 0;
}
static int sb_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    return gio_write(ctx, block * SPB, buf, count * SPB) ? SENFS_ERR_IO : 0;
}
static int sb_flush(void *ctx) { return gio_sync(ctx) ? SENFS_ERR_IO : 0; }
static uint64_t sb_size(void *ctx) { return ((const struct blockdev *)ctx)->sectors / SPB; }
static void *lib_alloc(void *ctx, size_t n) { (void)ctx; return kmalloc_owner(n, OWNER_KERNEL); }
static void lib_free(void *ctx, void *p) { (void)ctx; kfree(p); }

static int64_t now_ns(void) { return (int64_t)time_now_us() * 1000; }

const struct senfs_mem *disk_senfs_mem(void)
{
    static const struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    return &m;
}

/* mkfs, then give the top folder to the user: a volume only root could write to would be of no use */
int disk_format_volume(const struct blockdev *part, const char *label, uint16_t uid, uint16_t gid)
{
    struct senfs_bdev b = { .read = sb_read, .write = sb_write, .flush = sb_flush, .size = sb_size,
                            .ctx = (void *)part, .max_blocks = IO_BYTES / BLOCK };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_mkfs_opts f = { .now = now_ns() };
    random_bytes(f.uuid, sizeof(f.uuid));
    strlcpy(f.label, label, sizeof(f.label));
    int r = senfs_mkfs(&b, &m, &f);
    if (r) return r;
    struct senfs_mount_opts o = { .cache_bytes = 256u << 10, .dirty_bytes = 64u << 10 };
    struct senfs *fs;
    r = senfs_mount(&b, &m, &o, &fs);
    if (r) return r;
    struct senfs_attr a = { .uid = uid, .gid = gid };
    r = senfs_tx_begin(fs);
    if (!r) r = senfs_setattr(fs, SENFS_ROOT_INO, SENFS_SET_UID | SENFS_SET_GID, &a);
    if (!r) r = senfs_tx_commit(fs);
    senfs_unmount(fs);
    return r;
}

/* The installer's files on the volume just made (include/installfiles.h) */
int disk_install_files(const struct blockdev *part, const char *keys)
{
    struct senfs_bdev b = { .read = sb_read, .write = sb_write, .flush = sb_flush, .size = sb_size,
                            .ctx = (void *)part, .max_blocks = IO_BYTES / BLOCK };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    return install_files(&b, &m, keys, now_ns());
}

static int steps(const struct blockdev *disk, struct gpt_table *t, void *buf)
{
    struct gpt_io io = { .read = gio_read, .write = gio_write, .sync = gio_sync, .ctx = (void *)disk,
                         .sector_size = disk->sector_size, .sectors = disk->sectors };
    uint8_t guid[2][16];
    random_bytes(guid, sizeof(guid));
    uint64_t first, last;

    erase.phase = C3_ERASE_CLEAR;                   /* no earlier table or file system is found again */
    int r = gpt_clear(&io, buf, IO_BYTES / disk->sector_size);
    if (r) return r;
    erase.phase = C3_ERASE_TABLE;
    r = gpt_new(&io, t, guid[0]);
    if (!r) r = gpt_span(&io, t, &first, &last);
    if (!r) r = gpt_add(t, gpt_type_senfs, guid[1], first, last, erase.label);
    if (!r) r = gpt_write(&io, t, buf);
    if (!r) r = disk_job_table_written();
    if (r) return r;
    erase.phase = C3_ERASE_FORMAT;
    if ((r = disk_job_phase())) return r;
    struct disk_part part;
    r = disk_part_view(disk, first, last - first + 1, &part);
    if (!r) r = disk_format_volume(&part.dev, erase.label, erase.uid, erase.gid);
    if (r) return r;
    erase.phase = C3_ERASE_VERIFY;                  /* read back what the next one will find */
    if ((r = disk_job_phase())) return r;
    r = disk->sync(disk);
    if (r) return r;
    if (gpt_read(&io, t, buf) != GPT_OK || t->flags || t->nparts != 1 || t->part[0].first != first) return -5;
    struct senfs_bdev b = { .read = sb_read, .write = sb_write, .flush = sb_flush, .size = sb_size,
                            .ctx = &part.dev, .max_blocks = IO_BYTES / BLOCK };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_probe_info p;
    r = senfs_probe(&b, &m, &p);
    return r ? r : p.kind == SENFS_PROBE_SENFS ? 0 : -5;
}

static int erase_job(const struct blockdev *disk, void *arg)
{
    (void)arg;
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    void *buf = kmalloc_owner(IO_BYTES, OWNER_KERNEL);
    int r = t && buf ? steps(disk, t, buf) : -12;
    kfree(buf);
    kfree(t);
    if (r) kprintf("[disks] erase failed in phase %u (%d)\n", erase.phase, r);
    return r;
}
#endif

int disk_erase_start(uint32_t id, uint32_t change, const char *label, uint16_t uid, uint16_t gid)
{
#ifdef CONFIG_SENFS
    if (!volume_name_ok(label)) return -22;          /* before anything is written */
    struct disk_info d;
    if (disk_info_get(id, &d)) return -19;
    struct disk_range whole = { 0, d.sectors };
    rmutex_lock(&start_lock);
    int r = -16;
    if (disk_job_state(NULL, NULL, NULL, NULL) != 1) {  /* the running job reads these */
        strlcpy(erase.label, label, sizeof(erase.label));
        erase.uid = uid;
        erase.gid = gid;
        erase.disk = id;
        erase.phase = 0;
        r = disk_job_start(id, change, DISK_ERASE, &whole, 1, erase_job, NULL);
    }
    rmutex_unlock(&start_lock);
    return r;
#else
    (void)id; (void)change; (void)label; (void)uid; (void)gid;
    return -95;
#endif
}

int disk_erase_state(struct c3_disk_job *out)
{
    uint32_t id;
    enum disk_purpose what;
    bool wrote;
    int result = 0, r = disk_job_state(&id, &result, &what, &wrote);
    if (r < 0 || what != DISK_ERASE || id != erase.disk) return -2;
    *out = (struct c3_disk_job){ .disk = id, .running = r == 1, .phase = erase.phase, .error = r == 1 ? 0 : result,
                                 .wrote = wrote };
    return 0;
}
