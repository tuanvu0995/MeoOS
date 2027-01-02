# App, library and command layout

The goal: adding an app, a library or a shell command adds files and edits no shared one, so that branches stop
conflicting, without making the system slower or larger. Apps in a folder of their own are built (first step
below); the rest is **Planned**.

## An app folder

```
rust/c3apps/src/bin/<name>/
    main.rs        the program: #![no_std] #![no_main], fn run(args), meokit::app!(run);
    package.conf   the manifest of docs/packages/packages.md: id (= the folder name), name, version, glyph, icon
    icon.png       optional: the icon, a PNG strip (docs/packages/packages.md, "Icons")
    system         required, empty: this app runs without the sandbox (see "Rights")
    test-only      optional, empty: a test fixture, in the image and in the lists only with TESTS=1
    hidden         optional, empty: built like any app and in no list; the system starts it (quick search)
    *.rs           modules of this app only
```

`rust/c3apps/src/bin/sample/` is the example, a test fixture: `make ... TESTS=1` puts it in the image. The
manifest and icon are the ones the SDK uses, so an app can move between the system and a package.

```mermaid
flowchart LR
    F["bin/&lt;name&gt;/package.conf, icon.png"] --> G["tools/genapps.py"]
    G --> C["build/gen/discovered.c"]
    C --> S["display server: All apps, search, top bar glyph"]
    F --> M["tools/apps.mk, user/user.mk: build and put in the image"]
```

Without an icon (no `icon` key, or the file it names is missing, which the build notes) the app gets the
letter tile of `appicon_draw()`. The table is written to the build directory and never committed. An app
folder is listed in "All apps", after the fixed entries, in the order of the ids.

Removing or renaming a folder needs no clean: the lists and the image are made again without it (the old
`$(BUILD)/user/apps/<name>.elf` stays on disk, outside the image).

## Rights: what makes an app a system app

**The kernel** decides from one thing: where the program was loaded from. `set_identity()` in `proc/exec.c` sets
`proc->is_system` when the path is `/system/apps/<name>`, that is, when the program is linked into the kernel
image (`sysimg_find()`); the app id is then that file name. No id, table, signature or manifest entry takes part.
A system app is exempt from the permission checks (`proc/syscall.c` and the calls that test `is_system`): the
sandbox asks nothing and refuses it no permission. Restrictions of the process still hold for it: a restricted or
masked process gets `-EPERM` for every call outside `proc/restrict.c`'s table, and one started without the network
or the files is refused those, system app or not. A program from `/data/apps/` or any other file is never a system
app.

**The build** decides what is in the image: every file of `rust/c3apps/src/bin/`, the crates in `CRATE_APPS` and
the test programs (`user/user.mk`). So every app in the image, folder or not, has full system rights.

For folder apps this has to be said aloud: **a folder without a file named `system` stops the build**
(`tools/genapps.py`). An app that should have the normal sandbox is not put in the image; it is a package
([packages.md](../packages/packages.md)), installed under `/data/apps/`.

- Not covered: a single file `src/bin/<name>.rs` (the older layout), the crates in `CRATE_APPS` (`music`,
  `video`, and with `TESTS=1` the test crates) and the C test programs of `user/tests/` enter the image, and so are
  system apps, without a `system` file.
- **Not planned; it would need the owner's decision** (system apps need no sandbox): a sandboxed app inside the
  image. It would take a flag per program in the `sysapps` table (`struct sysapp` in `include/proc.h`, written by
  `tools/mksysimg.py`), read by `set_identity()` so that `is_system` is false while the app id stays the file name,
  and a review of everything that reads "in the image" as "system" (`proc/sys_alarm.c`, `kernel/pkg.c`).
- An app that reads untrusted files can already restrict itself: it gives the decoding to a helper started without
  permissions (`C3_SPAWN_NO_PERMS`), or, as a player, calls `C3_sbx_restrict()` on itself
  ([sandbox-design.md](../security/sandbox-design.md), "Restricted processes").

## Names

An app's id is its command name, so it must be free. `tools/genapps.py` stops the build, naming the folder and
what has the name, when

- the id is taken by a system or test program, an alias (`tar`, `zip`), a command, a shell builtin or keyword, a
  service, a word reserved for the system or the id of a sample package (`tools/appnames.py` reads these from the
  sources);
- the id starts with `dev-` or `file-`, or differs from the folder name;
- the display name is taken, ignoring case, by the Start menu, a system app of
  `sdk/kernel/pkg_format.c` or another folder.

`python3 tools/genapps_test.py` tests each case. Packages installed on a device are not known at build time; the
system's own always wins over them ([packages.md](../packages/packages.md)).

## What a dock or a pin list can ask

`discovered_find(id)` (`gui/discovered.h`) gives a folder app's name, id, glyph and icon; `appicon_draw()` draws
the icon; a folder app's `icon.png` is part of the system's icon art, found by `appicon_builtin(id)`. It returns 0 for the other apps, whose data is elsewhere today:

| Field | Folder app | Other system app |
|---|---|---|
| name | `discovered_find(id)->label` | `start_apps[]`, a `static` table in `gui/compositor.c` |
| icon | `appicon_builtin(id)` | `appicon_builtin(id)` |
| single instance | `proc_single_instance(id)` (both) | |
| order / default pin | none; ids are sorted | the order of `start_apps[]` and `pinned[]` |

Single instance is what the program declares in its ELF note (`meokit::app_manifest!(..., multiple_instances)`;
without it one instance). `package.conf` has an `instances` key, but the build of a system app does not read it.

The pin lists today are in `gui/compositor.c`: the `pinned` flag of `start_apps[]` (rows of the Start menu),
`pinned[]` (cells of the top bar), and `known[]` in `win_icon()` (glyphs). A folder app cannot be pinned, and
Its icon is the same everywhere: `appicon_builtin()` knows it.

