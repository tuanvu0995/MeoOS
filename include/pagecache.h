/* pagecache.h - the pages of files that processes map (fs/pagecache.c).
 *
 * A page of a file is read once and then shared by every mapping of it. The pages stay after the last mapping
 * is gone, so that the next start of a program finds its libraries in memory; the page pool takes back those
 * that nobody maps when it runs short. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

struct pgfile;                                   /* one cached file */

/* The cached file behind an open VFS descriptor, with one reference for the caller. write: pages of it are to be
 * written back, and the reference is a writer's (pagecache_unref_writer). 0, or -EACCES (not open for reading, or for writing when asked; /etc/passwd is never written
 * through a mapping), -ENODEV (nothing that can be mapped: a device, /proc, a folder, or a disk driver without
 * support for it), -ENOMEM. */
int   pagecache_open(int fd, bool write, struct pgfile **out);
/* Pages of something that is not a file of the disk and never changes (the system programs in the running slot).
 * pread: whole pages from byte off into buf, the bytes that exist, or -errno; called under the file system's lock.
 * id: tells sources apart, with the top bit set, so that no inode has it. path: for /proc/self/maps. */
/* release (may be NULL): the cache no longer uses h; unmounted (may be NULL): h reads through a handle of the file
 * system, which the unmount frees, so it must forget it (release still comes later). Both are called under the file
 * system's lock. */
struct pgsource {
    int  (*pread)(void *h, uint64_t off, void *buf, uint32_t n);
    void (*release)(void *h);
    void (*unmounted)(void *h);
};
int   pagecache_open_source(const struct pgsource *src, void *h, uint64_t id, const char *path, struct pgfile **out);
void  pagecache_ref(struct pgfile *f);           /* neither of the two sleeps */
void  pagecache_unref(struct pgfile *f);
/* The inode number of the file (0: its file system is gone) and the path it was first mapped under ("": none).
 * Both stay as long as the caller's reference. */
uint64_t pagecache_identity(const struct pgfile *f, const char **path);
/* The same for a shared mapping: while there is one, write() changes the cached pages where they are */
void  pagecache_ref_shared(struct pgfile *f);
void  pagecache_unref_shared(struct pgfile *f);
/* The same for a shared mapping that may be written. While a file has one, its cached pages may hold what the disk
 * does not: they are never read again over, whatever went wrong with a write or a truncation. */
void  pagecache_ref_writer(struct pgfile *f);
void  pagecache_unref_writer(struct pgfile *f);
/* The same for an executable mapping. While a file has one it is not opened for writing or truncated (-ETXTBSY);
 * a new version of a program or library is renamed over it. pagecache_mark_exec() turns a reference already held
 * into such a one. */
void  pagecache_ref_exec(struct pgfile *f);
void  pagecache_unref_exec(struct pgfile *f);
void  pagecache_mark_exec(struct pgfile *f);
bool  pagecache_executing(uint64_t ino);          /* does the file with this number have one? */
/* The page of the file at byte offset off (a multiple of PAGE_SIZE), zero filled after the end of the file,
 * with one page reference for the caller. NULL: past the end, a read error or no memory. May sleep and read
 * the disk. */
void *pagecache_page(struct pgfile *f, uint64_t off);
void *pagecache_cached(struct pgfile *f, uint64_t off);     /* the same if it is in memory, else NULL; no sleep */

/* n neighbouring pages (at most PAGECACHE_RUN) that were written through a shared mapping, from byte off on, to the
 * file in one write: what of them lies inside the file, whose size does not change. 0 or -errno; an error is
 * also kept on the file, for whoever asks next (pagecache_error). May sleep. */
#define PAGECACHE_RUN 16u
int   pagecache_writeback(struct pgfile *f, uint64_t off, void *const *pages, unsigned n);
/* Write-back errors, as Linux tells them: a file counts them, and each who may ask (a mapping, an open file)
 * remembers how many it has been told. pagecache_error(): the last error if there was one since *seen, else 0;
 * *seen is brought up to date. pagecache_error_of(): the same by the file's number. pagecache_error_mark(): what
 * a new asker starts with: it is told an error that nobody has been told yet. */
