/* Mounted volumes of other disks (docs/system/disks-design.md 4.3): which partition of which disk is where. The list of
 * disks gives the view (disk_volume_open(), which decides whether it can be written); the VFS mounts it. */
#include "kernel.h"
#include "ksync.h"
#include "disks.h"
#include "disk_service.h"
#include "gpt.h"
#include "vfs.h"
#include "proc.h"
#ifdef CONFIG_SENFS
#include "senfs.h"
#include "../fs/fatvol.h"
#endif

#define MOUNTS VFS_VOLUMES_MAX
#define RETRY_MS 500            /* how soon a pulled disk's volume that is still in use is tried again */

static struct mounted {
    bool used;
    uint32_t id, part;
    struct disk_volume volume;
    char at[VPATH_MAX];
} mounts[MOUNTS];
static struct rmutex lock = RMUTEX_INIT;
static sem_t left;              /* a disk was removed: watch_task() has something to do */
static volatile bool watching;

static struct mounted *find(uint32_t id, uint32_t part)
{
    for (unsigned i = 0; i < MOUNTS; i++)
        if (mounts[i].used && mounts[i].id == id && mounts[i].part == part) return &mounts[i];
    return NULL;
}

static int drop(struct mounted *m)
{
    int r = vfs_unmount_volume(m->at);
    if (r != VE_BUSY) {         /* any other error: it is unmounted, though its last changes may be lost */
        disk_volume_close(&m->volume);
        m->used = false;
    }
    return r;
}

/* Volumes whose disk was pulled out are let go as soon as nothing uses them; true: one is still in use */
static bool prune(void)
{
    bool busy = false;
    for (unsigned i = 0; i < MOUNTS; i++)
        if (mounts[i].used && disk_volume_gone(&mounts[i].volume) && drop(&mounts[i]) == VE_BUSY) busy = true;
    return busy;
}

/* Lets the volumes of a disk that left go at once. This is a task of its own because a driver removes a disk
 * while it holds its own locks (usb_lock()), and unmounting takes the file system lock, which is held over calls
 * into that driver. What still uses such a volume (a file, a mapping, a working folder) says nothing when it
 * stops, so it is tried again until it does. */
static void watch_task(void *arg)
{
    (void)arg;
    bool busy = false;
    for (;;) {
        if (busy) sem_wait_timeout(&left, RETRY_MS);
        else sem_wait(&left);
        rmutex_lock(&lock);
        busy = prune();
        rmutex_unlock(&lock);
    }
}

void disk_mounts_init(void)
{
    sem_init(&left, 0);
    /* the stack of a system call, which is what an eject runs on */
    if (task_create("disk-mounts", watch_task, NULL, PROC_KSTACK, 3, NULL) < 0)
        kprintf("[disks] no task for pulled disks: their volumes are let go at the next disk call\n");
    else watching = true;
}

void disk_mounts_left(void)
{
    if (watching) sem_post(&left);
}

#ifdef CONFIG_SENFS
/* The sectors of partition 'part' (from 1, 0: the whole disk) */
static int range_of(uint32_t id, uint32_t part, uint64_t *first, uint64_t *count)
{
    struct disk_scan *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    struct disk_info d;
    int r = !s || !t ? -12 : disk_info_get(id, &d) ? -19 : disk_inspect(id, s, t);
    if (!r) {
        r = -22;
        if (!part && s->table == SCAN_NO_TABLE) {
            *first = 0;
            *count = d.sectors;
            r = 0;
        }
        for (unsigned i = 0; part && i < s->nparts; i++)
            if (part == (s->table == SCAN_GPT ? t->part[i].slot + 1 : i + 1)) {
                *first = s->part[i].first;
                *count = s->part[i].sectors;
                r = 0;
                break;
            }
    }
    kfree(t);
    kfree(s);
    return r;
}

static int sb_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    const struct blockdev *d = ctx;
    uint32_t spb = 4096u / d->sector_size;
    return d->read(d, block * spb, buf, count * spb) ? SENFS_ERR_IO : 0;
}
static uint64_t sb_size(void *ctx)
{
    const struct blockdev *d = ctx;
    return d->sectors / (4096u / d->sector_size);
}
static void *lib_alloc(void *ctx, size_t n) { (void)ctx; return kmalloc_owner(n, OWNER_KERNEL); }
static void lib_free(void *ctx, void *p) { (void)ctx; kfree(p); }

/* The label of the SenFS or FAT32 volume on this view into out (32 bytes); -EINVAL: there is neither */
static int label_of(struct blockdev *dev, char *out)
{
    if (!dev->sector_size || 4096u % dev->sector_size) return -22;
    struct senfs_bdev b = { .read = sb_read, .size = sb_size, .ctx = dev, .max_blocks = 1 };
    struct senfs_mem m = { .alloc = lib_alloc, .free = lib_free };
    struct senfs_probe_info p;
    if (senfs_probe(&b, &m, &p)) return -5;
    if (p.kind != SENFS_PROBE_SENFS) {
        int r = fatvol_label(dev, out);         /* 12 bytes; -22: not FAT32 either */
        if (!r) dev->flags |= BLK_READONLY;     /* FAT32 is only read: say so to whoever lists the volume */
        return r;
    }
    strlcpy(out, p.label, 32);
    return 0;
}
#endif

int disk_mount(uint32_t id, uint32_t part)
{
#ifdef CONFIG_SENFS
    rmutex_lock(&lock);
    prune();
    struct mounted *m = NULL;
    for (unsigned i = 0; i < MOUNTS && !m; i++)
        if (!mounts[i].used) m = &mounts[i];
    uint64_t first = 0, count = 0;
    int r = find(id, part) ? -16 : !m ? -12 : range_of(id, part, &first, &count);
    if (!r) r = disk_volume_open(id, first, count, &m->volume);
    if (!r) {
        char label[32];
        r = label_of(&m->volume.dev, label);
        if (!r) r = vfs_mount_volume(&m->volume.dev, label, m->at);
        if (r) disk_volume_close(&m->volume);
        else {
            m->used = true;
            m->id = id;
            m->part = part;
            disk_set_ejected(id, false);
        }
    }
    rmutex_unlock(&lock);
    return r;
#else
    (void)id; (void)part;
    return -95;
#endif
}

int disk_unmount(uint32_t id, uint32_t part)
{
    rmutex_lock(&lock);
    struct mounted *m = find(id, part);
    int r = m ? drop(m) : -22;
    if (m && !m->used) disk_set_ejected(id, true);
    prune();
    rmutex_unlock(&lock);
    return r;
}

bool disk_volume_at(unsigned n, struct c3_volume *out)
{
    rmutex_lock(&lock);
    prune();
    const struct mounted *m = NULL;
    for (unsigned i = 0; i < MOUNTS && !m; i++)
        if (mounts[i].used && !n--) m = &mounts[i];
    if (m) {
        *out = (struct c3_volume){ .disk = m->id, .part = m->part,
                                   .flags = (m->volume.dev.flags & BLK_READONLY) ? C3_VOLUME_READONLY : 0 };
        strlcpy(out->at, m->at, sizeof(out->at));
    }
    rmutex_unlock(&lock);
    return m;
}

bool disk_mount_path(uint32_t id, uint32_t part, char *out, size_t n)
{
    rmutex_lock(&lock);
    prune();
    struct mounted *m = find(id, part);
    if (m) strlcpy(out, m->at, n);
    rmutex_unlock(&lock);
    return m;
}
