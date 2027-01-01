# Boot stick layout with a data partition that survives new images

An installed disk has its own layout, with system slots ([installer-design.md](installer-design.md#the-layout-written));
the stick has none and its loader boots itself. The install stick also carries the image to install as
`SENOS/SYSTEM.UPD` on partition 1.

**State:** the kernel's rules, `tools/mkgpt.py` and the PC image targets are built and tested in QEMU
([usb.md](usb.md#tested), `tools/pc-boot-test.py`); the writing tool (outside the repository) is tested on image
files only, and nothing has run on the stick. It changes
[pc-boot.md](pc-boot.md), "Files on the stick".

Goal: the stick keeps accounts, files, installed packages and settings when a new system is written to it.

## Partitions

GPT, 512-byte sectors, for the 240 328 704-sector (123 GB) stick in use. The tools take the size of the stick as
an argument.

| # | Type GUID | First sector | Sectors | Size | Content |
|---|---|---|---|---|---|
| 1 | EFI system (FAT32, 512-byte clusters) | 2048 | 131 072 | 64 MiB | the system (`BOOTX64.EFI`) and the log files |
| 2 | `18443b15-07ab-4dae-8991-ee8e8c72ff56` (as today) | 8 390 656 | 231 936 000 | 110.6 GiB (118.8 GB) | one SenFS volume, mounted as `/` |
| 3 | `c7bf1400-0db5-412f-af09-97a091c39994` ("SenOS system", the old product name, kept so that sticks already written can be updated) | 133 120 | 8 257 536 | 3.9 GiB | reserved for the system (the two update slots later); nothing writes, formats or mounts it |

- Partition 1 is small on purpose. A 4 GiB partition with 32 KB clusters was the first design; the PC
  (MSI B560, AMI firmware) did not start from that stick, although it had started from one with a 64 MiB partition
  of 512-byte clusters and otherwise the same fields, and QEMU's OVMF starts both. That the size was the cause is
  **not proven**; this layout goes back to what the machine is known to accept.
- The system is one file today (about 10 MB). The space up to 4 GiB is kept for it as partition 3: the third
  entry of the table, between the other two on the disk, so that partitions 1 and 2 keep their numbers. Its GUID
  follows from the disk's (`uuid5`), so the file of GUIDs needs no fourth one.
- Partition 2 is the whole root file system, not only `/home`. Everything that is written already lives there:
  `/home`, `/root` (with `authorized_keys`), `/etc` (accounts, settings, SSH host key, services, firewall),
  `/data/apps` (installed packages, WebKit and codec add-ons included) and `/var`. The kernel needs no second
  mount, which the VFS does not have.
- The disk GUID and both partition GUIDs are **fixed for one stick**: made once, kept in a file outside the
  repository and given to the image tool (`--ids`). An update then finds the table it expects, byte for byte.
  They are for the real stick only: a test image is made without that file, so that it is never taken for the
  stick's.

```mermaid
flowchart LR
    B["loader: GUID of the boot disk"] --> D["the one USB disk with that GUID"]
    D --> P1["partition 1: system and logs<br/>rewritten by a new image"]
    D --> P2["partition 2: SenFS, /<br/>never rewritten by an update"]
```

## How the kernel finds and mounts the data

Unchanged: `usb_root_find()` takes only the disk with the loader's GUID and on it the first partition of the
type above ([usb.md](usb.md#the-boot-stick)). Two disks with that GUID: none is used.

| State of partition 2 | What happens |
|---|---|
| a usable SenFS volume | mounted as `/` |
| missing, or the table fails its checks | the system starts without a disk; the log names the disk and says why |
| blank | the system starts without a disk, **not formatted** (change: today a blank partition is formatted) |
| not recognised, newer format, or damaged beyond mounting | the system starts without a disk, nothing is written (as today) |

Without a disk there are no accounts: `root` can log in on the console only and the SSH server lets nobody in.
`KERNEL.LOG` on partition 1 is still written. `mkfs --erase-disk` typed by root stays the one way the running
system formats this partition.

The root view of a boot disk chosen by GUID carries `BLK_KEEP_BLANK` (`include/hal.h`), which stops
`vfs_mount_root` from formatting a blank disk. One exception keeps the images with an empty partition working:
bit 48 of the partition's GPT attributes, which `tools/mkgpt.py` sets for `--data-mb` and A/B images and never
for `--disk-sectors`. QEMU's virtio disk keeps today's behaviour.

A boot disk with more than one partition of the data type is not used.

## Without the data

The system must not look like a first start when it has lost the data, or a new account would be taken for the
loss of the old one.

- The login screen shows no first-start form. It says why, under the box: "Data disk not found", "Data disk is
  blank", "Data disk is not recognised", "Data disk is damaged", "Data disk cannot be read" or "Data disk is from
  a newer MeoOS" (`fs/vfs.c`; the screen itself is `gui/session.c`, unchanged). No account can sign in there.
- The kernel log on screen says the same and more (the `[usb]` and `[fs]` lines). There is no desktop
  notification: without accounts there is no desktop.
- The SSH server does not run: it is off unless `/etc/services.off` of the data partition turns it on, and there
  are no accounts and no keys.
- The ARM64 QEMU machine is the exception: without a system disk it uses a RAM disk, so it does show a first
  start. It is not a machine that boots a stick.
- `root` without a password exists on the serial console only. A PC without a serial port therefore offers
  nothing but switching off: repair the stick on another computer.

## Copies of the stick

Two sticks written from one image have the same GUIDs. With two USB disks that carry the boot disk's GUID, none
is used, neither for the data nor for the log. A copy plugged in after the start is not noticed. Internal disks
are never read for this.

## Older and newer systems on one volume

A SenFS superblock has three feature words ([format](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-format.md)). An older system refuses a
volume with an unknown `incompat` bit or format version and mounts one with an unknown `ro_compat` bit read-only;
in neither case does it write. The login screen says "from a newer MeoOS" for the former. A new system must go on
reading a volume made by an older one, and **a format change that an older system cannot safely write must set
one of those bits**, or the fallback to an older slot can damage the volume.

## Formatting the data partition

Every image for a PC therefore carries a volume made on the host, with or without an SSH key, and the SenFS
host tool is needed to build it. The host tools format it, when the whole stick is written: an explicit act, on a machine where the result can
be checked. The kernel is not used for it, because a partition it finds blank may be one that lost its start.

`senfs mkfs` on a sparse file of the partition's size (`tools/mkgpt.py --disk-sectors N --layout` prints it,
`--volume` takes the file) takes 0.3 s on a Mac and writes 64 KB. With `total` = 28 992 000 blocks of 4096 bytes:

| Blocks of the partition | Content |
|---|---|
| 0 to 11 | zero, the 4 superblock slots of the start group (1 to 4), the first tree nodes |
| 14 496 000 to 14 496 003 (`total / 2`) | the 4 superblock slots of the middle group |

**All of them must reach the stick, the zero ones included.** A mount reads exactly those 8 slots (the kernel
does not search further), and `mkfs` itself clears all of them first, so no superblock of an earlier volume can
be picked up. `senfs repair` on a host does search the whole partition when the start group is lost; on the
present stick the old 256 MB volume lies wholly inside the new partition 1, so nothing old is in partition 2.
The files for SSH (`tools/pc-data.py`) are put into the same volume before it is written; their blocks come on
top of the two ranges.

`make ... PC_FIRMWARE=<folder> pc-image` also puts the files of a folder outside the source tree under
`/data/firmware/`, for devices whose firmware is not part of MeoOS (the [BCM43602 Wi-Fi](wifi.md#the-bcm43602)).
The folder is empty by default. Only plain files and folders are taken; a link stops the build, and so does a
file with a 4 KiB block of zeros, because the extent list below leaves such blocks out. An install stick
(`MEOOS_INSTALL_STICK=1`) refuses it. Do not hand out an image that carries firmware: MeoOS has no licence to
give for it. Like the rest of the volume the files reach the stick with a **full** write only; an update write
keeps what the volume already holds. How to add firmware to a running system: [wifi.md](wifi.md#the-bcm43602).

Cost of the size: mounting reads the 8 superblock slots and the tree roots; the node cache is bounded by RAM
(1/64, at most 32 MiB), not by the volume. Nothing is kept per block. `senfs check` and `repair`, run on a host,
need 3 bytes per block (87 MB for this volume).

## What is written when

What is written to the stick is a small **extent file** (`senos-pc.ext`, made by `tools/pc-extents.py`), not a
raw image of the stick: a list of (first sector, sector count, data), covering all that must be on the stick. Its size and SHA-256 are those of the file, and the read-back
compares every extent. The list is **not** made from the non-zero or allocated parts of a raw image, which would
leave stale sectors behind:

- both copies of the GPT and the protective MBR;
- partition 1, from its FAT32 structures: the reserved sectors, **both FATs in full** and every sector of every
  cluster in use, zeros included (the log files are all zeros);
- partition 2: the two ranges above and the blocks of the files put into the volume.

A good test of the writer: compose the extents onto a file filled with `0xff`, then run `senfs scrub` on the
volume and compare the files of partition 1.

| Mode | Writes | Refuses when |
|---|---|---|
| update (default) | extents inside partition 1 only (none lies in partition 3) | the stick's protective MBR, GPT header and entries differ in any byte from the image's |
| full (separate explicit flag) | MBR, both GPT copies, partition 1, the new volume on partition 2 | the stick is not the expected one (the checks of today) |

An update never writes a sector outside partition 1 and never repairs a table. It replaces the FAT and its
files, so read `KERNEL.LOG` first. An interrupted update leaves a stick that does not start: run it again; the
data is untouched. Files of the data partition made by the image (`authorized_keys`, `sshd_config`) are not
refreshed by an update: change them on the running system.

## Moving to this layout

The partition table changes, so the stick has to be **written in full once**. Everything on it is lost:
accounts, settings, files and the SSH host key (SSH clients will report a changed key). Copy what matters off
the running system first, for example with `scp`.

## Work

| Part | Files | Owner |
|---|---|---|
| no format of a blank boot-disk partition; clear log lines | `include/hal.h`, `fs/vfs.c`, `drivers/usb/usb_root.c` | USB branch |
| sizes, fixed GUIDs, disk size argument, backup table | `tools/mkgpt.py` | USB branch |
| QEMU tests: the table above; a partition 2 of full size (sparse); `df` without overflow; an update leaves partition 2 byte identical | `tools/usb-test.py` | USB branch |
| the small system partition and the reserved one | `tools/mkgpt.py`, `tools/pc-extents.py`, `soc/qemu-pc/soc.mk` | amd64 port |
| extent file, update and full modes, identity and table checks | `write-stick.py` (outside the repository) | amd64 port |
| exact volume size, image targets, boot test | `tools/pc-data.py`, `soc/qemu-pc/soc.mk`, `tools/pc-boot-test.py`, [pc-boot.md](pc-boot.md) | amd64 port |

The kernel, the layout and the writing tool change disk write paths: all of them are audited before the first
use on the stick.

Not verified: the Disk app with a volume of this size, this layout under the PC's firmware, any of it on the
real stick.
