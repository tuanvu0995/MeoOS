/* littlefs as the file system on the disk (fs/fsdrv.h): the block cache below it and the mapping of the
 * VFS calls. littlefs has no owners or modes of its own, so they live in a custom attribute. */
#include "fsdrv.h"
#include "lfs.h"
#include "pathbuf.h"

#define FS_INLINE   256         /* files up to this size live in their directory entry (the limit of older builds) */
#define FS_LOOKAHEAD_MAX (1u << 20)    /* bytes of allocator bitmap: 1 MB covers a 32 GB disk in one walk */

const char fsd_name[] = "littlefs";
static lfs_t lfs;

/* ---- block device ---- */
static const struct blockdev *dev;

/* Block cache between littlefs and the device. littlefs re-reads the same few metadata blocks for every
 * path lookup, a few bytes at a time, and on a disk each of those reads is a request to the device.
 * The cache keeps whole blocks in RAM and is write-through: a program or erase goes to the device before
 * the call returns, exactly as without the cache, so what is on the disk after a power cut is unchanged.
 * A cached block always equals the device (the file system is the only writer of its blocks); an entry
 * whose device write failed is dropped. One consequence: when littlefs reads back what it just wrote, it
 * sees the cache, so it no longer notices a device that stores something else than it was given without
 * reporting an error (worn flash). Devices like that need the cache bypassed for that check. */
#define BC_BLOCKS   64
#define BC_NONE     0xFFFFFFFFu
#define FS_BLOCK    4096u               /* littlefs block = cache block; a whole number of device sectors */
static struct { uint32_t block, used; } bc[BC_BLOCKS];
static uint32_t spb;                    /* sectors per block */
static uint8_t *bc_data;
static uint32_t bc_clock;

/* The cached copy of a block; load: read it from the device if it is not there (else the caller fills it) */
static uint8_t *bc_get(uint32_t block, bool load)
{
    int slot = 0;
    for (int i = 0; i < BC_BLOCKS; i++) {
        if (bc[i].block == block) { bc[i].used = ++bc_clock; return bc_data + (size_t)i * FS_BLOCK; }
        if (bc[i].used < bc[slot].used) slot = i;       /* least recently used */
    }
    uint8_t *data = bc_data + (size_t)slot * FS_BLOCK;
    bc[slot].block = BC_NONE;
    if (load && dev->read(dev, (uint64_t)block * spb, data, spb)) return NULL;
    bc[slot].block = block;
    bc[slot].used = ++bc_clock;
    return data;
}

static void bc_drop(uint32_t block)
{
    for (int i = 0; i < BC_BLOCKS; i++) if (bc[i].block == block) { bc[i].block = BC_NONE; bc[i].used = 0; }
}

static int bd_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buf, lfs_size_t size)
{
    (void)c;
    uint8_t *data = bc_get(block, true);
    if (!data) return LFS_ERR_IO;
    memcpy(buf, data + off, size);
    return 0;
}
/* littlefs hands a block device's error on to its caller, so a read-only disk can be named as such */
static int write_error(int r) { return r == BLK_EROFS ? VE_ROFS : LFS_ERR_IO; }
static int bd_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buf, lfs_size_t size)
{
    (void)c;
    uint8_t *data = bc_get(block, true);
    if (!data) return LFS_ERR_IO;
    memcpy(data + off, buf, size);
    /* the device takes whole sectors: write the ones this touches, from the cached block */
    uint32_t ss = dev->sector_size, first = off / ss, last = (off + size - 1) / ss;
    int r = dev->write(dev, (uint64_t)block * spb + first, data + first * ss, last - first + 1);
    if (r) { bc_drop(block); return write_error(r); }
    return 0;
}
static int bd_erase(const struct lfs_config *c, lfs_block_t block)
{
    (void)c;
    /* a disk has no erase: the block is overwritten with 0xff, which is what littlefs expects to find */
    uint8_t *data = bc_get(block, false);
    memset(data, 0xff, FS_BLOCK);
    int r = dev->write(dev, (uint64_t)block * spb, data, spb);
    if (r) { bc_drop(block); return write_error(r); }
    return 0;
}
/* littlefs calls this when what it wrote must survive a power cut: after every metadata commit and when a
 * file is synced or closed, before it goes on to depend on that data. A failed flush fails the call. */
