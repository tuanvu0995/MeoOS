# Filesystem and storage

How files work today: the block device, the VFS, SenFS or littlefs, and the virtual directories. Code:
`fs/vfs.c`, `fs/senfs_drv.c`, `fs/fatvol.c` and `lib/fatread.c` (FAT32), `fs/lfs_drv.c`, `fs/proc.c`, `fs/devfile.c`, `include/vfs.h`, `drivers/vblk.c`.
The Rust side is `sdk/rust/meokit/src/fs.rs`. How a call gets from a process to the disk, and which lock is held:
[kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md).

## Layers

```
processes                      Linux-style file system calls (proc/syscall.c)
kernel code                    vfs_open / vfs_read / vfs_write / ...   (include/vfs.h)
VFS (fs/vfs.c)                 paths, open files, permissions, routing
  /proc   fs/proc.c            text generated when a file is opened
  /dev    fs/devfile.c         device files: null, zero, full, random, urandom, tty and what drivers register
  /bin    fs/vfs.c             one entry per shell command
  /system fs/vfs.c             read-only files of the kernel image: packages/ (docs/packages/packages.md)
  /       the file system driver (fs/fsdrv.h): fs/senfs_drv.c = SenFS (default) or fs/lfs_drv.c = littlefs
struct blockdev (hal.h)        platform_rootdev(): virtio-blk disk (arm64 also has a RAM disk)
```

## Block device

`struct blockdev` (`include/hal.h`) is a disk or a partition of one. The header comment is the contract;
in short:

| | |
|---|---|
| Addresses | sectors, 64-bit; `sector_size` is 512 or 4096; `sectors` is the size |
| `read`, `write` | whole sectors, up to `max_count` per call; the buffer needs no alignment |
| `sync` | returns when every finished write is on stable storage; may take seconds; never NULL |
| `release` | for removable devices: the holder says it is done with a device that went away |
| `flags` | `BLK_WRITE_CACHE` (writes are volatile until `sync`), `BLK_NO_FLUSH` (and cannot be flushed: the VFS warns at mount), `BLK_REMOVABLE`, `BLK_READONLY` |
| Errors | `BLK_EIO`, `BLK_ENODEV` (gone for good), `BLK_EINVAL`, `BLK_EROFS` (protected range), `BLK_ESHUTDOWN` |
| Bytes | `blk_read_bytes()` reads any range; `blk_write_bytes()` writes whole sectors only (`lib/blockio.c`) |

- **virtio-blk** (`drivers/vblk.c`): 512-byte sectors, up to 128 KB per request, one request at a time under the
  driver's lock. The waiting task sleeps until the device's interrupt (it polls without an interrupt or before
  multitasking runs). A read-only device (QEMU `readonly=on`) is flagged `BLK_READONLY` and every write fails with
  `BLK_EROFS`. A request may stay unanswered for 10 s (30 s for a flush), counted in waits the guest really made,
  so a pause of the whole machine does not count. Then the device is reset and the request is tried once more; if
  that fails too the disk is retired (`BLK_ENODEV`) until the next boot. After a reset one `sync` fails, because
  writes the device had not flushed may be gone. It fails for whoever calls it next.
- `system_shutdown` (`kernel/power.c`) unmounts (`vfs_shutdown`) and then calls `block_shutdown()`: new writes and
  syncs fail with `BLK_ESHUTDOWN`, the write in progress finishes, the cache is flushed.
- **RAM disk** (4 MB, `soc/qemu-virt` only, used when QEMU has no disk; lost at power-off). It starts as zeros, so
  it is formatted at boot like any blank disk. The x86_64 platform has no RAM disk: without a virtio-blk disk only
  `/proc`, `/dev` and `/bin` exist. `/proc/mounts` and `mount` name the file system that is mounted on `/`, and
  list none when there is none.
- On an A/B disk the file system gets only the data partition; superblock, boot state and the two system slots
  come before it ([updates.md](updates.md)). The A/B superblock still has 32-bit fields, so the data partition of
  an A/B disk is below 4 GB. The write guard for the system area lives in the driver's one write
  function; the data partition wrapper in `kernel/update.c` only adds an offset and bounds.
