# Trash

One Trash for the whole system: deleting a file in an app moves it to a hidden folder on the same volume,
from where it can be put back or removed for good. The layout on disk follows the
[freedesktop.org Trash specification 1.0](https://specifications.freedesktop.org/trash-spec/1.0/), so the
trash of a removable drive can be read on a Linux desktop and the other way round.

**Status.** The system call, the Rust module apps use and the `trash-clean` program are built and tested, on the
host and on a running system in QEMU (arm64, see [Tests](#tests)). The Files app moves items to the Trash and
shows it ([ui-guide.md](../ui/ui-guide.md), "Files and Editor"). **Planned**, not built: a schedule for
`trash-clean`, the Settings switch and a shell command.

| Part | Where | State |
|---|---|---|
| Names, info text, refusal rules (C, pure) | `lib/trashinfo.c`, `include/trashinfo.h` | host-tested |
| Putting an item in: `trash_put`, `vfs_trash` | `fs/trash.c`, `include/trash.h`, steps under the VFS lock in `fs/vfs_locked.h` | tested in QEMU |
| `C3_trash(path)` system call, number `0x10A0` | `proc/sys_trash.c`, `sdk/user/lib/fs.c` (`vfs_trash`), `fs::trash` in `rust/c3apps/src/fs.rs` | tested in QEMU |
| List, restore, delete, empty, purge, total size (Rust) | `rust/c3apps/src/trash/{mod,info,storage}.rs` | host-tested, tested in QEMU |
| In-memory file system and tests | `rust/c3apps/src/trash/{memfs,tests*}.rs`, `tools/test_trashinfo.c` | run by `tools/test-trash.sh` |
| Test on a running system | `tools/trash-qemu-test.py`, probe: `sandboxdemo trash...` (test image only) | passes |
| Trash view in Files, Delete moving to the trash | `rust/c3apps/src/apps/{explorer,explorer_trash}.rs`, `trash_rules.rs` | texts host-tested; tested in QEMU |
| `trash-clean`, setting `trash.autoclean` | `rust/c3apps/src/apps/trashclean.rs`, `trash/clean.rs`, `kernel/settings.c` | host-tested, tested in QEMU |
| Starting `trash-clean` on a schedule | the service manager ([services.md](services.md#jobs-of-the-signed-in-user)) | built; tested on QEMU arm64 by starting it by hand (`tools/svc-test.py`), the 5-minute first run not waited for |
| The Settings switch, a shell command | | **Planned** |

The dock's Trash icon grows with the number of items ([dock.md](../ui/dock.md#the-trash-icon)).

## Layout on disk

| Volume | Trash folder |
|---|---|
| the one that holds the user's home directory | `<home>/.trash` |
| any other volume | `<mount point>/.Trash-<uid>` |

The specification puts the home trash at `$XDG_DATA_HOME/Trash` (`<home>/.local/share/Trash`). MeoOS uses
`<home>/.trash` because every byte of the prefix counts against the path limit (`VPATH_MAX`) and is taken
from what can be stored inside a trashed folder. The content of the folder is exactly the specification's.
Only the per-user form `.Trash-<uid>` is used on other volumes, never the shared `<mount point>/.Trash`.

Each trash folder holds two folders, created on first use with mode `0700` and owned by the user:

```
<trash>/files/<stored name>              the item itself (a file, or a folder with everything in it)
<trash>/info/<stored name>.trashinfo     where it came from and when it was deleted
```

An item is only ever moved into the trash of the volume it is on, by a rename. The trash never copies.

### Stored name

The stored name is the item's own name. If that name is taken in `files/` or `info/`, `.2`, `.3`, ... up to
`.999` is appended (`report.txt.2`). The name with `.trashinfo` (10 bytes) must fit in a file name, and the
info file's path in a path, so a stored name has at most
`min(VNAME_MAX - 1 - 10, VPATH_MAX - 1 - strlen("<trash>/info/") - 10)` bytes: 245 today. A longer name is
cut at a UTF-8 character boundary before the number is added. The real name is not lost: it is in the info
file. A volume whose mount point is so long that fewer than 8 bytes remain (`TRASH_NAME_MIN`) has no trash.

### Info file

```
[Trash Info]
Path=<original path>
DeletionDate=YYYY-MM-DDThh:mm:ss
```

- Three lines, each ended by a line feed, ASCII only.
- `Path` is the absolute path for the home trash, and the path relative to the mount point for a volume's
  trash (`photos/cat.jpg` for `/mnt/usb/photos/cat.jpg`). It is percent-encoded: letters, digits, `-._~`
  and `/` stay, every other byte becomes `%XX` (upper-case hex), so UTF-8 names and line feeds are safe.
- `DeletionDate` is local time (`time_local(time_now())`). While the clock is not set the kernel writes
  `1970-01-01T00:00:00`; readers treat such a date as "age unknown" (below).
- Readers accept more than the kernel writes: other keys, another order, CR LF, a missing last line feed,
  an absolute `Path` in a volume's trash. Of a repeated key the first counts. A file that does not start
  with `[Trash Info]`, a broken escape, a path that is not UTF-8 or contains `.` / `..` components, or a
  date that does not exist gives "unknown" for that field, never an error.

The deletion date and the age of an item come only from this file, never from the file system.

## Putting an item in: the `C3_trash` system call

Putting an item in is done by the kernel so that an installed (sandboxed) app can trash a file it may write
without ever getting access to the trash folders, and so that the steps happen under one hold of the VFS
lock.

`C3_trash(const char *path)` has number `0x10A0`; `0x10A0`-`0x10A3` are kept for the Trash
([syscall-design.md](../kernel/syscall-design.md)). Apps call `vfs_trash(path)` (C, `sdk/user/lib/fs.c`) or
`trash::trash(path)` (Rust). Kernel code calls `vfs_trash(path)` or `trash_put(abs)` (`include/trash.h`),
which do the same for the calling task without the sandbox check.

The sandbox closes `.trash` and every `.Trash-*` to installed apps, for any user on any volume
(`sbx_core_path`). So the gate checks the item's own path, which is where the sandbox decides, and after that
the kernel writes into the trash folder itself, without asking the sandbox again.

Steps, in this order. Names and text come from the functions in `include/trashinfo.h`; steps 4 to 9 run
between `vfs_lock()` and `vfs_unlock()`, through the functions of `fs/vfs_locked.h`:

1. `proc/sys_trash.c`: `user_path()` copies the path in (`proc/umem.c`), resolves it against the caller's
   working directory and asks the sandbox for write access to it, as a delete does (`-EACCES`). From here on
   only the resolved path is used.
2. The item must be on the disk: anything under `/proc`, `/dev` or `/bin` is refused (`-EACCES`).
3. The user is the calling task's (`uid`; home directory from `/etc/passwd`). The local time is read (1970
   while the clock is not set). The volume of the item and of the home
   directory are asked for under the lock (`vfsl_mount_point()`); `trash_refused()` → `-EACCES`.
4. The lock is taken. `vfsl_may_move()`: the item exists (`-ENOENT`) and the user may remove it from its
   directory: search permission on the way, write and search on the directory, and in a sticky directory
   only the owner of the item or of the directory. To move a directory the user also needs write and search
   on the directory itself. This is the rule of `rm` and `mv`, applied whatever the sandbox said (`-EACCES`).
   A user without a usable home directory has no trash (`-EROFS`).
5. `trash_dir()`, then `<trash>`, `<trash>/files` and `<trash>/info`: each must be a directory owned by the
   user; a missing one is created with mode `TRASH_DIR_MODE` (0700), owned by the user, and one of the user's
   own with other permission bits gets 0700 again (`vfsl_chmod`). Anything else there
   (a file, a directory of another user), or a failure to create other than "no space" → `-EROFS`.
6. The longest stored name is computed (formula above); fewer than `TRASH_NAME_MIN` bytes → `-EROFS`.
7. The info text is built: `trash_info_text(trash_recorded_path(...), local time)`.
8. For attempt 1 to `TRASH_NAME_TRIES`: `trash_stored_name()`; the name is skipped if `files/<stored>`
   exists; `info/<stored>.trashinfo` is created **exclusively** with the text (mode 0600, owned by the user;
   the name is skipped if the file exists). `vfsl_create()` returns when content and name are on the disk
   and leaves nothing behind when it fails (`-ENOSPC`, otherwise `-EROFS`). This file reserves the name.
   No free name → `-EEXIST`.
9. The item is renamed to `files/<stored>`. Nothing is there (step 8, same hold of the lock), so nothing is
   replaced. If the rename fails the info file is removed and the error returned.
10. The lock is released; the result is 0.

The work space of steps 5 to 9 (three paths, the stored name, the info text) is static and used only under
the lock, so the call needs one path buffer on the 16 KB kernel stack of the process (`user_path` uses a
second one before it returns), however long paths become.

Differences from the in-memory file system of the host tests: the kernel resolves a relative path and `..`
instead of refusing them, and it has the ownership rules of steps 4 and 5.

| Result | Meaning | `TrashError` |
|---|---|---|
| `0` | moved | |
| `-ENOENT` | no such item | `NotFound` |
| `-EACCES` | refused item, no permission on its folder, or the sandbox said no | `Denied` |
| `-EROFS` | read-only volume, or its trash folder cannot be created or written | `NoTrashOnVolume` |
| `-ENOSPC` | volume full | `NoSpace` |
| `-EINVAL`, `-ENAMETOOLONG`, `-EEXIST` | bad path, path too long, 999 items of that name | `InvalidPath`, `PathTooLong`, `Exists` |

On `NoTrashOnVolume` and `NoSpace` (`TrashError::can_delete_instead()`) nothing was changed and the app may
offer to delete the item for good.

**Never trashed** (`trash_refused`): `/`, a mount point, the home directory and every folder above it, and
every path that has a component named `.trash` or starting with `.Trash-`, wherever it is: the trash of
any user on any volume and everything in it. (Otherwise root could trash an item out of another user's trash
and leave its info file behind.) The shared `.Trash` at the top of a volume is refused too. This is the rule
by which the sandbox closes those names to installed apps. It follows that a folder of the user's own that
happens to be called `.trash`, anywhere, cannot be trashed, and neither can anything in it: such things
can only be deleted for good.

## What apps call (Rust)

`rust/c3apps/src/trash/`, module `c3apps::trash`. Times are local time in seconds since 1970.

```rust
/// Move one item to the trash of its volume. For every app, sandboxed or not.
pub fn trash(path: &str) -> Result<(), TrashError>;

pub enum TrashError {
    NotFound, Denied, NoTrashOnVolume, NoSpace,      // what trash() returns (table above)
    CrossVolume, InvalidPath, PathTooLong, Exists,   // restore: other volume, bad path, limits, no free name
    Io(i32),                                         // any other negative errno value
}
impl TrashError {
    pub fn from_errno(e: i32) -> Self;
    pub fn can_delete_instead(&self) -> bool;        // NoTrashOnVolume or NoSpace
}

pub struct Item {
    pub volume: String,             // mount point of the volume whose trash holds it
    pub stored: String,             // name in the trash; with `volume` it identifies the item
    pub original: Option<String>,   // absolute path it was deleted from; None: info missing or damaged
    pub deleted: Option<u32>,       // as written in the info file; None: missing or damaged
    pub is_dir: bool,
    pub size: u64,                  // bytes; 0 for a folder
}
impl Item {
    pub fn name(&self) -> &str;                                       // name to show
    pub fn age_secs(&self, now: u32, min_valid: u32) -> Option<u32>;  // None: age unknown
}

/// For system apps only: these read and change the trash folders directly.
pub struct Trash<F: Storage>;
impl<F: Storage> Trash<F> {
    pub fn new(fs: F, home: &str, uid: u32) -> Self;     // Trash::new(KernelFs, &home, uid)
    pub fn trash(&self, path: &str) -> Result<(), TrashError>;
    pub fn list(&self) -> Vec<Item>;
    pub fn restore(&self, item: &Item) -> Result<String, TrashError>;   // the path it now has
    pub fn delete(&self, item: &Item) -> Result<(), TrashError>;
    pub fn empty(&self) -> Result<usize, TrashError>;                   // items deleted
    pub fn purge(&self, now: u32, max_age_days: u32, min_valid: u32) -> Result<usize, TrashError>;
    pub fn total_size(&self) -> u64;                                    // bytes of all files, folders walked
}

// trash::clean, for trash-clean
pub const SETTING: &str = "trash.autoclean";
pub const KEEP_DAYS: u32 = 30;
pub struct Clock<'a> { pub utc: u32, pub zone: &'a str, pub build_date: &'a str }
pub fn auto_clean<F: Storage>(trash: &Trash<F>, enabled: bool, clock: &Clock) -> Result<usize, TrashError>;
```

| Call | What it does, in order |
|---|---|
| `list` | For the home trash and `.Trash-<uid>` of every other volume: read `files/`, read each item's info file, then remove every `info/*.trashinfo` that has no item. Creates nothing. Order of the result is not defined. |
| `restore` | Target is `original`, or `<home>/<stored name>` when that is unknown. Create the missing parent folders. If the target exists, take the first free `name 2.ext`, `name 3.ext`, ... `name 999.ext` (a folder: `name 2`), cut to fit a file name. Rename the item there, then remove the info file. |
| `delete` | Remove the item with everything in it (files first, then each empty folder), then the info file. An item or info file that is already gone is not an error. `restore` and `delete` first compare the deletion date and the kind (file or folder) with what was listed: another item under the same stored name is `NotFound`. |
| `empty` | `list`, then `delete` each item. Goes on after a failure and returns the first error. The folders stay. |
| `total_size` | Walk `files/` of every trash of this user and add up the file sizes, with what is inside trashed folders. Info files are not counted. A folder that cannot be read is left out; a link is never entered. Slower than `list`: call it when the figure is shown, not on every redraw. |
| `purge` | Nothing while `now < min_valid`. Otherwise `delete` each item whose age is known and greater than `max_age_days` days. |

**Age unknown.** `age_secs` is `None` when the item has no readable date, the date is before `min_valid`
(pass the build date: the item was deleted while the clock was not set), or the date is after `now`.
`purge` never deletes such an item; the user removes it by hand.

**Links.** Nothing follows a symbolic link: `Storage::stat` and `read_dir` report a link as "not a
directory", so `delete` removes a link inside a trashed folder as a name, and a link in the place of a trash
folder (or of `files/`) makes that trash empty for `list` and unusable for `trash`. The VFS has no links
today; the rule is there for the file systems that will.

## Automatic cleaning

`trash-clean` (`/system/apps/trash-clean`; `rust/c3apps/src/apps/trashclean.rs`, decision in
`rust/c3apps/src/trash/clean.rs`) is a program without a window that cleans once and ends. It works on the
trashes of the user it runs as. In order:

1. It reads the setting `trash.autoclean` (boolean, default on, [settings.md](settings.md)). Off: it ends.
2. It reads the clock (`time_now()`). Not set: it ends.
3. It makes local time from UTC and the `time.zone` setting, because info files hold local time: a zone
   **name** (`Europe/Berlin`) gives today's offset from the system's zone table, daylight saving included;
   `+HH:MM`, `-HH:MM` and `UTC` are read as they are; anything else counts as UTC.
4. `Trash::purge(now, 30, earliest)`, where `earliest` is midnight of the day before this system was built
   (`build_date()` in `user/lib`, the compiler's date). A clock before that is wrong and nothing is removed.
   Items deleted more than 30 days ago are removed for good; exactly 30 days stays.

An item is never removed when its age is unknown: no info file, no readable date, a date before `earliest`
(deleted while the clock was not set or wrong) or a date in the future.

Exit code 0 when everything that should go went, and also when there was nothing to do (steps 1, 2 and 4).
Exit code 1, with one line on the console, only when an item that should have been removed could not be, or
the user has no home directory. It keeps no state: stopping it at any point and running it again is safe
(see "After a power loss").

**The service manager starts it** as the signed-in user, 5 minutes after the sign-in and then every 24 hours,
at low priority, and stops it at sign-out ([services.md](services.md#jobs-of-the-signed-in-user)). The switch
"Delete after 30 days" in System Settings is still hidden (**Planned**).

Settings are system-wide: one `/etc/settings.conf` for all users, so `trash.autoclean` switches cleaning for
every user's trash at once. Writing a setting needs the "settings" permission for an installed app; any
system app and any shell user can change it.

## After a power loss

Changes happen one at a time and a later one never survives without the earlier ones, so after a power cut the
disk is in a state between two steps. On SenFS (the default, [filesystem.md](filesystem.md), "Durability") a
call that returned may not be on the disk for some seconds, so the state can be an earlier one than the last
call: an item may be back where it was before it was trashed, restored or deleted. The info file is committed
before the item is renamed into the trash. Every such state is handled, and the host tests stop each operation
after every single change to check it:

| Stopped | On disk | What happens next |
|---|---|---|
| trash: after the info file's name exists, before or after its text | info file without item | `list` removes it; the item is still where it was |
| trash: after the rename | complete | |
| restore: parents created, before the rename | item still in the trash, empty folders at the target | listed; restoring again works |
| restore: after the rename, before the info file is removed | info file without item | `list` removes it; the item is back |
| delete: part of the item removed | smaller item with its info file | listed; `delete` again finishes |
| delete: item removed, info file not | info file without item | `list` removes it |

The file is never in two places and never in none. An item whose info file was lost some other way is
listed with no origin and can be restored to the home directory or deleted.

## Limits and what is not done

- A program that has a file open for writing keeps writing into it after it is trashed: on SenFS the trashed
  file has everything, both when the file itself and when its folder was trashed. On littlefs
  (`FS=littlefs`) a file trashed by itself keeps only what was on the disk when it was opened, as with `mv`.
- On a full volume `trash` fails with `NoSpace` and leaves the item and no info file. On littlefs it can still
  succeed with no free block, because a small info file fits inside the folder's own block. `df` on SenFS
  counts the reserve kept for deleting as available, so a volume can be full while `df` shows free space.
- `fs/trash.c` works on either file system through `fs/vfs_locked.h`.
- amd64 does not build on the current base (undefined `pkg_icon` and `vfs_getcwd` in the apps), with or
  without the Trash; the Trash has not been run there.
- Moving follows the rule for deleting an entry, so a user can trash a file of someone else that lies in a
  folder the user may write (not a sticky one), as `rm` can delete it. A folder of someone else is refused.
  A trashed folder can still hold files the user cannot delete; `empty` then reports the error and goes on.
- A user whose home directory is missing from `/etc/passwd`, is `/`, or is not a clean absolute path has no
  trash.
- No user interface and no shell command (`rm` in `shell/cmd_fs.c` deletes for good). `trash-clean` runs by
  itself (see "Automatic cleaning").
- No shell command (`rm` in `shell/cmd_fs.c` deletes for good). `trash-clean` exists but nothing runs it (see
  "Automatic cleaning").
- When the trash folder in the home directory belongs to somebody else, Files cannot open the Trash (it says
  why), and moving an item there answers as for a drive without a Trash, so the dialog says "This drive has no
  Trash."
- The trashes of other volumes are found through the list of mounted volumes (`C3_volumes`,
  [disks-design.md](disks-design.md#5-system-calls)). The trash of a volume that is not mounted is not listed.
- No quota: the trash can fill the volume. `Item::size` of a folder is 0; `total_size` gives the sum.
- A folder deep enough that `<trash>/files/<stored>/...` passes the path limit for something inside it can
  be trashed and restored (one rename), but `delete` fails with `PathTooLong` until the limit is raised;
  restore it and delete it in place.
- `restore` checks for an existing target and then renames: the VFS has no rename that refuses to replace,
  so another program creating the same file between the two steps would have it replaced.
- `list` reads at most `3 * PATH_MAX + 64` bytes of an info file through `fs::read`, which loads the whole
  file first (up to 4 MB) because `fs.rs` has no bounded read on this branch.
- The Rust module carries its own copy of the limits (`trash::NAME_MAX`, `PATH_MAX`) because `fs.rs` on
  this branch exports none; the C functions take the limit as an argument.
- Trashes of other users are not listed, also not for root.

## What the trash needs from other parts

| Needed | From | Why |
|---|---|---|
| The functions of `fs/vfs_locked.h` kept (or reimplemented) when `fs/vfs.c` changes | VFS | `fs/trash.c` is built only from them |
| Exclusive create (`VO_EXCL`) and `mkdir` with a mode for everyone | VFS | the trash has its own (`vfsl_create`, `vfsl_mkdir`); `sys_openat` checks `O_EXCL` before the VFS lock is taken |
| "No follow" stat and directory entries that mark links | VFS | when a file system with symbolic links arrives |
| The mount point of a path (`vfsl_mount_point()`), and the list of mounted volumes (`C3_volumes`) | VFS, disks | step 3 and `Storage::volumes()` |
| `EXDEV` from rename across volumes | VFS | `TrashError::CrossVolume` |
| Exported limits (`fs::NAME_MAX`, `fs::PATH_MAX`) | `fs.rs` | the trash module keeps its own copy |
| The zone offset for apps from the kernel (`time_zone()`), instead of reading the `time.zone` setting | clock | `trash-clean` reads the setting; a hand-edited `/etc/timezone` can differ |
| Current uid and home directory for a system app | `sys::uid()` (added here), `sandbox::home_dir()` | `Trash::new` |
| `.trash` and `.Trash-*` stay closed to installed apps (done: sandbox commit 599df46) | sandbox | the trash holds files from places the app may not read |

## Tests

```sh
tools/test-trash.sh
```

Builds and runs two host programs: `tools/test_trashinfo.c` with `lib/trashinfo.c` (encoding, info text,
stored names and cutting, folder choice, refusals), and `tools/test_trash.rs` with the Rust module over the
in-memory file system `memfs.rs`, whose `trash` follows steps 1 to 10 above. Covered: info round trip with
non-ASCII names, damaged info files, name clashes, over-long names, restore with missing parents and with the
place taken, info without item, item without info, a second volume, read-only and full volumes, refusals,
links, the total size with nested and unreadable folders, purge with an unset clock and with dates in the
future, the rules of automatic cleaning (setting off, clock not set or before the build, the 30-day limit,
zones), and a power loss after every change of trash, restore, delete, empty and purge. Not covered: anything
on the real VFS.

```sh
tools/trash-qemu-test.py [build directory]
```

Builds a test image with the Sandbox Demo program (`make SANDBOX_DEMO=1`, as the
sandbox test does), boots it in QEMU without a display and drives the serial console; no host port is used.
The probe is `sandboxdemo trash <path>`, `trash-list`, `trash-restore <stored name>` and `trash-empty`, as a
system app (`sandboxdemo`) and as an installed, sandboxed app (`demo`); a normal image does not contain it.
It checks the system call on the real file system: a file, a folder, names that need escaping, a name clash,
owner and mode of the folders, the refusals, other users' files, a trash folder that is not the user's own,
a sandboxed app with and without the folder permission, restore, a reboot, empty, and `trash-clean` with
the clock not set, a wrong clock, the setting off and items of every kind of age; an item trashed while a
program has a file of it open; a folder too deep to be deleted inside the trash; and a full disk, both without
and with trash folders already there.

```sh
tools/files-trash-test.py [build directory] [--shots <directory>]
```

Drives Files with real input (keyboard and pointer through QMP) as the desktop's own user, the account made
on the first-start screen, in the light and the dark theme; also the user's folders with `trash-clean` and a reboot:
Del, Shift+Del, the Trash view (list and icons) with Restore, delete and Empty Trash, a drive without a Trash,
that Enter never deletes, leaving the view, an ordinary user and a full disk. `--shots` saves a picture of each state of the design.

### Last results (2026-12-25, arm64, QEMU, SenFS)

| Check | Result |
|---|---|
| `tools/test-trash.sh` | 66 C checks and 36 Rust tests pass |
| `tools/trash-qemu-test.py` | 123 checks pass |
| `tools/files-trash-test.py` | 62 checks pass |
| Normal image (without `SANDBOX_DEMO`) | builds without warnings; the probe commands are not in it |
| `make SOC=qemu-pc` (amd64) | does not build, the same without the Trash |

## Size

arm64 image, compared with `main` without the Trash (same toolchain):

| What | Added |
|---|---|
| Kernel code and constants (`fs/trash.c`, `lib/trashinfo.c`, `proc/sys_trash.c`, additions to `fs/vfs.c` and `kernel/settings.c`) | about 5.8 KB |
| Static kernel RAM | about 1 KB (work space of `fs/trash.c`, one file handle in `fs/vfs.c`); the image's `.bss` total grows by one 4 KB page because of alignment |
| `trash-clean` in the system image | 48616 bytes; about 1 KB of static data while it runs |
| Whole image (`text` + `data`) | 54624 bytes |
