/* Virtual filesystem: the disk's file system at /, plus the virtual /proc, /dev and /bin */
#pragma once
#include "kernel.h"
struct blockdev;

/* Bytes of a path and of a name, the final 0 included. A longer one fails with VE_NAMETOOLONG. Kernel code keeps
 * paths in heap buffers (pathbuf.h), never on a stack. */
#define VPATH_MAX 1024
#define VNAME_MAX 256

/* VO_EXCL with VO_CREAT: fail with VE_EXIST if the name exists (checked and created under one lock) */
enum { VO_READ = 1, VO_WRITE = 2, VO_CREAT = 4, VO_TRUNC = 8, VO_APPEND = 16, VO_EXCL = 32 };
/* VT_LINK: a symbolic link, reported as itself: nothing follows one. Only a disk written from a host holds them. */
/* VT_FIFO: a named pipe: a name, owner, mode and times on the disk, never any data (SenFS only). */
enum { VT_FILE = 1, VT_DIR = 2, VT_DEV = 3, VT_LINK = 4, VT_FIFO = 5, VT_SOCK = 6 };
enum { VS_SET = 0, VS_CUR = 1, VS_END = 2 };        /* vfs_seek */

/* Errors are negative errno values, as on Unix */
enum { VE_PERM = -1, VE_NOENT = -2, VE_IO = -5, VE_BADF = -9, VE_NOMEM = -12, VE_ACCES = -13, VE_BUSY = -16, VE_EXIST = -17,
       VE_XDEV = -18, VE_NODEV = -19, VE_NOTDIR = -20, VE_ISDIR = -21, VE_INVAL = -22, VE_MFILE = -24, VE_NOSPC = -28,
       VE_TXTBSY = -26, VE_ROFS = -30, VE_MLINK = -31, VE_NAMETOOLONG = -36, VE_NOTEMPTY = -39, VE_LOOP = -40, VE_NOTSUP = -95 };

/* mode holds the Unix permission bits (rwxrwxrwx plus sticky 01000) */
/* File sizes and positions are 64-bit everywhere; one read or write moves at most 2 GB */
/* Times are seconds since 1970-01-01 UTC plus nanoseconds. 0 seconds means unknown: the file system keeps no
 * times (littlefs), or the clock was not set when the file was written. */
struct vstat {
    uint64_t size;
    int64_t  atime, mtime, ctime;       /* last access (set at creation only), last change of the contents, of the inode */
    uint32_t atime_ns, mtime_ns, ctime_ns;
    uint8_t  type;
    uint16_t uid, gid, mode;
    uint32_t nlink;                     /* names of the file: 1 for anything but a hard-linked file (0 = unknown) */
};
struct vdirent { char name[VNAME_MAX]; uint64_t size; uint8_t type; uint16_t uid, gid, mode; };
/* rust/meokit/src/fs.rs declares both structs too and asserts these sizes: change all of them together */
_Static_assert(sizeof(struct vstat) == 56 && sizeof(struct vdirent) == 272, "layout shared with programs");

void vfs_init(void);                    /* find the disk; before multitasking */
void vfs_mount_root(void);              /* mount its file system; from the init task */
int  vfs_resolve(const char *path, char *out);     /* absolute, normalized path (VPATH_MAX bytes) */
/* The absolute path of `path` (relative to `cwd`) with no symbolic link in it, in out (VPATH_MAX bytes):
 * links are followed, ".." means the real parent. Nothing in this system calls it yet (docs/system/links-design.md).
 * A path to an existing entry with no link, "." or ".." is taken as it is, without asking for search permission:
 * the operation that follows asks. Do not use the result to learn whether something exists.
 * flags: VFS_*. closed (may be NULL) is asked about a link's own path before the link is followed and, when it
 * answers true, the call fails with VE_ACCES; it is asked under the file system's lock and must not block.
 * On any failure out still holds the whole path, resolved as far as res->resolved bytes and taken as text
 * after that: a permission check runs on it before the caller reports the error.
 * VE_LOOP: more than VFS_LINKS_MAX links. VE_NAMETOOLONG: the result, or what is left to walk after a link,
 * does not fit. */
