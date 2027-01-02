# App sandbox: permissions for installed apps

MeoOS isolates apps in two layers. Layer 1 gives every app its own process and memory (see
[syscall-design.md](../kernel/syscall-design.md)). **Layer 2, described here, decides what an installed app may ask the
kernel to do outside itself**: the user's files, the clipboard, other apps, system settings. It works like the
privacy permissions of macOS: an app declares what it may ever need, the user is asked the first time the app
uses it, and every decision can be changed in **System Settings > Privacy**.

Status: **implemented on ARM64 (QEMU virt) on top of user processes.** An app cannot go around a check: it has
no way into the kernel except the system call, and every check is made there, in the gate or in the call's
handler. What is not built is marked *Planned* and listed in [Open ends](#open-ends).

## Rules

1. **System apps are not sandboxed.** A system app is a program in the read-only system image
   (`/system/apps/<name>`). The gate skips every check for it. The kernel, the shell and built-in commands are
   the system as well.
2. **Everything else is sandboxed and denied by default**: installed apps and any program run by its path
   (a development build in a user's home included). It gets a permission only if its manifest lists it *and*
   the user allowed it.
3. **The user is asked on first use**, not at install time. The answer is remembered; "Deny" is
   remembered too, so an app cannot nag.
4. **Identity comes from the kernel.** Which app a call belongs to is what the loader recorded from the place
   the program was loaded from (`struct proc`: `app_id`, `is_system`). Nothing an app passes in is used.
5. **Failing closed.** A missing or damaged grant file, an unknown app, an unknown permission, a full app
   table, a prompt that cannot be shown or times out, a locked screen: all of these deny.
6. **Grants are per user and per app.** What one user allowed is not allowed for another: the same app run
   by a second user is "not asked yet". Checks use the user id of the calling process. Removing an app
   deletes its grants for every user.

## Permissions

`sdk/include/sandbox.h`, `enum sbx_perm`. The numbers are part of the manifest and the grant file: append only.
The key is the name used in `package.conf`, by the `sandbox` command and in the log.

| # | Key | Shown as | Lets an app | Enforced |
|---|---|---|---|---|
| 0 | `documents` | Documents | read and change files in `<home>/Documents` | yes (paths) |
| 12 | `downloads` | Downloads | read and change files in `<home>/Downloads` | yes (paths) |
| 13 | `desktop` | Desktop | read and change files in `<home>/Desktop` | yes (paths) |
| 1 | `disk` | All files | read and change every file the Unix permission bits allow, except what is [never allowed](#path-rule) | yes (paths) |
| 3 | `clipboard` | Clipboard | read what was copied in other apps | yes (`C3_clip_get`, `C3_clip_size`), except for a [paste](#paste-by-the-users-own-action). Writing (`C3_clip_set`, `C3_clip_set_secret`) needs no permission: the display server lets only the app with the focused window do it |
| 4 | `launch` | Open other apps | start other apps by name | yes (`C3_launch`) |
| 5 | `settings` | System settings | change system settings | yes (`C3_setting_set_*`, `C3_settings_ctl`) |
| 11 | `keychain-others` | Other apps' keys | ask the keychain app for a secret another app stored | *Planned* in the keychain app: the calls (`sbx_query`, `sbx_request_for`) exist, nothing uses them for this yet |
| 14 | `background` | Background | keep background tasks registered with the service manager (bit `0x4000`) | by the service manager (`kernel/init.c`), through `sbx_query` and `sbx_on_change` |
| 2 | `network` | Network | use sockets of the network (not local ones), read interface status, resolve names | yes (`PERM_NETWORK`, [network.md](../network/network.md#socket-system-calls)) |
| 8 | `notifications` | Notifications | post notifications | yes for `C3_notify_post` (class `PERM_NOTIFY`, so the first notification asks). Alarms set with `C3_alarm_set` do not check it |
| 9 | `camera` | Camera | | enforced: `C3_cam_open` ([camera-design.md](../apps/camera-design.md)) |
| 10 | `microphone` | Microphone | record sound | in `AUDIO=1` images: opening `/dev/dsp` for reading asks (class `PERM_AUDIO`); switching the grant off stops an open recording. Reserved otherwise |
| 6 | `screen` | Screen Recording | see and record the screen and other apps' windows | class `PERM_SCREEN` (`C3_win_capture`), and `win_screenshot_allowed()` for remote development. A third-party app may ask ([below](#app-origin-and-restricted-permissions)) |
| 7 | `input` | Input Control | see and send keys and pointer events for other apps | **restricted**; checked by the display server (`win_inject_allowed()`). *Planned:* a system call that lets a process inject |
| 15 | `net-listen` | Incoming Connections | accept connections from the network (bit `0x8000`) | class `PERM_NET_LISTEN`: `listen`, `accept` and [what else lets others in](../network/network.md#incoming-connections). The [firewall](../network/firewall.md#ports-of-apps) asks per port; a third-party app: local network only |
| 16 | `dev-install` | Install Development Builds | install apps that are being developed (bit `0x10000`) | **restricted**; class `PERM_DEV_INSTALL`. *Planned*: no call has it yet |
| 17 | `jit` | Generated code (JIT) | run code it creates while running (bit `0x20000`) | the answer is `perm_jit_allowed()`; the memory checks that ask it are the process layer's ([below](#running-generated-code-jit)) |
| 18 | `windows` | See open windows | see which windows are open, their apps and places (bit `0x40000`); no titles, no content | class `PERM_WINDOWS`: asked at the first `win_list()`, checked by every call and again before `WIN_EV_WINDOWS` is sent. System apps have it |
| 19 | `window-thumbnails` | See window thumbnails | see small pictures of the windows that are open (bit `0x80000`) | class `PERM_WINDOW_THUMBNAILS`; the call checks `windows` too. System apps have it ([gui.md](../graphics/gui.md), "Window thumbnails") |
| 20 | `gpu` | Graphics processor | use the GPU for 3D work (bit `0x100000`) | yes: opening `/dev/gpu0` (class `PERM_GPU`, [gpu-device.md](../graphics/gpu-device.md)). **Granted on declaration**: an app that declares it has it without being asked, until the user switches it off (`SBX_GRANTED_BY_DECLARING`) |
| 21 | `contacts` | Contacts | read your contacts (bit `0x200000`) | yes: the folder `<home>/.appdata/contacts` and the files directly in it, for reading; asked at the first use. "All files" does not include them ([handoff.md](../apps/handoff.md#contacts-permission)) |

`<home>` is the home folder of the user the process runs as (`/etc/passwd`), not of whoever is signed in on
the screen. The three folders are separate permissions and are resolved by path whether or not they exist; the
sandbox never creates them. "All files" covers them.

Settings lists only permissions with something behind them (`sbx_desc.live`), in keeping with the rule that
Settings shows no fake controls. Setting `live` to 1 in `sdk/kernel/sandbox_core.c` is all it takes to show one.

Always allowed, no permission needed: the app's own data folder, reading its own program folder, reading
`/proc`, `/bin` and `/system`, the devices under `/dev`, its own windows, time, memory, ending itself.

The system class (`PERM_SYSTEM`: ending other processes, clock, users, power) can never be granted to a
sandboxed app.

## App origin and restricted permissions

Input control and installing development builds are only for packages signed by the OS vendor, which still
run in the sandbox; third-party apps never get them. Screen capture and listening on the network were
restricted in the same way until the owner decided that third-party apps may ask for them.

Every app has an **origin**, `enum app_origin` in `sdk/include/app_origin.h` (shared with the installer):

| Value | Name | What | Sandboxed |
|---|---|---|---|
| 0 | `APP_ORIGIN_THIRD_PARTY` | every other package, development builds, loose programs, anything unknown | yes |
| 1 | `APP_ORIGIN_FIRST_PARTY` | an installed package (`/data/apps/<id>/`) whose signature the installer verified against the vendor's key | yes |
| 2 | `APP_ORIGIN_SYSTEM` | a program of the read-only system image | no |

* **One lookup**: `enum app_origin app_origin_of(const struct proc *p)`, and `app_origin_of_id(const char *id)`
  for lists. System comes only from the loader's `is_system`. First party comes only from the installer's
  `bool pkg_signer_is_vendor(const char *id)` (`kernel/pkg.c`, referenced weakly in one place,
  `vendor_signed()` in `kernel/sandbox.c`). Nothing in the manifest or anything else the app says plays a part.
  Zero is third party, so every failure is closed.
* **Restricted permissions** are one mask, `SBX_RESTRICTED` in `sdk/include/sandbox.h`: `input`, `dev-install`. An app may hold one only if it is first party (or system) **and** its manifest
  declares it. For a third-party app they are removed from what it "asks for" (`may_hold()` in
  `sdk/kernel/sandbox_core.c`), so with one rule the check answers deny, the prompt is never shown, `sbx_set`
  and the Settings switch refuse, a record in the grant store is not honoured, and Settings does not list
  them. A first-party app is still asked like any app: the user decides.
* `screen` is asked for like any permission, by third-party apps too, and can be switched off again in System
  Settings. A locked screen refuses every caller, private windows are never in the picture, and each capture by
  an app that is not part of the system lights the red screen sign in the top bar
  ([privacy-indicator.md](../ui/privacy-indicator.md)). Remote screenshots stay limited to the vendor.
* `net-listen` was restricted until the owner decided (2026-12-25) that third-party apps may ask, for the
  local network only. The firewall enforces that limit, whatever the prompt says.
* **A question about one port** (`sbx_ask_port()`): the prompt names the port, the protocol and who may
  connect, from values the kernel holds (`struct sbx_prompt.detail`), and is shown even when `net-listen` is
  allowed already. A yes allows the permission; a no refuses that port and stores nothing (the firewall backs off).
* An app that stops being first party (a changed signing key) loses its restricted grants at once.
* **At install time** the installer calls
  `int pkg_install_check(const char *staged_elf_path, bool vendor, uint32_t *request)` (in `kernel/sandbox.c`):
  `-EACCES` if the package is not the vendor's and its manifest declares a restricted permission, `-EINVAL` for a
  damaged manifest, `-EIO` for a file it cannot read, 0 otherwise. The check at run time does not depend on it.
* **Injected input**: `win_inject_allowed(caller_uid)` is true for the system, or for a first-party app that
  holds `input`, and always only under the [remote development](#remote-development) rule (the switch, the
  active session, the signed-in user). `win_caller_is_system()` is true only for the system.
* **Screenshots**: `bool win_screenshot_allowed(int caller_uid)` (the display server's hook) is true for the
  system, or for a first-party app that holds `screen`, with the switch on and the caller's user signed in.
  A locked screen does not refuse here, because the display server then hands out only the lock screen's own
  picture; with nobody signed in it refuses.
* **Capture by an app**: `win_capture_allowed(caller_uid)` (`C3_win_capture`) is true for the system, or for
  any app that holds `screen`, and only while the caller's user is signed in with the screen unlocked, for
  system apps too. The remote development switch plays no part.
* Ordinary outgoing network (`network`) stays a normal grantable permission.

## Shared libraries of an app

An app may depend on shared libraries, packages of the OS vendor
([packages.md](../packages/packages.md#dependencies-shared-libraries)). `pkg_dependencies()` says which; the sandbox asks it,
with no lock held, keeps the answer in the process and asks again when something was installed or removed.

* The app's program, its background tasks and its helpers, those without the files right included, may **read**
  (and so map) `/data/apps/<library>/` for each of them, with no permission and no question. Never write. Nothing
  else follows: the library has no identity, and what runs from it runs as the app.
* `perm_helper_allowed(caller, path)` answers which programs may be started as a helper of the caller's app: those
  directly in its own `libexec/` or in a library's. It says which programs, not who may ask. **Planned** (process
  layer): `C3_spawn` asks it; today only the app's own `libexec/` can be started.
* A library is **not an app** to the sandbox: it is not registered, holds no grants and has no row in Privacy.
* A library the app does **not** name is readable too ([Libraries](#system-libraries)), but declaring still matters:
  only a declared one can be read by a process without the files right, lends the app a helper, or `jit` for it.

## Running generated code (JIT)

A just-in-time compiler (a browser's script engine) writes code and then runs it. That makes a flaw in such an
app easier to attack, so it is meant to be an exception that a package asks for, per program, and that the user
controls. **The kernel does not enforce this yet**: see the end of this section.

**Declaring it** (for app developers). One line in `package.conf`, naming the programs that need it:

    jit = app.elf, libexec/jsengine

`sdk/tools/c3pkg.py` stores it in the package as the file `app.jit`, one program per line, `app.elf` or
`libexec/<name>`, each ending in a newline ([packages.md](../packages/packages.md#running-generated-code)). The package
signature covers it. A file with anything else in it declares nothing. The manifest note cannot declare it: bit
17 there is ignored, so a program file alone never gets the permission.

**Standing.** Any package may declare it; the installer does not refuse it.

| Package | Until the user decides | Asked |
|---|---|---|
| signed by the OS vendor (first party) | allowed | never |
| any other (third party) | undecided, which refuses | when the app calls `sandbox::request(Permission::Jit)` |

The prompt says "&lt;App&gt; wants to run code it creates while running (JIT). This makes a flaw in the app easier to
attack." and opens with the keyboard focus on Deny. Nothing else raises it: starting a program or mapping memory
never shows a prompt. Privacy shows the row "Generated code (JIT)" for a declaring app (Allow or Deny for a
vendor app; Ask, Allow or Deny for others). `sandbox::status(Permission::Jit)` tells an app where it stands, so
that it can turn its compiler off; this is the app's standing, not a property of the running process.

**The answer per process.** `bool perm_jit_allowed(const struct proc *p)` (`include/perm.h`) is true only if all
of these hold:

* the process is sandboxed (system apps get no exception) and has no restriction level;
* its package is installed and declares the permission;
* the program the loader started is exactly `/data/apps/<id>/<line>` for a line of `app.jit`: the same program
  elsewhere, or another program of the package, is not listed. A **helper of a library** the app depends on,
  `/data/apps/<library>/libexec/<name>` run as the app, is listed when the app's `app.jit` has
  `<library>:libexec/<name>` and the library's own `app.jit` has `libexec/<name>`;
* the user's standing is "allow".

A masked helper ([helpers.md](../packages/helpers.md#rights)) may have it: the mask is about rights. Nothing is inherited: a
program that a listed helper starts is judged by its own path. A change (a prompt answer, the switch) applies to
programs started afterwards, so after "Allow" a helper started next has it and the main program from its next
start. Programs that are not from a package (development builds, loose programs, runtimes a user installs) get
nothing: **open**. If the grant store was found damaged, the vendor's apps are not allowed by default until the
next boot, because a refusal may have been lost. Removing the declaration in an update removes the decision.

**Planned** (process layer): asking the hook when a program starts, and allowing writable-then-executable only
for a process it says yes to, on anonymous private memory only. Until then the permission changes nothing about
memory: every process without a restriction level can map memory writable and make it executable afterwards
with `mprotect` (never both at once, [syscall-design.md](../kernel/syscall-design.md#address-space-of-a-process-arm64)), whether its
package declares `jit` or not and whatever the user answered.

## Identity and folders

| Kind of program | Loaded from | App id (set by the loader, `proc/exec.c`) | Sandboxed |
|---|---|---|---|
| system app | the system image, `/system/apps/<name>` | `<name>` | no |
| installed app | a program below `/data/apps/<id>/` (the manifest is that of `app.elf`) | `<id>`, `[a-z0-9-]{1,31}`, never the name of a system app | yes |
| loose program | any other path | made up by the loader from the path (today `file-<hash>`) | yes |

* **App data is per user and per app**: `<home>/.appdata/<id>/`, mode 0700, owned by the user. The loader
  passes it as `C3_APPDATA` (`proc/exec.c` builds the same path). It is created when an installed app starts; a loose
  program gets it when it asks (`sandbox::data_dir()`). An app reaches only its own folder under the home of
  the user it runs as: never another app's folder, never another user's, **even with "All files"**.
* **Programs are read-only to apps**: an app may read `/data/apps/<own id>/` and can never write anywhere under
  `/data/apps`, whatever was granted. A program is an identity; an app that could replace one would take over
  its grants.
* Only an id that passes `sbx_id_ok()` (`[a-z0-9-]{1,31}`, no leading dash) is ever used as a folder name.
  The sandbox accepts any printable id from the loader for the table, so a hostile id names no folder.
* A loose program is known only while it runs. When its last process ends it is forgotten, unless the user
  decided something for it: then the decisions stay as a record (shown in Settings, where they can be reset)
  that makes room when the app table is full. The table has 128 slots (`SBX_MAX_APPS`, about 100 bytes each):
  one for every program of the system image (about 30, about 60 in a test image), up to 24 installed packages and
  the programs run by path. A package that would get no slot is not installed ("no room in the permission
  table"): without one it would be refused every permission. Its identity is its path: whoever can replace the
  file inherits its grants, so grant loose programs sparingly.
* A process whose app was removed while it ran is denied everything from then on (`handle_of` compares the
  id in the slot with the process's).

## Developer tools

A process with the [developer mark](developer-mark.md) is a tool the user runs from their own shell: a compiler,
`git`, a build. It gets what a build needs and nothing else. All of this is in `kernel/sandbox.c` and
`sdk/kernel/sandbox_core.c`.

**The switch.** Each user has a Developer switch, **off** by default, kept in the grant store. Turning it on takes
an administrator's consent (`developer-on`, target: the user's name): the dialog for System Settings > Privacy,
the password question for `sandbox developer on` on the local console. Turning it off asks nobody
(`sandbox developer off`, or the same toggle) and works at once: a marked process that is still running is
refused every path and permission from its next checked call. Files and connections it holds open stay open. "Reset all permissions" also turns it off. At most
`SBX_DEV_USERS` (8) users can have it on; root has none. A damaged store means off.

**One identity.** Every marked process is the app `dev-tools`, whatever file it runs, so a build takes one row of
the app table and not one per program. The id cannot be a package (`dev-` is reserved).

| What | A marked process |
|---|---|
| `<home>/Developer` | reads, writes, renames, deletes; hard links inside it. A file of another user than the user or root is refused |
| `/usr`, `/opt`, `/lib`, and what every app may read of libraries | reads, if the file and every folder above it are root's alone |
| `/etc/claude-code` | reads, never writes: a folder that is not there then answers `ENOENT`, which [Claude Code](../packages/claude-code.md) accepts, and not `EACCES` |
| `/proc`, `/dev` | `/proc` read (its own kind only); devices, but one with a permission of its own is refused |
| `/etc/gitconfig`, and in the home folder `.gitconfig` and `config`, `ignore`, `attributes` of `.config/git` | reads, never writes: `git` and `cargo new` stop when they get no answer about them. The files that hold git's passwords (`.git-credentials`, `.config/git/credentials`) stay closed. A marked program also has the network: a token or password written into one of the readable files (in the address of a remote, or as an `http.extraHeader`) can be read and sent away, so keep none there |
| everything else, `/tmp`, the rest of the home folder, the rest of `/etc` | refused; the folders above `Developer` are passed through, see below |
| network, outgoing | allowed |
| incoming connections | as for any third party: the `net-listen` row of `dev-tools`, local network only, refused until allowed |
| every other permission (camera, microphone, screen, clipboard, launch, system, ...) | refused, **never asked** |
| programs of `/system`, or one as the dynamic linker | cannot be executed |
| other processes | sees and signals itself and its descendants only ([developer-mark.md](developer-mark.md)) |

**Passing through.** Tools go down from `/` to their folder: `mkdir -p` makes each folder on the way its working
directory. So a marked process may `stat` the folders above `Developer`, `chdir` to them and open them, and nothing
more. The descriptor of such an open is good for `fchdir` and `fstat` (without size and times) only: listing is
`-EACCES`, and no path is taken from it. The path has to be written out in full, or be `.` or `..`, so that the
answer never depends on what else exists. The folders beside them, other users' homes among them, stay closed.

Libraries a build makes in `Developer` (for example Rust procedural macros) can be mapped executable: the rule
that code must be installed code of root's applies to installed packages only.

**Where code comes from.** A marked process loads libraries and reads scripts only from what the table above
lets it read: `~/Developer` and the few system folders. In `~/Developer` a file is used only if it belongs to
the user or to root. The sandbox checks this on the paths a marked process names, and the process layer on every
program that gets the mark, the one the shell itself starts included ([developer-mark.md](developer-mark.md)).
The administrator's dialog says that these tools may use the network and run programs in `~/Developer`.

**The folder is protected from everyone else.** A sandboxed app, "All files" or not, may read `<home>/Developer`
and never write it: no create, rename, delete, link or move into or out of it, and no write to the home folder
itself or above it, which would move it. A file dragged from it can be copied and not moved. System apps
(Files, the archive tool, Trash) act for the user and are not held to this.

**Not the sandbox's:** who gets the mark and what a marked process may start belongs to the process layer
([developer-mark.md](developer-mark.md)). The sandbox sets no environment: `TMPDIR` has to point below
`Developer`.

## Manifest

What an app asks for. It carries **no name, id or version**: identity is where the kernel loaded the app from.

16 bytes, little endian (`struct sbx_manifest`):

| Offset | Size | Field | Value |
|---|---|---|---|
| 0 | 2 | `version` | 1 |
| 2 | 2 | `size` | 16 (a later version may append fields) |
| 4 | 4 | `request` | bit *n* set = permission number *n* may be asked for |
| 8 | 4 | `flags` | bit 0: the app may run more than once per user ([apps.md](../apps/apps.md#one-instance)); it grants nothing |
| 12 | 4 | `reserved` | 0 |

Unknown bits in `request`, an unknown bit in `flags`, a non-zero `reserved`, another version or size make the
manifest invalid; an app with an invalid or missing manifest may ask for nothing.

It is the descriptor of an **ELF note** with owner `c3os` and type 1, in the input section **`.note.c3os`**
(`sdk/user/app.ld` keeps it and gives it a `PT_NOTE` segment). 36 bytes in all:

```
05 00 00 00   namesz = 5
10 00 00 00   descsz = 16
01 00 00 00   type   = 1
63 33 6f 73 00 00 00 00   "c3os\0" padded to 4 bytes
<16 bytes of struct sbx_manifest>
```

The loader keeps the descriptor in `proc->manifest`. One parser exists and everyone uses it:
`sbx_manifest_parse(desc, len, &m)` for a descriptor, `sbx_note_find(notes, len, &m)` for the bytes of a
`PT_NOTE` segment and `sbx_elf_manifest(read, ctx, scratch, len, &m)` for a whole program file, all in
`sdk/kernel/sandbox_core.c`. Reading a file tells three things apart: a manifest (0), a well-formed program
without one (`SBX_E_NONE`: it declares nothing and is let in), and a file that cannot be read, is cut short or
is not a program (`SBX_E_FILE`) or has a malformed note: those are refused at install
(`pkg_install_check`: `-EIO`, `-EINVAL`) and get no permissions at all when run. "Cannot tell" is never taken
as "declares nothing". That file has no kernel dependencies: the installer and
host tools compile it as it is (`cc -Iinclude sdk/kernel/sandbox_core.c`).

In Rust, once, in the program file (`src/bin/<name>.rs`) so that only that program carries it:

```rust
use meokit::sandbox::Permission;
meokit::app_manifest!([Permission::Documents, Permission::Clipboard]);
// an app that runs several times: meokit::app_manifest!([Permission::Documents], multiple_instances);
```

## Grant store

One file on the writable data partition, `/etc/sandbox.db` (mode 0600, root), read once and kept in memory.
The system image is replaced as a whole by an update and holds no state ([immutable.md](../system/immutable.md)), so
grants survive system updates.

```
header, 16 bytes:  "C3PG" | version u16 = 2 | record count u16 | record size u16 = 48 | 0 u16 | checksum u32
record, 48 bytes:  id[32] (NUL padded) | granted u32 | decided u32 | uid u16 | 6 reserved bytes (0)
```

Little endian. One record per **(user, app)** with a decision. `decided` has a bit for every permission that
user answered; `granted` is the subset that was allowed. Not decided means "ask". 16 bytes on a fresh system,
at most 6160 bytes (128 pairs, `SBX_MAX_GRANTS`; when the table is full a new decision cannot be stored and the
permission stays undecided, which denies).

* **Version 1 files** (one record per app, for all users) are **ignored, not converted**: nobody can say which
  user gave those answers, and guessing would hand one user's grant to another. Everybody is asked again.
* **Lookup takes no lock**, no allocation and no file access: a scan of the in-memory table.
* **Written atomically**: to `/etc/sandbox.db.new`, then renamed over the old file, right after every change.
* **A change counts even if it cannot be saved**: it takes effect in memory at once. The store is then marked
  behind and written again at the next change; the failure is logged once. The installer's calls
  (`pkg_removed`, `sbx_appdata_retire`) report a failed save so that it can call again.
* **Damage is detected and denies.** A file that fails the checksum or any other check is ignored as a whole
  and reported in the system log; every app is back to "ask".
* Grants never exceed the manifest: on start, install, upgrade and load they are cut down to what the app
  asks for now, for every user. A grant can only be given for a permission the manifest declares.
* `pkg_removed(id)` deletes an app's records of every user (uninstall, or a changed signing key).

Why not settings keys: the settings registry is a small text file that any app with the System Settings
permission may write and that `settings reset` wipes. Grants need a checksum and a writer that is not reachable
through the settings calls.

## Where the checks happen

One place: the system call gate, `proc/syscall.c`. The process layer decides nothing itself; it calls the
hooks of `include/perm.h`, which `kernel/sandbox.c` implements as thin wrappers over the `sbx_*` API
(`proc/perm_default.c` holds weak versions, for a kernel built without the sandbox: they allow every check, and
`perm_jit_allowed` says no).

| Hook | Called | Does |
|---|---|---|
| `perm_check(p, class)` | by `syscall_dispatch` before a handler whose `SYSCALL()` entry names a class | maps `PERM_*` to `SBX_*` (one table, `class_to_perm`), asks on first use |
| `perm_check_path(p, abs, access)` | by `user_path()` for every path argument, after it was made absolute and normalized | applies the [path rule](#path-rule), asks on first use |
| `perm_check_launch(p, line)` | by `C3_launch` after `perm_check(PERM_LAUNCH)` | limits what may be started (below) |
| `perm_app_path_granted(ref, app, uid, abs, access)`, `perm_drop_closed(p, abs)` | by `proc/dnd_grant.c` | [files that are dragged](#files-that-are-dragged); neither asks the user |
| `perm_jit_allowed(p)` | **Planned**: by the process layer when a program starts, after `perm_proc_start` | [may it run code it creates](#running-generated-code-jit); the weak version says no |
| `perm_proc_start(p)` / `perm_proc_exit(p)` | around the life of a process | registers the app, reads its manifest, attaches `struct sbx_proc` (table slot, home folder) to `p->sandbox` |

System apps never reach the hooks (the gate tests `is_system` first): their cost is one comparison per call.
For a sandboxed app an allowed call costs a table lookup and, for paths, a few string comparisons.

The gate also checks the permission a device file of the registry asks for (`fs/devfile.c`), and
`perm_check_setting(p, key, write)` is asked by every settings call (below). Sockets are checked by family in
`net/net_syscalls.c`, `/dev/dsp` in `audio/dev_dsp.c`.

A denied call returns `-EACCES`. The first denial per app and permission is written to the system log with the
path: `[sandbox] demo: documents denied (/root/Documents/doc.txt)`.

**Launching.** With the "Open other apps" permission a sandboxed app starts a program **by its name and
nothing else**: the whole command line must be exactly one program name (a system app or an installed app;
spaces around it are ignored). No arguments at all, no path, no built-in command, no package that runs inside
the kernel, no shell syntax: anything else is `-EACCES` (`sbx_launch_name()` in `sdk/kernel/sandbox_core.c`,
`perm_check_launch()`). The started program runs under its own identity and sandbox. Why no arguments: a
system app started this way runs unrestricted as the caller's user, so a path handed to it would make it read
or write where the caller may not (a confused deputy). System callers are not limited. A later "open this file
with that app" feature must go through a system file picker, or check every path against the caller's grants.

**Show in Files.** The one thing a sandboxed app may hand to a system app: a browser's "Show in folder" for a
download. `C3_show_in_files(int fd)` (`win_show_in_files()` in C, `sys::show_in_files()` in Rust) takes an **open
descriptor**, never a path: a file or folder the app has opened (`open()`, `fs::File::open`). The kernel finds where
it is now and opens Files at that folder, or at the file's folder with the file selected. Files is given nothing the
caller could not list or open itself, so it is not a confused deputy, and nothing is opened, run or changed. It needs
no permission and no manifest entry.

The call returns 0, or `-EACCES` for every refusal: nobody is asked, nothing is logged and no reason is told. All of
this has to hold:

| Condition | Why |
|---|---|
| the descriptor is a file or folder of the file system | pipes, sockets and memory files have no place |
| it still has a name (not removed or replaced since it was opened) | |
| the caller may read that path now without a question (`perm_path_granted()`) | a descriptor alone is not enough: a dropped file, or a grant taken back since, is not shown |
| it is not a place a dropped file may not come from (`perm_drop_closed()`: the closed places, `/etc`, installed programs, `/proc`, `/dev`) | those are not for the Files window of an app's choosing |
| a window of the caller has the keyboard focus | an app in the background cannot put windows in front of the user |
| that window got a real click or key press within the last second, not used by an earlier call (or by full screen) | one action of the person, one window; injected input and timers do not count |
| the session is unlocked and no question of the system is up | |

Files is started with the path as its only argument, quoted as one word
([`gui/showfile.c`](../../gui/showfile.c)); the caller supplies no option and no further argument. Restricted and
masked processes do not have the call (`-EPERM`, `proc/restrict.c`). Files lists the whole folder, which the caller
does not see. A hidden file is not selected while hidden files are not listed.

**Settings.** A sandboxed app reaches only the settings that are about looks and sound: keys starting with
`ui.`, `menubar.`, `time.`, `input.` or `sound.` (one table, `sbx_setting_key_ok()` in
`sdk/kernel/sandbox_core.c`). It may read those freely and change them with the "System settings" permission.
Every other key (`session.*`, `privacy.*`, `keyapp.*`, `notify.*`, anything new) is `-EACCES` for reading and
writing, whatever was granted: some of them steer the system (`session.autostart` is a command line run at
login, `privacy.remote_dev` is the remote development switch). The hook is
`perm_check_setting(p, key, write)` (`include/perm.h`), called by every settings call for a non-system process,
the enumeration and the notification mute switch included (`proc/sys_c3.c`). There are no per-app
setting keys; an app keeps its own preferences in its data folder.

### System libraries

**Reading a library is never a question.** A program that links shared libraries reads them before its own code
runs, and may load more later. Every sandboxed app may **read** (open, list, look at, and so map as code) these,
with no permission, no manifest entry and no prompt:

* everything under `/lib`, `/lib64` and `/usr/lib`, `/usr/share/zoneinfo` and `/usr/share/locale`;
* `/etc/ld.so.cache`, `/etc/ld.so.conf`, everything under `/etc/ld.so.conf.d/`, and `/etc/localtime`;
* what libraries read that tells nothing about the system or its users: the CA certificates (`/etc/ssl/certs`,
  public by design; `/etc/ssl/private` stays closed), fonts and their configuration (`/etc/fonts`,
  `/usr/share/fonts`, `/usr/share/fontconfig`), GLib's settings schemas (`/usr/share/glib-2.0/schemas`) and the
  keyboard layouts (`/usr/share/X11/xkb`);
* the folder `/data/apps/<id>/` of every installed **shared library** of the vendor's
  ([packages.md](../packages/packages.md#dependencies-shared-libraries)), named by the app or not (`pkg_is_library()`: installed,
  a library, signed with a vendor key, its id not taken by the system). Not the folder of an app, and nobody's data;
* `/data/codecs/ffmpeg63/lib`, the [optional codecs](#the-codec-folder).

Only what is root's: every existing part of the path belongs to root and is writable by nobody else (no
group or other write bit). `perm_check_path()` asks the file system, with `sbx_system_path()` (and for a library's
folder `sbx_package_of()`) and `sbx_system_trusted()` of `sdk/kernel/sandbox_core.c`. An app's own libraries are the
exception: they are allowed by the [dependency rule](#shared-libraries-of-an-app), which asks the installer only.
Anything else at these places (a user's file, a file or a
folder that others may write) falls under the [path rule](#path-rule) like any other path. A file that is not
there is reported as missing, not as refused.

Writing, creating, renaming and removing are not touched by this: a sandboxed app never writes there.

**Graphics drivers.** An app that may use the GPU (the `gpu` permission: declared and not switched off), installed
or run by its path, may also read `/usr/share/vulkan/icd.d`, where the Vulkan loader looks for the drivers, under
the same ownership rule. It is tied to `gpu` because a driver description is of no use without the device. The
libraries those files name must be under `/lib` or `/usr/lib`, which are open already; nothing else under
`/usr/share/vulkan` (layers included) is opened.

**DNS servers.** An app that declares the `network` permission and has not been refused it may also read
`/etc/resolv.conf`, under the same ownership rule, so that a C library that resolves names by itself (glibc,
musl) finds the servers. Undecided is enough: the library reads the file before its first packet, and the
question is asked at that packet. The file names only the servers DHCP gave ([network.md](../network/network.md)). The rest
of `/etc` (accounts, password hashes, host keys, settings, `/etc/hosts`) stays closed.

The check is made on the resolved path: absolute, with no `.`, `..` or symbolic link left
([links-design.md](../system/links-design.md)). The file system itself follows no link, so what is checked is what is
opened, and a link below `/usr/lib` opens nothing that its target does not allow.

**What follows from it.** Every file in a library package or in the codec folder can be read by every app, so
neither may hold a secret or anything of a user's. An app can also map code it did not declare; that code runs
with the app's own rights and no more.

[Restricted processes](#restricted-processes) get nothing from this: the compute and player levels have no call
that opens a path, and a helper without the files right still reads its own package only
([helpers.md](../packages/helpers.md#loading-code-without-the-files-right)).

### The codec folder

`/data/codecs` is for libraries the system did not ship ([codecs.md](../packages/codecs.md)).

* **Every sandboxed app** may read and map what root owns in `/data/codecs/ffmpeg63/lib`, as it may any
  [library](#system-libraries), and follows the links there. The browser's web process needs it for web media.
* **The rest of `/data/codecs`** no sandboxed app reads, lists or follows a link in, whatever was granted.
* **A codec reader** started without the files right (`C3_SPAWN_NO_FILES`, [helpers.md](../packages/helpers.md)) reads and maps
  the one folder named for it in `sbx_codec_folder()` (`sdk/kernel/sandbox_core.c`), and nothing else there:

  | Program | Folder |
  |---|---|
  | `/system/apps/video-decoder` ([video.md](../apps/video.md#15-the-codec-add-on); amd64) | `/data/codecs/ffmpeg63/lib` |

The program is known by where it was loaded from: the system image, or a signed update of one of its programs
(`perm_codec_reader()`, `kernel/sandbox.c`). A name, an app id or a file of the disk is not enough, and
`is_system` is not asked. The path check is on the resolved path, so `..` and a link lead to where they point and
are judged there. A reader follows the links inside its folder. The folder, what is below it and every folder above
it must belong to root and be writable by nobody else, else it is refused (`perm_codec_file()`). Unrestricted
system programs read the folder as they read everything else.

**Its dynamic linker.** `perm_loader_allowed()` says yes only to a codec reader started with all four rights taken
(files, network, windows, spawning), for a file in its folder under the same ownership rule. A reader that runs
such a loader is not a system program any more (`is_system` cleared) and gets **no record in the sandbox**: every
permission is refused and no question is asked. `proc/exec.c` asks it for every program of the system image that names
a linker ([security.md](security.md)).

**Restricting itself.** A codec reader may call `C3_sbx_restrict` while it has a memory file mapped writable, which
it uses to hand frames back; see [the player level](#the-player-level).

#### Web media in the browser

WebKit plays web media through GStreamer in its web process, so H.264, H.265 and AAC on web pages need FFmpeg's
libraries there. The process reads them by the rule above, like any app.

**What this does not protect.** The rule adds code, it confines nothing. The web process has **everything the
browser has**: no rights mask and no restriction level, the app's grants, its data folder (cookies, saved data), the
network, windows and starting the app's helpers. WebKit's own sandbox does not run on MeoOS. A flaw in FFmpeg
that a web page reaches can therefore do all that, as a flaw in any other decoder or parser of that process
already can. The browser must not ask for "All files". **Planned**, owner not set: start the web process with a
rights mask (no files, network, windows or spawning). Without the files right it reads its package and declared
libraries only, so the codec folder has to be added for it then. The mask also refuses new threads today, which
WebKit needs.

**Where `video-decoder` differs.** It decodes with nothing to reach. Using it for web media would need a GStreamer
element in the browser that talks to it and a rule that lets an app start that system program; neither exists.

### fork by installed apps

An installed app, its helpers and its background tasks **may `fork`**
([processes-and-threads.md](../kernel/processes-and-threads.md#fork)), unless they have a restriction level or were
started without the right to start programs. It gives them nothing they do not have: the child is the same app,
of the same user, with the same manifest, grants, rights mask and right to generate code, and `execve` in it
follows the rule of every start (only a helper of the own package). The child goes on running code the parent has
in memory, including code a JIT made. What it costs the system is memory and task slots, as starting helpers
does: a child has a `mem_max` of its own, so a limit on the parent does not bound the sum.

### What an app sees of other processes

The files of `/proc` are generated when they are opened, for the process that opens them. A **confined** process
(`proc_confined()` in `include/proc.h`: not a system program, and loaded from below `/data/apps/`, so an
installed app, its helpers and its background tasks) is told of its own app's processes **of the same user**
only (`proc_may_see()`). System programs (Task Manager, the shell's commands, System Settings), kernel tasks and
programs run by their path from anywhere else are told of all, as before. No permission lifts this.

| File | A confined process gets |
|---|---|
| `/proc/procs` | the header and the lines of its own processes |
| `/proc/tasks` | the header and the tasks of its own processes: no kernel task, no idle task |
| `/proc/services` | the system's and the users' services, and its own app's background tasks ([services.md](../system/services.md)); this one also holds for a program run by its path |
| `/proc/reset` | the reason of the last reset, without the crash record and the notes, which name programs |
| `/proc/audio` | the device and gain lines, and its own recorders and streams |
| `/proc/hardware`, `/proc/modules`, `/proc/gpudesktop` | nothing: opening it fails with -EACCES, also for a restricted process. The list of devices and what the GPU can do help to recognise a machine |

The other files (`clock`, `cpuinfo`, `cpus`, `meminfo`, `mounts`, `syslog`, `uptime`, `version`, `watchdog`)
name no program and are the same for everybody; `cpus` and `meminfo` are totals of the whole machine. Calls
that take a process id tell a confined process nothing about others: `kill` of a process that is not its child is
refused before the number is looked up.

What still tells an app something about others: `sysinfo` counts the running tasks; `C3_launch`, with "Open
other apps", succeeds only for a program that exists; "All files" opens `/var/log/messages`, where apps are
named.

### Path rule

`sbx_core_path(app, uid, abs, home, write)` in `sdk/kernel/sandbox_core.c`, in this order:

1. the grant store (`/etc/sandbox.db*`), the keychain vault (`/data/keyapp`), the
   [codec folder](#the-codec-folder) (`/data/codecs`, its libraries excepted), the Trash of any user on any
   volume (a path component `.trash`, or one starting with `.Trash-`), writing under `/data/apps`: **never**.
   (Trashing a file is a system call of its own, `C3_trash`, [trash.md](../system/trash.md); no path rule opens the Trash
   to apps.)
2. the app's own data folder `<home>/.appdata/<id>/`: allowed.
3. any other `.appdata` folder (another app's, another user's): **never**.
4. reading `/data/apps/<own id>/`: allowed.
5. `/dev`; reading `/proc`, `/bin`, `/system`: allowed. Reading a [system library](#system-libraries) that is the
   system's is allowed before any of these rules are asked.
6. **`/etc`: never**, for reading and writing, except reading `/etc/timezone` and `/etc/hostname`. It holds
   the accounts (`passwd`, `group`), password hashes (`shadow`), the SSH host key and server configuration
   (`ssh/`), the stored settings (`settings.conf`, which includes keys an app may not reach through the
   settings calls), start-up scripts (`inittab`, `rc`, `profile`, `crontab`), the firewall rules and the
   package source. New files there are closed by default.
7. **writing outside the home folder of the app's own user: never** (other volumes under `/mnt` and `/media`
   excepted). Nothing under `/system`, `/data`, `/var`, `/tmp`, another user's home or any other system folder
   is writable by a sandboxed app, whatever was granted.
8. **hidden entries at the top of the home folder (`<home>/.*`): never**, for reading and writing. They steer
   the system or other programs: `.ssh/authorized_keys` lets someone sign in, `.apps/` holds development
   builds (identities), and a shell start-up file would run commands. Hidden files deeper down are ordinary.
9. All files granted: allowed.
10. inside `<home>/Documents`, `Downloads` or `Desktop`: needs that folder's permission if the manifest lists
    it, otherwise All files.
11. everything else: needs All files.

The Unix permission bits are checked afterwards by the filesystem as for everyone: the sandbox only ever
takes access away.

**Folders above an app's own ones.** SQLite, `realpath()` and many libraries `lstat` every folder of a path
before they use it. So the stat calls (`newfstatat`, `statx`) answer for a folder that lies above the app's data
folder `<home>/.appdata/<id>` or its program folder `/data/apps/<id>`: `/`, the folders down to the home folder,
`<home>/.appdata`, `/data` and `/data/apps` (`sbx_core_ancestor`). This is the one thing the rules above do not
decide, and it gives no more than this:

* type, owner, group, mode and file number. Size and times are 0 and the link count is 1, so nothing tells that
  something was added to or removed from such a folder. With a permission that opens the folder, `stat` gives all
  of it, as before;
* nothing else: opening, listing, `readlink`, `access`, `statfs` and `chdir` follow the rules above;
* only for a path written out in full. A path with `.` or `..`, a trailing slash, a link on the way or one
  relative to a folder descriptor is judged as before, so no answer depends on whether some other name exists;
* not for a process under a restriction level (the file server confined to its folders included) or without the
  files right.

`readlink` of these folders stays refused, so a C library `realpath()` that asks it of every component still
fails; `C3_realpath` asks for the place it ends at.

**Symbolic links** ([links-design.md](../system/links-design.md)). The rules above look at where a path leads, never at
the link: a link from an app's folder to a document needs the permission for the document, and one into a closed
place is refused. Two things are judged at the link's own place. `lstat` and `readlink` ask for that place. And
a link that lies in a place closed to every app (items 1 to 7, what no grant opens) is not followed at all
(`sbx_core_closed`). A path that cannot be resolved is checked as far as it goes before the error is told, so an
app does not learn what exists where it may not look.

### Second names of a file

A rule about paths cannot see that a file has two names. A program that kept a second name of a document inside
its data folder would still read and write it after the permission was taken back, or after the user threw it
away. So for every program in the sandbox, installed or run by its path (`sbx_core_link_ok()` and
`sbx_core_move_ok()` on resolved paths):

| Call | Refused |
|---|---|
| `linkat` | unless both names are inside the program's own data folder (`EPERM`) |
| `rename` | of anything from outside into the data folder (`EXDEV`) |
| `rename` | out of it: a file with more than one name, or any folder (`EXDEV`) |
| `rename` | of the data folder itself, or onto it (`EXDEV`) |

So only a file that was made in the data folder can get a second name, and no second name leaves it. `EXDEV` is
what a move to another volume answers: `mv` and libraries then copy, which gives a new file. A program that saves
by writing a temporary file and renaming it keeps the temporary file beside the target or in its data folder;
both directions of that still work for a file with one name. The rename check and the rename run under the VFS
"names" lock, which `linkat` takes too. System programs are not restricted.

### Files that are dragged

A user who drops a file on an app has chosen it, so the app may read that file without holding a permission for
its folder; nothing is stored or remembered. `proc/dnd_grant.c` implements both directions; `gui/dnd.c` decides
when it may be asked ([gui.md](../graphics/gui.md#drag-and-drop)): after a real drop by the input devices (injected input
cannot drop on a sandboxed app), with the drop's token, by the target's own program, run by the same user.

**A sandboxed target** gets one read-only descriptor for each dropped item (`win_drag_open()`) and the base
names. Refused:

* anything that is not a regular file: folders, links, devices;
* a path that is not the file system's own name for the file (a link in it, `.` or `..`);
* the places no grant opens (the [path rule](#path-rule)), and also all of `/etc`, `/data/apps`, `/proc` and
  `/dev` (`sbx_core_drop_closed()`), whoever offers them;
* for a sandboxed source, a file it may not read at the time of the open.

The file opened has to be the one that was checked (the same file number). The descriptor is closed on exec; it
can be neither written nor used to change mode or owner. `/proc/self/maps` of a sandboxed program names a
mapped file of the user by its last name only, so a mapping does not tell the path.

**A sandboxed source** may offer only regular files it can read now without a question (its own folders and the
user's grants; system and library folders do not count), outside the closed places above, and write too if the
drag allows a move. One file that fails refuses the whole drag. A system target gets the paths as checked when
the drag started.

Restricted processes (players, file servers, helpers without permissions), processes started without a right and
helpers of a package neither offer nor receive files.

### Paste by the user's own action

An app may take what the user pastes without holding `clipboard`. Only the display server sees the input devices,
so only it decides that a paste happened, never from what an app says and never from injected input
(`gui/compositor.c`, `paste_allow`):

* Ctrl+V, Ctrl+Shift+V, Leader+V or Shift+Insert, pressed on the focused window, after the keymap; a repeat of a held key
  does not count;
* a pick in the [clipboard history](../ui/text-input.md#clipboard-history);
* choosing a menu bar item that the app declared as its **paste item** (third field `p`, `sdk/include/win.h`). The
  system writes "Paste" on it itself. An open menu that has such an item, before or after, closes on any change
  of the app's menus, and a dimmed item cannot be chosen. The toolkit declares every item named "Paste" this way
  (`sdk/rust/meokit/src/menumodel.rs`).

What it gives is one read of the content that was on the clipboard at that moment, to the program that owns that
window, within one second (`PASTE_MS`) and while the window keeps the focus. It **ends at once** with a focus change,
a lock, a sign-out or a dialog of the system (the administrator dialog, a confirmation, the hand-off question, a
trusted prompt, the shutdown panel; the clipboard history too): it does not come back when that is gone again
(`paste_end`). A change of the clipboard also leaves nothing to read. `C3_clip_size` may be asked until
the read; `C3_clip_get` takes the paste. It also works after the user chose "Deny" for `clipboard`: "Deny" means
no reading on the app's own initiative. Masked and restricted processes get nothing from a paste. Every other read
needs the permission as before, checked in `proc/sys_c3.c`.

`C3_clip_has` (no permission) tells the focused window only **whether** there is text, so that enabling "Paste" in
a menu never raises a question.

Limits:

* A text field's right-click menu is drawn by the app inside its own window. The display server sees the clicks but
  not what they were on, and an app could draw "OK" where it says it drew "Paste", or report a menu that was never
  there. So a click in a window grants nothing, and that "Paste" asks for the `clipboard` permission (and does nothing
  after "Deny"). It stays so until the system draws this menu itself.
* An app that binds Ctrl+V or Shift+Insert to something else still receives the text: the user pressed paste in it.
* A paste that the app handles more than a second late finds nothing.

### A file the user picks

A sandboxed app opens one file of the user's choice without any files permission: `meokit::chooser::choose_open`,
or `file_pick()` in C ([filepick.h](../../sdk/include/filepick.h)). The user picks in the system's file chooser, and the
app gets a **read-only descriptor and the base name**, never a path. Nothing is stored: the right is the
descriptor. Saving works the same way with `choose_save` or a `C3_PICK_SAVE` request, described below.

```mermaid
sequenceDiagram
    participant A as App
    participant D as Display server (gui/filepick.c)
    participant C as filechooser (system, trusted window)
    A->>D: C3_file_pick(window, filter)
    D->>D: focused window, one real unused press
    D->>C: started by the kernel: "filechooser pick"
    C->>D: C3_file_pick_info, then C3_file_pick_attach(its window)
    C->>D: C3_file_pick_answer(descriptor, or -1)
    D-->>A: WIN_EV_FILE_PICKED (button 1: chosen, 0: cancelled)
    A->>D: C3_file_pick_take(window)
    D-->>A: descriptor and base name
```

* **Asking** takes the same moment as a hand-off: the window has the focus and got a click or key press within a
  second that nothing has used, the session is active and no question of the system is up (`-EPERM` otherwise).
  A window that is itself a dialog, or has one, cannot ask. One dialog at a time (`-EBUSY`). Restricted, masked and helper processes, and programs running outside their
  loader, are refused. `file_pick_cancel(window, request)` takes that request back, and no newer one.
* **The dialog** comes only while it is still expected: it is refused when the chooser takes more than 5 seconds,
  when the user has pressed a key or a button since, or when another window has had the focus. A chooser that puts
  up no window within 10 seconds is ended. While the dialog stands, its window cannot be minimised.
* **It shows** the app's name as the permission prompts show it ("Open for PickBox"), which is the name the
  package gives itself. Its window is a trusted one
  over the asking window: it gets no injected input, nothing covers it, and while it is up no other window takes
  the keyboard. A question the dialog asks of its own ("Replace …?", a new folder's name) has the keyboard until it
  is answered. The app chooses no start folder. Its filter only narrows the list ("All files" stays in the list)
  and only its endings are passed on: the dialog words them itself (`*.srt *.vtt`).
* **The answer** is a descriptor the chooser opened for reading, so the app gets the file that was chosen there,
  whatever happens to the name. The kernel takes a regular file only, opened read-only. When the app fetches it,
  a file from the places a dropped file may not come from (`perm_drop_closed()`) is refused, and so is one that
  has been removed. The descriptor closes on exec, and the file's times, mode and owner cannot be changed by it.
* **No link is followed** (`chooser::pick_open`): a file that is a symbolic link, or is reached through one, is
  refused, and so are pipes and devices. An app cannot make a second name for a file it may not read: a sandboxed
  program links only inside its own data folder ([second names](#second-names-of-a-file)).
* **Every other end is a cancel**: Cancel, Esc, the close button, a chooser that ends or is killed (noticed
  within a second), a lock, a log out, a sign-in, and shutting down or restarting. The window that asked gets the
  event in each case. When that window or its program goes, the chooser is ended.
* **Limits:** one file. A name that is not valid UTF-8 cannot be opened, as in the chooser of system apps, whose
  list holds names as text.

**Saving.** The user chooses a folder and a name in the Save form of the same dialog ("Save for PickBox"; the app
only suggests a name). A suggestion must read as what it is: UTF-8 of at most 128 bytes without `/`, `..`, a
leading dot, control, invisible or text direction characters, or two spaces in a row (`-EINVAL`); the user may type
any name a file can have. A file that is there is replaced only after the dialog asked. The chooser checks that no
link leads to the name and hands the path to the kernel, which gives the app an empty **new file beside it**,
readable and writable through the descriptor and, by its mode, by its owner only. `Choice::saving` (C:
`file_pick_commit`) writes it to stable storage, gives it the mode of the file it replaces (a new one: `0644`; the
owner and group are the old file's from the start) and renames it over the name in one step, then closes the
descriptor. Until then the old file is untouched. A discard, a close of the last descriptor or the end of the
process removes the new file and frees its place. A commit refuses a name in the closed places, a new file that is
no longer at its name (`-ENOENT`), a folder that has appeared at the chosen name, and with `-EEXIST` a file the
user was not asked about; the save then stays as it was. Only when the rename worked and the sync after it failed
is the error returned with the save over and the descriptor closed.

A commit with nothing written leaves an empty file, so an app must not commit after a failed write.

Limits of saving: a power cut or a crash of the system can leave `.<name>.<n>.part` beside the file. A commit is no
seal: a duplicate of the descriptor made before it (`dup`, or a helper's) and a writable shared mapping of the file
still change the saved file, and `/proc/self/maps` of a mapping of it names its path. At most 8 saves wait for a
commit at a time, over all apps. No choice of formats yet.

## The first-use prompt

A process that uses an undecided permission waits inside its system call while the kernel puts the question to
the user. The question is shown by **permd**, a system app, in a window of its own that the asking app cannot
draw into or click. The kernel starts permd when there is a question and permd ends a few seconds after the
last one: no process and no memory while nobody asks. "Allow" and "Deny" are stored at once; closing the window
refuses this one call and asks again next time.

* **Only an app with a window may raise a prompt.** A process without one (a background task, a command
  line tool) is refused at once and the permission stays undecided.
* The prompt is shown only while a display runs and the session is active (`session_state() == SESSION_ACTIVE`).
  Otherwise the call is refused and the permission stays **undecided**: never allowed, and asked again at the
  next use after unlocking.
* One question on the screen at a time; up to 8 wait in order (`sbx_pq_*` in `sdk/kernel/sandbox_core.c`). An app
  holds at most one place per user. When others wait, an unanswered question gives way after 30 seconds; with
  nobody waiting permd closes it after 110 seconds (the kernel's own limit is two minutes), which counts as
  closing the window. Either way it ends **undecided**: never allowed, never recorded as denied. After two
  questions in a row that the kernel ended unanswered the app is not asked about again for five minutes, or
  until it has a new process (its calls are refused meanwhile). A full queue refuses at once. A question whose
  asker ended is dropped. No lock is held while the user thinks.
* permd is started only from the read-only system image, by its full path there (`/system/apps/permd`), never
  through a name search: no package, installed app or file called `permd` can take its place. A process counts
  as the prompt app only if the loader marked it as a system app with that id.
* A question is shown only to the user it is about, only while that user is the one at
  the screen (`session_uid()`). When the asking app ends, the screen is locked, the user logs out or another
  user takes the screen, the question is withdrawn, permd closes its window and the permission stays
  undecided. Log out closes permd's window like every other window of the session.
* The prompt shows the question `"Allow <name> to <what the permission lets it do>?"` with the app's name (at
  most 31 bytes, no control characters; from the installer's `pkg.info`) **and, in a row of its own, its id**,
  which the system sets and the app cannot choose: a name can imitate another app, an id cannot. Left of it the
  icon the package came with (a fixed-size record the kernel checked), or a tile with a letter. The buttons are
  "Deny" and "Allow", both plain, neither the default: Enter does not allow.
* permd runs as root, whoever asks: the asking user's own shell cannot end it while its question is on the
  screen (ending it would only refuse that user's own request, but it should not be that easy). Root can end a
  prompt that hangs; the next question starts a new one, up to three times per question.
* To raise a live prompt from a script (an image built with `SANDBOX_DEMO=1`, a display): `sandbox install
  sandboxdemo demo Sandbox Demo`, then `demo ask documents &`. permd is up when `/proc/procs` lists it; the
  command prints `allowed` or `denied` when the prompt was answered or given up.
* The buttons of the prompt do nothing for the first 500 ms (`ARM_MS` in `permd.rs`), so a prompt that appears
  under the user's clicking or typing is not answered by accident.
* **Injected input cannot answer it.** Before its first frame permd marks the window as trusted (`ui.trust()`,
  `win_set_trusted()`, system processes only) and asks nothing if it cannot: injected events never reach a
  trusted window, and it stays above ordinary windows ([gui.md](../graphics/gui.md)). Events from injected input carry
  `WIN_EV_INJECTED` in the `mods` byte of `struct win_event`. The display server asks
  `win_caller_is_system()` and `win_inject_allowed()` (`kernel/sandbox.c`).
* *Planned:* the Privacy pane ignores injected clicks and keys on its switches. System Settings is not a trusted
  window, and the pane does not look at the mark today.

## System Settings > Privacy

One "App permissions" panel (`rust/c3apps/src/apps/privacy.rs`): the sandboxed apps on the left, and for the
selected app a row per permission it asks for and the system enforces, with an `Ask | Allow | Deny` control,
**for the signed-in user** (the user System Settings runs as). A choice takes effect at the next call of a
running app. "Reset all permissions" (`C3_sbx_reset_all`) forgets the user's answers for every app. A "Remote
access" panel holds the [Developer switch](#developer-tools) and the [remote development](#remote-development) switch. There is no view by permission and no
origin label (the origin is in `AppInfo::origin` for windows that want it). System apps are not listed: they have
no switches. Records of programs that are gone are listed so that their decisions can be reset. Only System
Settings (`prefs`) may change grants; the kernel checks the caller's identity.

On the local console, root has the same controls (a remote session, root included, may only `list`: grants are
changed by the person at the machine; `on_console()` in `kernel/sandbox.c`): `sandbox list [user] |
allow|deny|ask <app> <permission> [user] | reset <app> [user] | reset-all <user> | forget <id> | purge <id>`
and, for the caller's own [Developer switch](#developer-tools), `sandbox developer [on|off]`
(without a user: the caller). `sandbox install <system app> <id> [name]` copies a program of the system image to
`/data/apps/<id>/` as a stand-in for the installer (tests, demos).

### Remote development

The rule for screenshots and injected input from outside: the "Remote development" switch of the Privacy pane
is on (setting `privacy.remote_dev`, default on), somebody is signed in, the screen is not locked (a screenshot
is allowed behind a locked screen, see [above](#app-origin-and-restricted-permissions)) and `uid` is the user
signed in on the screen. `win_screenshot_allowed()` and `win_inject_allowed()` apply it, and
`bool sbx_remote_allowed(int uid, int what)` (`what` = `SBX_SCREEN` or `SBX_INPUT`) asks it for other callers.
*Planned:* the screenshot and input commands of the remote agent ([sdk-design.md](../sdk/sdk-design.md)); nothing calls
`sbx_remote_allowed()` yet.

The remote tool gets no grants of its own: a development build is a loose program, denied by default and
prompted like any app, and `sandbox allow` is refused in a remote session.

## Restricted processes

A restricted process can make the calls of one table (`proc/restrict.c`) and no others. It is a second gate in
front of the permissions above: `syscall_dispatch()` looks at it first, **before** the exception for system
apps, and answers `-EPERM` without asking the sandbox, so no prompt or dialog ever appears. The level is kept
in the process (`proc->restrict_level`), is set once and is never changed or removed. A new system call is
closed to restricted processes until it is added to the table.

There is a third level, [server](#the-server-level), for a program that serves files to the network.

A helper of an installed app can also be started with a **rights mask** (no files, network, windows or spawning),
which is checked in the same table: [helpers.md](../packages/helpers.md).

| Level | How a process gets it | For |
|---|---|---|
| compute | started with `C3_SPAWN_NO_PERMS` ([syscall-design.md](../kernel/syscall-design.md)) | a helper that decodes data it is handed |
| player | calls `C3_sbx_restrict(C3_RESTRICT_PLAYER)` itself | a media player: its windows, its sound, its file |

The two are different sets, not steps of one ladder: a helper cannot ask to become a player.

### The server level

`C3_sbx_confine(const struct c3_confine *)` (`sdk/include/confine.h`, `proc/confine.c`): a **system app running as
root** becomes an ordinary account and keeps only what a file server needs, on files below at most 8 folders,
each read-only or read-write. For good: a second call, and any other restriction, is refused. Its one user is
the sharing server ([sharing.md](../network/sharing.md)).

| The call | |
|---|---|
| is refused (`-EPERM`) | for a program that is not a system app, not root, or restricted already |
| is refused (`-EINVAL`) | for uid or gid 0, a uid without an account, no folder or more than 8 |
| is refused (`-EINVAL`) | for a folder that is not below the account's home (the home itself and every system folder included), relative, not a folder, or reached through a link or `..` |
| is refused (`-EINVAL`) | for two folders of which one is the other or lies in it |
| is refused (`-EBUSY`) | with another thread, shared memory, memory both writable and executable, or a descriptor above 2 that is not a socket |
| changes | uid and gid; descriptors 0 to 2 are closed (reading ends, writing is discarded) |
| does not change | read-only mappings made before the call, of files anywhere, stay readable: a server maps nothing it would not show before it confines itself |

**Left** (`proc/restrict.c`): memory without `PROT_EXEC` and no file mapping; reading, writing and closing
descriptors, `ppoll`; `accept`, `recv`, `send` without an address, `setsockopt`, `shutdown`; `openat`,
`newfstatat`, `getdents64`, `mknodat`, `mkdirat`, `unlinkat`, `renameat`, `statfs`, `fsync`, `ftruncate`; time, random
numbers, the log; `net_info`, and the server's two calls of [sharing.md](../network/sharing.md). **No** new socket,
`connect`, `ioctl`, signal, thread or program. Everything else answers `-EPERM`.

**Paths** are checked where every path is (`path_allowed()` in `proc/syscall.c`), on the resolved path, with
renames held off as for any call: it must lie below one of the folders, have no name that starts with a dot
below it, and for a write lie in a read-write folder and not be the folder itself. A rename stays within one
folder (`-EXDEV`). Reading a folder leaves out the names that start with a dot. The file system follows **no** symbolic link for such a process, so a link swapped in
between the check and the use gives an error and not another file. `/proc/self` is refused too.

### The player level

A program opens what it needs, restricts itself, and only then reads the first byte of the data it does not
trust. A decoder taken over by a crafted file then reaches the screen area and the speaker the program already
had, the file it was playing, and nothing else.

```rust
sandbox::restrict_player() -> Result<(), i32>          // sdk/rust/meokit/src/sandbox.rs, with an example
```

```c
long C3_sbx_restrict(int level);                       /* level = C3_RESTRICT_PLAYER */
int  sbx_restrict_player(void);                        /* sdk/user/lib/sandbox.c */
```

Returns 0 (also when the process is a player already), `-EINVAL` for another level, `-EBUSY` when a descriptor
is open that a player may not keep, a memory file is mapped writable, or the process has more than one thread
(nothing has changed then).

The one exception is a [codec reader](#the-codec-folder): it keeps writable mappings of memory files (never of a
file that writes back). It closes the descriptor first, which is refused like any memory file's. Whoever shares the
memory with it treats what it finds there as untrusted: that is what a taken-over decoder writes.

**Descriptors at the time of the call** (`proc_fds_seal()` in `proc/proc.c`):

| Descriptor | The call |
|---|---|
| a file opened for reading only | keeps it |
| either end of a pipe | keeps it: a player talks to an unrestricted front process over one pipe each way. A pipe carries bytes only, so no descriptor can be passed through it, and a player cannot make new ones |
| `/dev/dsp` opened with `O_WRONLY` | keeps it |
| the terminal (standard input, output, error of a program started from a shell, and duplicates) | **closes it**: reading returns the end, writing is discarded. The numbers stay taken |
| the empty input and discarded output of a spawned program | keeps them |
| a file open for writing, a folder, a socket, a pseudo-terminal, `/dev/mixer`, `/dev/dsp` open for reading (recording) or `/dev/dsp-monitor`, a device file of the registry (`fs/devfile.c`) even when open for reading only, the window descriptor of `C3_win_fd`, an `eventfd2` counter, and any kind added later | **refuses** (`-EBUSY`) |

A new kind of descriptor is refused until it gives its `struct fdops` a `keep` function.

**What still works**

| | Calls |
|---|---|
| windows it already has | `C3_win_present`, `C3_win_wait` (events), `C3_win_surface` and `C3_win_surface_scaled` (the new pixels after a resize, the second with their interface size: [ui-scale.md](../graphics/ui-scale.md); a process with a level only, a masked one does not have the second), `C3_win_close`, `C3_win_ctl` operations 2 (what has the keyboard), 5 (size and place), 11 (present a part), 17 (hide the pointer while full screen) and 19 (present and ask for a frame answer) and 20 to 23 (a second buffer of the window: [frame-timing.md](../graphics/frame-timing.md)), `C3_win_set_fullscreen` |
| waiting | `ppoll` on the descriptors it has. Window events have no descriptor here (see below): use `C3_win_wait` |
| descriptors it has | `read`, `readv`, `pread64`, `lseek`, `fstat`, `write`, `writev`, `fcntl`, `close`; `ioctl` with `FIONBIO` and the playback requests of `/dev/dsp`, among them `C3_DSP_GETOUTPUT` (whether the sound comes out: one word), not `GETISPACE`, nothing of the mixer |
| memory | `brk`, `mmap` of anonymous memory and of a memfd it holds, `mprotect`, all without `PROT_EXEC`, `munmap`, `madvise`. **No file is mapped**, not even privately one it may `read` (`mmap` answers `-EPERM`); what it had mapped before the call stays, and it may hold no mapping that can write a file (`-EBUSY`) |
| itself | `getpid` and the like, `futex`, `set_tls`, `sched_yield`, `umask`, signal handlers and masks, resource limits, `uname`, `exit`; `C3_sbx_restrict` again; `C3_batch` (each call in it is checked by itself) |
| threads ([below](#threads)) | `clone` with the flags of a thread, `set_tid_address`, `set_robust_list`, `sched_getaffinity`; at most 8 threads |
| time and numbers | the clock and sleep calls, `C3_time_format`, `getrandom` |
| the system log | `C3_log`, rate limited as for an installed app, also for a system app (a panic message still arrives) |

**Everything else is refused**: opening or looking at any path, a new window, moving, resizing or raising a
window, frameless, chip-less, over-another and trusted windows, the window's title and menus, the clipboard,
notifications, launching and spawning, new pipes, `dup`, `C3_win_fd` and `eventfd2` (a window descriptor or
counter opened before the call makes it `-EBUSY`), sending signals (to itself too: end with `exit`), sockets,
settings (reading too), system management, every `C3_sbx_*` call but this one, and every call not listed above.

**The window stays the user's.** Its frame still resizes, maximizes and minimizes it: the program gets the
events (`WIN_EV_RESIZE`, `WIN_EV_FOCUS`, ...), maps the new pixels with `win_surface` and draws. So the window
must be made resizable, titled and given its menus **before** the call. A program that uses the toolkit
(`ui::run`) restricts itself inside its first frame or a later one; `restrict_player()` keeps the theme it has at
that moment, because settings cannot be read afterwards.

**Events carry no data a player did not already have**: typed characters and keys are what the user types into
the window, a menu event is an index, and there is no event that carries clipboard or file content. Ctrl+V
arrives as a key; reading the clipboard is refused.

**Full screen** is the one change of its window a player may make: `C3_win_set_fullscreen(id, on)`, for a window it
already has. Every rule of entering (a real press within the last second, the focus, no prompt, not locked) is
checked by the display server, which also ends full screen by itself ([gui.md, "Full screen"](../graphics/gui.md#full-screen)).

A launch with an argument is never handed to a restricted instance of a single-instance app
([apps.md, "One instance"](../apps/apps.md#one-instance)): it could not take what it is given.

### Threads

The level is the process's, so it covers every thread. A program can restrict itself **only while it has one
thread** (`-EBUSY` otherwise): no other thread can then open a descriptor, map a memfd or be inside a system
call while the checks are made and the level takes effect (`sys_sbx_restrict()`, `proc/sys_restrict.c`).
A thread that has ended is cleaned up a little after `pthread_join()` has returned. The call waits for that
(`proc_wait_alone()`, `proc/thread.c`), so it can follow the join directly; `C3_sbx_confine` and `C3_drop_gpu` do
the same.

**A player makes threads of its own process**, at most 8 with the first one (`PROC_THREADS_RESTRICTED` in
`include/proc.h`; a further `clone` answers `-EAGAIN`, and an ended thread counts until it has been cleaned up).
`clone` makes a thread or nothing ([syscall-design.md](../kernel/syscall-design.md#threads)): `fork`, `vfork` and `execve`
answer `-EPERM`, and `clone3` answers `-ENOSYS`. The level is the process's and nothing keeps a copy per thread, so
a new thread is under it from its first instruction. The rules of the table read only the registers of the
calling thread, which no other thread can change.

```mermaid
sequenceDiagram
    participant M as First thread
    participant K as Kernel
    participant T as New thread
    M->>K: C3_sbx_restrict (alone, else -EBUSY)
    K->>K: proc->restrict_level = player
    M->>K: clone (thread flags, 8 at most)
    K->>T: start
    T->>K: any call
    K->>T: checked against proc->restrict_level
```

A helper with a rights mask that restricts itself to the player level makes no threads: `clone` is not in the
mask's column of the table. The compute level makes none either. Programs make threads with the C library
([apps.md, "Threads of a program"](../apps/apps.md#threads-of-a-program)); `tgkill` stays refused, so a thread cannot
signal or cancel another thread of a player.

*Planned:* restricting a program that already has its threads, which needs the checks of `C3_sbx_restrict` to
hold against them.

### Planned: a narrower form with a folder

For the archive extractor and file previews: a strict level that keeps one folder open by path
(`dir_fd`), everything under it and nothing else. Not built.

## System calls

`0x1050`-`0x105F` (`sdk/include/sandbox.h`, `kernel/sandbox_sys.c`); C wrappers in `sdk/user/lib/sandbox.c`.

| Nr | Call | Who | Result |
|---|---|---|---|
| 0x1050 | `C3_sbx_status(perm)` | anyone | own standing: `SBX_DENY` 0, `SBX_ALLOW` 1, `SBX_ASK` 2 |
| 0x1051 | `C3_sbx_request(perm)` | anyone | like status, but asks the user if undecided: 0 or 1 |
| 0x1052 | `C3_sbx_apps(out, max)` | system apps | the app table (`struct sbx_app_info` per slot); number of slots |
| 0x1053 | `C3_sbx_set(app_id, perm, state)` | `prefs` | state `SBX_DENY` 0, `SBX_ALLOW` 1, or `SBX_ASK` 2 to forget that one answer; 0, `-ENOENT`, `-EINVAL` (not in the manifest) |
| 0x1054 | `C3_sbx_reset(app_id)` | `prefs` | forget the app's decisions |
| 0x1055 | `C3_sbx_query(app_id, perm)` | system apps | that app's standing: 0, 1 or 2; 0 for an unknown app |
| 0x1056 | `C3_sbx_request_for(app_id, perm)` | system apps | like query, but shows the prompt in that app's name: 0 or 1 |
| 0x1057 | `C3_sbx_prompt_wait(out, timeout_ms)` | `permd` | 1 = a question (`struct sbx_prompt`), 0 = none |
| 0x1058 | `C3_sbx_prompt_answer(serial, answer)` | `permd` | answer: 1 allow, 0 deny, -1 dismissed |
| 0x1059 | `C3_sbx_info(what, ...)` | anyone | `SBX_INFO_SELF`, `_VERSION`, `_APP_DIR`, `_HOME`; `_PROMPT_PENDING` (permd) |
| 0x105A | `C3_sbx_reset_all()` | `prefs` | forget every answer of the calling user, for all apps |
| 0x105B | `C3_sbx_restrict(level)` | anyone | give up all but [the player level](#the-player-level): 0, `-EINVAL`, `-EBUSY` (`proc/sys_restrict.c`) |
| 0x105F | `C3_sbx_developer(op)` | read: anyone; on, off: `prefs` | the [Developer switch](#developer-tools) of the caller's user: `SBX_DEV_GET` 1 or 0, `SBX_DEV_ON` (after consent), `SBX_DEV_OFF` |

Everyone else gets `-EACCES`. **The user is implied in every call: the user the caller runs as.** System
Settings therefore shows and changes the grants of the signed-in user, and the keychain app asks about its
peer as the user both run as.

## API

Rust, for apps (`sdk/rust/meokit/src/sandbox.rs`):

```rust
sandbox::status(Permission::Documents) -> Status      // Allowed / Denied / NotAsked, never asks
sandbox::request(Permission::Clipboard) -> bool       // asks if undecided
sandbox::data_dir() -> Option<String>                 // <home>/.appdata/<id>, created on first use
sandbox::home_dir() -> String
sandbox::is_sandboxed() -> bool
```

An app does not have to call any of these: using the system is enough, the first call that needs a permission
asks. For system apps: `sandbox::apps()`, `set`, `reset`, `version` (Settings), `prompt_wait`,
`prompt_pending`, `prompt_answer` (permd), and for services that guard something of their own:

```rust
sandbox::query("notes", Permission::KeychainOthers) -> Status     // the peer's standing
sandbox::request_for("notes", Permission::KeychainOthers) -> bool // prompt in the peer's name
```

C, for the kernel and other subsystems (`sdk/include/sandbox.h`; these trust their caller):

| Function | For |
|---|---|
| `void pkg_installed(const char *id)` | the installer, after every install or upgrade: reads the note of `/data/apps/<id>/app.elf` and `name=` from `pkg.info` itself. An upgrade keeps the grants, minus permissions the new manifest no longer declares. Ids that fail `sbx_id_ok` or name a system app are ignored |
| `int sbx_register(id, name, cmd, notes, len, from_system_image)` | the same from bytes already in memory |
| `int pkg_removed(const char *id)` | the installer, for a real removal only: forget the app's grants of every user. 0 when they are gone from memory and the store on disk says the same (also when there was nothing to remove), a negative `VE_*` code if the store could not be written; the grants are gone from memory either way, and a later call (for example from `pkg_boot()` after an interrupted removal) writes again. An upgrade signed by another key is refused by the installer, not turned into a removal |
| `int sbx_appdata_retire(const char *id)` | the installer, when an id changed hands (at boot, `pkg_boot`: a system update ships a program named like an installed package; at install: another signer installs an id whose old data was kept): for every user, `<home>/.appdata/<id>` is renamed to `<home>/.appdata/.retired-<id>-<n>` (first free n), so the new owner of the id does not inherit the old one's data; the grants of that id are deleted for every user and the watchers told. 0 also when nothing was there; a negative `VE_*` code if a rename failed for some user (the others are still done). No session or display needed. No sandboxed app reaches retired data (it is "another `.appdata` folder") |
| `int sbx_appdata_purge(const char *id)` | the installer's purge: remove `<home>/.appdata/<id>/` of every user; 0 or a `VE_*` code, `VE_INVAL` for an id that is not a folder name. Removal alone keeps user data. Also removes the retired folders of exactly that id (`.retired-<id>-<digits>`) |
| `int sbx_query(const char *app_id, int uid, int perm)` | kernel-side services: `SBX_ALLOW` / `SBX_DENY` / `SBX_ASK` for that user, never shows a prompt (the service manager treats anything but `SBX_ALLOW` as off) |
| `int sbx_request_for(const char *app_id, int uid, int perm)` | the same, but puts an undecided permission to the user |
| `int sbx_set(int app, int uid, int perm, bool allow)`, `int sbx_reset(int app, int uid)`, `int sbx_app_info(int index, int uid, out)` | Settings-like kernel code; `app` from `sbx_find(id)` |
| `int sbx_on_change(cb)` with `cb(const char *app_id, int uid, int perm, bool allowed)`, `uint32_t sbx_version()` | the service manager (audio polls `sbx_version()`): called after a user's grant changed (switch, prompt answer, reset, an upgrade that asks for less, removal of the app: then `allowed` = false for each grant that went away). Task context, no sandbox lock held; it may call `sbx_query()` and take its own locks, and must be short. Two quick changes may arrive in either order: read the standing again with `sbx_query()`. Loading the store at boot is not a change. `sbx_version()` is the generation counter to poll. Up to 8 subscribers (`SBX_MAX_WATCHERS`) |
| `bool sbx_remote_allowed(uid, what)` | the [remote development](#remote-development) commands (*Planned*) |
| `sbx_manifest_parse`, `sbx_note_find`, `sbx_id_ok`, `sbx_by_key`, `sbx_describe` | the standalone parser and names (`sdk/kernel/sandbox_core.c`) |

Adding a permission: append to `enum sbx_perm` and to `descs[]` in `sdk/kernel/sandbox_core.c`, to `Permission`
in `sandbox.rs`, and, if a system call class should require it, add the class to `include/perm.h` and to
`class_to_perm` in `kernel/sandbox.c`.

## Sandbox Demo

`sandboxdemo` shows the sandbox at work and is the probe of the tests. It is **not in the normal system image**:
only an image built with `make SANDBOX_DEMO=1` contains it (the QEMU test builds one for itself). There it is a
system app;
`sandbox install sandboxdemo demo Sandbox Demo` makes a sandboxed copy that runs as `demo`. With arguments it
performs one operation without a window and exits with 0 or 1 (`demo read /etc/passwd`, see
`rust/c3apps/src/apps/sandboxdemo.rs`).

**Locking** (several cores: [smp.md](../kernel/smp.md)).

* **The tables** (apps, grants, the question queue, all in `sdk/kernel/sandbox_core.c`) are touched only inside
  `TABLE_LOCK()` .. `TABLE_UNLOCK()` in `kernel/sandbox.c`: interrupts masked, which on several cores is the
  one kernel lock. Table work only: no sleep, file access, `kprintf` or call into another module inside (the
  clock, the login code's session hooks and the system image are asked before the section; the one exception
  is reading the task table). A
  permission check on the system call path costs one such section around one lookup (for a path: a handful of
  string comparisons). Readers therefore never see a slot half written or reused under them. The longest
  section copies the records for saving (at most 128, a plain copy); it happens only when a grant changes.
* **The task table** is read in the same kind of section where the sandbox needs it (is the prompt app
  running, does a loose program have another process). This relies on the process layer clearing a task's
  `proc` pointer under the kernel lock before it frees the record.
* **`store_lock`** (a recursive mutex) serializes writing the grant file, so that the newest state is the one
  that lands. It is held across the disk write and by nothing else; no check waits for it.
* **Order:** `store_lock`, then the VFS's own lock inside the file calls; a table section is always innermost
  and never contains another lock. Nothing is held while the user thinks about a prompt, while a file is read
  (manifests, `pkg.info`) or while the installer is asked about a signer.
* **The prompt:** which question is shown, for which app and under which name is read in one section and
  remembered; an answer counts only if it carries the number of that question, the question is still the first
  in the queue, and app, user and permission are unchanged. Question numbers are never those of a waiting
  question.
* **Change subscribers** (`sbx_on_change`) are never called inside a table section. The section only notes
  what changed, in a batch of 8 that belongs to the calling task; the subscribers are called afterwards with
  no lock held. An operation that changes more (reset all, removing an app many users have granted) stops
  when the batch is full, the batch is delivered, and the operation is called again (`MUTATE()` in
  `kernel/sandbox.c`, `SBX_E_AGAIN` in the core), so nothing goes unreported.
* **Saving** copies the raw records inside a section (`sbx_core_snapshot`); the store image and its checksum
  are made outside (`sbx_core_format`).

**Architectures.** The sandbox is built only where apps are user processes (ARM64 today; `PROC_SRCS` in the
Makefile). On amd64 apps still run inside the kernel as a temporary fallback: the sandbox is not built
there, every app is the system, and **nothing in this document protects anything on amd64** until the process
layer exists there.

## Open ends

| Item | State |
|---|---|
| **Notifications** | `notify_allowed()` in `gui/notify.c`, the check for kernel posters (alarms included), always answers true |
| **KeyApp** | `/data/keyapp` is closed to every sandboxed app; *Planned:* handing out other apps' secrets under `keychain-others` |
| **Packages** | the installer refuses ids starting with `file-` and `dev-` (loader-made ids) |
| **Loose program ids** | the loader derives `file-<hash>` from the path; an id that is not `sbx_id_ok` simply has no data folder |
| **Injected input, capture** | *Planned:* system calls for processes, remote agent commands, injected clicks ignored by the Privacy pane |
| **Development installs** | permission numbers reserved, nothing to guard yet |

## Tests

* `tools/sandbox-test.sh`: host unit tests of `sdk/kernel/sandbox_core.c` (manifest and note parsing, the table, the
  path rule, folders, the store with every single-bit error, who may capture the screen or inject input, and the
  jit declaration and its standing), with sanitizers where available. `perm_jit_allowed` itself (the restriction
  level, system apps) has no host test: **Planned** with the process work, in QEMU.
* `tools/sandbox-qemu-test.sh build-arm64`: builds the test image in `build-arm64-sandbox-test`, boots QEMU
  without a display and drives the console with real processes: denied without a grant, allowed after it, a
  system app never refused, `stat` alone on the folders above an app's own, separate folder permissions, what stays closed with "All files" (grant store,
  vault, programs, other apps' and other users' data), launch limits, loose programs, reboot persistence, a
  damaged store, forget and purge.
* `tests/cases/54_file_save.py`: saving through the same dialog: commit, replace, discard, a closed place, log out,
  the replace question's keyboard, the new file's mode, a folder at the name, a closed descriptor, bad suggestions
* `tests/cases/53_file_pick.py`: [a file the user picks](#a-file-the-user-picks) from an installed test app
  (`pickprobe`), driven by device input
* `tests/cases/45_show_in_files.py`: [Show in Files](#where-the-checks-happen) from an installed test app
  (`showprobe`): what is shown, what is refused, a second call for one click, a call long after the click, an app
  behind another window, a locked screen. The quoting of the path: `tools/test_showfile.c` (`tools/test-input.sh`).
* `make -C tests/host`: among others the table of the restricted levels (`tests/host/restrict_test.c`).
* `tools/restrict-qemu-test.py build-arm64`: a process (`user/tests/restricttest.c`) restricts itself and tries
  every system call number, what must be refused and what must still work; its window is then resized by the
  frame with the pointer. Minimizing is not exercised.
* `tools/paste-test.py BUILD`: [paste](#paste-by-the-users-own-action) from a sandboxed test app
  (`user/tests/pastetest.c`) with the real keyboard and pointer: what gives the content, once, and what does not,
  among it a dimmed "Paste", clicks in the app's window, and a dialog or the lock screen that came and went between
  the paste and the read. The labels a
  paste item gets: `tools/test_appmenu.c` (`tools/test-input.sh`).
* By hand with a display (QMP clicks): the prompt appears on first use and its answer is stored; a switch in
  Settings denies and allows a running app's next call. Not automated.