- Both file systems use 4096-byte blocks. The QEMU disk image is a sparse 4 GB file by default (`DISK_MB`); an
  older, smaller image keeps its size until `make disk-grow` ([build.md](../development/build.md#growing-a-disk-image)).
- Test switch: `make VBLK_DEFS=-DVBLK_TEST_NO_FLUSH BUILD=<its own directory>` builds a driver that reports
  `BLK_WRITE_CACHE | BLK_NO_FLUSH` and sends no flush, to exercise the "cannot flush" warnings. The flush feature
  is then not accepted, so QEMU makes every write durable by itself: such a build loses nothing.

`platform_rootdev()` hands the file system the virtio-blk disk that holds the system when QEMU has one (with
several, see [drivers.md](../drivers/overview.md#which-disk-is-the-root)).

## littlefs

`make FS=littlefs` (use its own `BUILD` directory) builds with littlefs instead of SenFS. Exactly one driver is
linked; the VFS calls it through `fs/fsdrv.h` with its lock held, so a driver has no lock of its own.

littlefs keeps no times. It has no owners or modes, so the driver stores them in a custom attribute. Files end at
2 GB.

## SenFS

SenFS is the default (`FS=senfs`): `fs/senfs_drv.c` and the library in `senfs/`. It is young: keep a copy of data
that matters. The library and the disk format are described in `senfs/docs/`
([driver contract](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-driver.md), [design](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-design.md),
[format](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-format.md), [host tool](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-tool.md)); this is what the kernel's
driver adds.

- **A disk from a littlefs build** is not mounted by SenFS and not changed. Copy what you need with a littlefs
  build, then run `mkfs --erase-disk --lose-volume` (or delete the QEMU disk image).
- **Durability.** A call that returned is on stable storage after the next commit: about 5 seconds later
  (`fsd_periodic`, run by the `fsflush` task), or when `fsync`, `sync` or unmount returns. **Closing a file
  does not commit.** A power cut leaves the state of the last commit, so a later change never survives without
  the earlier ones.
- **Who waits for the disk.** Accounts and passwords, settings, sandbox grants, the list of disabled services, the
  SSH host key, package install and removal, the update result, moving to the Trash, shell history, `:w` in `vi`
  and Save in Editor call `vfs_fsync` or `vfs_sync`; so does the system before a restart or power off.
  Everything else (copies, shell redirects, downloads, `scp`, logs) is on disk a few seconds later.
- **Mount.** A blank disk is formatted by the VFS (not the data partition of a boot stick, see below). A SenFS volume that cannot be used (no usable superblock, or a
  newer format) is reported and never formatted by itself. A read-only disk is mounted read-only.
- **Errors.** When a failed commit leaves the volume unable to take changes, or the disk is gone, it says so once
  in the log; reading goes on. `fsync`, `sync` and unmount then fail with an I/O error.
- **Memory.** The node cache is 1/64 of RAM (256 KiB to 32 MiB; at most 2 MiB without a page pool), taken from
  the page pool where there is one; modified nodes are at most an eighth of it (at most 2 MiB).
- **Small writes.** The library joins appends that are shorter than 256 KiB into runs of blocks and writes each
  run with few disk requests, and keeps a block that is written again and again in memory until the commit
  (`senfs/docs/senfs-design.md`, "The write buffer"). The buffer is 512 KiB on the
  system volume from 256 MB of RAM on, 128 KiB below, and 64 KiB on each further volume. Data in it reaches the
  disk at the next commit at the latest, as before: `write` never promised more than that without `fsync`.
- **Checksums.** CRC32C is computed with the processor's instructions where it has them (ARM64 with the CRC32
  extension, x86-64 with SSE4.2), else with tables; the boot log says which.
- **Space held back.** So that files can still be deleted on a full disk, SenFS keeps a reserve that writes
  cannot use: an eighth of a volume up to 64 MiB, 8 MiB up to 800 MiB, then 1 % up to 256 MiB.
- **Requests.** Up to 32 blocks (128 KiB) in one disk request.
- **Symbolic links** can only come from a disk written on a host (the `senfs` tool); no call of the system
  creates one. The VFS itself does not follow them: `vfs_stat` and `vfs_readdir` give `VT_LINK`, the length of the
  target as size and mode `0777` (`ls -l` shows `l` and the target, programs get `S_IFLNK` and `DT_LNK`), a path
  through one fails with `VE_NOTDIR`, and opening it or changing its mode with `VE_LOOP`;
  its owner can be changed.
- **Following** is a separate step, `vfs_realpath(cwd, path, flags, ...)`: it gives the same path with no link
  in it, and says how far it got when it fails (`include/vfs.h`; the walk is `fs/realpath.c`, tested on the
  host by `tests/host/test_realpath.c`). The system calls of programs and the shell's commands (`shell/path.c`)
  use it, so for both a link is followed and `..` behind one is the real parent. What programs do with links:
  [links-design.md](links-design.md), section 7.
- **File numbers.** `vfs_stat_ino` and `vfs_fstat_ino` give SenFS's inode number; `stat` and `statx` report it
  and `getdents64` gives the same number (1 where there is none).
- **Hard links** (`linkat`, since 26/12): a regular file only, by its owner or root, on one volume. `stat`
  reports the number of names (a folder says 1). An app in the sandbox links only inside its own data folder
  ([links-design.md](links-design.md#6-hard-links)). littlefs has none (`EPERM`).
- **Named pipes** (SenFS only) keep a name, owner, mode and times on the disk ([Named pipes](#named-pipes)).
- **Not supported:** extended attributes. Names longer than 63 bytes, which only the host tool can
  create, are not listed.

## Which disk is formatted, and what happens to the others

The file system is mounted by a short-lived task that the init task starts (`vfs_mount_root`). A disk is formatted
without asking only if the block device does not carry `BLK_KEEP_BLANK` and it is **blank**: every byte of its first 2 MB and of its last 64 KB is zero (that is where
file systems, partition tables including the copy at the end of a GPT disk, and an A/B superblock keep their first
structures; about 35 read requests; `disk_is_blank()`, `lib/rootdisk.c`). Anything else that does not mount is not written to at all: the boot log says
so, only `/proc`, `/dev` and `/bin` exist, and the login screen says in a few words why the data disk is not used.
`mkfs --erase-disk` (root) is the explicit choice to erase it. A disk that holds a recognised volume (SenFS, also
damaged or of a newer version; littlefs) or cannot be read is erased only with `--lose-volume` added: `mkfs`
first says what would be lost. With
no file system mounted there are no account files, so `root` can log in on the console without a password (and
only there: sshd refuses accounts without a password).

`BLK_KEEP_BLANK` (`include/hal.h`) is set on the data partition of a boot disk chosen by its GPT disk GUID
([stick-layout.md](stick-layout.md)): a blank one is left alone. When there is no disk at all, the login screen
says "Data disk not found" and offers no first account.

After a mount the directories `/bin`, `/dev`, `/etc`, `/home`, `/proc`, `/root`, `/system`, `/tmp` and `/var` are created if
missing, and `users_init` writes default `/etc` files that do not exist yet (`passwd`, `shadow`, `group`,
`hostname`, `inittab`, `rc`, `timezone`, `ntp.conf`, `crontab`).

`reboot`, `poweroff` and the Restart and Shut Down menu entries unmount first (`vfs_shutdown`), the system root
before the further volumes ([disks-design.md](disks-design.md#43-mounting-more-than-one-volume)).

A driver can declare itself broken (`fsd_broken`, asked at every unlock, or `vfs_fs_failed`): the VFS then takes
the file system out of service until the next boot and every disk file call returns an I/O error. Neither driver
does so today.

## VFS

| Topic | Behaviour |
|---|---|
| Paths | `vfs_resolve` makes a path absolute against the task's `cwd` and removes `.` and `..`. At most 1023 bytes (`VPATH_MAX` with the NUL), names at most 255 (`VNAME_MAX`); see [Paths and names](#paths-and-names) |
| Open files | one global table of 64 files and directories (`MAX_FDS`). A kernel task's entry is closed when the task is reaped. A process has its own 32 descriptors (`PROC_FDS`) that point into the table; an entry shared between processes (`vfs_share`) closes with its last holder |
| Calls | `vfs_open` / `vfs_create` (flags `VO_READ`, `VO_WRITE`, `VO_CREAT`, `VO_TRUNC`, `VO_APPEND`, `VO_EXCL`), `vfs_read`, `vfs_write`, `vfs_seek`, `vfs_fstat`, `vfs_truncate`, `vfs_fsync`, `vfs_sync`, `vfs_close`, `vfs_stat`, `vfs_opendir`, `vfs_readdir`, `vfs_mkdir`, `vfs_remove`, `vfs_rename`, `vfs_chmod`, `vfs_chown`, `vfs_mkfifo`, `vfs_create_or_fifo`, `vfs_statfs`, `vfs_statfs_at`, `vfs_fstatfs` (the last two in the kernel only), `vfs_chdir`, `vfs_load` (a whole regular file into memory, for firmware and driver modules; kernel only) |
| Errors | negative errno values named `VE_*`; `vfs_strerror` gives the text |
| Whole-file helpers | `file_read`, `file_write`, `file_append` (`include/c3os.h`). `file_write` rewrites in place and does not report a failed close |
| Exclusive create | `VO_EXCL` with `VO_CREAT`: `VE_EXIST` if the name exists; the check and the creation happen under the VFS lock |
| Rename, mkdir | `vfs_rename2` with `VR_NOREPLACE`: `VE_EXIST` if the target exists, checked under the lock that renames. `vfs_mkdir_mode` takes the permission bits; `vfs_mkdir` uses 0755 |
| Times | `struct vstat` has atime, mtime and ctime in seconds since 1970 UTC, 0 = unknown (clock not set, or littlefs). atime is set at creation and by `vfs_utimens`. The `*_ns` fields are never filled in and stay 0 |
| Setting times | `vfs_utimens` (by path, a link's own times) and `vfs_futimens` (by a descriptor opened for writing) set atime and mtime to the nanosecond, to "now" or not at all. "Now" for both: the owner, root or whoever may write; any other time: the owner or root. SenFS keeps them; littlefs keeps no times and answers `VE_NOTSUP`. Programs: `utimensat`; x86-64 also `utime` and `utimes` |
| Sizes | file sizes and positions are 64-bit; one read or write moves at most 2 GB |
| Seek | a position past the end is allowed; writing there leaves zeros in the gap |
| Not there | creating symbolic links (those on a disk written by a host are followed, [links-design.md](links-design.md)), shared memory mapping of files (private mappings are there: [kernel/memory-and-exec.md](../kernel/memory-and-exec.md#mapped-files-and-the-page-cache)), mounting anything but SenFS and FAT32 volumes of other disks; writing FAT32 |
| Other disks | with SenFS, up to three further volumes (SenFS, or [FAT32](#fat32-volumes) read-only) under `/volumes`, mounted on request by Disks or Files: `vfs_mount_volume`, `vfs_unmount_volume`; a rename between volumes is `VE_XDEV`. [disks-design.md](disks-design.md#43-mounting-more-than-one-volume) |

## Paths and names

A path has at most **1023 bytes** and a name at most **255** (SenFS's own limit). Anything longer fails with
`ENAMETOOLONG`; nothing is ever cut.

- **No path on a kernel stack.** Kernel stacks have 8 or 16 KB. Kernel code takes path buffers from
  `kernel/pathbuf.c` (`PATH_BUF(name)` in `include/pathbuf.h`): a heap buffer of `VPATH_MAX` bytes that is given
  back when it goes out of scope, with four of them kept for the next caller. A function that keeps a path for
  longer stores a copy of its own length (open files, folder watches).
- **No recursion per folder where a tree is destroyed.** A path of full length is some 500 folders deep. `rm -r`
  and `fs::remove_all` walk without recursion.
- **A command line** (`CMDLINE_MAX`, `include/shell.h`) holds 2111 bytes: two paths of full length and the
  command. Launching an app, the terminal's command and a typed line have this limit.
- **Programs built before the limits were raised** (interface 1, `sdk/include/c3os_abi.h`) keep running. Their
  directory records have 64 bytes of name: `C3_readdir` still writes those and leaves out an entry whose name does
  not fit. `C3_readdir2` gives the full record. Such a program also has 128-byte path buffers: the calls that fill
  a buffer take its size and answer `ERANGE` when a path does not fit.
- **littlefs** records the longest name of a volume when it formats it. A volume formatted before keeps names of
  63 bytes; one formatted now cannot be mounted by an older system.
- **Packages** keep their own limit of 127 bytes for an installed file ([packages.md](../packages/packages.md)).

## Owners and permissions

littlefs has no owners or modes, so the VFS stores `{uid, gid, mode}` in a custom attribute of each file and
directory. Without the attribute a file counts as `root:root 0644` and a directory as `0755`.

A new file or folder gets its owner and mode **in the step that creates it**: the driver interface takes them
(`fsd_open` with `VO_CREAT`, `fsd_mkdir`; `struct fsd_new` in `fs/fsdrv.h`). SenFS writes them into the inode it
creates, so no power cut and no commit can leave the entry with others (`tests/host/test_fsd_create.c`).
littlefs has to write the attribute separately and keeps that gap. Code that makes something private passes the
mode when it creates it (`vfs_create`, `vfs_mkdir_mode`, `vfsl_mkdir`) instead of changing it afterwards. The VFS checks
read, write and search permission against the calling task's `uid` and `gid`, including search permission on
every directory of the path and the sticky bit on `/tmp`. Root may do anything. Only the owner or root changes a mode, only root an owner. A process's `openat` ignores the mode argument: a new file gets 0644.
Sandboxed apps are also checked by path before the VFS ([sandbox-design.md](../security/sandbox-design.md)). See
[security.md](../security/security.md).

## Named pipes

A named pipe (FIFO) is a file with a name, owner, mode and times and **no data**: the bytes go through a pipe in
memory. `mknodat` (`mknod`, `mkfifo`) makes one with the umask applied; littlefs cannot (`VE_NOTSUP`). `stat`
reports `S_IFIFO`, `getdents64` `DT_FIFO`, `ls -l` shows `p`. Rename, links, `chmod`, `chown`, removal and the
permission and sandbox checks are those of any file.

A program opens one with `openat` (`proc/fifo.c`), as on Linux: every opener of the file shares one pipe of 64 KB,
reading waits in `open` for a writer and writing for a reader; with `O_NONBLOCK` a reader opens at once and a writer
without a reader gets `ENXIO`; `O_RDWR` never waits. Bytes that nobody has read are dropped with the last descriptor.
The kernel's own shell cannot open one.

The VFS side (`include/vfs.h`):

| Call | Behaviour |
|---|---|
| `vfs_create_or_fifo` | `vfs_create` for a caller that can open a pipe. For a FIFO, after the usual checks, it makes no descriptor, gives the key `{dev, ino}`, counts the open and returns `VFS_IS_FIFO`. No VFS lock is held on return, so the caller may wait for the other end |
| `vfs_fifo_put` | one per counted open: on the last release of what was opened, or when opening the pipe failed |
| `vfs_fifo_stat` | `fstat` of an open pipe: owner, mode, times and number of names, also after the last name is gone |
| `vfs_fifo_path`, `vfs_fifo_change` | `fchmod`, `fchown` and `futimens` of an open pipe, from either end: the call by path on the name the file has now, with all checks of that call, also the sandbox's. Without a name only what `fstat` says changes. A pipe with several hard links that lost the one it was opened by gives `ENOENT` |
| `vfs_open`, `vfs_create` | `VE_NOTSUP`: kernel code never waits on a pipe by accident |

The key never comes to mean another file: SenFS does not reuse the number of a committed file, the number carries
the volume, and a volume with a counted open cannot be unmounted (`VE_BUSY`), although the driver holds no handle
of it. Writes to a pipe change no times on the disk. `tests/host/test_fifo.c` checks these rules.

## Virtual directories

| Directory | Content |
|---|---|
| `/proc` | `clock`, `cpuinfo`, `cpus`, `gpudesktop` ([gpu-compositor.md](../graphics/gpu-compositor.md#where-it-stands-procgpudesktop)), `interrupts`, `meminfo`, `mounts`, `power` (battery, charger and lid, one `key=value` per line: `battery` is `present` or `none`, then `percent`, `state`, `minutes` (left, 0: not known), `voltage_mv`, `current_ma`, `charge_now`, `charge_full`, `charge_design`, `unit`, `cycles` and `temperature_c` (0: not known); always `ac` and `lid`, which may be `unknown`, and `changes`, a count of changes; [pc-boot.md](../platforms/pc-boot.md#battery-charger-and-lid)), `procs`, `reset`, `sensors` (temperatures in °C, `temp_<place>=52`, and fans, `fan1_rpm`, `fan1_min_rpm`, `fan1_max_rpm`; empty without a known sensor chip, [pc-boot.md](../platforms/pc-boot.md#temperatures-and-fans)), `services`, `stat`, `syslog`, `tasks`, `uptime`, `version`, `wakeups` ([what wakes the cores](../kernel/scheduler.md#counting-what-wakes-the-cores)), `watchdog`; a build with `AUDIO=1` adds `audio` ([audio-design.md](audio-design.md#commands-and-procaudio)). Read-only; the text is generated at open. A program also opens `/proc/self/maps`, its own memory map, which is made as it is read ([kernel/memory-and-exec.md](../kernel/memory-and-exec.md#the-list-of-ranges)) |
| `/dev` | the table of `fs/devfile.c`: `null`, `zero`, `full` (zeros; writing is `VE_NOSPC`), `random` and `urandom` (the same generator as `getrandom()`, any length; reading fails with `VE_IO` until it is seeded; writes are ignored), `tty` (the caller's terminal, registered by `proc/proc.c`; `ENXIO` without one) `gpu0` ([gpu-device.md](../graphics/gpu-device.md)), `compose` ([gpu-compositor.md](../graphics/gpu-compositor.md)) and whatever a driver registers |
| `/bin` | a listing of every shell command, so `ls /bin` and `which` work; the entries cannot be opened. The one exception: a program's path `/bin/sh` leads to `/usr/bin/sh` where the developer tools are installed ([developer-tools.md](../packages/developer-tools.md#binsh)) |
| `/system/packages` | the packages of the kernel image that are not installed ([packages.md](../packages/packages.md#languages-that-come-with-the-system)); read only |

The loader counts a file opened under `/data/apps`, `/data/codecs`, `/lib`, `/lib64` or `/usr/lib` as installed code
(`vfs_code_path()` in `fs/vfs.c`; [kernel/memory-and-exec.md](../kernel/memory-and-exec.md)).

`/proc/mounts` is fixed text and names littlefs whatever is mounted.

`/proc/meminfo` counts the page pool in `MemUsed`; its `FsCache` line is the part of it that the file system holds
as its cache (SenFS: tree nodes, given back at unmount; littlefs: 0). It grows as files are read and written, so
a check for a leak takes it off first.

A new `/proc` file is a generator function and a row in the table in `fs/proc.c`. The default buffer is 1536
bytes; a row can ask for more.

A new device file is a call of `devfile_register(name, ops, ctx, perm)` (`include/devfile.h`, at most 16 with
the built-in three, never removed). `ops` is a `struct fdops` (`include/fdops.h`): `open` makes the object of
one open and `close` releases it; `read`, `write`, `ioctl`, `nonblock` and `poll` work on that object. A
sandboxed process needs the permission `perm` to open it. The sound devices are not in the table: `openat`
handles them itself ([audio-design.md](audio-design.md)).

## Where data lives

| Path | Content | Doc |
|---|---|---|
| `/etc/passwd`, `/etc/shadow`, `/etc/group` | accounts | [security.md](../security/security.md) |
| `/etc/inittab`, `/etc/rc` | boot script and legacy service lines | [services.md](services.md) |
| `/etc/services.d/*.svc`, `/etc/services.off` | services added by root; which services stay off at boot | [services.md](services.md) |
| `/etc/settings.conf` | settings registry | [settings.md](settings.md) |
| `/etc/timezone`, `/etc/ntp.conf`, `/etc/crontab` | time | [time.md](time.md) |
| `/etc/firewall.conf`, `/etc/resolv.conf`, `/etc/ssh/` | network | [firewall.md](../network/firewall.md), [network.md](../network/network.md), [ssh.md](../network/ssh.md) |
| `/etc/sandbox.db` | sandbox grants | [sandbox-design.md](../security/sandbox-design.md) |
| `/data/apps/<id>/` | installed packages | [packages.md](../packages/packages.md) |
| `<home>/.trash` | the Trash | [trash.md](trash.md) |
| `/var/log/messages` | persistent kernel log | [reliability.md](reliability.md) |
| `/var/www` | files served by `httpd` | [apps.md](../apps/apps.md) |

## Limits

- Open files and directories system-wide: one for each 128 KB of RAM (64 to 4096). Per process: 256 descriptors,
  up to 1024 ([syscall-design.md](../kernel/syscall-design.md#limits-of-open-descriptors)).
- One disk file system, mounted at `/`.
- One VFS lock: while one task reads, writes or commits, other disk file calls wait.
- One disk request at a time (virtio-blk).
- `openat` takes `AT_FDCWD` or an absolute path only.
- littlefs: files up to 2 GB, one 4 KB block per request, and each block is erased (written with `0xff`) before it
  is written. Its allocator walks the whole file system after a mount and whenever its free blocks run out.

## Block cache and littlefs configuration

This section is about `FS=littlefs` only; SenFS has its own node cache (above). Between littlefs and the block
device `fs/lfs_drv.c` keeps a cache of 64 whole blocks (256 KB), write-through. Configuration (same file): block
size 4096, littlefs cache = one block, lookahead bitmap = one bit per block of the whole disk (capped at 1 MB,
which covers 32 GB), inline files up to 256 bytes, `block_cycles` 500. The cache and the driver are only entered
with the VFS lock held.

littlefs keeps no block cache of its own and re-reads directory blocks on every path lookup, a few bytes at a
time; its allocator has no free-block map on disk. The cache and the large lookahead bitmap keep both from
becoming disk requests. Being write-through, the cache does not change what is on the disk at any moment. But
littlefs reading back what it wrote sees the cache, so a device that silently stores something else (worn flash)
is no longer noticed; a flash port needs that check back.

## What is guaranteed after a power cut

**SenFS** (default): the disk holds the state of the last commit (see "Durability" above).

- After `fsync` or `sync` returns 0, everything written before it is on stable storage. `close()` promises nothing.
- `fsync` works on a folder too (`open` it read-only; in the kernel `vfs_opendir`): it commits the folder's whole
  volume, so the names created, renamed or removed in it are on stable storage. It reports a failed commit or flush
  like `fsync` of a file. The virtual folders (`/proc`, `/dev`, `/bin`, `/system`) have nothing to save.
- Changes survive in order, but a commit can fall between two steps: a large write may be there in part, and a
  file that was truncated and is being rewritten may be empty or partial.
- To replace a file safely, write a new one, `fsync` it, rename it over the old one and `fsync` the folder or
  `sync` (in Rust,
  `fs::Replacement`, which instead calls `fsync` on the new file again after the rename).

**littlefs**: when `close()` or `fsync` returns, or a call that changes a directory, the change is on stable
storage. A file changes to its new version at `close()` or `fsync`: after a cut it has the old or the new contents,
and a file that was being created may be missing or empty. `sync` does not write out what open files still hold.

Both file systems rely on `blockdev.sync()`. virtio-blk accepts the device's write cache (`VIRTIO_BLK_F_FLUSH`)
and sends a flush request; a failed flush fails the call that asked for it. A device without a write cache makes
every write durable by itself. "Stable storage" under QEMU means what the host does for a flush of the image file
with the default `cache=writeback`; `cache=unsafe` turns flushes off and voids all of the above. The updater writes
the system area outside the file system and calls `sync` where the order matters ([updates.md](updates.md)). The
stage loader has its own small polled driver, which also flushes.

## Tests

`tools/fs-test.py <build dir>` works through the shell and does not depend on which file system is built in: a
blank disk is formatted and survives reboots; disks that are neither blank nor ours are byte for byte unchanged
after a boot; exclusive create (also two tasks racing), rename without replace, `mkdir -m`, the name and path
limits, file times, renaming a directory with its subtree; with `--large`, files beyond 4 GB (not for littlefs).

`tools/powercut-test.py [build dir] [rounds] [seed]` serves the disk to QEMU from `tools/lossydisk.py`, an NBD
server that keeps writes in memory until the guest flushes. Each round runs a file workload, cuts the power while
writes are waiting, throws away about half of the unflushed writes and checks at the next boot that the file
system mounts without formatting and that every file whose `sync` had returned is intact. It does not cover torn
writes (half of one request) or a host that loses flushed data. Killing QEMU alone does not test this, because
the host keeps everything QEMU wrote.

The SenFS library has its own host tests in `senfs/tests/`.

## FAT32 volumes

A FAT32 volume of another disk, a USB stick above all, is mounted under `/volumes` like a SenFS one: a click on its
row in Files, or Mount in Disks. It is the way to bring a file, such as a
[driver](../drivers/missing-drivers.md#installing-from-a-file), to a computer with no network.

```mermaid
flowchart LR
    F["Files or Disks: mount"] --> M["disk_mount.c"]
    M --> D["senfs_drv.c: fsd_volume_mount()<br/>no SenFS there: try FAT32"]
    D --> V["fs/fatvol.c<br/>the volume and its buffers"]
    V --> R["lib/fatread.c<br/>boot sector, table, folders, names"]
    R --> B["view of the partition<br/>(struct blockdev)"]
```

| Topic | Behaviour |
|---|---|
| Writing | none: every change fails with `EROFS`, for root too, and the volume is listed as read-only |
| Owners and modes | everything is root's; files are 0444, folders 0555, so nothing runs from a stick |
| Names | long names as UTF-8, up to 255 bytes; ASCII letters match in either case. A name with `/` or a control character is not listed. Bytes above ASCII in an 8.3 name without a long one show as `_` |
| Times | the entry's modification time, taken as UTC although FAT keeps the local time of whoever wrote it |
| Label | of the root folder's label entry, else of the boot sector; `USB` if there is none |
| Free space | what the volume's information sector says; nothing free if it says nothing |
| Mapped files, page cache | none: reads go to the disk each time |
| Not read | FAT12, FAT16 and exFAT, sectors that are not the drive's size |

The driver keeps 36 KiB for a mounted volume: one sector of the table and a 32 KiB buffer, through which every read
goes. A volume is what a stranger wrote: every number of it is checked, a chain of clusters is followed no further
than the file's size or a folder's 65536 entries, and `tests/host/fatread_test.c` reads thousands of damaged volumes
with the sanitizers on. `tools/usb-fat-test.py` reads a stick in QEMU and checks that not one byte of it changed.

## Locks and watches

Programs can lock files (`fcntl` record locks and `flock`, advice only) and watch files and folders for
changes (`inotify`). Paths of the `*at` calls may start at an open folder. The rules and limits are in
[syscall-design.md](../kernel/syscall-design.md#file-locks).