/* VFS_NO_LINKS: a link that would be followed makes the call fail with VE_LOOP */
enum { VFS_FOLLOW_LAST = 1, VFS_MISSING_LAST_OK = 2, VFS_WANT_DIR = 4, VFS_NO_LINKS = 8 };
#define VFS_LINKS_MAX 40
struct vfs_closed { bool (*closed)(void *ctx, const char *link); void *ctx; };
struct vfs_resolved {
    uint16_t resolved;                  /* bytes at the start of out that were walked */
    bool     closed_link;               /* refused because of a link in a closed place */
};
int  vfs_realpath(const char *cwd, const char *path, unsigned flags, const struct vfs_closed *closed, char *out,
                  struct vfs_resolved *res);
int  vfs_chdir(const char *path);
int  vfs_open(const char *path, int flags);
/* The same; a file that it creates gets this mode from the start instead of 0644 */
int  vfs_create(const char *path, int flags, uint16_t mode);
int  vfs_read(int fd, void *buf, uint32_t n);
int  vfs_write(int fd, const void *buf, uint32_t n);
/* Counters for caches of what rarely changes. The first moves with every change to /etc/passwd (before the
 * change is visible, so a copy read under an older number must be read again); the second with every removal or
 * rename of any file or folder. */
uint32_t vfs_passwd_generation(void);
uint32_t vfs_tree_generation(void);
/* The operations and the object behind a descriptor of a device file (devfile.h), NULL for anything else */
struct fdops;
const struct fdops *vfs_devfile(int fd, void **obj);
/* The file or folder of an open descriptor. vfs_node(): a number that every open descriptor of it shares, 0 for
 * what is not on the disk. vfs_path(): where it is now, renames followed; VE_NOENT once it is removed. */
uint32_t vfs_node(int fd);
int  vfs_path(int fd, char *out);              /* VPATH_MAX bytes */
/* While held, nothing is removed or renamed: for a path made from vfs_path() until it has been used.
 * vfs_names_release() gives back what the calling task holds, and does nothing if it holds nothing. */
void vfs_names_hold(void);
void vfs_names_release(void);
bool vfs_names_held(void);                     /* by the calling task: it must not touch user memory (proc.h) */
int  vfs_share(int fd);                        /* one more holder: closed by the last vfs_close(); 0 or VE_* */
int  vfs_close(int fd);
int  vfs_stat(const char *path, struct vstat *st);
/* A whole regular file of 1 to max bytes, for firmware and the like: in *out (kmalloc_owner(*len, owner)) and
 * *len. VE_NOENT: no such file, or no regular file; VE_INVAL: empty or larger than max; VE_NOMEM; VE_IO. */
int  vfs_load(const char *path, size_t max, int owner, uint8_t **out, size_t *len);
/* The same with the file's number (st_ino), 0 where there is none. It is not part of struct vstat, whose layout
 * programs share. Files of /proc, /dev and /bin have numbers that no file on the disk has. */
/* `path` (relative to cwd) as text, absolute and normalised, in out (VPATH_MAX bytes): false when only the walk
 * can say where it leads (a "." or "..", a "/" at the end, too long) or it is not on the disk. Nothing is looked
 * up. A vfs_ operation on the result succeeds only if no name of it is a link, so that the text is then the
 * resolved path (docs/system/links-design.md, section 3). */
bool vfs_plain_path(const char *cwd, const char *path, char *out);
/* The target of the link at this path (resolved: nothing is followed), ended with 0: its length. VE_INVAL: not a
 * link. VE_NAMETOOLONG: it does not fit. */
