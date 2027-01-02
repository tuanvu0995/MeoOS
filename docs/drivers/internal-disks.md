# Internal disks: NVMe and SATA, read only

How the amd64 port finds the machine's own disks and says what is on them. It is the first step of installing
MeoOS onto a disk ([installer-design.md](../system/installer-design.md)). This page is about a normal build, which cannot write them.
One build for virtual machines can erase them from the Disks app
([disks-design.md 6.3](../system/disks-design.md#62-writing-a-disk)).

## Use

At every start the kernel log names each disk (`[disks]` lines, also `dmesg` over SSH). Root can list them
again with `lsdisk`:

```
disk0: NVMe at 02:00.0, "<model>", 1.0T, serial ...A1B2
  GPT
  part 1: EFI system, 104M, FAT, holds Windows boot files
  part 2: Microsoft reserved, 16M
  part 3: basic data, 999G, NTFS
  LOCKED: [EFI partition] [Windows]
```

The list ends with `listing finished, N disks`.

The boot listing reads every internal disk, so it runs in a task of its own (`disk-list`) once root is mounted and
does not delay the boot on a slow disk. Its lines can therefore be mixed with later boot messages. Nothing takes
its result: `lsdisk` and the Disks app scan for themselves, and a disk that is not judged yet counts as locked.
A restart, a power-off and a kexec wait up to 15 s for it, then stop the controllers.

Only the last four characters of a serial number are shown. Sizes are decimal, as printed on the disk.

## When a disk is locked

A locked disk is one the installer must not offer.

| Lock | Found |
|---|---|
| EFI partition | a partition of the EFI system type (GPT) or `0xEF` (MBR), with or without Windows on it |
| Windows | a recovery, dynamic-disk or Storage Spaces partition, BitLocker (To Go too) or ReFS, or an NTFS volume holding a Windows installation or boot files. A data disk formatted by Windows, with its Microsoft reserved partition, is not locked |
| bootable partition | an MBR partition marked as the one to start from |
| Linux | a Linux partition type, or an ext, XFS, btrfs or LUKS signature |
| other system or RAID | an Apple, BSD or Solaris partition; a Linux md, Intel or DDF RAID description |
| read error | a sector needed to decide cannot be read |
| not understood | an NTFS volume whose root directory cannot be read completely, a Windows data partition with unknown content, a damaged, newer or too large partition table, a hybrid MBR, an extended partition, a partition outside the disk |

"Holds Windows boot files" means the EFI partition has a directory `EFI\MICROS~1`. Windows may keep its boot
files on another disk than its system.

**Telling an NTFS data volume from a Windows one**: the root directory is read (MFT record 5 and its index
blocks). Any of `Windows`, `Windows.old`, `WINNT`, `$Windows.~BT`, `Boot`, `EFI`, `bootmgr`, `ntldr` there locks the
disk, and so does what a second disk of an installation holds: `Users`, `Program Files`, `Program Files (x86)`,
`ProgramData`, `WindowsApps`, `pagefile.sys`, `swapfile.sys`, `hiberfil.sys`. A data disk with a folder of one of
these names is locked too. So does everything that stops the directory from being read completely: an attribute list, a compressed or
sparse index, more than 1024 index blocks, a torn or unknown structure in a block that the directory's `$BITMAP`
marks as used, or no bitmap. Volume labels are shown so that the owner
knows the disks.

**The listing names what it judged.** Under an EFI system partition: its top entries, every `.efi` file and every
`BCD`, and whether Windows Boot Manager, a BCD or a loader in `EFI/BOOT` is there. Under an NTFS partition: the
entries of its root directory (at most 200 are printed). Each ends with `read completely` or says that it was not;
a partition that cannot be read completely keeps its disk locked. Characters outside ASCII print as `?`.

**Not locked is not the same as empty**: it says that none of the above was found. An exFAT or FAT data disk is
not locked.

## Read only

```mermaid
flowchart LR
    I["platform_rootdev(), at boot"] --> N["nvme.c: opcodes Identify, Set Features,<br/>Create Queue, Read"]
    I --> A["ahci.c: IDENTIFY DEVICE,<br/>READ DMA EXT"]
    N --> L["kernel/disks.c: the one list of disks,<br/>read-only views"]
    A --> L
    L --> S["report.c + lib/diskscan.c + lib/gpt.c:<br/>tables, file systems, locks"]
    S --> O["kernel log and lsdisk"]
```

- The drivers register with `disk_add()` (`include/disks.h`, [disks-design.md](../system/disks-design.md)) a `read` and no
  `write` or `sync`, so the list can never grant them. Nothing mounts or formats them. With `DISK_INTERNAL_GRANT=1`
  or `DISK_INTERNAL_ERASE=1` they register both.
- Each driver checks the command before it sends it (`command()` in `nvme.c`, `issue()` in `ahci.c`); no
  command that changes a disk is compiled. With one of those flags there are two more for each, and no other:
  NVMe Write and Flush, SATA WRITE DMA EXT and FLUSH CACHE EXT (a SATA disk without FLUSH CACHE EXT stays
  read-only).
- What the drivers do write are controller registers: the queues and port memory of their own, bus mastering,
  and on AHCI the request that the firmware let the controller go.

## The drivers

| | NVMe (`drivers/storage/nvme.c`) | SATA (`drivers/storage/ahci.c`) |
|---|---|---|
| Found by | PCI class 01.08.02, up to 4 controllers, 4 namespaces each | PCI class 01.06.01, up to 2 controllers |
| Start | controller off, one admin and one I/O queue pair, on, its interrupts masked | the firmware asked to release it (left alone if it does not), every port stopped, then each port with a disk gets its own memory; no controller reset |
| Data | polled, one page (4 KB) per command | polled, command slot 0, one page per command |
| Cannot read | namespaces with metadata, sectors above 4 KB | disks without 48-bit addresses, ATAPI, port multipliers |
| On an error | a command that does not finish ends the controller | the port is stopped |
| Stop hook | normal shutdown (waits as long as the controller asks, 2 to 10 s), then off | command and FIS engines off |

A SATA disk that is locked by the ATA security feature is registered with `DISK_F_LOCKED`. A self-encrypting NVMe
disk is not detected as locked; [disks-design.md, section 6](../system/disks-design.md#6-safety-rules) says how the rules
for writing treat it.

A controller in **RAID mode** (PCI class 01.04, also Intel VMD) is not driven; the log says to set AHCI in the
firmware.

The code is linked into `SOC=qemu-pc` only.

## Tests

| Test | What it covers |
|---|---|
| `tests/host/diskscan_test.c` (`make -C tests/host`) | the classification: Windows, Linux, MBR, whole-disk, damaged and unreadable disks |
| `tools/disks-qemu-test.py <build>` | QEMU q35 with two NVMe (one with 4 KB sectors) and two SATA disks: the listing in the log and from `lsdisk`, and every image byte-identical afterwards |
| `tools/disks-internal-test.py <build> <plain build>` | erasing from the Disks app in the build with `DISK_INTERNAL_ERASE=1`: the refusals, the commands the drivers send, the erased images, and no write code in a build without it |

Not verified: a real controller.