static int bd_sync(const struct lfs_config *c)
{
    (void)c;
    return dev->sync(dev) ? LFS_ERR_IO : 0;
}

static struct lfs_config cfg = {
    .read = bd_read, .prog = bd_prog, .erase = bd_erase, .sync = bd_sync,
    .read_size = 16, .prog_size = 16,
    .block_cycles = 500, .inline_max = FS_INLINE,
    .name_max = VNAME_MAX - 1,
};

#define ATTR_META 1
struct meta { uint16_t uid, gid, mode; };

static void get_meta(const char *path, struct fsd_info *info)
{
    struct meta m;
    info->uid = 0; info->gid = 0;
    info->mode = info->dir ? 0755 : 0644;
    if (path[1] && lfs_getattr(&lfs, path, ATTR_META, &m, sizeof(m)) == (lfs_ssize_t)sizeof(m)) {
        info->uid = m.uid; info->gid = m.gid; info->mode = m.mode;
    }
}

int fsd_mount(const struct blockdev *d)
{
    dev = d;
    if (FS_BLOCK % dev->sector_size || dev->max_count < FS_BLOCK / dev->sector_size) return VE_INVAL;
    spb = FS_BLOCK / dev->sector_size;
    uint64_t blocks = dev->sectors / spb;
    cfg.block_size = FS_BLOCK;
    cfg.block_count = blocks > 0x7FFFFFFFu ? 0x7FFFFFFFu : (lfs_size_t)blocks;
    cfg.cache_size = FS_BLOCK;          /* file data reaches the device one whole block per request */
    /* One bit per block: the allocator then learns about every free block in a single walk over the file
     * system, instead of one walk for every 256 blocks it hands out (2 KB of RAM for a 64 MB disk). */
    cfg.lookahead_size = (cfg.block_count + 63) / 64 * 8;
    if (cfg.lookahead_size > FS_LOOKAHEAD_MAX) cfg.lookahead_size = FS_LOOKAHEAD_MAX;
    if (!cfg.lookahead_buffer) cfg.lookahead_buffer = kmalloc_owner(cfg.lookahead_size, OWNER_KERNEL);
    if (!bc_data) bc_data = kmalloc_owner((size_t)BC_BLOCKS * FS_BLOCK, OWNER_KERNEL);
    if (!cfg.lookahead_buffer || !bc_data) return VE_NOMEM;
    for (int i = 0; i < BC_BLOCKS; i++) bc[i].block = BC_NONE;
    return lfs_mount(&lfs, &cfg) ? FSD_NONE : 0;        /* littlefs cannot tell a damaged disk from a foreign one */
}

int fsd_format(const struct blockdev *d)
{
    (void)d;
    int r = lfs_format(&lfs, &cfg);
    return r ? r : lfs_mount(&lfs, &cfg);
}

int fsd_unmount(void)
{
    int r = lfs_unmount(&lfs);
    return dev->sync(dev) ? VE_IO : r;
}

bool fsd_failed(void) { return false; }
bool fsd_broken(void) { return false; }         /* littlefs commits or does not; nothing is left half done */
void fsd_periodic(unsigned volume) { }                     /* littlefs keeps nothing back between calls */
size_t fsd_cache_bytes(void) { return 0; }      /* its buffers are kernel heap */

int fsd_sync(void) { return dev->sync(dev) ? VE_IO : 0; }   /* littlefs keeps nothing back between calls */

int fsd_statfs(const char *path, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    lfs_ssize_t n = lfs_fs_size(&lfs);
    if (n < 0) return (int)n;
    *block_size = FS_BLOCK;
    *blocks = cfg.block_count;
    *used = (uint64_t)n;
    return 0;
}

int fsd_fstatfs(void *file, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    return fsd_statfs("/", block_size, blocks, used);        /* there is one volume */
}

