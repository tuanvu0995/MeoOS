/* Mounted FAT32 volumes (fs/fatvol.h, docs/system/filesystem.md "FAT32 volumes") */
#include "fatvol.h"
#include "hal.h"
#include "page.h"

static int dev_read(void *ctx, uint64_t sector, void *buf, uint32_t count)
{
    const struct blockdev *d = ctx;
    return d->read(d, sector, buf, count) ? FATREAD_EIO : 0;
}

struct fatvol *fatvol_mount(const struct blockdev *dev, int *err)
{
    struct fatvol *v = kmalloc_owner(sizeof(*v) + FATREAD_BUFFER, OWNER_KERNEL);
    *err = VE_NOMEM;
    if (!v) return NULL;
    v->dev = dev;
    struct fatread_io io = { .read = dev_read, .ctx = (void *)dev, .sector_size = dev->sector_size,
                             .sectors = dev->sectors, .max_count = dev->max_count };
    *err = fatread_open(&v->f, &io, v->buf);
    if (!*err) return v;
    kfree(v);
    return NULL;
}

void fatvol_unmount(struct fatvol *v) { kfree(v); }

int fatvol_label(const struct blockdev *dev, char *out)
{
    int r;
    struct fatvol *v = fatvol_mount(dev, &r);
    if (!v) return r;
    strlcpy(out, v->f.label[0] ? v->f.label : "USB", sizeof(v->f.label));
    fatvol_unmount(v);
    return 0;
}

void fatvol_info(const struct fatread_node *n, struct fsd_info *info)
{
    memset(info, 0, sizeof(*info));
    info->dir = n->dir;
    info->size = n->size;
    info->ino = n->id;
    info->mode = n->dir ? 0555 : 0444;
    info->atime = info->mtime = info->ctime = n->mtime;
    info->nlink = n->dir ? 0 : 1;
}

void fatvol_statfs(const struct fatvol *v, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    *block_size = v->f.spc * v->f.io.sector_size;
    *blocks = v->f.clusters;
    *used = v->f.free == ~0u ? v->f.clusters : v->f.clusters - v->f.free;
}
