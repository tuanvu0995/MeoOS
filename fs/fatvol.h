/* A FAT32 volume mounted read-only next to the SenFS ones: what fs/senfs_drv.c asks of lib/fatread.c.
 * Called with the VFS lock held, as the whole driver. Errors are VE_*. */
#pragma once
#include "fatread.h"
#include "fsdrv.h"

struct fatvol {
    struct fatread f;
    const struct blockdev *dev;
    uint8_t buf[];                              /* FATREAD_BUFFER bytes */
};

/* NULL with *err: VE_INVAL (no FAT32 volume), VE_NOMEM or VE_IO */
struct fatvol *fatvol_mount(const struct blockdev *dev, int *err);
void fatvol_unmount(struct fatvol *v);
/* The label of the FAT32 volume on dev into out (12 bytes), "USB" if it has none; 0 or as fatvol_mount() */
int fatvol_label(const struct blockdev *dev, char *out);
/* Everybody reads, nobody writes: files 0444, folders 0555, both root's */
void fatvol_info(const struct fatread_node *n, struct fsd_info *info);
void fatvol_statfs(const struct fatvol *v, uint32_t *block_size, uint64_t *blocks, uint64_t *used);