int fsd_stat(const char *path, struct fsd_info *info)
{
    struct lfs_info li;
    int r = lfs_stat(&lfs, path, &li);
    if (r) return r;
    memset(info, 0, sizeof(*info));        /* littlefs keeps no times: they stay 0 = unknown */
    info->dir = li.type == LFS_TYPE_DIR;
    info->size = info->dir ? 0 : li.size;
    get_meta(path, info);
    return 0;
}

int fsd_setmeta(const char *path, uint16_t uid, uint16_t gid, uint16_t mode)
{
    struct meta m = { uid, gid, mode };
    return lfs_setattr(&lfs, path, ATTR_META, &m, sizeof(m));
}

int fsd_readlink(const char *path, char *buf, size_t cap) { return VE_INVAL; }        /* littlefs has no links */

/* littlefs writes attributes by path in a step of its own; a power cut in between leaves the new entry without
 * them. SenFS, the default, has no such gap. */
static int set_new(const char *path, const struct fsd_new *as)
{
    int r = fsd_setmeta(path, as->uid, as->gid, as->mode);
    if (r) lfs_remove(&lfs, path);
    return r;
}
int fsd_mkdir(const char *path, const struct fsd_new *as)
{
    int r = lfs_mkdir(&lfs, path);
    return r ? r : set_new(path, as);
}
int fsd_mkfifo(const char *path, const struct fsd_new *as) { (void)path; (void)as; return VE_NOTSUP; }
int fsd_mksock(const char *path, const struct fsd_new *as) { (void)path; (void)as; return VE_NOTSUP; }
int fsd_symlink(const char *path, const char *target, const struct fsd_new *as) { (void)path; (void)target; (void)as; return VE_NOTSUP; }
int fsd_remove(const char *path) { return lfs_remove(&lfs, path); }
int fsd_rename(const char *from, const char *to) { return lfs_rename(&lfs, from, to); }
int fsd_link(const char *from, const char *to) { (void)from; (void)to; return VE_PERM; }  /* no hard links */

int fsd_open(void **file, const char *path, int flags, const struct fsd_new *as)
{
    struct lfs_info info;
    bool creates = (flags & VO_CREAT) && lfs_stat(&lfs, path, &info) == LFS_ERR_NOENT;
    int lf = (flags & (VO_READ | VO_WRITE)) == (VO_READ | VO_WRITE) ? LFS_O_RDWR : (flags & VO_WRITE) ? LFS_O_WRONLY : LFS_O_RDONLY;
    if (flags & VO_CREAT) lf |= LFS_O_CREAT;
    if (flags & VO_TRUNC) lf |= LFS_O_TRUNC;
    if (flags & VO_APPEND) lf |= LFS_O_APPEND;
    lfs_file_t *f = kmalloc_owner(sizeof(*f), OWNER_KERNEL);
    if (!f) return VE_NOMEM;
    int r = lfs_file_open(&lfs, f, path, lf);
    if (!r && creates && (r = set_new(path, as)) != 0) lfs_file_close(&lfs, f);
    if (r) kfree(f); else *file = f;
    return r;
}

int fsd_close(void *file)
{
    int r = lfs_file_close(&lfs, file);
    kfree(file);
    return r;
}

int fsd_read(void *file, void *buf, uint32_t n) { return lfs_file_read(&lfs, file, buf, n); }
int fsd_write(void *file, const void *buf, uint32_t n) { return lfs_file_write(&lfs, file, buf, n); }
int fsd_fstat(void *file, struct fsd_info *info)
{
    lfs_soff_t n = lfs_file_size(&lfs, file);
    if (n < 0) return (int)n;
    memset(info, 0, sizeof(*info));
    info->size = (uint64_t)n;
    info->mode = 0644;                  /* littlefs cannot look up attributes by handle */
    return 0;
}
bool fsd_handle_meta(void) { return false; }
int fsd_fchmod(void *file, uint16_t mode) { return VE_INVAL; }   /* no attributes by handle */
int fsd_fchown(void *file, uint16_t uid, uint16_t gid) { return VE_INVAL; }   /* no attributes by handle */
int fsd_set_times(const char *path, const int64_t *atime_ns, const int64_t *mtime_ns) { return VE_NOTSUP; }  /* no times */
int fsd_fset_times(void *file, const int64_t *atime_ns, const int64_t *mtime_ns) { return VE_NOTSUP; }
int fsd_truncate(void *file, uint64_t size) { return size > 0x7FFFFFFF ? -27 : lfs_file_truncate(&lfs, file, (lfs_off_t)size); }
/* the VFS knows a littlefs volume by its magic */
int fsd_identify(const struct blockdev *d, char *what, size_t n) { return 0; }
int fsd_fsync(void *file) { return lfs_file_sync(&lfs, file); }     /* ends in bd_sync(): the device flush */
int fsd_fsyncdir(void *dir) { return fsd_sync(); }  /* a change of a folder is on the disk when its call returns */

