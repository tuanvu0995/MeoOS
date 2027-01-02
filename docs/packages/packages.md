# App packages (`.c3pkg`) and the `pkg` command

Third-party apps are installed from signed package files. The system image is never touched: an installed
app lives entirely on the data partition and can be removed without a trace.

    pkg install /data/inbox/hello-pkg.c3pkg     # verify, unpack, make it visible
    pkg verify  /data/inbox/hello-pkg.c3pkg     # every check of install, nothing written
    pkg list                                    # id, version, size, name
    pkg info hello-pkg
    pkg remove hello-pkg                        # keeps the app's own data
    pkg remove hello-pkg --purge                # also deletes the app's data in every user's home
    pkg install --force older.c3pkg             # allow going back to an older version
    pkg keys                                    # the keys this system image trusts

From the repositories that were added ([repositories.md](repositories.md)):

    pkg refresh                                 # fetch their lists again
    pkg search [<text>]                         # id, version, size, repository, title
    pkg install <id> [<repository>]             # download, then install as above
    pkg repo [add <address> | remove <name>]    # the repositories
    pkg driver [install <name> | remove <name>] # drivers for devices ([missing-drivers.md](../drivers/missing-drivers.md))
    pkg firmware [install <file> [<name>] | remove <name>]  # files drivers need ([firmware.md](../drivers/firmware.md))

Everyone may use `list`, `info`, `verify`, `keys`, `search` and `repo`. Root installs and removes; on a terminal
somebody else may too, after typing an administrator's name and password, which approve exactly that file or that
app as Software's dialog does (`pkg-install`, `pkg-remove`; on the console only root). The repository subcommands
need the network: the kernel's `pkg` hands them to the Software app (`rust/software/src/cli.rs`), which asks in the
system's dialog. `install` with a word that has no `/`, is no file and does not end in `.c3pkg` is an app id of a
repository. A download and an installation from a file of a megabyte or more show how far they are, in percent on one
line. Status 0 on success, 1 on a failure. An installed app
appears in "All apps" of the Start menu, after the system apps, and in the menu's search as soon as the install
finishes, and disappears as soon as it is removed. No reboot is involved. An installed app is started by its id,
from the Start menu or the shell (`hello-pkg`), and runs as a process of its own. A command-line program
(`command-line = yes`) and a shared library have nothing to open: they are in no view of the Start menu, and are
listed by `pkg list` and Software like every package.

The same can be done with the mouse in the **Software** app (see "The Software window" below).

