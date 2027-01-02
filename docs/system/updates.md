# System updates: A/B slots, signed images, automatic rollback

The system (kernel, built-in commands, apps, fonts) is one signed image. The disk holds two of them, in
slot A and slot B. The running slot is never written; an update goes to the other slot and is only used
after it has been verified three times (before writing, after writing, at boot). A new system that does
not come up healthy is abandoned automatically and the previous one boots again. User data lives on a
separate partition that updates and rollbacks never touch.

All slots share that partition, so a newer system or tool can change the file system in a way an older slot
cannot read. Growing a SenFS volume (`senfs grow`, [senfs-tool.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-tool.md#21-growing))
is such a change: a build from before that feature then starts with only `/proc`, `/dev` and `/bin`, while
the files stay intact for a newer system. A rollback can end on such a slot
([The data partition and the trial](#the-data-partition-and-the-trial)). Never run `mkfs --erase-disk` there.

```
make BUILD=build-arm64 qemu-ab        # build loader + signed system image + A/B disk, boot through the loader
tools/update-test.py build-arm64      # the whole test suite on QEMU (about two minutes)
```

On the device:

```
update status                      running slot and version, boot state, both slots, last loader result
update check                       the images in /var/upd, with their versions, and which is newer
update apply [<file>] [-r]         verify and install an update image from the data partition (-r: restart);
                                   without a file the newest one in /var/upd that is newer than the system
update verify                      re-check hash and signature of both slots
update fetch <name> <file>         QEMU only: copy a file the host offers (-fw_cfg name=opt/c3os/<name>,file=...)
update confirm                     mark the running trial slot good by hand (normally automatic)
update wptest                      try to write the system area in every way; all must be refused
```

`update status` and `update check` work for every user; `update apply` too, after an administrator's name and
password on the terminal, which approve exactly that image (`update-install`, as in Settings); the other subcommands
are root's. Writing the slot shows its percent on one line. Status 0 on success, 1 on a failure. `update_status_line()` (`include/update.h`) returns the one-line
summary ("slot B, version 0.2.0 (meoos-0.2.0), up to date"). If a system program read from the running slot did not match
its checksum ([demand-loaded-system.md](demand-loaded-system.md)), `update status` adds a `running slot: DAMAGED`
line, until the next restart. The same can be done without the shell, on the
[Software Update page](#software-update-page-and-the-interface-for-apps) of System Settings.

## Disk layout

Offsets in bytes; the block size is 4096. Written by `tools/c3update.py disk`.

| Offset | Size | What | Writable at run time |
|---|---|---|---|
| `0x000000` | 4 KB | superblock, format 2 (below) | never |
| `0x001000` | 4 KB | boot state, copy 0 | updater and loader only |
| `0x002000` | 4 KB | boot state, copy 1 | updater and loader only |
| `0x100000` | 64 MB | slot A: update image (4 KB header + system image) | never while it is the running slot; otherwise updater only |
| `0x4100000` | 64 MB | slot B | same |
| `0x8100000` | rest (127 MB of 256) | data partition: SenFS, mounted at `/` | yes |

**Superblock, format 2**: 64 bytes, little endian, no padding (`struct ab_super`, `include/ab.h`). Every
position and size is in bytes, 64 bits wide and a multiple of 4096, which is valid on media with 512-byte
and with 4096-byte sectors; the data partition may be larger than 4 GB.

| Offset | Size | Field | |
|---|---|---|---|
| 0 | 8 | `magic` | `C3OSDSK2` |
| 8 | 4 | `format` | 2 |
| 12 | 4 | `block` | 4096 |
| 16 | 8 + 8 | `slot_off[2]` | start of slot A and slot B |
| 32 | 8 | `slot_size` | bytes per slot, header included; below 4 GB |
| 40 | 8 | `data_off` | start of the data partition |
| 48 | 8 | `data_size` | its size |
| 56 | 4 | `flags` | 0 |
| 60 | 4 | `crc` | CRC-32 of the 60 bytes before it |

`ab_super_load()` checks all of it: the values, that slot A, slot B and the data partition follow each other
after the first megabyte without overlap, and that no sum overflows. Format 1 (magic `C3OSDISK`, 32-bit
values) was never released and is not converted: the loader halts and the kernel uses no disk at all,
both with "the disk has superblock format 1, format 2 is needed: rebuild the disk image with
tools/c3update.py disk", and neither writes to the disk. `c3update.py info` refuses such an image the same
way. A format 2 superblock that is damaged is refused likewise, never treated as a blank disk.

The sizes are parameters of `c3update.py disk` (`--size-mb`, `--slot-mb`; 256 and 64 unless given) and are read
from the superblock, not compiled in. The table shows the defaults; `make ab` makes a disk of `DISK_MB` (4096) MB.

**Enforcement** is in the block driver (`drivers/vblk.c`), below the filesystem. The rules themselves are
in one common function that the driver asks before every write and erase (`include/ab.h`, `lib/ab.c`):

```c
bool ab_write_allowed(struct ab_guard *g, uint64_t addr, uint32_t len, bool sys);
```

`g` is the driver's guard for its disk (`struct ab_guard`, filled at boot through `ab_guard_protect_system()`
and `ab_guard_lock_readonly()`), `addr`/`len` a byte range on the disk, and `sys` is true only on the
updater's path into the driver. A range that overlaps a closed area even partly, or whose end wraps
around the 64-bit address, is refused. **Every block driver that can hold the system disk must call it before any
write or erase and must not carry its own copy of the rules.** They are:

- the filesystem's block device refuses every write and erase below the data partition, and the data
  partition's device refuses addresses outside it;
- the superblock and the running slot are locked read-only at boot for *every* path, including the
  updater's; there is no call that unlocks a range, only a reboot does;
- the rest of the system area (boot state, inactive slot) is reachable only through `vblk_sys_write()`,
  which only `kernel/update.c` uses.

The running system itself executes from RAM, where the MMU maps code and read-only data read-only
([immutable.md](immutable.md)). Limit: apps are still tasks inside the kernel's address space, so this
stops bugs and ordinary code, not a determined app that calls driver internals
([syscall-design.md](../kernel/syscall-design.md)).

A disk without the superblock is used as before: one littlefs over the whole disk, no updates
(`make qemu`).

### Slot size, and disks with 16 MB slots

Slots were 16 MB and are now 64 MB. A system that runs from a disk with 16 MB slots keeps working and takes every
update that fits. A larger one is refused, and a system with this check says why:

```
update: /var/upd/system.upd: image of 18 MB, slots of 16 MB: move the disk with tools/c3update.py migrate
```

An older system says "bad image size" for the same file. A disk cannot be repartitioned while it is in use; move
it on the host, with the virtual machine stopped:

```
tools/c3update.py migrate -o new.img old.img          # --slot-mb 64 unless given
```

| What | In the new file |
|---|---|
| superblock | written anew: 64 MB slots, the data partition behind them |
| boot state, both copies | byte for byte (active and pending slot, tries, sequence numbers) |
| slot A, slot B | byte for byte, whatever they hold |
| data partition | byte for byte, same size. SenFS stores no disk positions, so it may move; `make disk-grow` can enlarge it afterwards |

The old file is only read and stays as it was; an existing output file is never replaced. The command refuses a
disk without a superblock, a damaged or inconsistent one, format 1, a file shorter than its superblock says, slots
that would not get larger, and a disk without one complete system. It writes a sparse file under a temporary name,
reads it back (boot state, slots and data by SHA-256, the image hash of each slot) and renames it only when all of
it matches. Signatures are not checked, because the tool does not know which key the disk's system trusts; the
loader checks them at every boot.

`make ab` never rebuilds an existing `AB_DISK`. It prints a note when that disk has smaller slots than new disks.

## Update image

`tools/c3update.py image` wraps `c3os.bin`. It warns when the image (header included) fills 75% of a slot, fails
and writes nothing when it does not fit one (`--slot-mb`, 64 unless given), and notes an image that no longer fits
16 MB slots. The whole image is loaded into RAM, between the load address and the loader. Little endian, fixed-width fields (`struct ab_image` in
`include/ab.h`):

| Offset | Field | |
|---|---|---|
| 0 | `magic[8]` | `C3OSUPD1` |
| 8 | `format` | 1 |
| 12 | `header_size` | 4096; the payload starts there |
| 16 | `version` | the system version as a number ([Version numbers](#version-numbers)); older ones are refused |
| 20 | `flags` | 0 |
| 24 | `payload_size` | bytes of system image ("target size") |
| 28 | `load_addr` | where the loader puts the payload |
| 32 | `entry` | |
| 36 | `target[16]` | hardware name, `qemu-virt-arm64`; images for other hardware are refused |
| 52 | `name[32]` | readable version and build number, e.g. `meoos-0.1.0+202701010735` |
| 84 | `payload_sha256[32]` | |
| 116 | `key_id[8]` | first bytes of SHA-256(public key), for diagnostics |
| 124 | `signature[64]` | Ed25519 |

The signature uses the same scheme as app packages (`sdk/tools/c3sign.py`):
Ed25519 over the purpose text, a zero byte and a SHA-256, here `"c3os-system"`, 0,
SHA-256(header bytes 0..123). The header contains the payload hash, so the signature covers everything.
The verifying key is compiled into the loader and the kernel; nothing on the writable data partition can
change it.

## Version numbers

A system version is `X.Y.Z` (major, minor, patch), each part from 0 to 1023; 0.x until 1.0.0. It is set in one
place, make's `VERSION` (default `0.1.0`), which becomes both `C3OS_VERSION` (`uname -r`, `/proc/version`, About,
the boot screen) and the version of the update image.

The image header, the boot state, `struct update_info` and `/var/update.last` hold it in one 32-bit field as
`major << 20 | minor << 10 | patch`, so comparing the numbers compares the versions: 1.0.10 is newer than
1.0.9. 0 means "no version", so 0.0.0 is not allowed.

### Build numbers

The version is the **release** number: it changes only when the project owner tags and releases. Every build
also has a **build number**, the UTC date and time as `YYYYMMDDHHMM`, so that test builds of one version can be
told apart. It needs no setting; `BUILD_NUMBER=<digits>` fixes it, for example to rebuild a given image.
A `make` that rebuilds nothing keeps the number of the last build.

It shows after `#` in `/proc/version` and `uname -a`, in the boot message and in Settings > About ("Build"). An
update image carries it in its signed name, `meoos-0.1.0+202701010735`, so the header format is unchanged.

Images are ordered by version first, then by build number. A later build of the same version is therefore
offered by `update check`, and an earlier one is refused as a downgrade. An image without a build number (made
before build numbers, or given another `--name`) counts as build 0.

`tools/update-test.py` checks this order (case g2).

If both copies of the boot state are lost, the loader still compares versions only: of two slots with the same
version it takes slot A.

**Older images** were numbered 1, 2, 3 and so on. Those numbers order below 0.1.0 (which is 1024), so such a
system takes an `X.Y.Z` update like any newer one, and an old image is refused as a downgrade afterwards. A
number below 1024 is written as it is (`version 3`), in messages, in `c3update.py info` and on the Software
Update page; so a `VERSION` of 0.0.Z shows as `Z` in those places.

A system built before `X.Y.Z` installs a new image too, because the number is larger, and shows the image's name
(`meoos-0.1.0`) correctly; its sentences write the bare number ("Version 1024 is installed ...").

## Boot state

`struct ab_state`, stored twice (copies 0 and 1), each with a sequence number and a CRC-32:

| Field | |
|---|---|
| `active` | slot booted by default |
| `pending` | slot on trial, or none |
| `tries` | boots the pending slot still gets (3 after an install) |
| `last_good` | slot that was last confirmed healthy |
| `slot_status[2]` | empty, writing, pending, good, bad |
| `slot_version[2]`, `last_result`, `failed_slot`, `boot_count` | for `update status` |

A save takes the newest valid copy, increments the sequence number and overwrites the **other** copy, then
reads it back. A power cut during a save can only damage the copy being written; the previous state is still
there. If both copies are unreadable the loader rebuilds the state from the slots. One valid slot becomes the
active one. Of two valid slots with different versions, nothing says which was ever confirmed: the older one becomes
active and the newer one pending with three tries. Two equal versions: slot A.

### State machine

```
            update apply: verify file -> state "writing" -> write slot -> verify slot
                                                                │
   ┌──────────┐      one state write: pending = B, tries = 3    ▼
   │ active A │ ───────────────────────────────────────►  A active, B pending
   └──────────┘                                                 │ reboot
        ▲                                                       ▼
        │  tries == 0, or B fails hash/signature      loader: tries -= 1 (saved first),
        │  loader: pending = none, B = bad,                   verify B, start B "on trial"
        │  B's header erased                                    │
        └───────────────────────────────────────────────────────┤ B never confirms
                                                                │ (fault, hang + power cycle,
                                 kernel: healthy for 3 s        │  not healthy within 90 s)
   ┌──────────┐  active = last_good = B, pending = none         │
   │ active B │ ◄───────────────────────────────────────────────┘
   └──────────┘
```

**Loader** (every boot): load the state; if a slot is pending and has tries left, decrement and save, then
boot it on trial; if it has none left, give it up. The chosen slot is read into RAM and its signature and
hash are checked there; a slot that fails is never started. A pending slot that fails is given up; if the
active slot fails, the other slot is used when it verifies; if nothing verifies the loader halts.

**Restarting during a trial** uses up a try: the loader decrements the counter before it starts the slot, and
it cannot know why the previous boot ended. A good update that is restarted or power-cycled three times before
it was confirmed (a few seconds after the display is up) is rolled back at the fourth boot. No new
installation can be started while the running slot is on trial, because it would overwrite the rollback slot.

**Kernel** (`kernel/update.c`): on a trial boot a small task waits until the system is healthy,
continuously for 3 seconds. Then it writes `active = last_good = this slot, pending = none`.

Healthy means all of the following, and **none of it is decided by a name**. A task can be called anything,
and service names come from `/etc/inittab` and from packages, both outside the signed system image; a task
named `console`, `getty` or `sh` proves nothing.

| Condition | What identifies it |
|---|---|
| the data partition is mounted | `vfs_mounted()`; see [The data partition and the trial](#the-data-partition-and-the-trial) |
| init is supervising | the task that runs `init_task()` (it records itself) is alive and passed through its supervisor loop within the last 2 s: `init_supervising()` |
| the console service is running | the task in which the built-in `getty` serves the system console (the getty code records it: `console_service_task()`), and init started exactly that task, by slot and serial, as one of its services (`init_started()`) |
| the display server is up (platform condition, `update_port.healthy`) | the task the display server recorded when it became ready (`win_server_task()`), again started by init |

The 3 seconds must be the same instances throughout: a service that crashes and is restarted is a new task
with a new serial, and the count starts again, so a crash loop is never healthy. The console service is one
task from the login prompt through the session to the logout, so waiting at the login prompt, logging in
and logging out all keep it healthy. A system whose console service is switched off or removed from
`/etc/inittab` is not healthy and a trial slot on it rolls back. If that has not happened 90 seconds after boot it
restarts the system, which costs a try. A kernel fault restarts by itself (`fault_kernel()`), and so costs a
try as well.

A trial is also never confirmed, not by `update confirm` either, once a system program read from its slot did not match
its checksum (`sysimg_damaged()`, [demand-loaded-system.md](demand-loaded-system.md)); the slot is not marked bad for it.

### The data partition and the trial

A trial slot is confirmed only while the data partition is mounted. A new system that cannot mount the
volume (a driver or file system fault, a format it does not understand, an unreadable disk) restarts at the
90 s deadline, and after three tries the loader returns to the last confirmed slot.

| Data partition at the trial boot | Trial slot |
|---|---|
| mounts (read-only included) | judged by the other conditions |
| blank (all zero where a file system or partition table would start and end) | formatted at boot, then as above |
| holds something this system cannot mount | not changed; never confirmed, rolled back |
| cannot be read | the same; an error that passes costs one try |

**This cannot loop.** Only a trial is checked. A confirmed slot is never tested again, so the slot that the
rollback returns to boots whatever state the volume is in, and the loader marks the abandoned slot bad.

`update confirm` run by hand does not look at the health conditions, this one included (a damaged system program, above,
is the one thing that stops it). `mkfs --erase-disk` (with
`--lose-volume` for a recognised volume)
on a trial system that could not mount the volume erases it, after which the trial can become healthy.

**What the old system then does with the volume** depends only on what it can read. If it can, it carries
on as before. If it cannot (the volume is damaged for both, or a newer system upgraded its format before it
failed its trial), it starts without storage: only `/proc`, `/dev` and `/bin`. It does not format or
repair the volume, and it stays the confirmed slot. No update can be installed in that state, because the
file has to be on the data partition. Getting the data back needs a system or a host tool that can read
the volume; `mkfs --erase-disk --lose-volume` erases it.

So an update is also rolled back when the volume was damaged for both slots between the installation and
the trial (the file it was installed from was read from that volume). The new system is not at fault, but
the old one is the one known to have worked with the data.

A new on-disk format is only safe to roll back if the previous system can still mount it. A system that
changes the format during its trial, and then fails the trial for any other reason, leaves the old system
without its data until a newer one is started by other means.

### Power cuts

| Cut during | State on disk | Next boot |
|---|---|---|
| copying/verifying the file | unchanged | active slot |
| writing the inactive slot | target marked "writing", its header is written last | active slot; target has no valid header |
| read-back verification | same | active slot |
| the state write that sets `pending` | old copy still valid, new copy torn or complete | active slot, or the trial starts: both are consistent |
| the loader's `tries -= 1` save | either value | at worst one extra or one fewer try |
| the trial boot | `tries` already decremented | next try, then rollback |
| the confirmation write | old copy (still pending) or new copy (confirmed) | another trial boot of the same slot, or confirmed |
| the rollback write | old copy (pending, tries 0) or new copy | rollback is decided again, same result |

## The PC: an installed disk

On amd64 the installer ([installer-design.md](installer-design.md)) gives the boot state and each slot a partition
of their own instead of a superblock. The formats of this page, the boot state machine and the updater are the
same; what differs is where the three regions lie and who the loader is.

```mermaid
flowchart TB
    subgraph disk["installed disk (GPT)"]
        direction LR
        E["ESP<br/>the loader"] --> ST["boot state<br/>2 copies"] --> A["system A"] --> B["system B"] --> SW["swap"] --> D["data"]
    end
    F["UEFI firmware"] --> E
    E -->|"reads, counts a try"| ST
    E -->|"verifies and starts one"| A
    E -.-> B
    K["running system (from A)"] -->|"update apply: writes, verifies"| B
    K -->|"then marks B pending"| ST
```

| Part | ARM64 (QEMU) | installed PC disk |
|---|---|---|
| Where the regions are | superblock (`struct ab_super`) | the partition table: by type, and by name for the slots (`slot_find()`, `arch/x86_64/slotload.c`) |
| Boot state | `AB_STATE_OFF(copy)` from the start of the disk | the same offsets from the start of its partition (`struct ab_io.state_base`) |
| Loader | `soc/qemu-virt/boot/loader.c` | the UEFI stage of the kernel on the system partition, `arch/x86_64/efi.c` |
| Choice of a slot, tries, rollback | `lib/abboot.c` | the same |
| Signature and hash of a slot | `lib/ab.c` | the same, built position independent for the stage |
| What the loader tells the kernel | `struct ab_handoff` at a fixed address | the same structure, in a UEFI configuration table and then in `x86_ab_handoff` |
| Writes by the running system | driver guard (`ab_write_allowed()`) | the guard (`soc/qemu-pc/update_port.c`) and, below it, three allowed ranges (`kernel/disks.c`) |

```mermaid
sequenceDiagram
    participant F as firmware
    participant L as loader (ESP)
    participant S as system in a slot
    F->>L: start EFI/BOOT/BOOTX64.EFI
    L->>L: find boot state, slot A and slot B
    L->>L: state: a pending slot with tries left? count one, save
    L->>L: verify signature and hash (a bad trial slot: give it up)
    L->>S: call its UEFI entry, hand over slot, trial, result
    S->>S: desktop and console up and stable: confirm
```

- The loader is written once, by the installer, and no update rewrites it. It verifies with the keys built into it:
  `ab_pubkey`, and spare keys (`AB_SPARE_PUBKEYS`, none today) so that a key can be changed later.
- A disk without the three partitions (the boot stick) is started and updated as before. So is a disk on which
  one of the three shares a sector with another partition or leaves the usable area. If no slot can be started,
  the loader starts itself; updates are then off and `BOOT.LOG` says why.
- A trial starts only if its try could be saved, so a system that hangs cannot be tried for ever. A slot that
  cannot be read, or for which there is no memory, is passed over for this start and nothing is recorded against
  it. The loader falls back only to a slot the state calls good.
- A trial system that finds no disk it can update restarts after the 90 s of a normal trial.
- The running system writes only the boot state and the slots, and reads the partition table again before it
  does: the system partition, the swap area, the data and both copies of the table are not writable on that path.
  A loader built without `DISK_INTERNAL_ROOT=1` writes nothing.
- A system installed onto USB cannot be updated this way yet (known limit, below).
- Writing needs a build with `DISK_INTERNAL_ROOT=1`; without it the disk is read-only and `update apply` says so.
- A kernel started by `kexec` was not loaded from a slot: both slots stay read-only.
- **Not covered:** a disk installed onto USB has the slots but cannot be updated yet (the USB driver gives the
  system its data partition only). Not run on a real machine.
- **No watchdog.** A new system that crashes restarts and uses up its tries by itself, but one that only hangs
  stays hung: each try then needs the power button, and after the third the previous system starts. The kernel's
  90 s health check does not help when the kernel itself no longer runs. **Planned** as the later fix: arm a
  hardware watchdog (the chipset's TCO timer) in the loader before it starts a trial slot, and have the kernel
  feed it (`platform_watchdog_*()`, empty on the PC today).

An image for the PC is made with `tools/c3update.py image --soc qemu-pc` (`make SOC=qemu-pc <build>/system.upd`).
`tools/installed-update-test.py` runs the cycle on a virtual NVMe disk; `tests/host/installwrite_test` checks the
loader's choice on a disk file.

## Keys and signing

A build may carry spare public keys besides the main one (`UPDATE_SPARE_PUBKEY=<file>...`): the loader and the
system accept an update that any of them signed. How the owner of a machine makes and keeps keys:
[installer-design.md](installer-design.md#keys-for-updates-of-the-owners-machine).

- A build needs the **public** key only. `UPDATE_PUBKEY=<file with 64 hex digits>` bakes it into the loader
  and the kernel (generated header `$(BUILD)/gen/update_pubkey.h`).
- Without `UPDATE_PUBKEY` the build generates a **test** key pair in `.test-keys/` (ignored by git, never
  committed) and uses it. Such a build prints `*** TEST signing key baked into this build - NOT FOR RELEASE ***`
  while building, the loader and the kernel print a warning at every boot, and `update status` shows
  `(TEST KEY - NOT FOR RELEASE)`. No key material is in the repository.

For a release:

```
sdk/tools/c3sign.py --key /somewhere/safe/update.key keygen        # once; on a machine you trust, outside the repository
tools/c3update.py pubkey /somewhere/safe/update.key > update.pub
make BUILD=build-arm64 UPDATE_PUBKEY=update.pub ab UPDATE_SIGN_KEY=/somewhere/safe/update.key VERSION=0.2.0
```

or build with `UPDATE_PUBKEY` only and sign elsewhere:
`tools/c3update.py image --key <key> --version 0.2.0 -o system.upd c3os.bin`. Use a key of its own for system
updates, not the package signing key. Changing the key means shipping it inside an update signed with the old
one (loader and kernel carry the key; note that the loader itself is not updated, see the limits).

Build, install, watch:

```
make BUILD=build-arm64-v2 VERSION=0.2.0 build-arm64-v2/system.upd        # the update image
# get the file onto the data partition (scp once networking exists; on QEMU: update fetch), then on the device:
update apply /var/upd/system.upd -r
update status
```

`VERSION` is the [version](#version-numbers) in the image. An image older than the running system is refused. A build
with `UPDATE_DEFS=-DUPDATE_DEV` accepts `update apply --allow-downgrade`; other builds refuse the option.

## Software Update page and the interface for apps

System Settings has an **Updates** page (`prefs Updates` opens it directly). The page is one file,
`rust/c3apps/src/apps/prefs_update.rs`, on the crate `rust/pkgcore` (`update.rs`); Settings only creates it and calls its
`draw()` and `overlay()`.
It shows:

- the running system: readable version and slot;
- the other slot: its readable version (from the image header in the slot) and slot ("Previous system", or "Next system" while an installed version
  waits for the restart);
- the status: up to date, installing, damaged (the running slot, as in `update status`), restart to finish, on
  trial, rolled back, not installed, or updates not available;
- the update file, chosen from the `*.upd` files of `/var/upd`, and "Verify and install" with a progress
  bar while it runs;
- a dialog with the reason when a file is refused, and the question whether to restart once a version is
  installed.

The warning about a TEST signing key is not on the page: `update status` and the boot log print it.

The page does nothing by itself: everything goes through four kernel calls (`include/update.h`,
`kernel/update.c`; plain C calls like the rest of the app interface, architecture independent, structures
with fixed-width fields):

| Call | Does |
|---|---|
| `int update_get_info(struct update_info *out)` | running slot, version and name; on trial or not, tries left; pending slot; state, version and readable version of the other slot; TEST key flag; the last result as a code, a version and a sentence. On a system that cannot be updated (`supported == 0`) the sentence says why. Always returns 0. |
| `int update_apply_start(const char *path)` | starts verifying and installing the image file in a kernel task (`updapply`) and returns at once: 0 started, `VE_ACCES` not approved (a process) or not root (a kernel task), `VE_EXIST` an installation is running, `VE_NOMEM` no task could be created. The steps are those of `update apply`. |
| `void update_get_progress(struct update_progress *out)` | state (`UPDATE_IDLE`, `_VERIFYING`, `_WRITING`, `_CHECKING`, `_DONE`, `_FAILED`), percent of the whole installation, and the current step or the error as text. `_DONE` and `_FAILED` stay until the next installation starts. |
| `int update_restart(void)` | flushes the log and restarts (into the pending slot if there is one). See "Who may do it"; refused with `VE_EXIST` while an installation is running. Returns 0 at once on the desktop: the open apps are asked first and the person may cancel ([lifecycle.md](../ui/lifecycle.md)); without a desktop it does not return. |

**The caller never waits.** An installation holds the update lock from start to end (a minute or more).
`update_get_info()` and `update_get_progress()` therefore do not take that lock: they copy a snapshot that
the update code refreshes at every change (boot, confirmation, each step of an installation, a failure)
under a second lock that is only ever held for the copy. A user interface can call both every frame.

**The last result survives restarts.** It is a small text file on the data partition, `/var/update.last`,
replaced in one step (write to `.new`, rename). One `key=value` per line, numbers in decimal (versions as the
32-bit [version number](#version-numbers); the example has the plain numbers of older images):

```
result=3            UPDATE_LAST_*: 0 none, 1 installed, 2 confirmed, 3 rolled back, 4 refused, 5 failed
version=3           the version the result is about (0: unknown)
from=2              the version that was running then
attempt=0           an installed version that is not confirmed or rolled back yet (0: none)
attempt_from=0      the version it was installed from
reason=rolled back: new system was never confirmed healthy
```

From it the kernel makes one sentence:

| Result | Sentence |
|---|---|
| none | No update has been installed yet. |
| installed | Version 0.2.0 is installed and starts at the next restart. |
| confirmed | Updated from version 0.1.0 to version 0.2.0. |
| rolled back | The update to version 0.3.0 failed to start; the system returned to version 0.2.0. |
| refused | An update to version 0.1.0 was refused: downgrade refused (older than the running version). (Without a version if the header could not be trusted: "An update file was refused: bad signature.") |
| failed | Installing version 0.2.0 failed: write error on the inactive slot. Or, for an installation that was cut off: "... failed: interrupted by a restart or power loss." / "... failed: interrupted by shutdown." |

**An installation that is cut off** (restart, power loss, shutdown) cannot record its own end: at that
moment nothing can be written any more. So `apply()` writes "failed: interrupted by a restart or power loss"
into the record *before* it touches the slot, and every regular end, good or bad, replaces that. After a
cut the record is therefore already right. Two cases are put right at the next boot: the cut fell after the
commit (the new version is running on trial: the record becomes "installed"), and there is no record at all
while the other slot is still marked "writing" (the record becomes "The last installation failed:
interrupted by a restart or power loss.").

**Shutdown.** `system_shutting_down()` is true from the first step of an orderly restart or power-off
([reliability.md](reliability.md#shutdown-and-restart)). From then on no installation starts ("the system is
shutting down"), and a running one stops before its next 64 KB chunk, before it marks the slot "writing", or
before the commit, with "interrupted by shutdown". A slot already marked "writing" stays so and is never
offered for booting. `system_shutdown()` does not wait for the updater: if the filesystem or the disk is
closed before the end can be recorded, the record written beforehand stands and the next boot reports the
installation as interrupted (also on the console: "the last installation did not finish"). `io_why()` turns
an error of the block layer into a reason: a write or sync refused with `BLK_ESHUTDOWN` is "interrupted by
shutdown", not a disk fault. Only a kernel fault and the 90 s reset of an unhealthy trial bypass
`system_shutdown()`.

**Failed writes.** Every write and sync of an installation is checked, those of the record included, and any
error ends it as failed. The record is written before the slot is touched; if that fails, nothing is changed.
If the commit ("pending") or the record after it fails, the write may still have reached the disk, so
`uncommit()` erases the image header of the new slot and saves the state "writing" again. This is best effort:
a disk that refuses these writes too may still hold "pending", and then it offers a complete, verified image.
If saving the confirmation of a trial fails, the trial state is written back, the slot stays on trial and the
kernel tries again until the 90 s deadline. A confirmation whose *record* cannot be saved stays confirmed: it
is only reported on the console. An installation cannot be ended by killing its task: a kill waits until the
installation has released the update lock.

A rollback is made by the loader, when no filesystem is available, so the kernel notes it at the next
boot (once per boot, 1.5 s after the disk is mounted): either the loader reports a rollback for this
boot, or there is an open attempt whose version is neither running nor pending any more, and the inactive slot is
not marked "writing" (a pending version overwritten by an installation that did not finish was never tried).
The second rule covers a power cut between the rollback and the note. Refusals are recorded only for a file that could be
opened; "no such file" and "the running system is still on trial" are shown to the caller but do not
replace the last result. `update status` prints the same sentence as `last update:`.

**Who may do it.** The page runs as an ordinary user. Installing and restarting are for system apps only.

- *Installing* needs an administrator's consent ([login-lock.md](../ui/login-lock.md)), even when the program runs as
  root. The page hashes the image's header block (its first 4096 bytes) and calls
  `session_admin_request("update-install", "sha256:<64 hex digits>")`; the system shows its own dialog, which
  names the first 12 digits, and checks the password. `update_apply_start()` then reads the header, verifies its
  signature and uses the consent to exactly that header, in the calling task; the installer task, which runs as
  root, installs no other header (a file replaced in between is refused). The consent is good once, for 60
  seconds, for the process that asked. A file without a valid header is refused with its reason and uses nothing.
- *Restarting* needs no consent: root may, and the user at the screen while the session is unlocked.
- The `update` command on the console is for root and asks nothing.

Limits of the page: the file must already be on the data partition, there is no download; the text of a
refusal is the kernel's, in English.

## What is common and what is per platform

Architecture independent (no ARM or QEMU assumptions; fixed-width little-endian structures):

| File | |
|---|---|
| `include/ab.h`, `lib/ab.c` | disk layout, boot state load/save, image header and slot verification, CRC, write guard |
| `kernel/update.c` | data partition as the root device, install flow, confirmation, status, last-result record, the `update` command |
| `include/update.h` | `struct update_port`: what a platform must provide; the four calls for apps |
| `rust/c3apps/src/apps/prefs_update.rs` | the Software Update page of System Settings |
| `rust/pkgcore/src/update.rs` | the four calls for apps, the images of `/var/upd` and the administrator's approval, for Settings |
| `tools/c3update.py`, `tools/c3version.py`, `tools/c3migrate.py`, `tools/c3update-test.py`, `tools/update-test.py`, `tools/update-gui-test.py`, `tools/update-powercut-test.py` | image, disk and key tools; tests (they drive QEMU ARM64 today) |

QEMU virt / ARM64 specific:

| File | |
|---|---|
| `soc/qemu-virt/boot/` | stage loader: entry code, console, virtio-blk (with several disks, the one that holds an A/B system: [drivers.md](../drivers/overview.md#which-disk-is-the-root)), slot choice (the decision logic itself only uses `lib/ab.c`), jump |
| `soc/qemu-virt/ab_port.h` | target name, load address, where the handoff record is |
| `soc/qemu-virt/update_port.c` | `update_port`: disk access, handoff, GUI health condition, `update fetch` over fw_cfg |
| `drivers/vblk.c` | the block driver; asks `ab_write_allowed()` before every write |
| `soc/qemu-virt/update.mk` | build rules for loader, key header, image, disk, `qemu-ab` |

An amd64 port provides its own `ab_port.h`, a loader (or a bootloader stage that calls `lib/ab.c`), an
`update_port` on its block driver and a call to `update_rootdev()` from `platform_rootdev()`.

## Tests

`tools/c3update-test.py` tests the host tool alone, without QEMU, on made-up images and disks in a temporary
directory: [version numbers](#version-numbers) (ordering, refusals, what `image` writes), the size limits of `image`, and `migrate` (every region byte for byte, the input unchanged, a sparse
result, and each refusal with nothing written).

`tools/update-test.py [build dir]` builds versions 0.1.0 and 0.2.0 and a 0.3.0 that faults during boot,
creates good and bad images, and drives the system over the serial console of a headless QEMU. It uses no
network ports and writes only below the build directories. Every QEMU "power cut" is a `SIGKILL`.

| Case | Checks |
|---|---|
| a, a2 | good update A→B: trial boot, confirmed healthy, B active; still B after a power cycle; marker file on the data partition intact |
| b, b2 | image signed with an untrusted key, and a header modified after signing: rejected, still on A |
| c1-c4 | flipped payload byte, truncated file, file shorter than a header: rejected; slot B untouched |
| d | update that faults during boot: three tries, automatic rollback |
| d2 | update that verifies but hangs: three power cycles, the fourth boot is the old slot |
| d3 | update that boots but whose console service is ended again and again, while tasks named `console`, `getty` and `sh` are running (test build `UPDATE_TEST_FAKECONSOLE`): never confirmed, three tries, rollback |
| e | QEMU killed while the slot is being written: old slot boots, new slot not bootable, data intact, last result "interrupted by a restart or power loss" |
| e2 | `reboot` typed while the slot is being written: the same, after an orderly restart |
| f | thirteen ways to write the system area at run time, with wrapped addresses and the end of the data partition through the updater's path: all refused; the disk's last block is readable through the updater's path; slot still verifies |
| g | older version: rejected, also with `--allow-downgrade` on a non-dev build |
| h1, h2 | newest boot state copy destroyed; both destroyed (rebuilt from the slots) |
| i | active slot modified offline: the loader refuses to start it |
| j | kernel started without the loader: plain disk unchanged; A/B disk fully read-only, updates off |
| k | disk with a format 1 superblock: the loader halts, the kernel uses no disk, `c3update.py info` refuses it; the image is byte for byte unchanged |
| k2 | disk with a damaged format 2 superblock: the loader halts, the kernel uses no disk and does not format it; image unchanged |
| k3 | superblock that describes a larger disk than the one present: the kernel uses no disk and does not format it; image unchanged |
| m | sparse 6 GB disk: data partition of 6015 MB; write guard and the updater's read path work above 4 GB; a file written before a power cycle is there after it (a file larger than 4 GB is not tested: the file system of this tree cannot hold one) |
| o | pending system, then the data partition is filled offline with data that is no file system (test build with a 15 s trial period): never confirmed, three tries, rollback; the old slot boots twice to the login prompt, the partition is byte for byte unchanged |
| o2 | pending system, then the data partition is zeroed offline: formatted by the trial boot and confirmed |
| s1-s3 | disk with 16 MB slots: an update of 17 MB (the system followed by zeros) is refused with both sizes; after `c3update.py migrate` the disk boots, holds its file, takes that update and confirms it |
| n | driver test build whose disk cannot flush (`VBLK_DEFS=-DVBLK_TEST_NO_FLUSH`): announced once at boot by the file system, explained in `update status`, an update is still installed. Checks the messages only: QEMU makes every write durable in that build |

`tools/update-gui-test.py [build dir]` tests the Updates page on the same headless QEMU. It moves and
clicks the pointer and presses keys through QMP (`input-send-event`), takes screenshots with QMP `screendump`
into `<build dir>/update-gui/`, and uses the serial console only to log in, to copy the update files, to open
the page and to read the kernel log. It finds the window by the page's button and takes the other controls
relative to it, from the sizes of the design; every click is checked by its effect. It knows that a dialog is
open by an accent button other than the page's: the system's Administrator dialog dims the page, an app's
own dialog is a window over it and does not. It cannot read text, so
the screenshots are for a person to look at. **The script was rewritten for this page and has not been run
yet.**

| Case | Checks |
|---|---|
| gui1 | the page opens on a fresh system and its button is found (`1-status-fresh.png`) |
| gui2 | a file with a bad signature, chosen and installed from the page: refused, nothing pending (`2-bad-signature.png`) |
| gui3 | a large update file (12 MB, signed, not a system) installed from the page and watched from the click to the end: at least one screenshot shows a partly filled progress bar, and the shell lists the `updapply` task at that moment (`3-installing.png`) |
| gui3b | a good update installed from the page; the page then asks to restart (`5-restart-dialog.png`) |
| gui4 | "Restart" in that dialog: the pending slot boots and is confirmed (`6-after-restart-version2.png`) |
| gui5 | an update that cannot boot, installed from the page and restarted from its dialog: rollback, and the page shows it afterwards (`7-after-rollback.png`) |

gui3 does not wait a fixed time. If the machine is so fast that the installation ends before a screenshot
can show it in flight, the case is printed as `SKIP` and under "NOT VERIFIED in this run" and is left out of
the count; it is never passed without the evidence.

Both scripts end with status 0 only if every case passed, with 1 if a case failed, and with 2 and a
line `SETUP FAILED: <step>` if the run could not be set up or had to stop early.

`tools/update-powercut-test.py [build dir] [rounds] [seed]` cuts the power during an installation on a disk
that really loses unflushed writes (`tools/lossydisk.py`, shared with the file system's
`tools/powercut-test.py`; killing QEMU alone loses nothing, because the host keeps what QEMU wrote). The cut
is placed by position in the installation's sequence of writes and flushes, not by time: the test's disk
watches the requests to the boot state and to the slot and stops serving at a chosen one. A first
installation without a cut is measured and its order checked (boot state "writing" flushed before the slot
is touched, payload flushed before the header, header flushed before boot state "pending", that one flushed
too). Then every phase is cut at least once, and the remaining rounds are drawn from the seed:

| Phase | The disk stops | Next boot must be |
|---|---|---|
| writing-state | before the slot's first write | old system |
| payload | at a payload write chosen from the seed | old system |
| payload-header | before the header is written, payload durable | old system |
| header-pending | before the boot state "pending" is written, header durable | old system |
| state-save | before the flush of the "pending" boot state | old or new system |
| after | at the first request after the installation | new system |
| state1-flush, payload-flush, header-flush (optional) | before that flush, with the step's writes still in the cache | old system |

About half of the unflushed writes are dropped at the cut. "Old system" is slot A with nothing pending; "new
system" is slot B verified by the loader and then confirmed. A pending slot that fails verification, a halted
loader, an unreadable boot state or a file system that is formatted again fails the round. Each round prints
its phase, the unflushed and lost writes and the outcome; a table per phase follows, and a phase that was
never cut is reported as NOT VERIFIED and fails the run.

`update-test.py` has 32 cases, `update-gui-test.py` 7, `update-powercut-test.py` one per round plus one for
the coverage of the phases (13 by default). Result recorded for this document: of the cases above, a to j were last run before superblock
format 2 (19 of 19, QEMU 11.2.0 `virt`, `cortex-a57`, TCG); the run of the full set is recorded here when it
has been made.
Console logs of a run are in `<build dir>/update-test/`.

## Limits

> MeoOS is a hobby project, provided as is and used at your own risk; back up before running it on a real
> machine. See [the note in the README](../../README.md#use-at-your-own-risk).

- **No verified boot of the loader and no hardware root of trust.** On QEMU the loader is passed with
  `-kernel` and stands in for a boot ROM; nothing checks the loader, and whoever can replace it or the
  compiled-in public key owns the device. A real device needs its ROM or first-stage bootloader to verify
  the loader (or to be the loader).
- **The loader is not updatable** through this mechanism, and has no A/B copy.
- **No anti-rollback counter in secure storage.** The downgrade check compares against the running version
  on a disk the attacker may be able to rewrite offline: restoring an old disk image, or an old validly
  signed slot plus boot state, is not detected.
- **Offline tampering** with a slot is detected (signature and hash at every boot) and that slot is not
  started. If no slot verifies, the device halts instead of running unverified code; there is no recovery
  mode.
- **A hang is not detected without a power cycle.** QEMU virt has no hardware watchdog (the platform's
  watchdog functions are empty). A new system that hangs before the kernel's own 90 s check runs stays hung
  until someone restarts the device; each restart costs a try, so the third power cycle is followed by the
  rollback. A fault, or a system that boots but is not healthy, restarts by itself.
- **The health check trusts the kernel's own memory.** A C package that is loaded into the kernel
  (`kernel/pkg.c`) runs with the kernel's rights and can change any record, including the ones the health
  check reads; no check can be safe against that. What the check does withstand is everything that only
  chooses names: task names, service names, lines in `/etc/inittab`.
- **"Healthy" is shallow**: init, console service and display server are running (identified by the
  system's own records, not by names). It does not prove that
  apps work. Without a display (`-device ramfb` missing) a trial slot is never confirmed and rolls back.
- **The ARM64 stage loader reads only virtio-blk.** A system on another kind of disk (USB, for example) cannot
  be started through the A/B loader on ARM64; the kernel's write guard does not depend on the disk type.
- Runtime write protection is enforced by the block driver against the filesystem and ordinary kernel code,
  not against code that deliberately bypasses the driver (no memory isolation between apps and kernel yet).
- Updates are whole images (no deltas), and the image is checked on the data partition before installing, so
  the data partition needs room for one image.
- **Durability needs a disk that can flush.** An installation makes its steps durable in this order, each
  with `sync()` of the disk's block device (`kernel/update.c`, `apply()`): boot state "writing"; the payload;
  the header; then, after the read-back check, boot state "pending". `ab_state_save()` syncs every boot-state
  copy it writes, in the kernel and in the loader. On a disk that reports `BLK_NO_FLUSH` this order is not
  guaranteed: the kernel says so at boot and in `update status`, and installs anyway, because the loader's
  hash and signature check still keeps an incomplete slot from starting (the update is lost, the system
  is not). On a `BLK_READONLY` disk `update apply` is refused.
- The data partition and the write guard use 64-bit byte addresses throughout; a slot stays below 4 GB.
- The same two boot-state blocks are rewritten on every update step and trial boot; on raw flash this
  would need wear levelling.
- Signature verification is as strong as Ed25519 in Monocypher and SHA-256 in `sdk/lib/sha256.c`; the test key
  pair is for tests only.
- Hardly tested on real hardware: one update has been applied on one PC's installed disk, with a development build
  that had changes not in this tree; rollback has not been tried there. The cases under [Tests](#tests) run on ARM64;
  the PC's installed disk has a test of its own ([The PC: an installed disk](#the-pc-an-installed-disk)).
