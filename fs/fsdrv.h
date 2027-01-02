/* The file system on the disk, as the VFS (fs/vfs.c) sees it. Exactly one implementation is linked:
 * fs/lfs_drv.c (littlefs, the default) or fs/senfs_drv.c (SenFS), chosen with FS= at build time
 * (docs/system/filesystem.md).
 *
 * Every function is called with the VFS lock held, so an implementation needs no lock of its own and must
 * not take one. Paths are absolute and normalised ("/" or "/a/b"), and permission checks are done by the
 * caller. Results are 0 or a negative VE_* value (vfs.h) unless said otherwise. */
#pragma once
#include "vfs.h"

struct fsd_info {
    uint64_t size;                      /* 0 for a directory */
    bool     dir;
    bool     link;                      /* a symbolic link: size is the length of its target */
    bool     fifo;                      /* a named pipe: its name, owner and mode, never any data */
    bool     sock;                      /* the name of a local socket: as a named pipe */
    uint16_t uid, gid, mode;            /* permission bits including the sticky bit */
    int64_t  atime, mtime, ctime;       /* seconds since the Unix epoch, 0 = unknown */
    uint64_t ino;                       /* the file's own number for as long as the mount lasts, 0 = none; bits
                                           48 and up are 0 on the root volume and only there */
    uint32_t nlink;                     /* names of the file, 0 = unknown */
};

extern const char fsd_name[];           /* "littlefs", "senfs" */

/* Mount the file system on dev. FSD_NONE: the device does not hold this file system (nothing was written).
 * The VFS then formats it if it is entirely blank and otherwise leaves it alone and reports it. */
enum { FSD_NONE = 1 };
int  fsd_mount(const struct blockdev *dev);
/* For the driver: its own state is broken beyond use (a failed internal check). Marks the file system as
 * gone, gives the VFS lock back and ends the calling task; does not return. */
void vfs_fs_failed(void) __attribute__((noreturn));
int  fsd_format(const struct blockdev *dev);
/* For a device that is not mounted: 1 if it holds a volume of this driver's file system, also a damaged or a
 * newer one, described in `what` ("a SenFS volume of 2048 MB"); 0 if not; VE_* if it cannot be read */
int  fsd_identify(const struct blockdev *dev, char *what, size_t n);
/* True once the driver can no longer keep the disk consistent (it has then stopped writing): the VFS takes the
 * file system out of service. Asked after every call. */
bool fsd_broken(void);
/* Before power-off or reboot: every volume is left clean, the root first, then the others, whose open files are
 * committed with them. */
int  fsd_unmount(void);
/* True once a failure has made the driver give up what it had not committed: it goes on reading what it had
 * committed, and refuses writes */
bool fsd_failed(void);
int  fsd_sync(void);                    /* everything written so far is on stable storage */
/* Called about every 5 s while mounted: a driver that keeps changes in memory writes them out here. When a
 * change is durable without fsync or sync is the driver's own matter. One call for each volume, 0 (the root) to
 * VFS_VOLUMES_MAX; a number with no volume does nothing. The VFS lock is free between two calls. */
void fsd_periodic(unsigned volume);
/* The space of one volume: the one a normalised absolute path is on (the root volume where nothing else is
 * mounted), or the one of an open file or folder. */
int  fsd_statfs(const char *path, uint32_t *block_size, uint64_t *blocks, uint64_t *used);
int  fsd_fstatfs(void *file, uint32_t *block_size, uint64_t *blocks, uint64_t *used);
/* Bytes of the page pool the driver holds for its cache: they grow with use, up to the cache's size, and are
 * not given back before the unmount. Without a lock: one word. */
size_t fsd_cache_bytes(void);

int  fsd_stat(const char *path, struct fsd_info *info);
int  fsd_setmeta(const char *path, uint16_t uid, uint16_t gid, uint16_t mode);  /* VE_LOOP: another mode for a link */
/* The target of a link, ended with 0: its length. VE_INVAL: not a link. VE_NAMETOOLONG: longer than cap - 1. */
int  fsd_readlink(const char *path, char *buf, size_t cap);
/* Who a new file or folder belongs to, and its permission bits. It gets them in the step that creates it: there
 * is no state, not even after a power cut, in which it exists with others. */
struct fsd_new { uint16_t uid, gid, mode; };
int  fsd_mkdir(const char *path, const struct fsd_new *as);
/* A named pipe. The disk keeps the name and its attributes only: the data is the caller's business, and
 * fsd_open refuses the file (VE_INVAL). VE_NOTSUP where the file system cannot hold one. */
int  fsd_mkfifo(const char *path, const struct fsd_new *as);
int  fsd_mksock(const char *path, const struct fsd_new *as);    /* the same for the name of a socket */
int  fsd_symlink(const char *path, const char *target, const struct fsd_new *as);  /* VE_EXIST; VE_NOTSUP without links */
int  fsd_remove(const char *path);      /* a file or an empty directory; VE_NOTEMPTY otherwise */
int  fsd_rename(const char *from, const char *to);  /* replaces 'to' if it exists, atomically */
int  fsd_link(const char *from, const char *to);    /* a second name for a regular file; VE_PERM where none can be */