int   pagecache_error(struct pgfile *f, uint32_t *seen);
int   pagecache_error_of(uint64_t ino, uint32_t *seen);
uint32_t pagecache_error_mark(struct pgfile *f);
uint32_t pagecache_error_mark_of(uint64_t ino);
#ifdef C3_TESTS
void  pagecache_test_reread(void);      /* every page from the disk again, writers or not: shows what reached it */
void  pagecache_test_fail(int error);   /* the next write-back fails with this */
#endif

/* For the VFS, all with its lock held: what keeps the cache from going stale. `h` is the file system driver's
 * handle of the changed file. A page that somebody maps keeps its old contents for them, and the next one who
 * asks reads the new ones; unless the file is mapped shared, whose pages take the new bytes in place. */
/* A write of len bytes of buf answered n, and h's position is behind the n it counted. n < len or n < 0: the
 * whole range is read again, as more of it may have changed than was counted. */
/* read() of the file open as h, out of the cache, which keeps what it reads: up to n bytes from the handle's position,
 * which moves by what is returned. Less than n, also 0: the caller reads the rest from the driver (the end of the
 * file, no memory, a read error, a driver that cannot map). path: as for pagecache_open_source(). */
uint32_t pagecache_serve(void *h, const char *path, void *buf, uint32_t n);
void  pagecache_wrote(void *h, const void *buf, uint32_t len, int n);
/* The file (0: every file) may not hold what is cached: after a failed truncation, or when the file system went
 * back to an older state */
void  pagecache_stale(uint64_t ino);
/* [off, off + len) of the file changed without a buffer to show (a copy, a clone): shared mappings get what the
 * disk holds there now, and bytes outside the range stay as they are */
void  pagecache_changed(void *h, uint64_t off, uint64_t len);
void  pagecache_resized(void *h, uint64_t size);
void  pagecache_unnamed(uint64_t ino);           /* a name of this file is gone (0: of none) */
/* n bytes were read into buf, ending at h's position: what shared mappings have written and the disk does not
 * have yet goes over them, so that read() and a mapping agree */
void  pagecache_read(void *h, void *buf, int n);
void  pagecache_close_idle_under(const char *folder);  /* let go of the unmapped files below it, under the VFS lock */
void  pagecache_trim(void);                      /* let go of unmapped files without a name, and of too many idle ones */
void  pagecache_unmounted(void);                 /* the file system is gone, its handles with it */

/* Write-back (fs/pagecache.c; fs/fsd_wb.h). All with the VFS lock held. */
/* on: delay writes on every volume that can, except those mounted at a path in `off` (':' between them); else,
 * and for those, write out and stop */
void pagecache_wb_set(bool on, const char *off);
#ifdef C3_TESTS
bool pagecache_wb_check(void);      /* debug: the dirty pages, their references and the counts agree */
#endif
/* write() of n bytes at the handle's position (append: at the end), kept in the cache: n, with the position moved, or
 * -1 and nothing done: write through (then pagecache_wrote() as ever). path: as for pagecache_serve(). */
int  pagecache_wb_write(void *h, const char *path, const void *buf, uint32_t n, bool append);
int  pagecache_wb_file(uint64_t ino);       /* everything of this file to the driver (not yet committed): 0 or VE_* */
int  pagecache_wb_volume(unsigned volume);  /* and of a volume; also the driver's write_out() */
bool pagecache_wb_prepare(void);            /* the buffer a run is written from, kept for good; false: no memory */
uint32_t pagecache_wb_step(void);           /* one run of the longest dirty file: the pages written, 0: nothing to do */
uint32_t pagecache_wb_dirty(void);          /* dirty pages now */
void pagecache_wb_closed(uint64_t ino);     /* a handle was closed: an unlinked file's data may be nobody's now */
void pagecache_wb_touch(uint64_t ino);      /* its owner or mode changed */
void pagecache_wb_gone(unsigned volume);    /* about to be unmounted: forget it (write it out first) */
