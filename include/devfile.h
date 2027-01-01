/* devfile.h - device files: the names under /dev (fs/devfile.c). A driver registers the operations once; the
 * file system and the system calls do the rest. */
#pragma once
#include "fdops.h"

#define DEVFILE_MAX 16          /* device files, those built in (null, zero, full, random, urandom) included */

struct devfile {
    const char *name;           /* relative to /dev */
    const struct fdops *ops;
    void *ctx;
    int perm;                   /* PERM_* (perm.h) a sandboxed process needs to open it; 0: none */
    uint32_t number;            /* DEV_NUMBER(): st_rdev, by which programs written for Linux know a device; 0: none */
};

/* Linux's number of a device (Documentation/admin-guide/devices.txt), as its stat structures hold it. Both below 256. */
#define DEV_NUMBER(major, minor)    ((uint32_t)(major) << 8 | (uint32_t)(minor))

/* Add /dev/<name>. name, ops and ctx must stay valid for ever; there is no way to remove a device file. May be
 * called from any task. 0, VE_EXIST (the name is taken), VE_NOSPC (DEVFILE_MAX) or VE_INVAL (no name, a '/',
 * or too long for a directory entry).
 *
 * The operations, all optional: open() makes the object of one open (without it the object is ctx); close()
 * releases it with the last descriptor, also when the process died, so it must not wait for long; read(),
 * write(), ioctl() (processes only), nonblock() and poll() are those of fdops.h. read or write that is NULL
 * gives VE_INVAL. */
int devfile_register(const char *name, const struct fdops *ops, void *ctx, int perm, uint32_t number);

/* For the file system */
const struct devfile *devfile_find(const char *name);       /* NULL: no such device file */
const struct devfile *devfile_at(int index);                /* NULL past the last one */