## Known gaps

- No pinning of a folder app, and its icon is in "All apps" only (above).
- A new folder needs one full build before `ONLY=<name>` sees it everywhere.

## What adding something edits today

| Adding | Shared files edited |
|---|---|
| an app (before this layout) | `apps/mod.rs`, `apps/launcher.rs`, `gui/compositor.c` (`start_apps`, `win_icon`, `pinned`), `gui/appicons/` and the generated `gui/appicons.c`, `gui/rust_apps.c` and `kernel_apps.rs` (amd64), `sdk/kernel/pkg_format.c` (`system_apps`), `docs/ui/ui-guide.md` |
| a crate for an app | `rust/c3apps/Cargo.toml` and `Cargo.lock`, or `CRATE_APPS` in `user/user.mk` |
| code shared by apps (Rust) | `rust/c3apps/src/lib.rs` |
| a C file that apps link | `USER_SRCS` in `user/user.mk`, the list in [licensing.md](../project/licensing.md) |
| a shell command | its `shell/cmd_<area>.c` table, `docs/system/shell.md`; a new table also `include/shell.h` and `shell/shell.c` |
| a system call | `sdk/include/c3os_syscall.h` (or the subsystem's header), the registry in [syscall-design.md](../kernel/syscall-design.md), `user/lib`; the handler registers itself (`SYSCALL()`) |
| a setting or pane | `kernel/settings.c` (`defs[]`), `apps/prefs.rs` |
| any document | `docs/README.md` |

Of the 37 merges on the default branch at the time of writing, 17 had conflicts when replayed
(`git merge-tree`). Most often: `gui/compositor.c` (6), `apps/mod.rs` (4), `gui/rust_apps.c` (4),
`docs/platforms/arm64-qemu.md` (3), `rust/c3apps/src/lib.rs` (3).

## Plan

Each step is its own change, made when the branches that own its files are merged. The branch names are those
with commits not yet on the default branch (by patch id) when this was written; some may have landed in another
form.

| Step | What | Waits for |
|---|---|---|
| 1 (**built**) | App folders: discovery, name and rights checks | nothing |
| 1a (**built**) | Folder icons as PNG, in the full-color format | nothing |
| 2 | One file per shell command | `commands-lineedit`, `cmds-sed`, `archive-commands`, `services-s3-net`, `senfs-vfs`, `senfs-handover`, `ext4`, `fs-perf`, `packages`, `rtc`, `alarms-notify` |
| 3 | Libraries in folders | `alarms-notify`, `https`, `trash-files`, `calendar`, `capture`, `desktop` |
| 4 | The list of `CRATE_APPS` from the folders | `music-controls`, `video-preview` |
| 5 | Move existing apps, one commit each | `settings-restyle-batch`, `toolkit-render`, `ui-extra`, then the app's own branch (`keyapp`, `photos-app`, `pdf-app`, `archive-app`, `calendar`, `capture`, `desktop`) |
| 6 | Pinning and one lookup for all apps | the dock work; `app-lifecycle`, `animations` (`gui/compositor.c`) |

- **Step 2:** `shell/cmds/<name>.c`, registering its `struct cmd` in a linker section as `APP()` and `SYSCALL()`
  do. Commands stay built in: the same function call inside the shell's task, no program per command. `help` then
  has to sort, not rely on link order. `tools/appnames.py` follows.
- **Step 3:** new Rust code shared by apps is a crate (`rust/<name>/`) or a module in an app folder, not a line in
  `lib.rs`. New C code for apps and kernel goes in one folder that `user.mk` takes by wildcard and
  [licensing.md](../project/licensing.md) lists as a whole among the files
  the App SDK publishes. `sdk/rust/meokit` is one of them, system apps are not.
- **Step 5:** first those no branch is changing (`nettest`, `notifydemo`, `hellogui`), then the rest; `explorer`,
  `prefs`, `notes` and `photos` last. Then delete `start_apps[]`, `APPS`, `known[]` and the icon list, adding a
  `menu` order key to `package.conf` (`sdk/tools/c3pkg.py` has to accept it).
- Optional, last: split large shared files by topic (`compositor.c`).

**Icons.** A folder app ships `icon.png`, a square picture or a 184x64 strip that `sdk/tools/c3icon.py` turns into the
full-color format. The text format still converts, for packages that carry it.

## Performance

No inlining changes: kernel C is built with `-ffunction-sections` and `--gc-sections`, without link-time
optimisation, and small hot functions are `static inline` in headers; every Rust program is built with
`lto = true`. A folder app is compiled and linked as `src/bin/<name>.rs` programs are.

Measured in QEMU (ARM64, `-icount shift=1`), before and with the `sample` app:

| | Before | After |
|---|---|---|
| `c3os.elf` text, without the sample app | 8,715,008 | 8,715,232 |
| `c3os.elf` text, with it | | 8,854,496 (the program is 131,496 bytes, as `counter`) |
| drag a window, 5 open: display server CPU | 3.84 % | 3.80 % |
| `time sort` of 20,000 lines | 0.019 s | 0.019 s |
| `time help > /tmp/h`, median of 80 | 31 ms | 31 ms |

`tools/guiperf.py measure` showed no scenario outside the spread of its runs for display server CPU time. "All
apps" without the fixture is pixel for pixel the same before and after.

`time help`, 80 runs on each side (two boots of 40): median 31 ms to a file on both, means 32.3 ms before and
31.6 ms after, single runs from 28 to 76 ms. Writing to `/dev/null` it is under 1 ms. The time and its spread
are those of writing the file, not of the command.