int  vfs_readlink(const char *path, char *buf, size_t cap);
int  vfs_stat_ino(const char *path, struct vstat *st, uint64_t *ino);
int  vfs_opendir(const char *path);
int  vfs_readdir(int fd, struct vdirent *de);       /* 1 = entry, 0 = end, <0 = error */
int  vfs_readdir_ino(int fd, struct vdirent *de, uint64_t *ino);    /* with the number vfs_stat_ino() gives */
int  vfs_mkdir(const char *path);                   /* mode 0755 */
int  vfs_mkdir_mode(const char *path, uint16_t mode);
/* A folder for somebody else, theirs from the moment it exists; root only (VE_ACCES) */
int  vfs_mkdir_as(const char *path, uint16_t uid, uint16_t gid, uint16_t mode);
int  vfs_remove(const char *path);                  /* file or empty directory */
int  vfs_remove_type(const char *path, int type);   /* VT_FILE: not a directory; VT_DIR: an empty one only */
int  vfs_rename(const char *from, const char *to);   /* replaces 'to' if it exists */
/* flags: VR_NOREPLACE = fail with VE_EXIST if 'to' exists (checked under the lock that does the rename) */
enum { VR_NOREPLACE = 1 };
int  vfs_rename2(const char *from, const char *to, int flags);
/* A second name `to` for the regular file `from`, on the same volume (VE_XDEV otherwise). Its owner or root only
 * (VE_PERM); VE_EXIST if `to` is there. The caller checks the permissions of both paths (sandbox rule in
 * proc/syscall.c sys_linkat). */
int  vfs_link(const char *from, const char *to);
int  vfs_chmod(const char *path, uint16_t mode);
/* The same for an open file. Only through a descriptor that the caller itself opened for writing and never passed
 * on (vfs_share()): the checks of the path were made for that opener. VE_ACCES otherwise, and for another user's
 * file; VE_INVAL on a file system
 * that cannot do it (littlefs). */
int  vfs_fchmod(int fd, uint16_t mode);
/* The owner of the open file, under the same terms; only root gives a file to another. */
int  vfs_fchown(int fd, uint16_t uid, uint16_t gid);
int  vfs_chown(const char *path, uint16_t uid, uint16_t gid);
/* Access and modification time, as utimensat() sets them. nsec is below 1000000000, or VTIME_NOW (the time of the
 * call; sec is ignored) or VTIME_OMIT (leave this time; sec is ignored); anything else is VE_INVAL. With both
 * omitted nothing is looked at and the result is 0. Both "now": the owner, root, or whoever may write the file
 * (VE_ACCES). Anything else: the owner or root (VE_PERM). A time the file system cannot count in 64-bit
 * nanoseconds (years 1678 to 2262) becomes the nearest one it can. VE_NOTSUP on littlefs.
 * The path form follows nothing, as the other calls here: a path that names a link sets the link's own times.
 * A time set here is overwritten if what shared mappings had written is written back afterwards: the caller does
 * proc_writeback_all() (proc.h) first, as for vfs_copy(). */
struct vfs_time { int64_t sec; uint32_t nsec; };
#define VTIME_NOW  ((1u << 30) - 1u)    /* Linux's UTIME_NOW and UTIME_OMIT */
#define VTIME_OMIT ((1u << 30) - 2u)
int  vfs_utimens(const char *path, struct vfs_time atime, struct vfs_time mtime);
/* For an open file, also one that was removed: only through a descriptor opened for writing (VE_ACCES). A time
 * other than "now" for both needs the descriptor to be the caller's own and never passed on, as vfs_fchmod(). */
int  vfs_futimens(int fd, struct vfs_time atime, struct vfs_time mtime);
/* As the two above, with -1 to keep one of the ids: what the system calls take */
int  vfs_set_owner(const char *path, int uid, int gid);
int  vfs_fset_owner(int fd, int uid, int gid);
/* Is the last name of path "." or "..", with or without "/" after it? Such a path does not name an entry that can
 * be removed or moved: behind a link it would be the target or its parent. */
bool vfs_dot_name(const char *path);
/* The space of the system volume; of the volume a resolved path is on; of the volume of an open descriptor
 * (the system volume for one that is of no file on a disk). Who calls _at() has checked the path: the figures
 * tell about that volume. */
int  vfs_statfs(uint32_t *block_size, uint64_t *blocks, uint64_t *used);
int  vfs_statfs_at(const char *path, uint32_t *block_size, uint64_t *blocks, uint64_t *used);
int  vfs_fstatfs(int fd, uint32_t *block_size, uint64_t *blocks, uint64_t *used);
/* Durability. vfs_fsync: the file's data and size are on stable storage when it returns 0; for a folder (from
 * vfs_opendir), the names in it, and so a rename into it. vfs_sync: the same for everything written so far.
 * Both fail (VE_IO) if the device could not flush. */
