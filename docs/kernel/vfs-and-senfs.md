# Files: VFS, the file system driver, SenFS and the disk

Read this before you change how a file call reaches the disk, or when you need to know what is durable and which
lock is held. The first steps of a system call are in [system-call-path.md](system-call-path.md).

**Covers:** `fs/vfs.c`, `fs/pagecache.c`, `fs/vfs_locked.h`, `fs/locks.c`, `fs/fsnotify.c`, `proc/filelock.c`,
`proc/inotify.c`, `fs/fsdrv.h`, `fs/senfs_drv.c`, `senfs/` (`include/senfs.h`,
`src/`), `struct blockdev` in `include/hal.h`, `drivers/vblk.c`. Change this page together with those files.

## The layers

```mermaid
flowchart TB
    users["System calls (proc/syscall.c)<br/>and kernel code: vfs_*"]
    vfs["VFS: fs/vfs.c<br/>paths, permissions, open file table, fs_lock"]
    virt["/proc, /dev, /bin<br/>fs/proc.c, fs/devfile.c, shell"]
    drv["Driver: fs/senfs_drv.c<br/>fsd_* of fs/fsdrv.h"]
    lib["SenFS library: senfs/src"]
    bd["struct blockdev (include/hal.h)"]
    hw["drivers/vblk.c (virtio-blk)<br/>or the RAM disk of soc/qemu-virt/platform.c"]
    users --> vfs
    vfs -- "route()" --> virt
    vfs -- "fsd_*" --> drv
    drv -- "senfs_*" --> lib
    lib -- "struct senfs_bdev<br/>bd_read, bd_write, bd_flush" --> drv
    drv --> bd --> hw
```

On an A/B disk a wrapper in `kernel/update.c` sits between the last two boxes and gives the file system only the
data partition ([updates.md](../system/updates.md)).

## VFS

`vfs_resolve` makes a path absolute and removes `.` and `..`. `route` then picks `/proc`, `/dev`, `/bin` or the
disk. Only the disk goes through `fsd_*` and `fs_lock`.

- **Open files** are entries of one table: `fds[]` (`MAX_FDS`, 64) and further pieces made when those are in
  use, up to a limit that follows the RAM. A process's descriptor
  points to an entry (`install_kfd` in `proc/syscall.c`). `vfs_share` adds a holder, and the last `vfs_close`
  closes. Entries that a dead task still owns are closed by `vfs_close_owner`. A process has at most 32
  descriptors (`PROC_FDS`). **Planned:** a table that grows, 256 (soft) and 1024 (hard).
- **Permissions** are checked here, not in the driver: `walk` (search on every directory), `may` (owner, group,
  other) and `may_change_entry` (parent directory, sticky bit). Root passes. The sandbox path check comes earlier,
  in the system call.
- **Several steps as one** (`fs/vfs_locked.h`): `vfs_lock`, the `vfsl_*` functions, `vfs_unlock`. The lock is not
  recursive, so no `vfs_*` call may be made while it is held. `fs/trash.c` uses this.

## What the VFS knows of an open file

Each entry of a file or folder of the disk has a `path`, kept up with renames, and a `node` number that all
open entries of one file share. A removed or replaced entry is marked `gone`.

- **Locks** (`fs/locks.c`, calls in `proc/filelock.c`) are keyed by `node`. They are advice: the VFS does not
  look at them. A wait holds no file system lock.
- **Watches** (`fs/fsnotify.c`, calls in `proc/inotify.c`) are keyed by path. The VFS reports what it has done,
  after the fact, so a watch cannot fail an operation. New code that changes files must report it here too.
- **Folder descriptors.** `vfs_names_hold` keeps removals and renames off while a path made from an entry's
  `path` is in use. Never wait for the user while holding it, and never touch user memory (see the lock order
  below).

The rules for paths, permissions and `/proc` as a user sees them: [filesystem.md](../system/filesystem.md).