int fsd_seek(void *file, int64_t off, int whence, uint64_t *pos)
{
    if (off > 0x7FFFFFFF || off < -0x7FFFFFFF) return VE_INVAL;     /* littlefs files end at 2 GB */
    lfs_soff_t r = lfs_file_seek(&lfs, file, (lfs_soff_t)off, whence == VS_SET ? LFS_SEEK_SET : whence == VS_CUR ? LFS_SEEK_CUR : LFS_SEEK_END);
    if (r < 0) return (int)r;
    *pos = (uint64_t)r;
    return 0;
}

/* littlefs has no inode numbers that stay with a file: nothing can be mapped from it */
uint64_t fsd_file_id(void *file) { return 0; }
int  fsd_map_open(void **map, void *file) { return VE_NODEV; }
int  fsd_pread(void *map, uint64_t off, void *buf, uint32_t n) { return VE_NODEV; }
int  fsd_pwrite(void *map, uint64_t off, const void *buf, uint32_t n) { return VE_NODEV; }
int  fsd_clone(void *dst, uint64_t dst_off, void *src, uint64_t src_off, uint64_t len) { return VE_NOTSUP; }
bool fsd_linked(void *map) { return false; }

struct ldir { lfs_dir_t d; char path[VPATH_MAX]; };     /* from the heap */

int fsd_opendir(void **dir, const char *path)
{
    struct ldir *d = kmalloc_owner(sizeof(*d), OWNER_KERNEL);
    if (!d) return VE_NOMEM;
    int r = lfs_dir_open(&lfs, &d->d, path);
    if (r) { kfree(d); return r; }
    strlcpy(d->path, path[1] ? path : "", sizeof(d->path));
    *dir = d;
    return 0;
}

int fsd_readdir(void *dir, char *name, struct fsd_info *info)
{
    struct ldir *d = dir;
    struct lfs_info li;
    PATH_BUF(child);
    if (!child) return VE_NOMEM;
    for (;;) {
        int r = lfs_dir_read(&lfs, &d->d, &li);
        if (r <= 0) return r;
        if (!strcmp(li.name, ".") || !strcmp(li.name, "..")) continue;
        strlcpy(name, li.name, VNAME_MAX);
        memset(info, 0, sizeof(*info));
        info->dir = li.type == LFS_TYPE_DIR;
        info->size = info->dir ? 0 : li.size;
        info->uid = 0; info->gid = 0; info->mode = info->dir ? 0755 : 0644;
        if (ksnprintf(child, VPATH_MAX, "%s/%s", d->path, li.name) < VPATH_MAX) get_meta(child, info);
        return 1;
    }
}

int fsd_closedir(void *dir)
{
    int r = lfs_dir_close(&lfs, &((struct ldir *)dir)->d);
    kfree(dir);
    return r;
}

/* littlefs keeps to the one disk */
int fsd_volume_mount(const struct blockdev *dev, const char *at) { (void)dev; (void)at; return VE_NOTSUP; }
int fsd_volume_unmount(const char *at) { (void)at; return VE_INVAL; }
const char *fsd_mount_point(const char *path) { (void)path; return "/"; }
int fsd_scrub_start(const char *at) { (void)at; return VE_NOTSUP; }
int fsd_scrub_step(unsigned budget, bool *done, struct vfs_scrub_stats *stats) { (void)budget; (void)done; (void)stats; return VE_NOENT; }
void fsd_scrub_end(void) { }
