# Installing onto a disk

The installer writes MeoOS onto a whole disk. Whatever the disk holds is erased: it may carry Windows, Linux, an
EFI system partition, encrypted volumes, a member of a RAID set or nothing that can be read. The person is told
what that is, and confirms. The firmware's boot menu then chooses the system: no boot variable is written and no
partition is resized.

**State.** The layout (`lib/installwrite.c`), the loader of the system slots (`arch/x86_64/slotload.c`,
`lib/abboot.c`), the warnings (`lib/diskreport.c`) and the check of the disk before and during the writing
(`lib/diskseen.c`) are built and tested on the build host (`tests/host`). In QEMU on amd64, `tools/install-test.py`
installs through the installer's screens onto an NVMe disk and starts the result, `tools/installed-boot-test.py`
starts an installed disk with a good and with a damaged slot A, and `tools/installed-update-test.py` updates one
and rolls it back. On a real machine it has been run once (2026-12-27, the NVMe disk of one PC), with a
development build that had changes not in this tree; this tree's installer has not. **Planned**: a button for the installer on the first-start
screen; the use of the swap partition, which is other work.

## What the person does

```mermaid
flowchart TD
    W["Introduction: a hobby system, no warranty"] --> L["License: the AGPL in short, Agree"]
    L --> C["Select a disk: name with the end of the serial, size, state.<br/>Nothing is chosen beforehand"]
    C --> S["Confirm: what is on it and what follows.<br/>Go back, or Erase and install"]
    S --> P["Administrator window: the last four characters of the serial (live: no password)"]
    P --> K["Y on the machine's keyboard: the disk, the warnings, cannot be undone"]
    K --> I["Installing: bar, phase, time left; no cancel"]
    I --> D["Summary: remove the stick, Restart"]
```

The window is laid out as a Mac's installer: the steps (Introduction, License, Destination, Installation,
Summary) in a column on the left, done ones ticked and the current one in bold with a pink dot; the page's heading
and its pane on the right; Go Back and Continue at the bottom right. Enter is Continue and Esc is Go Back, except
on the confirmation (below). On the live stick the session is the guest's, and the Administrator window asks for
no password there; on an installed system it does.

Installing shows a bar and a time left from the job's phase (clearing, table, copying and formatting, checking)
and the time spent in it, against what each phase takes on a PC; a phase that runs long stops its share of the bar
short of its end and keeps "about 5 seconds" or more as the time left.

On the choice the list has the keyboard: the arrow keys choose, Enter continues once a disk is chosen, and a focus
ring shows only after Tab.

One disk is confirmed at a time. No question has a time after which it counts as accepted: the question at the
machine ends without a yes after a minute, the password dialog waits. Neither SSH nor the serial console can
answer them, and injected input does not reach them. The question is shown over an unlocked desktop, so the
installer runs after the first account exists.

The confirmation has no field and no focus ring when it opens: Enter goes back. Tab brings the ring to "Go back",
then to "Erase and install", which is enabled at once and pressed with Space or the mouse. Enter never presses it.

The serial's end is typed once, in the Administrator window, which the kernel words and checks (`kernel/disks.c`,
`TYPE_SERIAL` there switches it off). The confirmation has no field.

The window is 640x400. The confirmation's box is 102 px high, four rows of 24 px, and is left out when
nothing was found on the disk; it scrolls
with the wheel and the arrow keys; 8 px separate the heading, the box and the lines under it, at most three. Each
row has a 12 px icon (gear: a system or a set of disks; box: a volume, the boot files or another disk of the set;
lock: encrypted; triangle: unknown). The Administrator window is as high as its content: 180 px, 200 px when its
question takes two lines. The list of disks shows five rows and scrolls; an external disk can be chosen like any other.

## Which disks can be chosen

Every listed disk, **except** the ones below, which cannot be written at all. The list says why. What a disk holds
is never a reason, nor that it is external, has Windows, another system, a set of disks or an encrypted volume on
it: whoever installs chooses and carries the responsibility; the confirmation names everything that will be erased
(`disk_refusal()`, `kernel/disks.c`).