int  vfs_fsync(int fd);
int  vfs_sync(void);
/* Erase the disk and make a new file system on it. Only for a disk that was not mounted at boot because it
 * holds something else (the boot log says so); root only. VE_EXIST if a file system is mounted. A disk that holds
 * a recognised volume (SenFS, also damaged or newer; littlefs) or cannot be read is erased only with
 * lose_volume; else VE_NOTEMPTY and `found` says what it holds. */
int  vfs_format_disk(bool lose_volume, char *found, size_t n);
/* Why the disk is not used, in a few words for the user; NULL if it is mounted or there is none */
const char *vfs_disk_problem(void);
void vfs_shutdown(void);                /* unmount cleanly, keep everybody out; only before power-off or reboot */
/* ---- named pipes (docs/system/filesystem.md, "Named pipes") ----
 * The disk holds only the name; the bytes go through a pipe of the caller's, known by the key { dev, ino }. The
 * VFS counts the opens of a key and remembers the file's owner, mode and times, also after it loses its names.
 * A key never comes to mean another file, and a volume with a counted open cannot be unmounted (VE_BUSY). */
int  vfs_mkfifo(const char *path, uint16_t mode);   /* VE_EXIST; VE_NOTSUP where the file system has no pipes */
/* The name of a local socket (proc/unix.c): a file that only bind() makes and connect() looks up */
int  vfs_mksock(const char *path, uint16_t mode);
/* A symbolic link at path with this target text, stored as given (docs/system/links-design.md). VE_EXIST, VE_NOTSUP where
 * the file system has no links. Nothing is checked about the target: a link gives no access of its own. */
int  vfs_symlink(const char *target, const char *path);
struct vfs_fifo { uint32_t dev; uint64_t ino; };
#define VFS_IS_FIFO (-1000)             /* not an errno value */
/* As vfs_create(), for a caller that can open a pipe (open(2)). For a named pipe it returns VFS_IS_FIFO: no
 * descriptor was made, *fifo is filled in, the open is counted, and this task holds no lock of the VFS (also not
 * vfs_names_hold()), so it may block. The caller gives the count back with one vfs_fifo_put(): on the last release
 * of what it opened, or when it could not open it. vfs_open() and vfs_create() give VE_NOTSUP for a pipe. */
int  vfs_create_or_fifo(const char *path, int flags, uint16_t mode, struct vfs_fifo *fifo);
void vfs_fifo_put(uint32_t dev, uint64_t ino);
/* fstat() of an open pipe; VE_NOENT: no open of this key is counted */
int  vfs_fifo_stat(uint32_t dev, uint64_t ino, struct vstat *st);
/* Where the file of an open pipe is now, as vfs_path(): VPATH_MAX bytes. VE_NOENT: it has no name left, or only one
 * that nobody has opened it by. */
int  vfs_fifo_path(uint32_t dev, uint64_t ino, char *out);
/* What fchmod(), fchown() and futimens() change: -1 and VTIME_OMIT keep what there is. */
struct vfs_attr { int mode, uid, gid; struct vfs_time atime, mtime; };
/* The same for an open pipe that has lost its last name, with the checks of the calls by path: only fstat() still
 * tells. VE_NOENT: it has a name, and is changed by it. */
int  vfs_fifo_change(uint32_t dev, uint64_t ino, const struct vfs_attr *a);
#ifdef C3_TESTS
int  vfs_fifo_counted(void);            /* opens counted now, of all pipes (user/tests/fifotest.c) */
#endif

bool vfs_mounted(void);                 /* false: only /proc, /dev and /bin exist */
const char *vfs_fsname(void);          /* "littlefs" */
void vfs_close_owner(int task_id);
/* Move the position of an open file and return the new position (or a negative VE_*). whence: VS_SET, VS_CUR,
 * VS_END. A position past the end is allowed; writing there makes the gap read as zeros. */