A second kind of package holds data and no program: the languages of the text editor (see "Data packages:
languages"). The rest of this page is about apps where it does not say otherwise; signature, publisher, version,
power cuts and space work the same for both.

**State:** the installer, the host tool, the Software window and the tests are built and run on ARM64 QEMU. What is
planned is marked **Planned**.

## Where things live

| Path | What | Lifetime |
|---|---|---|
| `/data/apps/<id>/app.elf` | the program (ELF64, `ET_EXEC`) | replaced as a whole by an update |
| `/data/apps/<id>/...` | the package's other files (read-only resources) | same |
| `/data/apps/<id>/app.tasks` | the background tasks, if the package declares any (see "Background tasks") | same |
| `/data/apps/<id>/app.cli` | there if the package is a command-line program (`command-line = yes`); the installer notes it as `cli=1` in `pkg.info` | same |
| `/data/apps/<id>/app.jit` | the programs that may run generated code, if the package declares any (see "Running generated code") | same |
| `/data/apps/<id>/pkg.info` | written by the installer: id, name, version, size, key fingerprint and class of signer, tile, whether there is an icon | same |
| `/data/languages/<id>/` | a language package: `language.conf` and the installer's `pkg.info` | replaced as a whole by an update |
| `/system/packages/<id>.c3pkg` | packages that come with the system image and are not installed (read only) | part of the image |
| `<user home>/.appdata/<id>/` | the app's own files, separate for every user; created by the loader at first launch and given to the app as `C3_APPDATA`, never by the installer | kept across updates; deleted only by `--purge` |

The directory name **is** the app id. An id is 1 to 31 characters of `a-z`, `0-9` and `-` (not starting
with `-`), and may not be the name of any program in the system image (apps, services such as `permd`, test programs), of
a shell command, or of a word the shell handles itself (`exit`, `read`, `while` and the like): those are found first, so
starting the app would run something else, and an app named like a service could pass for it. This holds for packages
of the OS vendor too. The installer asks the table of the system image and the shell of the running system
(`name_taken` in `kernel/pkg.c`); there is no list of names. The host tool cannot know them and does not check this.

A system update can bring a program or command with the name of a package that is already installed. The system's own
always wins. At boot such a package gets one line in the log (`[pkg] <id> is not used: ...`) and is out of use: it is
not listed, not in the Start menu, has no icon and never counts as signed by the vendor. Its files stay. `pkg remove <id>`
deletes them and does not touch the program of the system; `--purge` is refused when it is a program of the image,
because the data folder of that name now belongs to that program.
Ids that start with `dev-` or `file-` are reserved and never accepted from a package, by the host tool or by
the installer: the SDK runs development builds as `dev-<name>` and the loader names a loose program
`file-<hash>`, and a package with such an id would inherit the permission grants made to those
(`pkg_id_reserved` in `sdk/kernel/pkg_format.c`). Ids that start with `meo-` belong to the OS vendor: only a package
signed with a vendor key may have one (see "Two classes of signer"). Ids that start with `lang-` belong to
language packages (see "Data packages: languages"), and no app may have one. At most 24 apps can be installed, and an app is refused ("no room in
the permission table") if the sandbox has no slot for it ([sandbox-design.md](../security/sandbox-design.md#identity-and-folders)).

`pkg.info` is `key=value` lines. Readers take the keys they know and must ignore the rest, so keys can be
added without a format change.

## The package file

One file, little endian, read front to back (the installer never needs to seek):

    header      128 bytes
    files       for every file (1 to 4096): an entry of 112 bytes, then its contents
    signature   64 bytes

Header (`struct pkg_header` in `sdk/include/pkg.h`):

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic `C3PG` (0x47503343) |
| 4 | 2 | format version, 2 |
| 6 | 2 | architecture: 1 = aarch64, 2 = x86_64 |
| 8 | 4 | size of the whole file, signature included (at most 1 GiB) |
| 12 | 2 | number of files |
| 14 | 2 | flags: 0, or bit 0 = the first entry is `app.deps` (see "Dependencies"), or bit 1 = a [system app update](#system-app-updates), or bit 2 = a [data package](#data-packages-languages); never more than one |
| 16 | 4 | version as a number: `major << 20 \| minor << 10 \| patch` (each part 0-1023) |
| 20 | 4 | tile color in the Start menu, `0xRRGGBB` |
| 24 | 32 | app id |
| 56 | 32 | display name (UTF-8) |
| 88 | 16 | version text, `1.2.3` |
| 104 | 16 | name of a built-in Start menu glyph, or empty |
| 120 | 8 | reserved, 0 |

File entry (`struct pkg_file`): the size of the contents (4), then the path (108, NUL terminated and padded). The
contents follow at once, and after them the next entry; there is no table that would have to be held in memory.

**Paths** are relative, `/` separated, at most 8 directories deep, each name at most 63 bytes, characters
`A-Z a-z 0-9 . _ - +`, no name may start with a dot. **The longest path depends on the app id:** a file is unpacked to
`/data/apps/.staging-<id>/<path>`, and that must fit in 127 bytes (`PKG_FULL_PATH_MAX`, a limit of the package format), so a path may have
106 - (length of the id) bytes: 105 for an id of one character, 98 for `ladybird`, 75 for an id of 31. The other
places the files are ever in (`<id>`, `.old-<id>`, `.trash-<id>`) are shorter. The host tool says the limit when it
refuses a path, the installer says `a file path is too long for this app`. The entries are **sorted by path**, comparing bytes
with `/` before every other character, so that everything below a folder follows its name at once: comparing each
path with the one before finds duplicates and a file that another entry needs as a folder. `app.elf` is required, except in a shared library, which has none (see "Dependencies").
`pkg.info` is not allowed.

**Helpers.** `libexec/` holds the app's helper programs ([helpers.md](helpers.md)):
only files directly in it, named with letters, digits and `-` (1 to 31 bytes), each an ELF64 program (`ET_EXEC` or
`ET_DYN`) for this processor, at most 32.

The signature is Ed25519 over the bytes `c3os-package`, one zero byte, and the SHA-256 of everything before
the signature. It is the scheme `sdk/tools/c3sign.py` uses for other system files, with its own purpose text, so
a signature made for one purpose is never valid for another. There is no compression in format 2. Format 1 (a file table, 32 files, 32 MB) is not read any more.

The package does not repeat what the program says about itself: the permissions an app may ask for are in
the manifest inside `app.elf`, an ELF note. The installer does not parse it; it asks the sandbox
(`pkg_install_check`, [sandbox-design.md](../security/sandbox-design.md)).

### Icons

A package may carry one app icon, the file `icon.c3icon` (`sdk/include/appicon.h` has both layouts):

* **Format 3**, 14408 bytes: a full-color picture at 16, 24, 32, 48 and 96 px with its own palette of 256 colors.
  The packaging tool writes only this format.
* **Format 2**, 2696 bytes, from packages made before: two-tone masks of 16, 32 and 64 px and one of six accents.
  Still installed and drawn.

The installer refuses anything else: a wrong length, a wrong header, a color 0 that is not transparent, or a
picture that reaches outside the tile. It notes `icon=1` in `pkg.info`. `sdk/lib/appicon.c` is the one drawing routine;
an app without an icon gets a tile with its first letter.

**Making an icon.** Draw a PNG, 8 bits a channel, not interlaced: a strip of 216 x 96 px with one drawing for each
size, side by side from the left and top aligned (16, 24, 32, 48, 96), or a square of at least 96 x 96 px, which is
scaled down. The tool cuts it to the tile. Name the PNG in `package.conf`, or convert it yourself:

    c3pkg.py icon picture.png -o app.c3icon
    c3pkg.py icon --glyph glyph.png --colours '#5FB4F7' '#2C6BE0' -o app.c3icon

The second form puts a white glyph on a tile with a gradient between the two colors. An `icon.txt` source of
format 2 (`accent = ...` and the masks `[16]`, `[32]`, `[64]`) is still accepted and converted to format 3.

**Drawing.** The size asked for, times the interface size ([ui-scale.md](../graphics/ui-scale.md)), gives the real size. The
smallest stored size that is at least as large is used: copied one for one if it matches, else averaged down over
the area, weighted by alpha; above 96 px the 96 px picture is enlarged. Averaged pictures are kept, at most 32 of
them and 256 KB in each process and in the display server.

The Software window and the "All apps" view of the Start menu show icons. `glyph` and `color` of `package.conf` are
from the earlier menu and are not shown any more.

## Data packages: languages

A data package holds a file that is read and never run. The one kind so far is a language of TextEdit:

| | |
|---|---|
| id | `lang-<name>` (`pkg_id_language`); the header flag `PKG_HF_DATA` and this id go together |
| content | exactly one file, `language.conf`, at most 32 KB; no icon, glyph or color; not an ELF file |
| signer | a vendor key only (third parties are refused: **Planned**, if ever) |
| installed at | `/data/languages/lang-<name>/`: `language.conf` and `pkg.info`, both mode 0644 |
| display name, size | `name` and `size` of `pkg.info`, from the package header |

The installer checks the name, the number and the size of the file and nothing about its content; TextEdit reads
`/data/languages` and validates what it finds there (**Planned** until the editor's side is built). A package that
holds anything else is refused (`not a valid language package`).

Nothing can run it: the folder is not where programs are looked for, and the loader refuses every path below
`/data/languages`, whatever the file holds (`load_allowed` in `proc/exec.c`). The sandbox, the service manager and
the Start menu never hear of a data package, it has no background tasks, no helpers and no app data, and
`pkg_list` (and so the list of apps) does not include it; `pkg list` prints the languages after the apps, and
`pkg info` and `pkg remove` take their ids. As with apps, only root installs and removes, a sandboxed app can read
`/data/languages` only with the grant for all files and can never write it. At most 32 can be installed
(`PKG_MAX_LANGS`).

### Languages that come with the system

The image carries packages that are not installed, in the read-only folder `/system/packages` (served by the VFS
from the kernel image, table `pkg_shipped`; a library an app needs is looked for there too, see
"Dependencies"). Installing one is an ordinary install of that file, with every check;
removing it deletes the installed copy, and it can be installed again. Today: Rust and C.

**Adding one** is adding a folder: `languages/lang-<name>/` with `package.conf` (`id`, `name`, `version`) and
`language.conf`. The build makes `<build>/pkgs/system/lang-<name>.c3pkg` and links it into the image. They are signed
with the vendor TEST key of the build. A release build (`PKG_PUBKEY=...`) has no private key, so it ships no language
unless the key file is given as `LANG_PKG_KEY=<file>`.

A system update can bring a newer version of a language that is installed; the installed one stays, and Software
offers no update (**Planned**). `pkg install /system/packages/lang-<name>.c3pkg` updates it.

## What install checks, and in which order

The package is read **once**, front to back.

1. **Header, nothing written.** Magic, format, architecture, sizes, id, text fields.
2. **Policy, nothing written.** The id is not reserved and not the name of a program of the system, a command or a shell word; the package is not older
   than the installed version (unless `--force`); there is room in the app table and on the disk (the size of the package, plus 3 blocks per file, 1/64 for
   checksums and tree nodes and 64 blocks of reserve, after a commit so that freed blocks count; the log says how
   much was needed and how much was free). These rules use
   header fields that are not authenticated yet; they can only refuse, so a forged header gains nothing.
3. **Files.** Each entry is checked (path, order, size against what is left of the package, the rules for
   `app.elf`, the icon and `libexec/`) **before** anything of its file is written. The files are unpacked into
   `/data/apps/.staging-<id>/` while the same bytes are hashed, so the
   bytes that are verified are exactly the bytes that are written. `app.elf` must be an ELF64 executable for
   this processor. At the end the SHA-256 of the whole file is checked against the signature and the trusted
   keys, and the signing key against the id and the installed version (see "Signing keys").
   If anything fails, the staging directory is deleted, the deletion is committed (its space is free again) and the
   install is refused. Until then the files
   sit in a hidden directory that only root can enter; the loader never looks at names that start with a dot,
   and a program is only "the app `<id>`" when it is loaded from below `/data/apps/<id>/`, so unverified bytes
   are never visible in the Start menu and never run with an app's identity or grants.
   `pkg verify`, and an install attempted by a user who is not root, do the same pass without writing anything.
   Before the app gets its name, `pkg_install_check()` of the sandbox reads the manifest of the unpacked program: a
   third-party app that declares a permission reserved for the vendor's apps is refused, and so is a damaged manifest or a
   program that cannot be read to its end. Any answer but "yes" is a refusal and removes the staging directory.
   (`pkg verify` unpacks nothing, so it does not report these two.)
   A package with background tasks is refused if `app.tasks` is damaged or names a file that is no program for
   this processor, if `app.elf` does not declare the `background` permission, or if the service table has no room
   for the tasks (`svc_pkg_room`).
4. **Swap.** The service manager ends the app's tasks (`svc_pkg_stopping`, before anything changes) and reads the
   tasks of the new version afterwards (`svc_pkg_installed`). Running instances are stopped (`proc_find_app`, `task_kill`). The old version is renamed to `.old-<id>`, the staging
   directory to `<id>`, then `.old-<id>` is deleted. Each rename is one atomic step of the filesystem. The sandbox is
   told (`pkg_installed`), and only then `pkg_generation()` changes, so whoever
   reloads the list finds the app in the sandbox as well.

A power cut at any point leaves either the old state or the new one. What is left behind is finished at boot
(`pkg_boot()`, which runs before any program is started) and, without a boot, before the same id is installed or
removed again: an `.old-<id>` is renamed back if `<id>` is missing, `.staging-<id>` is deleted, and a removal is
completed. The loader ignores names that start with a dot.

**Removal.** A running instance is stopped. With `--purge` the sandbox first deletes `<home>/.appdata/<id>` of every user
(`sbx_appdata_purge`; the sandbox owns that layout); if that is interrupted, the app is still installed and the removal
can be repeated. Then the app is renamed to `.trash-<id>`, so a half-deleted app is never visible; the sandbox drops its
permission grants (`pkg_removed`); its files are deleted. If the sandbox cannot save its store, the files stay, the
removal reports an I/O error, and the save is tried again at the next boot or before the id is installed again.
As long as `.trash-<id>` exists the last two steps are repeated,
so a new app of that name can never inherit the grants of the old one. Whoever else keeps something under an app's id
is told in the same place, `finish_removal()` in `kernel/pkg.c`, and must accept being told twice: the service manager
forgets the background tasks and their switches (`svc_pkg_removed`), and the app's alarms are deleted for every user
(`alarm_app_removed`, [alarms.md](../system/alarms.md)). An update calls none of these. A removal without `--purge` still keeps
the app's data, and the app's notification switch (`notify.mute:<id>`, [notifications.md](../ui/notifications.md)) stays in
the settings.

Refused, with a clear message: a bad or missing signature, a changed byte anywhere, an unknown key, a path
with `..`, an absolute path, a hidden name, an id with other characters, an id equal to a system app,
another architecture (in the header or in `app.elf`), a missing `app.elf`, a truncated file, a downgrade, a signer that
may not publish the app, a permission reserved for the vendor's apps.

A task that is killed during an install or a removal finishes it first: a half-done swap is never left behind, and the
installer never stays locked.

Memory while installing: two buffers of 128 KB, one file entry and about 2 KB of stack, whatever the size of the
package. The package is streamed, never held in memory.

**Durability.** On SenFS a change is durable after the next commit, and commits keep the order of the changes: a
later one never survives without the earlier ones. So the renames of step 4 can never reach the disk before the
files they rename. The installer commits (`vfs_sync`) once, at the end of an install, an update and a removal,
before it reports success.

### In the background

`PKG_F_BACKGROUND` (`pkg_start`, `kernel/pkg_job.c`) runs the same check or install in a kernel task with the
caller's user and returns at once; `pkg_progress` reports the bytes read, the total and at the end the result.
There is one job at a time (`another installation is running`), the task cannot be killed, and only the user who
started it and root see it. The Software window uses it; the `pkg` command does not.

### Where the time goes

Measured on QEMU (virt, TCG, 2 cores, 128 MB of RAM, SenFS), counting the requests the block driver served:

A package of 238 MiB (250 MB) with 2000 files (`tools/c3pkg/qemu_big_test.py`), on a development computer that
was busy with other work (load about 90 on 10 cores), so read the times as upper bounds:

| Step | Time | Disk requests (reads, writes) |
|---|---|---|
| install | 76 to 111 s | about 2,000, 6,600 |
| update (install, then delete the old version) | 100 to 134 s | about 2,300, 6,700 |
| `pkg verify` (read, hash, signature; nothing written) | 57 s | 1,900, 0 |
| `cat` of the package file, for comparison | 12 s | 7,700, 0 |
| remove | 10 to 14 s | about 200, 130 |

With 4 KB pieces a 30 MB package needed about 23,000 requests; now 250 MB needs about 8,600, and most of the time
is computing (SHA-256 and the file system's checksums on an emulated processor), not the disk. The Software window
reads a package twice, to check it before it asks and to install it.

The disk costs time per request, so the installer reads and writes 128 KB at a time. Small files cost more per byte:
each has its own entry in the file system.

## System app updates

A newer copy of **one program of the system image** comes as a package of its own kind: header flag 2
(`PKG_HF_SYSAPP`) and exactly two entries, `app.elf` (at most 32 MB) and `app.sys` (the program's signed record,
[app-kernel-split.md](../system/app-kernel-split.md)). The package system checks and unpacks it; which copy of a program runs
is the loader's business (`sysapp_install`, `sysapp_revert`).

Only a build with a release key, or with `SYSAPP_TEST=1`, runs updates
([app-kernel-split.md](../system/app-kernel-split.md)): any other build has no app that is updated on its own, and refuses
every such package. `make sysapp APP=<name>` writes the two files. **Not built or run yet.**

What is checked before the loader is asked (`install_system` in `kernel/pkg.c`):

* the whole package is signed by a key of the **OS vendor**; it never comes from an added repository, and
  `c3repo.py` does not list it;
* the id is that of an app the loader updates on its own (`sysapp_query`): refused already when the package is
  checked, before anybody is asked for a password. Whether the version is high enough, the loader decides;
* there is room on the disk;
* a **program** that asks, root or not, has an administrator's approval for exactly this record: action
  `update-install`, target `sha256:`, the SHA-256 of the whole `app.sys`, the version code and the app's name; the
  window says "Update `<name>`?" and the version. The version is the one in `app.sys`, which has to be the package's, and
  the name is the system's own for the id, never the package's. What is unpacked has to have all three. Software asks just before it installs. The `pkg` command asks on the terminal when it runs on a
  program's terminal (also a person's Terminal window: the system cannot tell the two apart); on the console and
  from a service it needs root alone.

The two files are unpacked into `/data/system/.sysapp-<id>/` (root's), never below `/data/apps`, and handed to
`sysapp_install(id, folder, approved)`, which moves the folder away. `approved` is the SHA-256 of the `app.sys` an
administrator approved (nothing where none is needed): the loader checks it again on the file it takes over, so a file
changed in the folder in between is refused. What it refuses is deleted, and so is what a power cut
left behind, at the next boot. `--force` has no effect.

An update replaces the updated copy before it: none is kept. `pkg revert <id>` goes back to the program of the system
image. A program needs the same kind of approval as for an installation (target: the SHA-256 of `revert <id>`, then
`0` and the name), the console needs root. It fails when there is no updated copy, and when the image's program is
below the lowest version an update has called safe. Going back is not a removal: no removal hook runs, the app's data and
permissions stay.

A program that is running keeps the copy it was started from. `pkg info`, `pkg list` and Software show the version a
start takes now.

    python3 sdk/tools/c3pkg.py build --key <vendor key> --conf package.conf --elf app.elf --record app.sys -o editor.c3pkg

`package.conf` gives `id`, `name` and `version` only; the tool refuses a record that says another id, version,
processor or size.

## Signing keys

The trusted public keys are compiled into the system image (`kernel/pkg_keys.c`), which is read-only at run
time; nothing on the data partition can add a key.

* **Development (default).** The build creates three TEST key pairs on the build machine: the private halves in
  `<build dir>/keys/` (`pkg-test.key`, `pkg-test2.key`, `pkg-test-vendor.key`), which are outside version control,
  the public halves in the image, labelled `TEST key - not for release` (`pkg keys` shows them). Packages are signed
  with the first; the second stands for another publisher in the tests, the third for the OS vendor. Every build directory has its own test keys, so a
  package built elsewhere is refused. Never ship an image with a test key.
* **Release.** Create the key once, away from the source tree and the build machines, and keep it secret
  and backed up:

      python3 sdk/tools/c3pkg.py keygen /secure/place/c3os-packages.key     # prints the public key

  Build the image with only the public key, and sign packages where the private key lives:

      make PKG_PUBKEY=<64 hex digits>
      make pkg APP=<name> PKG_KEY=/secure/place/c3os-packages.key

### Two classes of signer

Every trusted key is either the **OS vendor's** or a **third party's** (`struct pkg_key`; in the build,
`c3pkg.py keyinc` takes `vendor:<public key>` for a vendor key and a bare public key for a third party's). The
release key given as `PKG_PUBKEY` is a vendor key. Three rules follow, checked after the signature
(the first two in `accept_signer` in `kernel/pkg.c`); `--force` does not lift them, and `pkg verify` reports the first two:

* an id that starts with `meo-` is accepted only from a vendor key;
* a third party's app may not look like part of the system: its display name may not be that of a system app (upper or
  lower case and spaces around it do not count), and neither its id nor its name may be `system`, `meoos`, `files`,
  `updates`, `settings` or `textedit` (the old name of the Editor, which stored shortcuts and settings may
  still say). Both short tables are in `sdk/kernel/pkg_format.c`. Look-alike letters (a Cyrillic letter in
  "Terminal") are **not** detected;
* only a vendor's app may declare a restricted permission (the sandbox checks this, see above).

The refusals say `not signed by the app's publisher`, `it uses a name of the system` and `it asks for a system-only
permission`. `pkg.info` keeps the class as `vendor=1` or
`vendor=0`. The sandbox asks `pkg_signer_is_vendor(id)`, which compares the recorded fingerprint with the vendor keys
of the running system, so an app signed with a vendor key that is no longer trusted loses the rights of its class.

### An app keeps its publisher

`pkg.info` records the fingerprint of the key that signed the installed version. An update must be signed by the same
key, whatever its class; any other key is refused, also with `--force`. So the permission grants and the data of an app
never pass to another publisher by an update. To install an app of the same name from somebody else, remove the
installed one first. If `pkg.info` cannot be read, nobody knows whose app it is, and it has to be removed as well.

Keys are compared whole (`signer=` in `pkg.info`, 32 bytes); `key=` is the short form that is shown.

**Data stays with its publisher.** A removal notes who signed the app (`/data/apps/.signers/<id>`). Before the id is
installed again, unless that very key signs the new package, the data left in the users' homes is set aside
(`sbx_appdata_retire`: `.appdata/.retired-<id>-<n>`), the grants are dropped and the app's notification switch is
cleared. An app removed before this was noted counts as somebody else's.

**Known limits.** A publisher who loses or changes the signing key cannot update installed apps: they have to be removed
and installed again. This holds for the OS vendor's release key too.

**Planned: changing a key.** The smallest design that fits: the old key signs a short statement that names the new key,
under a purpose text of its own, so that it can never be taken for a package signature. A package signed with the new
key carries the statement, and the installer accepts the update if the installed version was signed with the old key and
the statement is valid. It helps when a key is replaced in time, not when it is already lost.

Not covered either: key revocation (it needs a new system image), and protection against replaying an old package of an
app that is not installed any more. Any trusted key may sign any id that is not installed.

## Packaging an app

An app is a Rust `no_std` program in its own directory (its own crate, depending on `sdk/rust/meokit` for the
system bindings and the c3ui toolkit, see `rust/pkg-samples/hello-pkg`), with a `package.conf` next to
`Cargo.toml`. It is linked like the system's own apps (`sdk/user/app.ld`, the C library for apps):

    id = hello-pkg
    name = Hello Package
    version = 1.0.0
    glyph = counter
    color = 2e9e6b
    icon = icon.png

### `package.conf` keys

`key = value` lines; `#` starts a comment line. The list is closed: an unknown key is an error, so a typing
mistake is not silently ignored.

| Key | Required | Meaning |
|---|---|---|
| `id` | yes | app id, see "Where things live"; not `dev-...` or `file-...`; `meo-...` only with a vendor key |
| `name` | yes | display name, at most 31 bytes of UTF-8, no `=` |
| `version` | yes | `1`, `1.2` or `1.2.3`, each part 0-1023, not all zero |
| `glyph` | no | name of a built-in Start menu glyph, up to 15 lower-case letters |
| `color` | no | tile color, `RRGGBB` |
| `icon` | no | the app icon, a path relative to `package.conf`: a PNG picture (or a binary `.c3icon` file, or an old text source); see "Icons" |
| `permissions` | no | **consumed by the SDK build**, which writes it into the program's ELF note for the sandbox. The package tool accepts the key and ignores its value; nothing of it is copied into the package header or `pkg.info`. The signed `app.elf` stays the only source of what an app may ask for, except running generated code (the `jit` key). |
| `accepts` | no | what other apps may hand to this one, `<open\|add> <MIME type>` entries separated by `,`, the type may end in `/*` ([handoff.md](../apps/handoff.md)). The package holds them as the file `app.handoff` (`--files` cannot supply it), inside the signature. |
| `jit` | no | the programs that may run code they create while running (see "Running generated code") |
| `command-line` | no | `yes` for a program that is used in a terminal and shows nothing when opened: no Start menu entry. The package then holds the file `app.cli` (`--files` cannot supply it), inside the signature. A system from before this key installs the package and shows the entry. |
| `shared-library`, `abi` | no | makes the package a library (see "Dependencies") |
| `depends` | no | the libraries an app needs: `<id>:<abi>` or `<id>:<abi> >= <version>`, separated by `,` |
| `task.<name>.exec`, `task.<name>.start` | no | a background task, at most 4 (see "Background tasks") |

Files below `files/` are added to the package under the same relative paths.

    make BUILD=build-arm64 pkg APP=hello-pkg            # rust/pkg-samples/hello-pkg -> build-arm64/pkgs/hello-pkg.c3pkg
    make BUILD=build-arm64 pkg APP=myapp APP_DIR=path/to/myapp
    make BUILD=build-arm64 pkg-test-samples             # meo-hello.c3pkg and hello-restricted.c3pkg, for tests
    python3 sdk/tools/c3pkg.py info build-arm64/pkgs/hello-pkg.c3pkg

To try it in QEMU, copy the package onto the data disk image while the virtual machine is off:

    make BUILD=build-arm64 pkg-disk APP=hello-pkg       # -> /data/inbox/hello-pkg.c3pkg on build-arm64/disk.img
    make BUILD=build-arm64 qemu
    root@meoos:~# pkg install /data/inbox/hello-pkg.c3pkg

`senfs/build/senfs put --parents <disk.img> <file> </path>` copies any file into a disk image the same way
(`<build dir>/host/lfsput` for a build with `FS=littlefs`).

## Stable CLI

Other tools (the SDK's `meoapp package`) build and sign a package with this command line. It will not change
incompatibly; new options may be added.

    python3 sdk/tools/c3pkg.py build --key <key file> --conf <package.conf> --elf <app.elf>
                                 [--files <dir>] [--arch aarch64|x86_64] -o <out.c3pkg>

With `--record <app.sys>` in place of `--files` it builds a [system app update](#system-app-updates).

| Option | |
|---|---|
| `--key` | signing key: a file with 32 random bytes as 64 hex digits (`c3pkg.py keygen <file>` makes one and prints the public key; it never overwrites a file) |
| `--conf` | the `package.conf` above |
| `--elf` | the program; stored as `app.elf`. Must be an ELF64 little-endian `ET_EXEC` for `--arch` |
| `--files` | optional directory of resources; every file below it is added under its relative path, names starting with a dot are skipped |
| `--arch` | `aarch64` (default) or `x86_64`. It is not taken from the program: a package for the PC (amd64) needs `--arch x86_64`, and a system refuses a package of another processor. `make pkg` sets it from the build |
| `-o` | the package to write; missing directories are created |

A language package is built from its one file instead of a program; `--elf` and `--files` are not used:

    python3 sdk/tools/c3pkg.py build --key <key file> --conf <package.conf> --data <language.conf> -o <out.c3pkg>

Success: exit status 0 and one line on standard output,
`<out>: <id> <version>, <n> file(s), <bytes> bytes, signed by <key fingerprint>`.
Failure: a non-zero exit status, exactly one line `c3pkg: <reason>` on standard error, and no output file.

    python3 sdk/tools/c3pkg.py keygen build-arm64/keys/my-test.key
    python3 sdk/tools/c3pkg.py build --key build-arm64/keys/my-test.key --conf myapp/package.conf \
        --elf target/aarch64-unknown-none-softfloat/release/myapp --files myapp/files --arch aarch64 \
        -o build-arm64/pkgs/myapp.c3pkg

Also stable: `c3pkg.py pubkey <key file>` (prints the 64 hex digits of the public key), `c3pkg.py info <package>`,
and `<build dir>/host/lfsput <disk.img> <host file> </path/on/the/disk>` (source: `tools/c3pkg/lfsput.c`).
`tools/c3pkg/cli_test.py` (part of `make pkg-test`) holds this interface in place. `c3pkg.py icon <picture> -o <out.c3icon>` turns a picture into the
icon file. `keyinc` belongs to the build of the system image and is not stable.

## The Software window

The window has four tabs: **Installed**, described here, **Available** and **Repositories**
([repositories.md](repositories.md#offering-installing-and-updating)), and **Languages**.

**Software** (`software`, in the Start menu) lists every installed app in one table: App, Source, Version, Size. A
status bar says how many there are. There is no toolbar and no install button.

* First the apps of the system, with no button: they are in the read-only image. Their version is that of the system,
  except for an app that is [updated on its own](#system-app-updates): the version a start takes now. Then the
  packages, each with **Remove**. The programs of the system image that are apps to a user, and their names, are the
  table `system_apps` in `sdk/kernel/pkg_format.c`; services, examples and test programs are not listed.
* **Source** shows `Built-in` for the apps of the system and for packages signed with a vendor key, and nothing for every
  other app. The list takes it from the sandbox's record of the app's origin, the question before an install from the
  signature that was just checked; never from text in the package. The word is one constant in `software.rs`.
* **Size** is shown as `1.4M`, and as `30K` below 1M.
* `software <file.c3pkg>` shows the list, checks the package and asks "Install ...?", or "Update ...?" if an older
  version is installed (the same version again is an installation). There is no other way to install
  with the mouse yet: Files does not open packages (**Planned**).

**Languages** (the fourth tab) is a plain list, one row (28 px) per language, by name: the name, the size of its files (dim) and
**Install** or **Remove**. It shows the languages of `/system/packages` and the installed ones. Neither button asks:
a language has no data and can be installed again. A failure shows the usual window.

**Media codecs** is one more row, though it is no package ([codecs.md](codecs.md)): in **Available** with Install or
Update, and once installed in **Installed** with Source "Debian" and Remove. Its install window is a process of its
own, `software --codecs ["<film name>"]`, which ends with status 0 or 1.

`software --languages` opens that tab. When Software is already running, the same launch switches it to the tab
and raises the window (a command typed in a shell is not such a launch: it starts a Software of its own). This is how the Editor opens it ("Get languages..." in its language list):

    meokit::sys::launch("software --languages");

There is no notification when the languages change: whoever shows them reads `/data/languages` again when its window
gets the focus.

The questions and refusals are windows of their own over the list, which takes no input meanwhile:

| Window | Size | Content | Buttons (focus first on) |
|---|---|---|---|
| Install *name*? | 360x152 | 64 px icon; Source (only for a package of the system's vendor); Version | Cancel, **Install** (Install) |
| Update *name*? | 360x152 | as for an installation, with Version as "1.0.0 to 2.0.0" | Cancel, **Update** (Update) |
| Remove *name*? | 360x152 | 64 px icon; "Also delete its data" (`--purge`), not ticked | Cancel, **Remove** in the danger color (Cancel) |
| Could not install *name* | 360x120 | the reason in one line (`pkg_strerror`, at most 41 characters), or the disk needed and free, or the app that needs the library | OK |

When a library comes with the app, the install question has two more lines, "Also installs" with its name and
"Total size", and is 48 px higher. A library is a row of the list like any package; its Remove button is missing while
an app uses it.

Escape cancels and Enter presses the focused button. A package that was refused is called by its file name, because the
name inside it is not to be trusted. A removal that fails says "Could not remove *name*" in the same way. While the
kernel removes, the question stays open with its buttons disabled; it can be moved and covered, but not
used. Closing it then does not stop the work. A user who is not root sees the list; installing and removing are refused
by the kernel with a message.

The program is `rust/software` (Software, and the `pkg` subcommands that need the network). It contains no package
logic: it calls the crate `rust/pkgcore` (`pkg.rs` binds to the system calls below, `repo.rs`, `drivers.rs` and
`codecs.rs` download), so every check is the installer's; a download runs in a thread of its own (`task.rs`). It draws with the `meokit` toolkit
(`sdk/rust/meokit`): `Ui::run_over` opens a question over the list.

`make DESIGN_SAMPLE=1` builds a Software that shows the apps of the design boards, and `software --sample` shows the
three questions one after the other, to compare screenshots with the design. Never use such an image for anything else.
`tools/c3pkg/design_shots.py <build> <out>` takes those screenshots.

While a package is checked, installed or updated, a meter row above the status bar says which of the three it is
("Checking", "Installing" or "Updating" and the name), with a bar and the bytes read of the total; the list can be
scrolled and Remove is disabled meanwhile. The row is not there while the question waits for its answer. A window
that is opened while such a job runs shows it too.

**Planned:** tabs for available apps and updates, which need a repository.

## System calls

Numbers 0x1060-0x106F and 0x10D0-0x10DF belong to packages (`sdk/include/pkg.h`, handlers in `kernel/pkg_sys.c`, user side in
`sdk/user/lib/pkg.c`, which gives apps `pkg_list`, `pkg_info`, `pkg_generation`, `pkg_install`, `pkg_remove` with
the same signatures as in the kernel, and `pkg_icon`). The numbers 0x1131-0x1133 are those of the three calls
that hand out an icon; 0x1063, 0x1065 and 0x1066 remain for programs built for ABI 10 and older
([app-kernel-split.md](../system/app-kernel-split.md#old-programs-abi-10-and-11)).

| Number | Call | Who may call it |
|---|---|---|
| 0x1060 | `pkg_list(index, struct pkg_info *out)` | system apps: every installed app; others: a list of one, themselves |
| 0x1061 | `pkg_info(const char *id, struct pkg_info *out)` (also for a program of the system image) | system apps: any id; others: their own |
| 0x1062 | `pkg_generation()` | every app (a counter: it says that something changed, not what) |
| 0x1131 | `pkg_install(const char *path, flags, struct pkg_info *out, uint8_t *icon)` | permission class "system", and root |
| 0x1064 | `pkg_remove(const char *id, flags)` | permission class "system", and root |
| 0x1132 | `pkg_icon(const char *id, uint8_t *icon)` | system apps: any id; others: their own |
| 0x1133 | `pkg_progress(struct pkg_progress *out, uint8_t *icon)` | permission class "system"; the job of the caller's user (root: any) |
| 0x1067 | `pkg_plan(const char *path, struct pkg_plan *out)`: what installing a file takes | permission class "system" |
| 0x1068 | `pkg_users(const char *id, char ids[][32], int max)`: who uses a library | permission class "system" |
| 0x1069-0x106F | repositories: add, update, remove, get, list text, install from one, where an app came from ([repositories.md](repositories.md)) | permission class "system"; adding, removing, new signers and, for a user who is not root, installing also need an administrator's approval |
| 0x10D0 | `pkg_needed_by(const char *path, char ids[][32], int max)`: the apps that keep a package file from being installed | permission class "system" |

**Which apps are installed is private.** A process that is not a system app gets for every id but its own the answer
"not installed", the same as for an id that does not exist (`may_see` in `kernel/pkg_sys.c`). Its own id is the one
the loader gave it. The class "system" is checked before an install or remove handler runs and no user can grant it,
so those calls reveal nothing either.

A call returns 0, a negative errno when the call itself failed (bad pointer, permission class refused), or a
positive number `n` for the package error `-n` (`PKG_E_*`). The path goes through `user_path()` (copied in, made
absolute, checked by the sandbox); ids are copied with a length limit and checked with `pkg_id_ok`; unknown flag
bits are refused; all user memory is reached with `copy_from_user`/`copy_to_user`/`strncpy_from_user` only.
The root check is inside `pkg_install`/`pkg_remove`, so the shell command and the system calls cannot differ.

## Dependencies: shared libraries

For a large library that apps use and that is not part of the system image; the first one is the web engine,
`webkit`, needed by the browser. It is kept as small as that case allows. **Built:** the format, the installer,
removal, the kernel call below, `pkg`, Software and the sandbox's rules; tested on ARM64 QEMU. **Not built yet**,
by their owners: what the process layer and the browser have to add (the table below), so no app can start a
library's helper today.

**Scope.** A package may be a *shared library*: signed by the OS vendor, never started by itself. An app package
may depend on at most 4 libraries. A library depends on nothing (no chains), one version of a library is installed
at a time, and there is no repository, no version ranges and no virtual names.

### Format

`package.conf` gets three keys. Everything they say is inside the signature.

    shared-library = yes                  # a library: refused unless a vendor key signed it
    abi = 3                               # a library: 1 to 65535
    depends = webkit:3 >= 2.0.0           # an app: <library id>:<abi>, and optionally a lowest version
    jit = app.elf, webkit:libexec/jsc     # an app: its own programs, and helpers of a library

`sdk/tools/c3pkg.py` writes them as the file `app.deps` (`--files` cannot supply it), one line per fact:

    library 3
    depends webkit 3 2.0.0

and sets **bit 0 of the header's `flags`**: "the first entry is `app.deps`". Two things follow. An installer from
before this design refuses any flag, so it never installs an app without its library. And the installer knows what
is needed after the header and one entry, before it writes or reads anything large. The format number stays 2.

* The **name** of a library is its package id. There is no separate `provides` name.
* The **ABI number** changes whenever an app built against the library before would no longer work with it. An app
  names one number and accepts no other. The optional lowest version is for additions that keep the number: an app
  that uses a new function names the first version that has it.
* A library needs no `app.elf` and has no icon, tile, tasks or permissions of its own. It is not in the Start
  menu, cannot be launched, and gets no grants and no data folder. `pkg list` and Software show it, with its size
  and who uses it. It counts toward the 24 installed packages.
* The ids `webkit`, `lara` and `media-codecs` are reserved for the vendor, like the `meo-` ids. New MeoOS apps
  take a `meo-` id, so this list does not grow.
* A helper's name may have capital letters and `_` (`libexec/WebProcess`); two that differ only in case are
  refused. One rule for the package format, the loader and `app.jit` (`sdk/include/helper_name.h`).
* A library's `jit = libexec/<name>` lists which of its helpers may have `jit`. A consumer's
  `jit = <library>:libexec/<name>` asks for it for one of them. The permission needs both lines **and** the user's
  grant to the consumer ([sandbox-design.md](../security/sandbox-design.md#running-generated-code-jit)).

### Where the files go, and what runs as whom

A library is installed as `/data/apps/<id>/` like any package (`lib/`, `libexec/`, resources), owned by root and
readable by all. Nothing is copied into the consumer's folder. An app that depends on a library reads its files
there (code, fonts, certificates, data) and **starts its helpers under its own identity and rights**: the same app
id, uid, grants and data folder as the app. The library has no identity at run time. A dependency is recorded
only by the installer, as `dep=webkit:3` lines in the consumer's `pkg.info`; a library records `library=3`.
Nothing is written from an app's runtime.

### What the sandbox, the loader and others ask the package layer

One call, in `sdk/include/pkg.h`:

```c
/* The libraries installed app `app_id` may use: how many ids were written to ids (at most max), 0 for an app
 * without any, negative on error. Only verified ones: installed, a library, signed with a key that the running
 * system trusts as the vendor's, with the ABI (and lowest version) the app names. May sleep; the caller holds
 * no lock. The sandbox has a weak default that returns 0. */
int pkg_dependencies(const char *app_id, char ids[][32], int max);
```

The folder of a library is `/data/apps/<id>/`. The answer is worked out from root-owned files and the keys of the
running system each time, so a library whose signer is no longer trusted, or whose id a system update has taken,
stops being an answer at once. The consumer keeps its grants.

| Owner | Has to add |
|---|---|
| sandbox | **built** ([sandbox-design.md](../security/sandbox-design.md#shared-libraries-of-an-app)): read access to the folders of `pkg_dependencies`, `<library>:libexec/<name>` in `app.jit`, `perm_helper_allowed` for the process layer; every app may [read a library](../security/sandbox-design.md#system-libraries) it does not name |
| processes | a consumer starting a helper of a library ([helpers.md](helpers.md): the rules stay, the folder differs) |
| browser | loading code from `/data/apps/webkit/lib` |
| packages | everything else here, `app.deps` in the tool and the installer, Software and `pkg` |

### The first library: `webkit`

Measured on the engine's build tree; nothing was run. `webkit` is 665 MiB (about 470 MiB without LLVM, an estimate)
in 2865 files, holding the loader, glibc, libraries, helpers, GStreamer plugins, fonts, certificates and data; no
symbolic links, 20 executables, about 3 of them helpers. The app, `lara`, holds only its program and an icon. It
fits the format's limits with two changes to the tree: one path is 102 bytes (the limit for this id is 100) and one
name has a character a package path may not have; both files can be left out. Lara finds the library through
`LD_LIBRARY_PATH` and `WEBKIT_INJECTED_BUNDLE_PATH`.

**Open, for the browser's owner** (not the package layer's work):

* programs name the loader as `/lib/ld-linux-aarch64.so.1` and look for WPE's helpers in a folder under
  `/usr/lib` (release builds have no environment variable for it). That needs a patch, a path alias or a build of
  our own;
* a helper's name is 1 to 31 characters of letters, digits, `-` and `_` directly in `libexec/`; a WPE helper with a
  longer name or another character has to be renamed.

### Installing

`pkg install lara.c3pkg`, when `lara` needs `webkit` and what is installed does not satisfy it, looks for the
library's file as `webkit.c3pkg`, first in the folder of the app's package, then in `/system/packages/`. If
neither has one that fits, nothing is written and the refusal says that a library is not available. Only one
library can be installed along with an app; if two are missing, install one by name first. The file found is
checked like any package, and must be a library, vendor signed, with that id and ABI. `pkg verify` of the app
checks only the headers of that file; its signature is checked when it is installed. Before anything is written,
the question and the output show **the sizes and the total** (`pkg_plan`, from the headers), and the space check covers the sum.

Nothing becomes visible until **both** packages are unpacked and their signatures checked:

```mermaid
flowchart LR
    A[unpack library<br/>verify] --> B[unpack app<br/>verify] --> C[sync] --> D[write .pair<br/>sync] --> E[stop users<br/>rename library, rename app] --> F[delete .pair and .old<br/>sync]
```

`/data/apps/.pair` names the two ids. It is written only when both staging folders are complete and on the disk.
At boot, and before the next install or removal, a `.pair` means "finish": the renames that are missing are done.
Without it, staging folders are deleted, as today. So a power cut leaves both old versions or both new ones. Only
one app is installed with its library in one operation.

### Updating

| Update | Rule |
|---|---|
| library, same ABI, newer | allowed; every running consumer is stopped first, as for an app update |
| library, another ABI | refused while an installed app needs the old one (`needed by lara`), unless that app's new version is installed in the same operation. With two such consumers it is refused: a limit of one app per operation |
| library, older | refused below a consumer's lowest version, also with `--force`; otherwise as today (`--force`) |
| app | its dependencies must be satisfied, or be installable beside it |
| any | the same signing key as installed, as today |

A refusal because apps need the library as it is names them: `pkg` prints `needed by: Lara (lara)` before the
reason, and Software says "needed by Lara" (with more than one, the first and how many more). Both ask
`pkg_needed_by(path)`, which judges by the headers as `pkg_plan` does.

So to change a library's ABI, `pkg install lara.c3pkg` with the new `webkit.c3pkg` beside it.

### Removing

* `pkg remove webkit` is refused while an installed app lists it, and names the apps. `--force` does not lift it.
* A library that was installed because an app needed it (`auto=1` in its `pkg.info`) is removed with the last
  app that lists it, in the same operation and, after a power cut, at boot. One installed by name stays until
  `pkg remove` names it.
* A library has no alarms, grants or data, so removing it deletes only its folder.

#### Optional dependencies (Planned)

Not built and not needed yet. A part of a library could ship on its own: a shared library signed by the vendor that
names the library and ABI it was built against; an app names it with `optional-depends = <id>:N`; it is never
required, and `pkg_dependencies()` returns it while it is installed and fits. It needs one more line in `app.deps`
for each side (an installer that does not know the line refuses the package). Codecs do **not** use it: they are
not a MeoOS package ([codecs.md](codecs.md)).

### Disk space

A package file is at most 1 GiB, with at most 4096 files and 32 helpers. A path below `/data/apps/webkit/` may be
100 bytes.

The installer keeps **no copy** of the package: it reads the file once, from any path, and writes only the unpacked
files. What doubles the need is that the package file itself is on the data disk. Before the first write it asks
for, per package, `size / 4096 + 3 * files + size / 4096 / 64 + 64` blocks of 4 KiB, for both packages of a pair
together, and says how much is needed and free (`pkg`, Software, the log). For a 900 MiB library with 300 files
that is 918 MiB; for `webkit` as measured (665 MiB, 2865 files) 709 MiB.

| Free space needed for the 900 MiB library, MiB | package file on the data disk | read from another volume |
|---|---|---|
| first install | 900 (file) + 918 = **1818** | **918** |
| update, beside the installed 900 | 900 (file) + 918 = **1818** | **918** |

**Today** a developer copies the package files onto the data disk while the machine is off
(`senfs put`, or `make put` where that target exists) and installs from there. The app's file and the library's
file must be in one folder and be named `<id>.c3pkg`.

**Not built:**

* **A second volume.** `pkg install` takes any path, so a mounted medium works as it is. The system cannot mount
  one yet (the external disk work); `/system/packages` needs such a volume too, since the system image is linked into
  the kernel and cannot hold a library.
* **Sharing unchanged files in an update** through SenFS clones: the library has `senfs_clone_file`, the system has
  no VFS call for it. If 80 % of the data is unchanged (an assumption), an update would need about 200 MiB.
* **Downloading** from a package server of the OS vendor over HTTPS: designed in
  [repositories.md](repositories.md), which downloads to a file and uses the installer as it is.

## Optional packages at first start (Planned)

Nothing of this is built. Large apps (the browser first) are not part of the system image: they are signed packages
the user may tick while setting up the system, and can still install later in Software. Not ticked means nothing of
the app is on the disk.

**Where the file comes from.**

| Source | For | Against |
|---|---|---|
| a read-only volume of the install medium that holds `pkgs/*.c3pkg` | works without a network; no copy of the package file on the data disk (needs the app's size, not twice); nothing new to trust | the medium is larger; the version is the medium's |
| download | newest version; small medium | a network and its setup at first start, a repository, a client that resumes, and room for the file and the app |

**Choice:** the install medium. The first-start screens offer what is on it, and nothing when there is no such
volume. Downloading comes with the repository of Software and then serves "later". The package is not part of the
system image: it would be carried by every A/B slot and every update.

**Checks.** The same installer, so the same checks: nothing is visible or runnable before the signature over the
whole file has been checked. The names shown in the list come from package headers, which are not yet verified: they
only offer; the first-start screens offer packages of the vendor's key only, and the install refuses a file that is
not what it says.

**Flow.** One row per offered app: name, size on disk, a tick (not ticked). Before the account is made, the sum of
the ticked sizes is compared with the free space; an app that does not fit cannot be ticked and says how much is
missing. After the account, the ticked apps are installed one after the other with the meter row. The user may go
on to the desktop at once, because the job runs in the kernel. A failure shows the installer's one line
(`pkg_strerror`) with Retry and Skip; a failed or interrupted install leaves nothing behind (also after a power
cut), so Retry is a new install, and a skipped app is installed later from Software.

**What the package layer has and must add** (the screens belong to login and design):

| Need | State |
|---|---|
| start an install and follow it | `pkg_start`, `pkg_progress` (built) |
| read a package's id, name, version and size on disk without reading it all | to add: `pkg_peek(path)`, the header checks only |
| would these fit? | to add: the space rule of `check_space` as a call that takes the sizes of several packages |
| stop a running install | to add, if the screens offer it |
| mount the medium's volume | not in the system (drivers and file system) |

## Running generated code

A program with a just-in-time compiler asks for it by name:

    jit = app.elf, libexec/jsengine

Each entry is `app.elf` or a helper under `libexec/` that is in the package. The tool writes them as the file
`app.jit`, one per line; `--files` cannot supply that file. It is installed with the package and read by the
kernel. A vendor's app starts allowed, any other app has to ask the user; the rules are in
[sandbox-design.md](../security/sandbox-design.md#running-generated-code-jit). The installer does not check or show the
declaration yet (**Planned**); a file it cannot make sense of simply declares nothing.

## Background tasks

A package may declare up to 4 programs that the service manager runs while its user is signed in
([services.md](../system/services.md#background-tasks-of-apps)). Sample: `rust/pkg-samples/task-pkg`.

    permissions = background
    task.sync.exec = bin/sync
    task.sync.start = timer:900

| Key | Value |
|---|---|
| `task.<name>.exec` | a program of the package: `app.elf` or a file under `--files`, at most 47 bytes of path, without arguments |
| `task.<name>.start` | `login` (at sign-in), `timer:<seconds>` (every so often, at least 60, at most 31 days) or `manual` |

`<name>` is 1 to 15 characters of `a-z`, `0-9` and `-`. Nothing else can be declared: no user, no limits, no
arguments. The tool refuses tasks unless the `permissions` line lists `background`; the installer refuses them
unless `app.elf` declares that permission (`meokit::app_manifest!([Permission::Background])`), and the user still
has to allow it.

The tool writes the tasks into the package as one more file, `app.tasks`, one line `<name> <start> <exec>` per
task; it is signed and installed with the rest, so tasks appear and disappear atomically with the app. The package
format is unchanged; a system older than this feature installs such a package and ignores the file.

A task's program, when the service manager starts it, runs as the app `<id>` with its grants. What the app may ask
for is what `app.elf` declares: the manifest of another program of the package is not used. Anybody else who starts a
program of a package other than `app.elf` gets none of the app's rights. A helper under `libexec/` cannot be a task:
the tool and the installer refuse it.

## Tests

    make BUILD=build-arm64 pkg-test                     # host: format checks (the kernel's own code), stable CLI
    make -C senfs tool                                  # the QEMU tests write their disk images with it
    python3 tools/c3pkg/qemu_test.py build-arm64        # install, Start menu, update, refusals, power cuts,
                                                        # publisher and classes of signer, the Software
                                                        # window, remove, the app's alarms
    python3 tools/c3pkg/qemu_big_test.py build-arm64    # 250 MB and 2000 files: times, power cuts, full disk
    python3 tools/c3pkg/deps_test.py build-arm64        # libraries: install with an app, updates, removal,
                                                        # power cuts; --big 700 times a library of that size
    python3 tools/c3pkg/sysapp_qemu_test.py build-arm64 # system app updates: what is refused before the loader (SYSAPP_TEST=1)

On the PC (amd64) `repo_qemu_test.py`, `repo_https_test.py`, `software_repo_test.py` and `sysapp_qemu_test.py` run
the same way with
`ARCH=amd64` and a `SOC=qemu-pc` build; the machine is that of `tests/arch/amd64.py`, with 4 cores (`C3_SMP`).

The QEMU test needs `make pkg APP=hello-pkg` and `make pkg-test-samples` first. It uses its own disk image and sockets and writes screenshots and the console log to
`build-arm64/pkgtest/`.

Power cuts are tested in two ways: the virtual machine is killed in the middle of real installs and updates, and
every state a cut can leave in `/data/apps` (`LEFTOVERS` in the test) is made by hand before a boot, because the
moment between two renames is too short to hit by timing. A step that a check depends on is checked itself, so a
disk error before the cut is reported as that and not as a lost app.

## For other parts of the system

* `sdk/include/pkg.h` is the whole interface: `pkg_install`, `pkg_remove`, `pkg_list`, `pkg_info`,
  `pkg_generation` (changes whenever the set of apps changes) and `pkg_menu_item` for the Start menu.
* Whoever wants the installed languages reads `/data/languages/<id>/language.conf`; a folder whose name starts with
  a dot is an install or removal in progress and is to be ignored.
* `sdk/kernel/pkg_format.c` holds every check on untrusted package bytes and nothing else; it has no kernel
  dependencies. The only architecture-dependent line is `pkg_native_arch()` in `kernel/pkg.c`.
* The sandbox (`sdk/include/sandbox.h`) provides what the installer calls: `pkg_install_check`, `pkg_installed`,
  `pkg_removed`, `sbx_appdata_purge`. The installer provides `pkg_signer_is_vendor(id)` to the sandbox.
* An id is refused if it is a program in the system image (`sysimg_find`), a shell command (`shell_find_cmd`) or a word
  of the shell (`shell_word_reserved`), because all are found before installed apps when a name is run.

## Limits and what is not done

* Packages reach the device as files; there is no download command and no repository.
* The Software window has no file picker, and it waits while a removal runs. Pressing the close button of that
  question twice, more than two seconds apart, makes the window go away; the work goes on. A check or an install
  cannot be stopped.
* In the shell only root installs and removes. In the Software window another user installs a package file or a
  language, and removes one, with an administrator's password. The Administrator window names the app; the approval
  is for exactly that: the very file and the library that comes with it (`pkg-install`), or the installed app, its
  version, its signer and whether its data goes too (`pkg-remove`).
* **Open:** the first time the Start menu opens after the app list changed, `pkg_menu_item()` in `kernel/pkg.c` reads
  the app directory, every `pkg.info` and the icons from disk while the display server holds its main lock, so every
  window stalls. Suggested fix (**Planned**): build the list at boot and after each install and removal, so that the
  menu only reads memory.
* The sample app is built for aarch64 only.
* 4096 files and 1 GiB per package, 24 installed apps and 32 languages, no compression, no delta updates.
* **Disk space.** The package file, the new files and, for an update, the old version are on the data disk at the
  same time: about three times the size of the app. The default data disk (128 MB) is too small for a large app.
* The program loader reads the whole program into memory before it runs; a large one needs a machine to match.
* The filesystem reports a completed write when the block driver has written it; on QEMU that is the host's
  cache, so "power cut" is tested by killing the virtual machine, not the host. On a disk that keeps writes in a cache of
  its own, the renames are safe only once the filesystem flushes it.
