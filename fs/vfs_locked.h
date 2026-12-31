/* Steps on the disk's file system for kernel code that must do several of them with nobody in between
 * (fs/trash.c). Private to fs/; implemented at the end of fs/vfs.c.
 *
 * Rules: call vfs_lock(), then any of the vfsl_ functions, then vfs_unlock(). The lock is the one every
 * vfs_ call takes and it is not recursive, so no vfs_ function may be called while it is held. Paths are
 * absolute, normalized (vfs_resolve) and on the disk (vfsl_on_disk). Only vfsl_may_move checks the rights of
 * the calling task: the others act as the kernel. Results are 0 or a negative errno value (VE_*). */
#pragma once
#include "vfs.h"

void vfs_lock(void);
void vfs_unlock(void);
/* The lock of the file system alone, for the page cache, which works on inodes and never on names. A page fault
 * takes it with the memory lock held, while a thread that holds names may be waiting for that memory lock to copy
 * to user memory: a fault that also asked for the names would never get them. */
void vfs_lock_io(void);
void vfs_unlock_io(void);

bool vfsl_on_disk(const char *abs);                 /* not /proc, /dev or /bin, and a file system is mounted */
/* The driver's handle of an open file of the disk, NULL for anything else, and the VO_READ and VO_WRITE that a
 * mapping of it may have */
void *vfsl_file(int fd, int *mode);
/* The mount point of the volume abs is on, into mount (VPATH_MAX bytes) */
void vfsl_mount_point(const char *abs, char *mount);
int  vfsl_stat(const char *abs, struct vstat *st);  /* the entry itself: a link would not be followed */
/* May the calling task move this entry out of its directory? The rule for removing an entry (search on the
 * way, write and search on the directory, the sticky rule), and for a directory also write and search on the
 * directory itself, as Unix asks before a directory gets a new parent. abs is changed and restored. */
int  vfsl_may_move(char *abs);
int  vfsl_mkdir(const char *abs, uint16_t uid, uint16_t gid, uint16_t mode);
int  vfsl_chmod(const char *abs, uint16_t mode);    /* the permission bits; the owner stays */
/* Create a file that must not exist (VE_EXIST) with this content. When it returns 0 the content and the
 * name are on the disk; on any failure nothing of the file is left. */
int  vfsl_create(const char *abs, const void *data, uint32_t n, uint16_t uid, uint16_t gid, uint16_t mode);
int  vfsl_rename(const char *from, const char *to); /* replaces a file at `to`: look first */
int  vfsl_remove(const char *abs);                  /* file or empty directory */