int64_t vfs_seek(int fd, int64_t off, int whence);
int  vfs_fstat(int fd, struct vstat *st);
int  vfs_fstat_ino(int fd, struct vstat *st, uint64_t *ino);
/* The number of a device file (devfile.h) whose 'ino' a stat call of this file system gave; 0: it has none */
uint32_t vfs_device_number(uint64_t ino);
/* The folders of installed code, which no sandboxed app can write into: /data/apps, /lib and /usr/lib.
 * vfs_code_path(): does this resolved path (vfs_resolve) lie in one? vfs_code_file(): was this descriptor's file
 * in one when it was opened? */
bool vfs_code_path(const char *abs);
bool vfs_code_file(int fd);
/* Where an open file keeps count of the write-back errors it has been told of (pagecache_error_of) */
uint32_t *vfs_wb_seen(int fd);
/* One more holder for the time of a call, without giving up ownership as vfs_share() does; end with vfs_close() */
int  vfs_hold(int fd);
/* Copy between two open files of the disk at given places, the positions untouched: blocks are shared where the
 * alignment allows it. Returns the bytes done, which may be fewer than len (call again), or VE_*: VE_NOTSUP where
 * the file system cannot, VE_INVAL for overlapping ranges of one file. clone: all of len as shared blocks or
 * VE_INVAL. What shared mappings have written must have been written back first (proc_writeback_all()). */
int64_t vfs_copy(int in, uint64_t off_in, int out, uint64_t off_out, uint64_t len, bool clone);
int  vfs_truncate(int fd, uint64_t size);            /* shorter, or longer with zeros */
int  vfs_allocate(int fd, uint64_t end);             /* longer with zeros if shorter than end; never shorter */
const char *vfs_strerror(int err);

/* ---- other disks (docs/system/disks-design.md 4.3) ----
 * A SenFS volume of another disk mounted at /volumes/<name>. dev stays valid until the unmount returns 0.
 * name: the label; where it cannot be a folder name "disk" is used, and on a clash " 2", " 3" follow. at
 * (VPATH_MAX bytes) gets the mount point. VE_NOMEM: VFS_VOLUMES_MAX are mounted or no memory, VE_NOTSUP:
 * littlefs. A rename between volumes fails with VE_XDEV. */
#define VFS_VOLUMES_MAX 3               /* besides / */
int  vfs_mount_volume(const struct blockdev *dev, const char *name, char *at);
/* VE_BUSY: an open or mapped file of it, or a task's working directory inside */
int  vfs_unmount_volume(const char *at);
/* A disk appeared (there) or left: tells who watches /volumes, as an entry ".disk-<id>" that is made or removed.
 * No such entry exists; it only says to ask for the disks again. Task context, takes fsnotify's mutex only. */
void vfs_disk_event(uint32_t id, bool there);
/* The mount point of the volume an absolute, normalised path is on, into mount (VPATH_MAX bytes) */
void vfs_mount_point(const char *path, char *mount);

/* ---- check of a mounted volume (docs/system/disks-design.md 4.4) ----
 * One at a time: verifies every tree node and data block of the volume mounted at `at` ("/" or a mount point) and
 * repairs nothing. The caller steps it, so that other file calls get the lock in between. */
struct vfs_scrub_stats { uint64_t nodes, blocks, bad_nodes, bad_blocks; };
int  vfs_scrub_start(const char *at);       /* VE_NOENT: nothing mounted there, VE_BUSY, VE_NOTSUP, VE_NOMEM */
/* At most `budget` block reads; done: everything was looked at. VE_NOENT: the volume was unmounted, which ends the
 * check. VE_NOMEM: nothing happened, try again. Other errors: a part could not be verified. */
int  vfs_scrub_step(unsigned budget, bool *done, struct vfs_scrub_stats *stats);
void vfs_scrub_end(void);

/* /proc */
int  proc_count(void);
const char *proc_name(int i);
int  proc_find(const char *name);
bool proc_may_open(int i);                         /* may the current process read file i? */
int  proc_size(int i);                             /* buffer that holds file i in full */
int  proc_generate(int i, char *buf, int max);
