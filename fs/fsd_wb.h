/* Delayed writes: what the page cache needs from a file system driver to keep written data for a while
 * (write-back). Only fs/senfs_drv.c has it. The names are weak, so a build with another driver links: ask
 * `fsd_wb_attach && fsd_wb_attach(&host)`.
 *
 * Volumes: each has its own reservations, its own AGAIN rule and its own speed, and is switched on for itself.
 * A volume is named by its number: 0 is the root, further ones are what fsd_wb_volume_at() answers. A number
 * is good until that volume is unmounted.
 *
 * Locking: as fsd_*, every function is called with the VFS lock held, and so are the host's two functions,
 * which the driver calls from inside fsd_* calls. The driver takes no lock of its own.
 *
 * Space: the cache reserves before it marks a page dirty, so "no space" is the answer of write(). A dirty page
 * holds 1 data block, also when it overwrites, and its share of an estimate of tree nodes: 3 for each run of
 * pages that does not touch another dirty run of the file, 1 per 256 pages.
 *
 * A delayed write that meets a device error fails and keeps its pages, to be tried again. The third such
 * failure without a commit in between shuts the volume: what would be committed is newer than that data.
 *
 * A volume that has shut (an error, a disk that is gone) commits nothing more, but write_out() is still called
 * for it, at the next sync or unmount: every fsd_wb_write() fails with *held false, which tells the cache to
 * drop the pages and record the error.
 *
 * The AGAIN rule: while anything is reserved on a volume, its file system commits nothing. A driver call that
 * needs a commit there, and fsd_sync, fsd_fsync, fsd_periodic, fsd_unmount and fsd_volume_unmount, first call
 * host->write_out() for that volume, then commit, then do their work. So write_out() may run inside any fsd_* call that changes something, and the cache must
 * be consistent whenever it makes one. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Size and times of a file as the cache knows them, newer than the file system's. Times in nanoseconds. */
struct fsd_wb_attr { uint64_t size; int64_t mtime, ctime; };

struct fsd_wb_host {
    /* Hand every dirty page of this volume to fsd_wb_write(). 0, or VE_*: something could not be handed over,
     * and then nothing is committed there. It calls fsd_wb_write(), fsd_wb_release() and fsd_pread() only, for
     * files of this volume. */
    int (*write_out)(unsigned volume);
    /* If the cache holds a size or times for the file `ino` (fsd_file_id, unique across volumes) that the file system does not have yet,
     * fill *a and return true. For stat, fstat, readdir, appending writes and seeks from the end. */
    bool (*cached)(uint64_t ino, struct fsd_wb_attr *a);
};

/* The number of the volume mounted at `at` ("/" or a mount point), -1: none. */
int fsd_wb_volume_at(const char *at) __attribute__((weak));
/* The number of the volume of an open file (also of a `map`). */
unsigned fsd_wb_volume_of(void *file) __attribute__((weak));
/* Start delaying writes on a volume. false: not possible (nothing mounted there, or read-only); the cache then
 * writes through. host NULL: stop; only when nothing is reserved there. An unmount stops it too. */
bool fsd_wb_attach(unsigned volume, const struct fsd_wb_host *host) __attribute__((weak));
/* Reserve room for `blocks` data blocks and `nodes` tree nodes. 0, or VE_NOSPC (also: the volume takes no
 * changes): write through, and let the write give the answer. Refused early near a full volume. */
int fsd_wb_reserve(unsigned volume, uint32_t blocks, uint32_t nodes) __attribute__((weak));
/* Give a reservation back without writing: the pages were dropped. */
void fsd_wb_release(unsigned volume, uint32_t blocks, uint32_t nodes) __attribute__((weak));
/* Write len bytes of a run of dirty pages at byte `off` of the file behind `map` (fsd_map_open), and give up
 * the reservation they held (blocks, nodes). The file gets mtime and ctime. buf is copied before anything is
 * checksummed or written, so it may be memory that others change. Returns 0, or VE_*; then *held says whether
 * the reservation is still there (keep the pages dirty) or not (they cannot be kept: the volume has shut or is
 * full after all). A device error here shuts the volume or is reported as a failed write; nothing commits. */
int fsd_wb_write(void *map, uint64_t off, const void *buf, uint32_t len, uint32_t blocks, uint32_t nodes,
                 int64_t mtime, int64_t ctime, bool *held) __attribute__((weak));
/* The clock in the unit of the times above; 0 while the time is unknown. */
int64_t fsd_wb_now(void) __attribute__((weak));
/* Is the file behind `map` open through any other handle? If not and it has no name (fsd_linked), its dirty
 * pages can be dropped. */
bool fsd_wb_other_handle(void *map) __attribute__((weak));
/* What the device managed lately: kilobytes written per second (0: nothing measured yet) and the time of a
 * cache flush in microseconds. */
void fsd_wb_speed(unsigned volume, uint32_t *kb_per_s, uint32_t *flush_us) __attribute__((weak));