/* Files. flags: VO_*. The handle is allocated by open and freed by close. VE_LOOP: the path names a link, which
 * is not opened as a file. */
/* as: for the file that VO_CREAT makes; an existing file keeps what it has. NULL without VO_CREAT. */
int  fsd_open(void **file, const char *path, int flags, const struct fsd_new *as);
int  fsd_close(void *file);
int  fsd_read(void *file, void *buf, uint32_t n);           /* bytes read, 0 at the end */
int  fsd_write(void *file, const void *buf, uint32_t n);    /* bytes written */
int  fsd_seek(void *file, int64_t off, int whence, uint64_t *pos);   /* whence: VS_SET, VS_CUR, VS_END */
int  fsd_fstat(void *file, struct fsd_info *info);    /* size, owner and mode of an open file */
/* Sets the access and modification time, in nanoseconds since the Unix epoch (0 = unknown, as in now_ns of a clock
 * that was not set); NULL leaves that time, and at most one of the two is NULL. The change time follows by itself.
 * The times set here must last: data of the file that the driver still holds back must not move mtime later.
 * A path that names a link changes the link's own times. VE_NOTSUP: the file system keeps no times (littlefs).
 * The second form is for an open file, also one whose name is gone. */
int  fsd_set_times(const char *path, const int64_t *atime_ns, const int64_t *mtime_ns);
int  fsd_fset_times(void *file, const int64_t *atime_ns, const int64_t *mtime_ns);
bool fsd_handle_meta(void);      /* are owner and mode kept by handle? Where not, the VFS goes by the path */
int  fsd_fchmod(void *file, uint16_t mode);           /* VE_INVAL: the driver cannot */
int  fsd_fchown(void *file, uint16_t uid, uint16_t gid);  /* as fsd_fchmod() */
int  fsd_truncate(void *file, uint64_t size);         /* shorter, or longer with zeros */
int  fsd_fsync(void *file);             /* this file's data and size are on stable storage */

/* Further volumes (SenFS only). Every path function above works on the volume whose mount point the path is at
 * or below; the root volume holds the rest. The folder `at` exists on the root volume and is hidden while the
 * volume is mounted. fsd_failed, fsd_identify and fsd_format are about the root volume alone.
 * A file's id and number are unique across the volumes. A rename from one to another is VE_XDEV, a clone
 * VE_NOTSUP, and removing or renaming a mount point or a folder that holds one VE_BUSY. */
int  fsd_volume_mount(const struct blockdev *dev, const char *at);   /* VE_NOMEM, VE_NOTSUP, VE_INVAL: no volume */
int  fsd_volume_unmount(const char *at);        /* VE_BUSY while a handle of it is open */

/* Mapped files (fs/pagecache.c). The id of an open file is its own for as long as this mount lasts; 0: this
 * driver's files cannot be mapped, and the three others are then never called. */
uint64_t fsd_file_id(void *file);
int  fsd_map_open(void **map, void *file);  /* a second handle on the same file; fsd_close() frees it.
                                               It keeps a file that loses its name, as any handle does */
int  fsd_pread(void *map, uint64_t off, void *buf, uint32_t n);    /* at off, the position untouched: bytes read,
                                                                      short only at the end of the file */
int  fsd_pwrite(void *map, uint64_t off, const void *buf, uint32_t n);  /* 0 or VE_*; a page of a mapping */
/* Make [dst_off, +len) of one open file share the blocks of another's [src_off, +len). Offsets are multiples of
 * 4096, and so is len unless the range ends at the source's end and at or beyond the destination's: else VE_INVAL.
 * VE_NOTSUP: this driver cannot share blocks. */
int  fsd_clone(void *dst, uint64_t dst_off, void *src, uint64_t src_off, uint64_t len);
bool fsd_linked(void *map);                 /* does the file still have a name? */

/* Directories. readdir: 1 = an entry (never "." or ".."), 0 = end. name has VNAME_MAX bytes. */
int  fsd_opendir(void **dir, const char *path);
int  fsd_readdir(void *dir, char *name, struct fsd_info *info);
int  fsd_closedir(void *dir);
/* The names in this folder are on stable storage, and with them whatever else its volume has not committed */
int  fsd_fsyncdir(void *dir);
/* The mount point of the volume a path is on: "/" or what fsd_volume_mount() got. Valid until that unmount. */
const char *fsd_mount_point(const char *path);

/* The check behind vfs_scrub_*() (vfs.h), with the same results. fsd_unmount() and fsd_volume_unmount() end it. */
int  fsd_scrub_start(const char *at);
int  fsd_scrub_step(unsigned budget, bool *done, struct vfs_scrub_stats *stats);
void fsd_scrub_end(void);
