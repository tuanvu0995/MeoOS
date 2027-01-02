# Separating the system apps from the kernel

Two goals:

1. **A change to the kernel builds only the kernel**, and it boots with the programs built before, desktop
   included.
2. **A system app can be updated on its own**, without updating the kernel.

| Step | What | State |
|---|---|---|
| 1 | a development build reuses the programs of an earlier build (`APPS_FROM=`) | written, see [build.md](../development/build.md#kernel-changes) |
| 2 | a numbered interface between kernel and programs | written (`sdk/include/c3os_abi.h`, `make abi-check`) |
| 3 | one system app built and signed by itself; the kernel runs a newer signed copy from the data partition | built (`proc/sysupdate.c`, `tools/sysapp.py`); `tools/sysapp-qemu-test.py` passes on ARM64 and amd64 QEMU |
| 4 | installing, going back and showing it: `pkg`, Software, repository | the package system's part ([packages.md](../packages/packages.md)) |

## 1. Today

The programs are ELF files linked into the kernel (`tools/mksysimg.py`), called the **factory** copies below. They run as processes of their own. An
ELF is a **system program**, which runs without the sandbox and has a reserved name, because it is in the kernel
image.

`make` already leaves unchanged programs alone. All of them are built again in a new build directory, and when an
object of the C library or libssh is compiled again, even after nothing but a change of its time
([build.md](../development/build.md#kernel-changes)).

## 2. Step 1: reuse in development builds

A full build records what the programs were made of in `apps.manifest`: build options, a SHA-256 of every source
that the compilers' dependency files name plus the program trees, and of every program. `APPS_FROM=<directory>`
checks all of it against the tree, copies the programs and links them in. Contents count, not file times, and the
check is stricter than the interface between kernel and programs: any change to a program's sources refuses the
reuse.

Measured on ARM64 on the development Mac (2026-12-25, while a test run loaded the machine, so approximate):

| Change, then build | Full build | With `APPS_FROM=` |
|---|---|---|
| new build directory | 48 s | 2.7 s |
| one kernel `.c` file | 1.8 s | 1.2 s |
| time of `sdk/lib/string.c` changed, contents not | 42 s | 0.9 s |

The programs in both images were byte for byte the same, and an image made that way boots to the desktop.

## 3. Updating a system app on its own

The kernel image and its factory copies stay as they are, on every machine. An update of an app is **one signed
file per app** on the data partition, which the kernel prefers to its factory copy. So nothing changes in the A/B
slots, the loader or the boot partition of a PC, and it also works on a PC, which has no A/B updates.

```mermaid
flowchart TD
    e["start /system/apps/editor"] --> u{"updated copy:<br/>signature good, interface fits,<br/>newer than the factory copy?"}
    u -- yes --> r["run it, pages checked against its hashes"]
    u -- no --> f["run the factory copy"]
```

### The file

No new container: a system app update is a signed package ([packages.md](../packages/packages.md)) of a new kind, and uses the
package installer, its staging folder and its architecture field. The package holds `app.elf` and **`app.sys`**.

`app.sys`, little endian (`struct sysapp_record`, `include/sysapp.h`):

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | magic `SENAPPS1` |
| 8 | 4 | format, 1 |
| 12 | 4 | header size, 96 |
| 16 | 4 | interface version the program was built for |
| 20 | 4 | version, `major << 20 \| minor << 10 \| patch` |
| 24 | 4 | architecture: 1 = aarch64, 2 = x86_64 |
| 28 | 4 | flags, 0 |
| 32 | 8 | size of `app.elf` (at most 32 MB) |
| 40 | 32 | app id, NUL padded |
| 72 | 4 | floor: versions below this are unsafe (0: none; not above the version) |
| 76 | 20 | reserved, 0 |
| 96 | 32 each | SHA-256 of each 4096 bytes of `app.elf`, the last filled up with zeros |
| end | 64 | Ed25519 signature over `c3os-system-app`, a zero byte and the SHA-256 of everything before it |

It is written and signed by a host tool of this work (`tools/sysapp.py`), which also reads the id and
version from the list of updatable apps. The package tool puts the two files into the package.

### What the package system does

- Accepts the new kind only under the vendor key, from a file or from a repository of the vendor, never from a
  third party's, although the id is that of a system program.
- After checking the package, unpacks `app.elf` and `app.sys` into a staging folder of the data partition and calls
  `sysapp_install(id, staging, approved)` (`include/sysapp.h`), where `approved` is the SHA-256 of the approved
  `app.sys` (or NULL for a console install): the staging folder is not protected, so the loader compares it with the
  bytes it uses. That call checks the record, the pages and the version and
  puts the copy at `/data/system/apps/<id>/current`, replacing the one there. It returns a `PKG_E_*`
  code, and on failure leaves the staging folder to the installer.
- Going back to the factory copy is `sysapp_revert(id)`. It runs no removal hook: the app's data and permissions stay.
- These copies never appear under `/data/apps`, where a package with the id of a system program counts as hidden.
- The approval before installing is that of a system update (`update-install`). Its target is the **SHA-256 of the
  whole `app.sys`**, which covers the content of the program, not only the header of the package. Going back needs
  the same approval when a program asks.
- `sysapp_query()` and `sysapp_id_at()` say which apps are updated on their own and which version runs.

### What the kernel does

System apps run **without the sandbox**, and the data partition is writable, so a check at installation is not
enough. When the program is started the kernel checks the signature with a public key built into it, copies the
page hashes into its own memory and checks every page it reads from the file against them. A file changed later
fails that check. Only a file that passes gets the rights of a system app. It also refuses writes to the
directory of these files by processes, root included, as a second line.

This is the page source of [demand-loaded-system.md](demand-loaded-system.md), reading from a file instead of the
running slot, with the hashes from the signed header instead of constants of the kernel.

### Interface version

A number for everything a program relies on: system calls, the structures they use, the shared page. The kernel
states the newest it has and the oldest it still serves; an app states the one it needs. Installing a file that
does not fit is refused, and the kernel checks again at every start, so an older kernel after a rollback simply
runs its factory copy. A check in the tests must fail when the headers that programs include change and the number
does not. This is the lasting cost of the split: the kernel has to keep the interface of older apps working.

### Old programs: ABI 10 and 11

**The kernel serves every ABI from 1 to 11** (`C3_ABI_OLDEST`, `C3_ABI_VERSION`); there is no end date for 10. It
is only raised past 10 when an older program would no longer work, as a change of its own.

ABI 11 is the larger app icon (format 3, 14408 bytes; format 2 is 2696). A program built for ABI 10 or older gives
buffers of the smaller size, so the four calls that hand out icons have new numbers since ABI 11 and the old numbers
keep the old shape:

| Call | ABI 10 number | ABI 11 number | What the old number answers for a format 3 icon |
|---|---|---|---|
| `app_list` | 0x103C | 0x1130 | the app, with `icon_len` 0 |
| `pkg_install` | 0x1063 | 0x1131 | installs as usual, `info.icon` 0 |
| `pkg_icon` | 0x1065 | 0x1132 | `PKG_E_NOTFOUND` |
| `pkg_progress` | 0x1066 | 0x1133 | the job, `info.icon` 0 |

So an old program never has more written into its memory than it asked for, and shows a letter tile where the icon
is a newer one. `win_list_icon` takes the size of the buffer and needed no new number.

**The system draws an old package's icon as before**: a format 2 `icon.c3icon` is still accepted at install and
drawn in the dock, the Start menu, "All apps", the window switcher and Software.

Ordinary packages carry no interface number, only system app updates do (above). A package built with the ABI 11
tools has a format 3 icon, which an older system refuses as "not a valid app icon".

### Versions and going back

- An updated copy is used only when its version is **higher than the factory copy's**, so a system update with a
  newer app wins, and an old signed file cannot replace a newer factory copy.
- Installing is refused for a version that is not above the factory one, is below the highest ever installed or
  below the floor, or is the one in place (unless that one cannot be used).
- A record can raise the **floor** after a security fix. No updated copy below the highest floor ever installed
  runs, and nothing goes back below it. The factory copy still runs when there is nothing else, so that an app is
  never unavailable; a system update is what replaces an unsafe factory copy.
- There is one updated copy of an app, which an update replaces. Going back is a command that works from the
  console: it removes the updated copy, and the factory copy runs.
- A copy that crashes three times within ten seconds of its start (a fault of the processor or a panic, not a
  signal somebody sent) is passed over for that user until the next restart, and the user is told. This never goes
  below the floor.
- A copy of which a page cannot be read or does not match its sum, or that cannot be loaded, is not run again until
  the next restart. Installing the same version again repairs it.
- The floor is also what the records in place say, so losing its file does not lower it; a floor that cannot be
  read refuses every updated copy.
- The interface range is checked at installation and at every start.
- A bad or damaged file is never a reason not to boot: the factory copy is there.
- An app must leave data alone that a newer version of it wrote in a format it does not know: going back is normal.

A kernel runs updated copies only if it was built with a release key (`PKG_PUBKEY`), or with `SYSAPP_TEST=1` for
development. The file system refuses every write, rename and removal under `/data/system/apps` by anything but the
installer: processes, console commands and the kernel's SSH and file copy servers alike, root included. The folders
above it cannot be renamed or removed. Writing to the disk device itself is not covered.
A kernel from before this feature, started by an A/B rollback, has no such protection: under it the kept floor
and highest version can be lowered or deleted. The floor in the record in place still counts.

No trial boot and no health check are needed, because the system comes up without the updated copy if need be.

## 4. Which programs are updated on their own

Only programs that exist in the factory image and are marked for it; the kernel refuses all others. A program
that is not listed for updating on its own stays with the system.

| Updated on their own | With the system (only a system update changes them) |
|---|---|
| Editor, Photos, Music, Video, Archiver | Files (`explorer`) and the desktop (`desktop`, wallpaper included) |
| Clock, Calendar, Notes, Sticky Notes, the sample apps, and apps that come later | System Settings, Task Manager, KeyApp, Software, Terminal |
| | permission prompts (`permd`), file chooser, File info |
| | helper programs, shell commands and services (`shtools`, `awk`, `wget`, `ssh`, `archive-tool`, `trash-clean`) |

The login and lock screens are part of the display server in the kernel.

System Settings stays with the system: its pages follow features of the kernel (network, users, updates, time) and
it has to work after a bad app update. Files and the desktop are two programs that share code (the grid, file
rules, the trash, the clipboard of files), and the desktop opens folders in Files, so they change together.

There are no shared libraries: each program carries its own copy of `meokit` and of the modules of
`rust/c3apps`. Programs still meet in files and arguments (the trash, settings, the file chooser, archives), so
those formats must stay compatible between versions.

## 5. One file per app, or one for all

| | One file per app (**recommended**) | One file with all apps |
|---|---|---|
| Updating one app | only that app | all of them are sent |
| A bad update | that app goes back to the factory copy | all apps go back together |
| Builds | an app is built and released by itself | the whole set is built |
| Reuses | the package format, installer and repositories ([packages.md](../packages/packages.md)) | the slot machinery: state record, trial, confirmation |
| Apps fit together | each states its interface; formats between apps stay compatible | tested as one set |

Today packages cannot update a system app: their ids are refused on purpose, they install into `/data/apps`, run
sandboxed, and their signature is checked at installation only. The missing parts are a package kind for system
apps (vendor key only, ids of the image only), the interface version, and the check at every start above.

## 6. Work

| Step | Touches | Size |
|---|---|---|
| 1 | `tools/appreuse.py`, `user/user.mk`, docs (written) | small |
| 2 | one header with the number, the check in the tests, rules in the docs | small |
| 3 | `make sysapp APP=<name>`, `sdk/tools/c3pkg.py`, `proc/` (the source, the choice of copy, identity), `kernel/sandbox.c` | large |
| 4 | `kernel/pkg*.c`, the `pkg` command, Software and Software Update, the repository tools | medium |

Demand loading has to be merged before step 3.

## 7. Open

- **The vendor release key does not exist yet**; only test keys do. Who holds it and how has to be decided before
  the first release of an app update.
- How many crashes in what time send an app back.
- Whether repositories deliver these packages as they deliver others.