| Reason in the list | When |
|---|---|
| In use | the disk the system runs from (so the install stick), the log disk, a disk with the booted GPT identifier, a disk a job writes; an internal disk while it is not certain which disk the system runs from |
| Eject its volumes | a volume of it is mounted |
| This build cannot write it | an internal disk, in a kernel without `DISK_INTERNAL_GRANT=1` |
| It takes no writes | a read-only device, a locked self-encrypting disk, a driver without a write function |
| Sectors are not 512 B | |
| Too small | below the smallest layout, 4.6 GiB: the system's partitions do not fit |
| Same as another disk | two disks with one identity, or a disk **without a serial number** whose model and size another disk shares |

**A disk without a serial number** can be chosen only when its model and size tell it from every other disk; the
password dialog then asks for the word `none` instead of the serial's end. When another disk's serial ends the
same way, more than four characters are asked for. Letter case does not matter.

## What the confirmation shows

`disk_report()` (`lib/diskreport.c`, [disks-design.md 6.4](disks-design.md#64-the-warnings)) makes the rows of the
box (the systems, then the volumes by label, then the boot files with the systems they start, each with its used
size or, when that cannot be told, its size) and at most two warning lines: what is lost on this disk, then a
system on another disk that may stop starting. "This cannot be undone." comes after them, always.

## The layout written

GPT, every partition on a 1 MiB boundary. A partition is found by its type and name, never by its number.

| Partition | Type GUID | Size | Content |
|---|---|---|---|
| EFI system | `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` | 64 MiB | FAT32: the loader `EFI/BOOT/BOOTX64.EFI` and the log files |
| MeoOS boot state | `281585A5-AC44-4045-90FA-511938267E38` | 1 MiB | raw: two copies of `struct ab_state` (`include/ab.h`), each with a sequence number and a CRC |
| MeoOS system A | `955F9242-57D5-4229-BD7C-461DCB72A1FB` | 1 GiB on a disk of 32 GB and more, else 256 MiB | a signed update image ([updates.md](updates.md), `struct ab_image`) |
| MeoOS system B | the same type | as A | empty |
| MeoOS swap | `AF175F0B-8E86-400D-8CF6-0B3901516B9F` | the RAM rounded up to whole GiB, at most 8 GiB and at most a tenth of the disk | reserved |
| MeoOS data | `18443B15-07AB-4DAE-8991-EE8E8C72FF56` | the rest | SenFS, `/` |

There is **no swap partition** when the size above would be under 1 GiB, on a disk under 16 GB, on a USB disk, or
when the data volume would get less than 4 GiB. Sizes of disks (16 GB, 32 GB) are decimal, as disks are sold.

```mermaid
flowchart LR
    E["ESP 64 MiB<br/>loader, logs"] --> ST["boot state<br/>1 MiB"] --> A["system A"] --> B["system B"] --> SW["swap"] --> D["data"]
```

The loader is written once, by the installer: updates never rewrite it. The state written makes slot A good and
active; later updates go to the other slot ([updates.md](updates.md#the-pc-an-installed-disk)). A system installed onto USB has the slots
but cannot be updated yet.

## The job

`C3_disk_install` is for the installer's system program alone: `C3_INSTALL_CHECK` answers why a disk cannot be
written, `C3_INSTALL_REPORT` what is on it, `C3_INSTALL_START` needs the consent `disk-install`, asks Y at the
machine and runs the job.

What is installed is **`SENOS/SYSTEM.UPD`** on the system partition the running system was started from: a signed
update image. Before the disk is asked about, the kernel checks its signature, target and hash, and refuses
without them. Its payload also becomes the loader.

```mermaid
flowchart LR
    V["image read, signature and hash checked"] --> Q["consent, then Y at the machine"]
    Q --> C["before the first write: identity from the drive,<br/>partition table, ends and partition starts"]
    C --> G["forget the old system, GPT,<br/>ESP, slot A, boot state, SenFS"]
    G --> K["read back and check"]
```

The drive is asked for its identity again before every write, and the partition table is compared again at the
start of every phase ([disks-design.md 6.2](disks-design.md#62-writing-a-disk)). A new SenFS volume is made, so
the installed system begins with its first start.

**A reinstallation cut off** by a failure or a power cut must not start with the data of the earlier
installation. The order of the first writes sees to that (`forget()`, `lib/installwrite.c`):

1. the first MiB of the system partition, where the old loader's boot sectors are, and a flush;
2. the old partition tables;
3. every place the new layout is read from: the boot state, the start of both slots and of the swap area, and all
   eight superblock slots of the data volume, at its start and in its middle; then a flush;
4. the new table, the system partition (its boot sector last), slot A, the boot state, the data volume.

Read back at the end: both copies of the table with their entries, every sector written on the system partition
(boot sector, both FATs, folders, files), slot A and the boot state. The data volume is not read back.

## What the new data volume holds

| Path | Content | When |
|---|---|---|
| `/var/upd` | empty: where update images are put | always |
| `/root/.ssh/authorized_keys` | the public key of the install build's `SSH_KEY` | only with `SSH_KEY` |
| `/etc/ssh/sshd_config` | `PasswordAuthentication no`, `PermitRootLogin prohibit-password` | only with `SSH_KEY` |
| `/etc/services.off` | `+sshd`: the SSH server is on | only with `SSH_KEY` |

The key is compiled into the kernel of the install stick, and only into a kernel with `DISK_INTERNAL_GRANT=1`;
every other build carries an empty string, and `tools/release-check.py` refuses a kernel that says it has a key.
Accounts, packages and files of the boot stick are **not** carried over: they are installed or copied again.

An update then goes over SSH, as root, which is the only account that may run `update apply`:

```sh
make SOC=qemu-pc BUILD=<dir> PKG_PUBKEY=<hex> DISK_INTERNAL_ROOT=1 AUDIO=1 IGD_AUDIO=1 KEXEC=1 \
     UPDATE_PUBKEY=<update.pub> UPDATE_SIGN_KEY=<update.key> VERSION=<not lower than the running one> <dir>/system.upd
scp -O <dir>/system.upd root@<pc>:/var/upd/
ssh root@<pc> update apply /var/upd/system.upd -r
ssh root@<pc> update status
```

## Keeping the files

A disk that already has this layout can be installed again without touching the data partition: the
confirmation then offers **Keep my files** beside **Erase and install**, with the same Administrator window (the
serial's end) and the same `Y` on the keyboard, both worded "Reinstall".

| Offered only when | `lib/installkeep.c` |
|---|---|
| The partitions | exactly the installer's, by type **and** name: system partition, boot state, slot A, slot B, data, and at most one swap partition; a good GPT in both copies |
| The system partition | holds nothing but MeoOS's loader and logs (another system's loader there would be lost), or nothing at all after a run that was cut off |
| The data partition | holds a SenFS volume that mounts read-only |

The job is granted the system partition, the boot state and the two slots and nothing else, so the partition
table, the swap area and the data partition cannot be written. It writes the boot state blank first, then the
loader, slot A and a new boot state; a run that is cut off leaves a disk that does not start and can be run again.
What is kept: accounts, files, packages, settings and the SSH keys **already on the disk**: the stick's `SSH_KEY`
is not written. What is lost: both earlier systems and the logs on the system partition. A reinstallation can
bring other update keys, since it writes a new loader. Do not reinstall an older system than the one that wrote
the files.

## Keys for updates of the owner's machine

The loader of an installed disk is written once and verifies every update with the keys built into it. A system
installed with a test key trusts test-signed updates until it is reinstalled (with the files kept, above).

1. Make a main key and a spare, on a machine you trust, outside the repository (a second or two; choose a folder
   that is backed up, never a git checkout):

   ```sh
   python3 sdk/tools/c3sign.py --key ~/meoos-keys/update.key keygen
   python3 sdk/tools/c3sign.py --key ~/meoos-keys/spare.key keygen
   python3 tools/c3update.py pubkey ~/meoos-keys/update.key > ~/meoos-keys/update.pub
   python3 tools/c3update.py pubkey ~/meoos-keys/spare.key > ~/meoos-keys/spare.pub
   ```

   The `.key` files are the private keys, unencrypted, readable by you only. Copy both to storage that is not
   connected, and keep the spare away from the main key: it is what is left if the main key is lost.
2. Give every build `UPDATE_PUBKEY=~/meoos-keys/update.pub UPDATE_SPARE_PUBKEY=~/meoos-keys/spare.pub`, and the
   builds that make `system.upd` also `UPDATE_SIGN_KEY=~/meoos-keys/update.key`.
3. Install, or reinstall with **Keep my files**. From then on the loader and the system accept updates signed
   with either key. Updates are signed with a key of their own, not the package key (`PKG_PUBKEY`).

## How the installed disk starts

```mermaid
flowchart TD
    F["firmware starts EFI/BOOT/BOOTX64.EFI, the loader"] --> S{"boot state, slot A and slot B<br/>on the same disk?"}
    S -- "no: the boot stick's layout" --> Y["the loader boots itself"]
    S -- yes --> C["choose a slot by the boot state<br/>(tries, rollback, fallback)"]
    C --> V{"signature and hash good?"}
    V -- "no slot passes" --> Y2["a line in BOOT.LOG;<br/>the loader boots itself"]
    V -- yes --> J["read the payload into memory<br/>and call its UEFI entry"]
```

The choice and the checks are those of every MeoOS loader ([updates.md](updates.md#the-pc-an-installed-disk)). The
signature is verified against the keys built into the loader. The image that is called runs from where it was read
and recognises that: it does not look at the slots again. The loader reads the primary GPT only; when that is
damaged it boots itself.

The stage also tells the kernel how the firmware reached the disk (`boot_info.boot_bus`, from the EFI device
path). For a SATA or NVMe disk the kernel looks at the internal disks first and does not wait for USB; for
anything else it waits for the USB disk as before, so a system started from a stick never takes an internal disk
that carries the stick's identifiers.

The started system finds its data by the GPT identifier of the disk, which the stage passes to the kernel
(`disk_root_open()`): exactly one internal disk with it and exactly one partition of the data type; writing needs
`DISK_INTERNAL_ROOT=1`. On a USB disk the rules of the boot stick apply ([stick-layout.md](stick-layout.md)).

## The install stick

The boot stick's layout, without slots, plus the image to install.

```sh
# the system to install: it can write the disk it runs from, and no other
make SOC=qemu-pc BUILD=<b> DISK_INTERNAL_ROOT=1 AUDIO=1 IGD_AUDIO=1 <b>/system.upd
# the stick
make SOC=qemu-pc BUILD=<a> MEOOS_INSTALL_STICK=1 DISK_INTERNAL_GRANT=1 DISK_INTERNAL_ROOT=1 \
     SSH_KEY=<public key file> SYSTEM_IMAGE=<b>/system.upd pc-image
# both also take PKG_PUBKEY, UPDATE_PUBKEY, UPDATE_SPARE_PUBKEY and, for the owner's own machine only, KEXEC=1
```

| Rule | Detail |
|---|---|
| Only this way | without `MEOOS_INSTALL_STICK=1` the Makefile refuses `DISK_INTERNAL_GRANT` and `DISK_INTERNAL_ROOT` for a stick image |
| Any disk | the build names no disk: every disk in the list can be chosen, and the person chooses |
| Signed with the right key | the installer takes only an image signed with the key its own kernel was built with; a kernel that writes other disks is never made into an image |
| No test code | for a stick image `EXTRA_SRCS`, `TESTS` and `TEST_DEFS` are refused |
| No erase from Disks | `DISK_INTERNAL_ERASE` is refused |
| Booted from the stick | the root stays the stick |
| No installer once installed | a system whose data is on the internal disk it was started from leaves the installer out: not in the menu, search or dock, and it does not start by name or path (`proc_app_absent()`, `proc/exec.c`) |
| `KEXEC=1` | for the owner's own machine, never a release ([kexec.md](../kernel/kexec.md#on-an-installed-disk)) |

The NVMe, SATA and USB write paths and this stick need their review before a real machine
([disks-design.md 6.2](disks-design.md#62-writing-a-disk)). Stock builds hold no code that writes an internal disk.

## Live

Started from the install stick, the system is live: `system_live()` (`kernel/disks.c`) holds for a kernel built
with `DISK_INTERNAL_GRANT=1`, which only the stick's is, whose data is not on an internal disk. Then, before the
first start's questions, the session makes an account "guest" (uid 1000, administrator, no password, signed in at
boot) when no ordinary account exists, so the stick goes straight to a desktop (`gui/session.c`). Administrator
windows have no name and no password field there: the question and its button are the consent; the end of the
serial and Y at the machine are still asked for an installation. The installed system never is live, so it keeps
the password and starts with the Setup Assistant ([login-lock.md](../ui/login-lock.md#first-start)).

## Open points

Found by review, not fixed:

* **Sets that are not recognised.** bcache, Ceph, firmware RAID other than Intel RST and DDF, and a Storage Spaces
  pool on a disk without its partition type get no "whole set" line. Only Linux md (superblock version 1) says how
  many disks and how large the set is, and names the other members.
* **Two disks whose serials end alike.** The list and the confirmation show and ask for the last four characters.
  The Administrator window asks for more when the endings collide, so the two differ there; the page's name alone
  does not tell them apart.