**Named pipes.** The driver keeps no handle for an open FIFO, so `vfs.c` keeps one record for each open one
(`fifos`, under `fs_lock`): the number, the count of opens, the mount point, its path and what `fstat` says, renewed by
every call that changes the file or takes a name from it. The rules: [filesystem.md](../system/filesystem.md#named-pipes).

## The driver interface (`fs/fsdrv.h`)

Exactly one driver is linked: `FS=senfs` (the default) or `FS=littlefs` (`fs/lfs_drv.c`), see the `Makefile`.

| Group | Functions |
|---|---|
| Volume | `fsd_mount`, `fsd_format`, `fsd_unmount`, `fsd_statfs`, `fsd_cache_bytes` |
| Durability | `fsd_fsync`, `fsd_sync`, `fsd_periodic` |
| By path | `fsd_stat`, `fsd_setmeta`, `fsd_set_times`, `fsd_mkdir`, `fsd_mkfifo`, `fsd_remove`, `fsd_rename` |
| Open files | `fsd_open`, `fsd_close`, `fsd_read`, `fsd_write`, `fsd_seek`, `fsd_fstat`, `fsd_truncate`, `fsd_fchmod`, `fsd_fset_times` |
| Directories | `fsd_opendir`, `fsd_readdir`, `fsd_closedir` |
| Mapped files | `fsd_file_id`, `fsd_map_open`, `fsd_pread`, `fsd_linked` (littlefs: none) |
| Health | `fsd_broken` (asked at every unlock), and `vfs_fs_failed` for the driver to give up |

**Named pipes.** `fsd_mkfifo` (SenFS only) makes an inode that holds a name, owner, mode and times; `fsd_info.fifo`
marks it. `fsd_open` refuses it, so no handle and no data exist in the driver, and an open pipe does not keep the
inode or its volume: the layer above must allow for a removed file and an unmounted volume.

**Space figures.** `fsd_statfs` (the volume a path is on) and `fsd_fstatfs` (the volume of a handle) answer `blocks`
and `used`, and every reader takes `blocks - used` as what is available. SenFS reports as used what is really
allocated (`total - free`), and as `blocks` that plus what a write can still take (`avail_blocks`). The space the
library holds back (the deletion reserve, the 1/256 margin for metadata still to come, the bound on the next
commits) is in neither figure, so an empty volume does not look used. The price: the total is less than the size of
the partition (on a 115 GB volume by about 0.75 GB) and grows a little as the volume fills.

`fsd_set_times` and `fsd_fset_times` take nanoseconds since 1970, "now" already filled in by the VFS; NULL keeps a
time, two NULLs change nothing, anything else also moves ctime.

The VFS holds its lock around every call except `fsd_cache_bytes`, so a driver has no lock of its own. Paths are
absolute and normalised.

**Mount.** `vfs_init` gets the disk with `platform_rootdev`. Later the init task calls `vfs_mount_root`, which
runs `mount_task` and then starts the `fsflush` task. `fsd_mount` returns `FSD_NONE` for a disk that is not
SenFS; the VFS formats it only if `is_blank` says so and the device does not carry `BLK_KEEP_BLANK`, and otherwise does not write to it
([filesystem.md](../system/filesystem.md#which-disk-is-formatted-and-what-happens-to-the-others)).

**The page cache** of mapped files (`fs/pagecache.c`,
[memory-and-exec.md](memory-and-exec.md#mapped-files-and-the-page-cache)) reads through a handle of its own
(`fsd_map_open`) with the VFS lock held. The VFS tells it what changed: after a write or a truncation, after a
name was removed or replaced, every 5 s from `fsflush`, and when the file system goes away. `read` and `write`
themselves go to the driver, not through the cache.

## SenFS: the driver and the library

SenFS is a copy-on-write file system. `fs/senfs_drv.c` turns paths into inode numbers (`walk`, `split`), keeps
one `struct handle` per open file or directory, and gives the library memory (`mem_alloc`), a clock (`now_ns`)
and the disk (`bd_*`). The library (`senfs/`) includes nothing from the kernel and uses 4096-byte blocks.

- **One transaction is always open.** `attach_volume` calls `senfs_tx_begin`; `commit` calls `senfs_sync`,
  which commits and opens the next one.
- **Deleted but still open.** `fsd_remove` and `fsd_rename` pass `SENFS_KEEP_OPEN`; `handle_drop` calls
  `senfs_reap` when the last handle closes. `senfs_recover` cleans up after a crash, at mount.
- **A failed commit** that already wrote makes the library refuse all changes (`senfs_give_up`). Reading goes on,
  and `report_state` logs it once. `fsd_broken` returns false, so the volume stays mounted.

The full contract is in [senfs-driver.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-driver.md), the design in
[senfs-design.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-design.md), the disk layout in
[senfs-format.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-format.md).

## What a write does

```mermaid
sequenceDiagram
    participant S as proc/syscall.c rw()
    participant V as vfs_write
    participant D as fsd_write
    participant L as senfs_write
    participant B as blockdev write

    S->>V: kernel address of the data
    V->>D: fs_lock taken
    D->>L: chunks of up to 256 KiB
    loop steps of up to 64 blocks
        L->>L: senfs_fs_reserve, may commit first
        L->>L: senfs_alloc_extent, new blocks
        L->>B: copy, checksum, write data to the new blocks
        L->>L: update extent map, checksums and inode in cached nodes
    end
    D-->>V: bytes written
    V-->>S: fs_lock released
```

- `rw` passes the process's own pages when they are next to each other in physical memory, else it gathers them in
  a buffer (`rw_gathered`), at most 128 KiB (`RW_RUN`) at a time.
- A call of more than one run is cut on a block boundary of the **file** (`run_end`), wherever its buffer starts,
  so that no block is shared by two runs and read, merged and written twice. A shorter first run brings an
  unaligned position to a boundary. After an open with `O_APPEND` the position is known from the first write on,
  so the first run of such a call may still end inside a block. `readv` and `writev` cut each part by itself.
- Old blocks are never overwritten. A partial block is read, changed and written to a new block (`write_part`).
- When the call returns, the data blocks have been sent to the device, but nothing on disk points to them yet.
  **The write is not durable.**

## What a commit does

A commit starts from `fsync` (`vfs_fsync`, `fsd_fsync`), from `sync`, from the `fsflush` task every 5 s
(`FLUSH_PERIOD_MS`, `fsd_periodic`), from `vfs_shutdown`, or inside a changing call when the dirty cap or lack
of free space asks for it (`senfs_tx_reserve`). All of them run `commit` in `senfs/src/tx.c`.

`fsflush` calls `fsd_periodic` once for each volume, the root first, and gives up the file system lock between
two calls. `vfs_shutdown` has the driver unmount the root first. Why, and what a slow drive can still hold up:
[disks-design.md](../system/disks-design.md#43-mounting-more-than-one-volume).

A further volume may also be a FAT32 one: `volume.fat` is set instead of `volume.fs`, every change ends in `VE_ROFS`,
and reads go to `lib/fatread.c` ([filesystem.md](../system/filesystem.md#fat32-volumes)). Its files have no number for the
page cache (`fsd_file_id` answers 0).

```mermaid
sequenceDiagram
    participant C as commit (senfs/src/tx.c)
    participant N as node cache
    participant K as disk

    C->>N: senfs_alloc_commit, tree roots brought up to date
    C->>K: senfs_cache_write_dirty, new tree nodes
    C->>K: senfs_dev_flush
    C->>K: senfs_dev_write, next superblock slot
    C->>K: senfs_dev_flush
    Note over C: working state w becomes committed state c
```

- The superblock write is the switch. A power cut before it leaves the previous commit, after it the new one.
- `fsync` of one file commits everything. Closing a file commits nothing.
- A commit with no changes returns at once.
- A volume that shut itself after an error (`senfs_error`) has dropped what was not committed. From then on
  `fsync`, `sync` and unmount return `VE_IO` for it, whatever the reason was, also through a handle that never
  wrote; `fsflush` leaves it alone. A volume that was read-only from the start returns 0. `close` returns 0 in
  both cases. The reason is in the log. `fsync` of a folder does not reach the driver and returns 0.
- A commit can fall between two steps of a large write, so after a power cut a part of it may be there.

How long data can stay uncommitted and who calls `fsync`: [filesystem.md, "SenFS"](../system/filesystem.md#senfs).

## Delayed writes (the driver's side)

`fs/fsd_wb.h` is what the write-back of the page cache uses ([below](#write-back-the-caches-side)); it is off by default,
and writes then go out as above.
The cache reserves space for a page before it marks it dirty (`fsd_wb_reserve`, so "no space" stays the answer
of `write`), hands runs of dirty pages over later with their times (`fsd_wb_write`) and registers two functions
(`fsd_wb_attach`): one writes out everything it holds, one tells the size and times it has that SenFS does not.
Each mounted volume is switched on for itself and has its own reservations and speed.

While anything is reserved the library commits nothing and answers `SENFS_ERR_AGAIN` where it would have to. The
driver meets that in one place (`RETRY`): write out, commit, do the call again. `fsd_sync`, `fsd_fsync`,
`fsd_periodic` and `fsd_unmount` write out before they commit, so what is on disk never holds a later operation
without an earlier write. While data is held back, `rename` and `remove` keep an inode that lost its name and
free it in a call of its own, so that its steps can be repeated. The library side:
[senfs-design.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-design.md#8-transactions-and-space-reservation).
Host test: `tests/host/test_fsd_wb.c`.

## Write-back (the cache's side)

With the setting `fs.writeback` on (**off by default**; the flush task applies it within 5 s), `write()` may only
copy into the page cache (`fs/pagecache.c`) and mark the pages **dirty**. A dirty page has one reference more, so
the pool does not take it, and its file is not let go of.

```mermaid
flowchart LR
    W["write()"] -->|fits| D["dirty pages,<br>space reserved"]
    W -->|does not fit| T["driver: fsd_write"]
    D -->|"flush task, fsync, sync,<br>any commit, mmap, copy"| O["driver: fsd_wb_write"]
    D -->|"unlink, truncate,<br>volume gone"| X["dropped"]
    O --> C["commit"]
    T --> C
```

**Which volumes.** SenFS volumes that are not read-only and not in memory (a RAM disk, `BLK_RAM`). The setting
`fs.writeback.off` switches single volumes off by their mount points, `:` between them (`/volumes/usb`, or
`/:/volumes/usb` for the root too); what such a volume holds is written out.

**What is delayed.** A write of at most 1 MB to a file of such a volume, that leaves no
gap behind the end of the file, to a file that is not mapped shared and is not `/etc/passwd`. Everything else goes
through; where it meets dirty pages, its bytes go into them as well. A write is delayed as a whole or not at all.

**Limits.** With `L` = a 16th of the RAM, at most 64 MB:

| What | At most |
|---|---|
| dirty data, all volumes | `L` |
| one volume | what its device writes in about 100 ms (measured), at least 256 KB, at most `3L/4` |
| one confined program (`/data/apps`) | `L/4` |
| tree nodes reserved | `L/4` bytes of them |
| files with dirty pages | 2048 |

A writer that would pass a limit first writes out what waits, one run at a time. A page that the cache would have to
allocate is never one of those kept free for programs (`page_spare()`): the write goes through instead. A write that
went through and meets dirty pages puts its bytes into them; if a held page cannot be copied for that, it is changed
in place, as old bytes left there would later overwrite the new ones.

**Writing out.** The flush task writes one run of at most 128 KB per hold of the file system's lock, from the file
that has been dirty longest, then commits. It runs every 5 s, and while dirty pages wait also when memory runs
short (`page_low_wait`, at most once in 100 ms). Such an early round only writes out: the flush task's commits stay
about 5 s apart. The 128 KB buffer that a run is written from is allocated at mount, also with write-back off.
The driver calls `write_out` before every commit, so a commit never holds a later operation without an earlier
write. A failure that passes keeps the pages and nothing is committed; a volume that has shut drops them from the
cache, so `read` answers with what the disk holds, and the
file remembers the error: each open file and mapping is told once, by `fsync`. Shutdown and unmounting a volume
write out first.

**Coherence.** While a file has dirty pages the cache owns its size and times: the driver asks for them
(`cached`), so `stat`, `fstat`, folder listings, appending writes and seeks from the end agree with `read`. Every
byte that SenFS does not have yet lies in a dirty page. A private mapping or another holder of a page keeps the
old bytes: the cache goes on with a copy. Mapping a file writes it out first; while it is mapped shared its writes
go through. A read-only shared mapping is counted without the file system's lock, so it can appear during a delayed
write; a page is therefore exchanged for a copy only if the file is still not mapped shared at the exchange.
`copy_file_range` and clones write out both files first.

**Debug check.** A kernel built with `C3_TESTS` verifies each time the setting is applied that the dirty bits, page
references, counts and reservations agree (`pagecache_wb_check`).

**Not built (planned):** delayed writes through shared mappings. Host test: `tests/host/test_writeback.c`.

## The block device

`struct blockdev` has `read`, `write` and `sync` in sectors. Its header comment in `include/hal.h` is the
contract. The adapter in the driver (`bd_attach`, `bd_read`, `bd_write`, `bd_flush`) turns blocks into sectors,
with at most 32 blocks in one request.

`drivers/vblk.c` sends one request at a time. `do_io` submits it and `answered` polls briefly, then sleeps until
the interrupt. A request without an answer resets the device and is tried once more; after that the disk is
retired. `dev_sync` sends a flush when the device has a write cache. At power off, `system_shutdown`
(`kernel/power.c`) calls `vfs_shutdown` and then `block_shutdown`.

## Locks

| Lock | Where | Protects |
|---|---|---|
| `p->pos_lock` | `rw`, `proc/syscall.c` | the order of file reads and writes of a process with threads |
| `names` (rmutex) | `fs/vfs.c` | paths of open entries stay true: held by remove, rename and `*at` calls from a folder |
| `mutex` (rmutex) | `fs/locks.c`, `fs/fsnotify.c` (one each) | the lock table; watches and their queues |
| `fs_lock` (semaphore, not recursive, handed over in turn) | `lock`, `fs/vfs.c` | the driver, the library and everything they cache |
| `vb.lock` (rmutex) | `drivers/vblk.c` | the one request queue of the disk |
| interrupts off | `fd_alloc`, `vfs_share`, `vfs_close` | claiming and sharing entries of `fds[]` |

- The order is `names`, `fs_lock`, then the driver's lock or the watches' mutex.
- A process's memory lock (`proc_mm_lock`) comes **before** `names`: a fault or a write-back that reads or writes
  a file holds it. So nothing touches user memory while holding `names`. A system call that resolved a path from
  a folder descriptor calls `vfs_names_release()` before it answers (`statx`, `newfstatat`); `user_page_held()`
  logs `[proc] BUG: ... holding the names lock` if a call forgets.
- `fs_lock` is held while the disk is read, written and flushed. Every other disk file call waits, also from
  another core. `/proc` and `/dev` reads do not take it.
- `unlock` hands `fs_lock` to a waiting task (`sem_pass`), so one that takes it again at once queues behind the
  others: each waiter of the same priority gets its turn, at the price of a task switch whenever the lock is
  contended. A task of low priority (`cpu = low` services) has normal priority while it waits for `fs_lock` and
  holds it, and likewise from before it waits for `names` until it has released it
  ([scheduler.md](scheduler.md#sleeping-and-semaphores)). `names` and the other locks are not handed over. To check and measure on several cores:
  `locktest turn` (`user/tests/locktest.c`).
- `lock` also postpones a kill (`task_nokill_enter`), so no task ends in the middle of an update.

## Not built

**Symbolic links** are followed only by `vfs_realpath()`, which system calls run on every path they are given;
`vfs_*` follow nothing ([links-design.md](../system/links-design.md)).

**Planned:** creating symbolic links, hard links and extended attributes through the kernel (`fs/senfs_drv.c`
says they are not supported; the library has calls for them).
