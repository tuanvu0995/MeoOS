# Disks: design

The Disks app and the kernel work under it, and the list of disks and write guard that the installer uses too.
[Section 12](#12-where-to-resume) says what of it is written and what has been run.

## 1. Scope

Version 1:

- See every drive and its volumes, with a partition bar.
- See what uses the space of a mounted volume, folder by folder (only what the user may read).
- Check a mounted SenFS volume (scrub). Errors are reported, not repaired.
- Mount and eject drives other than the system drive.
- Erase a whole **external** (USB) drive into a GPT with one named SenFS volume. An internal drive only in a
  build for that, on a virtual machine ([6.2](#62-writing-a-disk)).

Installing onto a disk is the installer's work ([installer-design.md](installer-design.md)); the rules under which
the kernel lets it write are in [section 6](#6-safety-rules).

Writing anything, erase and mounted volumes included, works on virtual machines only until the drivers' write
paths have been audited: on a real machine an external volume mounts read-only, Erase says why it cannot, and the
installer's job does not write an external disk (`guard_write_machine()`).

Version 2, not designed here: creating, deleting, resizing and renaming partitions; disk images.

Files lists the drives in its sidebar, mounts and ejects them ([ui-guide.md](../ui/ui-guide.md), "Files").

Later: a drive icon in the status bar, repair in the app, SMART, writing FAT, exFAT. SenFS cannot shrink.

## 2. Where the parts are

| Area | What it does | Where |
|---|---|---|
| Disk list and guard | every whole disk, read-only except for one job or mounted volumes | `kernel/disks.c` |
| Contents | partition tables, file systems, what is on a disk | `lib/gpt.c`, `lib/diskscan.c` |
| What is on a disk | the warnings, the sets of several disks, the system disk | `lib/diskguard.c`, `lib/diskreport.c` |
| Erase | GPT and one SenFS volume, as a disk job | `kernel/disk_erase.c` |
| Mounted volumes | which partition is mounted where | `kernel/disk_mount.c` |
| Check | the scrub of a mounted volume, in the background | `kernel/disk_check.c` |
| Several volumes | one SenFS driver with a table of volumes | `fs/senfs_drv.c`, `fs/vfs.c` |
| Drivers in the list | virtio-blk (no write), USB (write, sync), NVMe and SATA (read only; write and flush with `DISK_INTERNAL_GRANT=1` or `DISK_INTERNAL_ERASE=1`) | `drivers/` |
| Consent | "disk-erase", "disk-erase-internal", "disk-install" | `gui/admin.c` |

## 3. Layers

```
rust/c3apps/src/bin/disks/        the app: shows, asks, starts operations
sdk/rust/meokit/src/disks.rs          safe wrappers
sdk/user/lib/disks.c                  system call wrappers
kernel/disk_sys.c                 system calls: copy in and out, permissions
kernel/disks.c                    the disk list and write guard, scan, mount requests, erase job
    lib/diskreport.c, diskguard.c what is warned of; the system disk
    lib/diskscan.c, lib/gpt.c     partition tables and contents
    fs/ (VFS)                     mounting and scrub
    senfs/                        probe and mkfs of drives that are not mounted
drivers/*                         register their disks with disk_add()
```

Every rule of [section 6](#6-safety-rules) is enforced in the kernel. The app repeats them only to grey out
controls.

## 4. Kernel

### 4.1 Several disks

Every disk of the machine is in one list ([4.2](#42-the-disk-list-and-the-write-guard)):

| Kind | Driver | In version 1 of the app |
|---|---|---|
| internal | virtio-blk (its static `vb` becomes an array); NVMe and SATA on the PC | read-only, whatever it holds |
| external | USB mass storage, flag `BLK_REMOVABLE` | read, mount, eject, erase |

In QEMU, internal drives are virtio, NVMe or SATA disks and external ones `usb-storage` devices, which can be
added and removed while it runs.

**Which disk is the root (required first step, branch `disk-rootpick`).** QEMU `virt` fills the virtio-mmio slots
from the highest one down, so a second disk added on the command line is found first and would be taken for the
root. The disk is chosen **by what is on it, never by its slot**:

- Started by the stage loader: the one A/B disk. Two A/B disks: the loader halts, the kernel uses none.
- Direct boot: the one disk with a system on it (A/B, or a file system over the whole disk). If a disk cannot be
  read, nothing is chosen.
- With several disks a blank-looking one is never chosen, so nothing is ever formatted by guess.
- When the choice cannot be made, no disk is used, and no USB disk is taken instead.

The loader passes no disk identity on QEMU `virt`; "exactly one, else none" makes loader and kernel agree.

### 4.2 The disk list and the write guard

**One list** (`include/disks.h`, `kernel/disks.c`): every disk driver (virtio-blk, USB mass storage, NVMe, SATA)
registers its whole disks with `disk_add()`. It replaces the read-only list of the internal disks that the
installer work started (`drivers/storage/disks.c`); `struct disk` and `disk_add()` keep their shape.

| Per disk | Meaning |
|---|---|
| `id` | a number never reused until the next boot |
| bus, model, serial | the identity that survives a restart |
| sector size, sectors | size |
| removable | external (USB) or internal |
| in use | the system disk, the log disk, mounted, or held by a grant |
| contents | EFI, Windows (NTFS, BitLocker, Microsoft partitions), Linux, another system, this system, data, unknown, unreadable |

One rmutex guards the list; an operation marks its disk busy and releases the mutex while it works. A `change`
counter per disk moves whenever its contents change (a grant ends, a rescan, removal), and a global generation
lets apps see that something changed.

**The guard.** A driver's `write` function is stored in the list and called from nowhere else. Everybody gets a
disk as a `struct blockdev` from the list: its `write` fails with `BLK_EROFS`. **No process ever holds raw write
access.** Writing is done by **one kernel job** at a time, started through the list with the disk, the purpose and
the **sector ranges** it will write. The job gets a view that the block layer checks on every write: the caller is
the job's own task, the whole write lies inside one declared range, and the grant still holds. The view is dead
when the job returns, when the task that asked exits, or when the disk leaves. A driver that registers no `write`
function can never be granted. The system disk is not granted to anybody: its data partition stays the root view
it is today, with the same protection of the system area (`include/ab.h`). Disks with sectors other than 512
bytes are not granted for now.

A disk is refused only when it cannot be written correctly or must be kept ([section 6.1](#61-all-drives)). What
it holds decides nothing: it is read for the warnings ([6.4](#64-the-warnings)) by functions without kernel
services, so that host tests drive every case. A disk is never called blank: a few sectors read do not prove that.

A partition is a `blockdev` view (first sector and length over another view), and can be written only where its
parent can.

Classification of a drive:

| Found | Shown as | Method |
|---|---|---|
| the drive the system runs from | system drive; slots and data from the A/B superblock | `update.c`, `usb_root.c` |
| GPT | its partitions | `lib/gpt.c` |
| SenFS on the whole drive | one volume | `senfs_probe` |
| MBR, damaged GPT, unsupported GPT | that, by name | `lib/gpt.c` |
| anything else, **all zeros at the ends included** | unknown contents | |
| a read fails | unreadable | |

**There is no "empty drive" class.** Zeros in the first and last MiB do not prove a drive is blank: data can lie
anywhere between them. The app never calls a drive empty.

Each partition is classified the same way (`senfs_probe`: SenFS, damaged SenFS, newer SenFS, other).

SenFS partitions use the GPT type `44b6b2ad-248e-46b3-a85b-3a7e77decae0`.

### 4.3 Mounting more than one volume

The VFS still has one file system driver and one lock. The SenFS driver keeps a table of volumes: the root and up
to three more (`VFS_VOLUMES_MAX`), each mounted below `/volumes`.

```mermaid
flowchart LR
    A["Disks app: Mount"] --> M["disk_mount.c"]
    M --> L["disks.c: disk_volume_open()<br/>view of the partition, writable only for an external disk"]
    M --> V["vfs_mount_volume(): folder /volumes/label"]
    V --> D["senfs_drv.c: fsd_volume_mount()"]
    P["any path below /volumes/label"] --> D
```

- A call with a path is served by the volume whose mount point the path is at or below; a call with an open file by
  the volume it was opened on. `fs/vfs.c` does not look volumes up; it only tells a further volume from the root,
  for the two rules below.
- The numbers of files carry the volume above bit 48, so they are unique and the page cache needs no other key.
- A rename from one volume to another fails with `EXDEV`, a clone with `ENOTSUP` (copies then move the data).
  A mount point and the folders above it cannot be removed or renamed (`EBUSY`).
- The mount point is named after the label (`disk` where it cannot be a folder name), with ` 2`, ` 3` on a clash.
- Eject is refused (`EBUSY`) while a file is open or mapped or a task's working directory is inside.
- A volume of a disk that was pulled out is let go at once. One that is still used (an open or mapped file, a
  working folder) follows within half a second of the last use ending: the task `disk-mounts` tries again, and a
  disk call does the same.
- An internal volume is mounted read-only, and nothing is mounted unless asked for.
- The volumes beyond the root have 256 KiB of cache, 64 KiB of dirty nodes and a 64 KiB write buffer each.
- A FAT32 volume takes one of the three places and is read-only: [filesystem.md](filesystem.md#fat32-volumes). It has
  nothing to check.
- littlefs has one volume; mounting fails with `ENOTSUP`.

**A slow drive and the one lock.** While a call waits for a drive, every other file call waits too. So that the
system root waits no longer than it must:

- One call of `vfs_copy` moves at most 256 KiB (4 MiB on the root alone) where one of the files is on a further
  volume; the caller calls again, as after any short copy. Sharing blocks (clone) moves no data and is not cut.
- The periodic commit takes the lock once for each volume, the root first, and keeps only the volume's number
  between two of them: a volume that was unmounted or replaced meanwhile is looked up again.
- `vfs_shutdown()`, once it holds the lock, commits and unmounts the root before it writes a further volume. (The
  one exception: an open file of a further volume for whose name there was no memory is written out first.)

This shortens the waits and does not remove them: one read, write or commit that hangs still holds the lock. The
root-first order of shutdown starts only in `vfs_shutdown()`. The steps before it (`kernel/power.c`) can still wait
for a stuck drive, and until they are through, the root's latest changes may not be committed:

- any step that needs the lock, while the periodic commit of a further volume hangs;
- `settings_flush()`, where a setting is unsaved: its `vfs_sync()` commits all volumes under one hold of the lock
  (the root first, but it returns only after the last);
- `proc_writeback_all()`: what programs wrote through memory mappings is written back in no order of volumes.

**Next step.** The real cure is a time limit on each I/O as a whole, so that a stuck drive soon gives an error (today
a single USB transfer has a limit, but one commit is made of many), or a lock for each volume, so that only calls on
that drive wait.

**Space figures.** `statfs` and `fstatfs` answer for the volume that the path or the open file is on. The path has
passed the ordinary path rule first, so a program learns the figures of a volume only where it may read something;
`fstatfs` needs a descriptor the program already holds. `/proc`, `/dev` and `/bin` answer for the system volume.
`vfs_statfs()` of the C library and `fs::disk_usage()` take no path and are about the system volume;
`vfs_statfs_at()` and `fs::disk_usage_at()` are about the volume of a path.

**Known limits** of the further volumes:

- A sandboxed app cannot write under `/volumes`.
- Twice, on a heavily loaded build machine in QEMU, the Files window stopped answering for at least half a minute
  after a stick was pulled right after a copy; it was not reproduced in about 200 repeats. The likely cause, disk
  calls on the window's own thread while transfers to the pulled stick timed out, is gone for the list of drives
  and for mounting; the copy engine still reads and writes on that thread.
- An eject can lose the report of an earlier failed write-back: whoever had not asked for it with `fsync` is not told.
- A watch on a folder of a volume stays after the eject.
- One drive pulled out while something still uses it makes every `sync` fail until it is let go.

**Being told.** `/volumes` exists from the start, and a watch on it (`inotify`) sees a volume's folder being made
and removed. A disk that appears or leaves, mounted or not, is reported there too, as an entry `.disk-<id>` made or
removed. No such entry exists: the event only says to ask for the disks and volumes again.

**Ejected.** An external disk whose last volume was ejected, and that is still plugged in, has `C3_DISK_EJECTED` in
`C3_disks`: a list of drives leaves it out (`ejected` in `meokit::disks::Disk`). Mounting one of its volumes clears
it, and plugged in again it is a new disk. It comes with the same event as a disk that left or appeared. A disk of
which nothing was mounted cannot be ejected.

```mermaid
sequenceDiagram
    participant D as driver (usb task)
    participant L as disks.c
    participant T as task disk-mounts
    participant V as vfs.c
    D->>L: disk_remove(), under usb_lock()
    L->>V: vfs_disk_event(): fsnotify's mutex only
    L->>T: disk_mounts_left(): sem_post()
    T->>V: vfs_unmount_volume(), no driver lock held
```

The driver cannot unmount by itself: it holds `usb_lock()`, and the file system lock is held over calls into the
driver. The order is `disk_mount.c`'s lock, the VFS's names and file system locks, the disk's `io`, the USB lock.

**Moving between volumes.** A rename cannot do it, so whoever moves files asks which volume a path is on and
copies instead. `C3_volumes` lists the mount points, for every program. There is no device number in
`struct vstat`: the mount points are enough and its layout is shared with programs.

- The copy engine of Files and the desktop (`copyjob.rs`, `diskfs.rs`) copies, flushes and then removes each
  source file.
- The shell's `mv` copies to `<name>.part` beside the destination, flushes, renames it into place and only then
  removes the source. It keeps modes, and owners when root runs it.
- The Trash of an item on another volume is `<mount point>/.Trash-<uid>` ([trash.md](trash.md)), so trashing
  stays a rename.

### 4.4 Check

SenFS scrub runs inside the file system driver, because the library handle lives there:
`vfs_scrub_start(mount point)`, `vfs_scrub_step(budget, ...)`, `vfs_scrub_end()`. `kernel/disk_check.c` runs it in
a kernel task, one check at a time, 64 blocks per hold of the file system lock and a short pause after each, so
other file calls get the lock in between. A check reads only; it can be cancelled, and eject ends it. The
system volume (`/`) and every mounted volume can be checked. The log names the first 16 damaged places.

### 4.5 Erase

`C3_disk_erase` (`kernel/disk_erase.c`) starts the disk job for the whole drive; the app polls `C3_disk_job`.

1. The job takes the consent, checks the refusals of [section 6](#6-safety-rules) and asks at the machine.
2. The first and last MiB are zeroed (`gpt_clear`).
3. A GPT with one partition over the drive, aligned to 1 MiB, type SenFS.
4. `senfs_mkfs` with the chosen label; the top folder is given to the user who asked.
5. Sync, then the table and the volume are read back.

The name of the new volume is checked before the job starts, so that a refused name writes nothing
(`lib/volname.c`): 1 to 31 bytes of well-formed UTF-8, without "/" and control characters, neither "." nor "..".

A failure after step 2 leaves a drive that shows what is left, and the app says that erasing failed. The new
volume is not mounted by itself.

## 5. System calls

Block `0x10A4-0x10AF`, defined in `sdk/include/disk_abi.h` with the records; `sdk/rust/meokit/src/disks.rs` has copies of
their layouts. All are for system programs.

| Number | Call | What it does |
|---|---|---|
| 0x10A4 | `C3_volumes` | the mounted volumes of other disks: disk, partition, mount point, read-only; for every program |
| 0x10A5 | `C3_disks` | the disks, each with its bus and why it cannot be erased |
| 0x10A6 | `C3_disk_parts` | its partitions, or one entry for a disk without a table: file system, mount point |
| 0x10A7 | `C3_disk_mount` | mount the SenFS or FAT32 volume of a partition |
| 0x10A8 | `C3_disk_unmount` | eject it |
| 0x10A9 | `C3_disk_erase` | start erasing a disk, for the Disks app only; needs the consent "disk-erase", for an internal disk "disk-erase-internal" |
| 0x10AA | `C3_disk_check` | start, follow or stop the check of a mounted volume |
| 0x10AB | `C3_disk_job` | progress and result of the running or last erase |

## 6. Safety rules

### 6.1 All drives

| Rule | Where |
|---|---|
| Every disk can be erased, whatever it holds; what it holds is warned of ([6.4](#64-the-warnings)) | `disks.c`, `lib/diskreport.c` |
| The disk the system runs from, the log disk and a disk with the booted GPT identifier are never written | `disks.c`, `guard_system_disk()` |
| One disk per confirmation: an administrator's password, the last four characters of the serial, then Y at the machine | `gui/admin.c`, `kernel/confirm.c` |
| No answer by SSH, the serial console or injected input; no time after which a question counts as accepted | the same |
| The drive is asked for its identity before every write; the partition table is compared before the first write and in each later phase | `lib/diskseen.c` |
| USB is not supported yet on a real computer: the USB write path is not audited, so an external disk is written on a virtual machine only | `guard_write_machine()` |

A disk is refused only when it cannot be written correctly, or must be kept
([installer-design.md](installer-design.md#which-disks-can-be-chosen) lists the reasons, the same for erasing).
There is no safety lock.

### 6.2 Writing a disk

#### The build

| Rule | Detail |
|---|---|
| Off by default | every command of the NVMe and SATA drivers that changes a disk is compiled only with `DISK_INTERNAL_GRANT=1`, `DISK_INTERNAL_ERASE=1` or `DISK_INTERNAL_ROOT=1`. Without them those drivers register no `write` function |
| Two commands | NVMe and SATA have **write and flush** and nothing else that changes a disk: no format, sanitize, secure erase, trim, write zeroes, namespace or firmware command |
| Separate grants | `DISK_INTERNAL_GRANT` lets the installer write an internal disk, `DISK_INTERNAL_ERASE` the Disks app (on a virtual machine only); neither gives the other. `DISK_INTERNAL_ROOT` grants no disk |
| No stick images, no updates | the Makefile refuses the flags for the boot stick targets, but for the install stick ([installer-design.md](installer-design.md#the-install-stick)); `tools/c3update.py` makes no image of a kernel with a grant |
| Named | the version mark of the build says which grants it has |
| Reviewed | the NVMe, SATA and USB write paths need their own review before a real machine |

#### The grant

| Step | Rule |
|---|---|
| Who asks | the installer's or the Disks system app, checked by the kernel from the calling process: a shell, root and other programs are refused |
| Bound to one disk | the disk's `id` and `change` counter |
| Password and serial | the display server's dialog, action `disk-erase`, `disk-erase-internal` or `disk-install`, worded by the kernel from its own list. The terminal path (`session_admin_approve`, so SSH) refuses every disk action |
| Confirmed at the machine | `confirm_ask()` (`include/confirm.h`), which only the keyboard drivers can answer: the disk's name with the end of its serial, the warning lines of [6.4](#64-the-warnings) and that it cannot be undone (an erase from Disks adds a line with model, size and bus) |
| Read again | the refusals are checked again after the question. The disk is remembered as it was when the question was asked: its identity, the partition table, the first and last MiB and the first 64 KiB of every partition |
| Before every write | the drive is asked for its identity (NVMe Identify, ATA IDENTIFY DEVICE). One that does not answer, or answers differently, leaves the list. Before the first write the refusals and everything remembered are compared too |
| Each later phase | the identity and the partition table as the job wrote it are compared again. Any difference: nothing more is written (`-ESTALE`) |
| One kernel job | the kernel writes; the grant ends when the job returns, when the task that asked exits or when the disk leaves, and it is only in memory |
| No kexec meanwhile | refused while a disk job runs |

USB and virtio drivers ask nothing again: a disk that leaves is removed from the list by its driver, and what it
registered stands. A sector that cannot be read counts as such in the comparison. Writes into a mounted volume are
not checked this way.

### 6.3 Which disk the system runs from

Decided by `guard_system_disk()` (`lib/diskguard.c`) from every listed disk:

- **Exactly one** disk must be marked as the system disk by its driver.
- When the boot loader named a disk (its GPT disk GUID), exactly one listed disk carries that GUID, and it is the
  marked one.

If either fails, no internal disk is written: the one disk that must be kept is unknown. Besides, **any disk whose
GPT disk GUID equals the booted one** is refused unless it is the system disk itself: a boot stick that was pulled
out and plugged in again is a new disk in the list, without the mark.

### 6.4 The warnings

`disk_report()` (`lib/diskreport.c`) reads the disk and every other disk but the running one.

**The rows** (the installer's box; never blank): a set of disks, for Linux md with the number of its disks, its
size and each other disk of it that is in the machine; one row per system (Windows, Linux, MeoOS, another); the other
volumes in the order of their labels; a disk that cannot be read; the boot files with the systems their loaders
name. Each row has a label and "412G used", or the size when the file system does not say what is used (NTFS, ext,
exFAT, FAT16, FAT32, XFS and btrfs do).

**The warning lines**, at most two. First what is lost on this disk, the first of these that holds:

| Line | When |
|---|---|
| The whole set will be lost. | a member of Linux md, DDF, Intel RST, LVM, ZFS, Windows dynamic disks, or a btrfs file system on several devices (`guard_set_member()`) |
| *Systems* will be deleted. | what `lib/diskscan.c` finds. Not said when only the files that start a system are here and the system is on another disk |
| Everything in it will be lost. | a BitLocker or LUKS volume |
| Everything on it will be lost. | a volume of files (NTFS, exFAT, FAT or unknown data), a partition table that is not understood, or a sector that cannot be read |
| (none) | an empty disk, or nothing on it but partitions without files |

Then, when it holds: "*System* on *disk* may stop starting.": a loader of that system here, and its own volume on
another disk. A guess: what a loader starts is not read.

"This cannot be undone." follows, always. The question at the machine shows the disk, the warning lines and that
sentence. An ext volume is taken for a Linux system's: whether one is installed on it is not read.

The Disks app's own dialog keeps its words (`C3_WARN_*`, `guard_erase_check()`).

Host tests: `tests/host/diskreport_test.c`, `diskseen_test.c` (a disk swapped, removed or changed) and
`diskguard_test.c` (the system disk decision, the sets). In QEMU,
`tools/disks-internal-test.py`, not run since this rule changed.

## 7. The app

`rust/c3apps/src/bin/disks/`, a system app, laid out to the approved drawing, 720 px wide. It declares no menus,
so there is no strip under the title bar; Ctrl+R reads the disks again.

| File | What it holds |
|---|---|
| `main.rs` | the state, the column of disks, the toolbar, the dialogs, the status bar |
| `volumes.rs` | the bar, the table of volumes and the panel of the selected one |
| `usage.rs` | counting the home folder, and the Usage page |
| `words.rs` | names, sizes, colours and states of disks and volumes |

- **Toolbar:** the switch Volumes | Usage; at the right Check (where there is something to check), Eject or Mount
  (not for the system disk) and Erase... (red while it can be pressed). In Usage: Show in Files.
- **Left column**, 160 px: the disks under Internal and External, by short name ("System disk", "NVMe disk",
  "SATA disk", "USB stick", numbered from the second of a kind).
- **Volumes:** the model and "96M, NVMe"; a bar of the partitions and the unused space (below 8 MiB or a hundredth
  of the disk is not shown); the table Volume, Format, Size, State; and for a mounted volume a panel with Used and
  Last check. A row is there only when its figure is known, and a panel without rows is not shown: Used is known for
  the system volume only (the app asks `fs::disk_usage()`, which is about that volume), Last check once a check of that volume ran since startup.
  A volume where Windows was found is named "Windows", whatever its partition is called. Grey parts are EFI,
  recovery, reserved and system slots, blue Windows and Linux, teal the system volume, green other SenFS, yellow
  other data.
- **Usage:** every folder of the user's home with a bar of its share of the used space. The app counts it with the
  ordinary file calls, in the background, and only what the user can read.
- **Status bar:** the running erase ("Erasing") or the check of a volume of the selected disk ("Backup: no
  errors"), what the last action said, why the selected disk cannot be erased ("System disk: layout locked"),
  else the number of volumes or folders. One line, with no path and no full stop; what an action said goes when
  another disk is selected.
- **Erase:** every box is a window of its own over the Disks window. The question "Erase <model>?" with what will
  be deleted ("Windows on this disk will be deleted."),
  Cancel and a red Erase that Enter never presses; then the administrator dialog, which also asks for the end of
  the serial, then the kernel's question at the machine. For an external disk the first question
  also has the fields Name ("Untitled" until changed; Erase does nothing while the name cannot be used) and Format
  (SenFS, the only one). The new volume of an internal disk is named "Untitled". While the job runs, a second box
  shows "Erasing <model>", a meter of the steps done and a greyed Cancel: an erase cannot be stopped.

## 8. `lib/gpt.c`

Partition tables as bytes: no heap, no kernel services, the device is three callbacks, so the same file is tested on
the build host (`make -C tests/host`). The interface and its limits are in `include/gpt.h`.

- **Read.** Both copies are checked (signature, header CRC, own position, bounds, entry CRC, every partition inside
  the usable area, no overlap). The primary wins; the backup is used when the primary is bad. Flags say when a copy
  is bad, when the two differ and when the MBR is hybrid.
- **Answers.** A table; MBR (a boot signature and no protective entry, which includes FAT and NTFS boot sectors);
  none; damaged (a GPT was here); unsupported (newer revision, larger entry array or more than `GPT_MAX_PARTS`
  partitions). A read error that leaves no good copy is an I/O error, never "none". "None" does not mean blank: a
  file system may cover the whole drive.
- **Write.** The table is validated first, then backup entries and header, flush, protective MBR, primary entries and
  header, flush. A power cut leaves at least one good copy when the drive had a table before.
- `gpt_clear` zeroes the first and last MiB.

The CRC-32 is local to the file. `ab_crc32` (`lib/ab.c`) computes the same sum but its file drags in signature
code; moving both to one `lib/crc32.c` is a change of its own.

## 9. Ownership

| Files | Who changes them |
|---|---|
| `lib/gpt.c`, `include/gpt.h`, `tests/host/gpt_test.c`, `kernel/disk*.c`, `sdk/include/disk_abi.h`, `sdk/user/lib/disks.c`, `sdk/rust/meokit/src/disks.rs`, `rust/c3apps/src/bin/disks/`, `tools/disks-qemu-test.py`, `tools/disks-internal-test.py`, this document | the Disks work alone |
| `include/disks.h`, `lib/diskguard.c`, `lib/diskscan.c`, `include/diskscan.h` (the scanner started as installer work) | the Disks work; the installer registers its drivers and asks for grants |
| `drivers/usb/` and `drivers/storage/` write paths | reviewed by the safety audit before merge; no PC image holds them before that |
| `fs/`, `include/vfs.h`, `drivers/vblk.c` | written by the Disks work, reviewed by the file system work before merge. Small commits on the newest `main`: `fs/vfs.c` also has pending changes for sockets, processes (page cache) and `copy_file_range` |
| `proc/`, `include/hal.h`, `soc/qemu-virt/platform.c`, `soc/qemu-virt/boot/loader.c`, `gui/admin.c`, `gui/compositor.c` (Start menu), `apps/launcher.rs` | shared: small, separate commits |

## 10. Steps

Every step builds without warnings and is checked before the next. Tests use **only disk images made for the test**,
never a developer's working disk or a real drive.

| Step | Content | Files touched outside the Disks work | Test |
|---|---|---|---|
| 1 (done) | `lib/gpt.c` | `tests/host/Makefile` | host tests with ASan and UBSan; a written image is read by an independent tool |
| 2 | the system disk chosen by content (own branch) | `drivers/vblk.c`, `loader.c` | a second disk image in both slot orders, direct boot and through the loader |
| 3 | the disk list and the guard; virtio and USB disks register, and the installer's drivers | `drivers/vblk.c`, `drivers/usb/`, `drivers/storage/`, `platform.c` | boot with extra virtio and USB disks; a USB disk added and removed while it runs |
| 4 | `kernel/disks.c`: table, scan, classes, guards; calls 0x10A5, 0x10A6; `kernel/disk_sys.c`; wrappers | none | host tests of classes and guards on fake block devices; QEMU with prepared images |
| 5 | the app, read-only views | launcher, Start menu | screenshots in QEMU |
| 6 | erase job and its grant, consent, erase dialog | `gui/admin.c`, `drivers/usb/` | QEMU: every refusal of section 6; erase of a test USB image, then `senfs check` on the host; every other image unchanged (hash) |
| 7 | multi-volume VFS, mount and eject, `C3_volumes`, `dev` and `ino` | `fs/`, `include/vfs.h`, `proc/` | open file blocks eject; data survives eject and reboot; power cut |
| 8 | check | `fs/senfs_drv.c` | scrub of a clean image and of one with a damaged block |
| 9 | used by folder | none | QEMU |

## 11. Open questions

1. Whether mounting a volume should happen at boot once the user mounted it. Version 1: no.

## 12. Where to resume

**Branch `disk-list`.** Steps 1 to 8 of section 10 are written. Run in QEMU on amd64: the listing
(`tools/disks-qemu-test.py`) and erasing internal NVMe and SATA disks
(`tools/disks-internal-test.py`), both **before the rules of section 6 changed**: not run since. Not exercised in
QEMU: the set warnings (host tests only), a disk pulled during the job, and the check before the first write.

| Still to do |
|---|
| in QEMU with `usb-storage` test images: every refusal, an erase checked with `senfs check` on the host, mount, write, check, move, eject, a disk pulled while mounted, every other image unchanged |
| review by the file system work of `fs/` and `drivers/vblk.c`; audit of the USB write path before any PC image holds it |
| the installer's QEMU tests (`tools/install-test.py`, `tools/installed-boot-test.py`); review of the NVMe and SATA write paths before a real machine |
| the safety audit's second look at its two findings in `lib/diskscan.c`, fixed in this branch: no merge before it agrees |
