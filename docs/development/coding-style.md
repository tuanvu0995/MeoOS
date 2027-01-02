# Coding and structure guide

The rules every change follows. They describe the code as it is written today; where the code and this guide
disagree, fix whichever is wrong in a change of its own.

**Principle:** MeoOS is meant to be complete, light, compact, stable and fast. When these conflict with a new
feature, they win. Prefer the smaller design, fixed limits over unbounded growth, and no code over unused code.

## 1. Hard rules

1. English only: code, comments, docs, commit messages, text on screen. (Test data may be in other languages
   when it tests exactly that, with a comment saying so.)
2. Kernel, drivers and the display server are C. Apps are Rust. No new C apps in `apps/`
   (that directory holds examples from before this rule).
3. Portable code never touches hardware directly: only through `include/hal.h` or a driver interface.
4. No new third-party code without a note in `docs/project/third-party-notes.md` and `NOTICE.md`.
5. Licences ([licensing.md](../project/licensing.md)): the system is under the GNU AGPL version 3 or later, SenFS is
   LGPL-2.1-or-later, the App SDK in `sdk/` is MIT. A file in `sdk/` never depends on a file of this repository. No licence
   headers in source files until one-line SPDX identifiers are added in one announced commit; no change to the
   licence files.
6. A change that alters behaviour updates the doc that describes it in the same commit (section 9).
7. The build has no warnings (`-Wall -Wextra`) and `make SOC=qemu-virt BUILD=<your build dir>` passes
   on the last commit of a branch before it is handed over.
8. Do not reformat code you are not changing. No drive-by renames or file moves: propose them first
   (they collide with other branches).

## 2. Layers and folders

Higher layers call lower ones, never the other way round. A lower layer reaches a higher one only through a
callback or a table the higher layer registered.

```
rust/c3apps/src/apps/      apps (Rust)
sdk/rust/meokit/src/*.rs       c3ui toolkit and safe wrappers over the kernel API (never uses c3apps)
--------------------------------------------------------------- C API: include/*.h
gui/                       display server, drawing library, notifications
shell/   net/              shell and commands; lwIP glue, network services
fs/                        VFS, /proc, /dev
kernel/                    scheduler, heap, init, users, settings, clock, updates, logging
lib/                       freestanding helpers: string, printf, SHA-256, CSPRNG, A/B state
--------------------------------------------------------------- include/hal.h, driver headers
drivers/                   device drivers usable on more than one machine (virtio, framebuffer)
arch/<arch>/               CPU: entry, MMU, traps, context switch
soc/<soc>/                 one machine: interrupt controller, timer, console, linker script, QEMU targets
```

| New code | Goes in |
|---|---|
| Something only one machine can use (address map, its interrupt controller) | `soc/<soc>/` |
| CPU-specific code | `arch/<arch>/` |
| A device driver | `drivers/` |
| Kernel service with no hardware and no network dependency | `kernel/` |
| Pure function library (no tasks, no VFS) | `lib/` |
| Anything that needs lwIP | `net/` |
| A shell command | `shell/cmd_<area>.c` (network commands: `net/cmd_net.c`) |
| A public C interface | `include/<name>.h`; private to one directory: a header in that directory |
| A GUI app or toolkit widget | `rust/c3apps/src/apps/<name>.rs`, `sdk/rust/meokit/src/ui.rs` |
| Host-side scripts and test tools | `tools/` |
| Vendored code (upstream sources) | `third_party/<name>/`; changes only through a script beside it, as in `third_party/symphonia/port.py` |

Keep one subject per file. When a file passes about 600 lines or a function about 80, split it along an
existing seam instead of adding to it. Generated files say at the top which tool generated them.

## 3. C style

Formatting (no formatter is configured; match the surrounding code):

- 4 spaces, no tabs (tabs only in Makefiles). LF line ends, no trailing spaces, newline at end of file.
- Lines up to 120 columns.
- Function braces on their own line; all other braces on the same line (`if (x) {`).
- A short guard may stay on one line: `if (!p) return -1;`. Trivial accessors may be one-line functions.
- `/* ... */` comments in `.c` and `.h`. `#pragma once` in every header.
- Includes: own project headers in quotes first (the most specific first), then third-party headers.
  Include what you use; `kernel.h` already brings `stdint.h`, `stddef.h`, `stdbool.h`, `stdarg.h`.

Naming:

- `lower_snake_case` for functions, variables, types; `UPPER_CASE` for macros and enum constants.
- Exported symbols carry the module prefix: `vfs_open`, `task_create`, `netdev_register`, `win_create`.
  HAL functions are `arch_*` and `platform_*`. Shell command functions are `cmd_<name>`.
- Everything not used outside its file is `static` and needs no prefix.
- `struct name` without typedef. Typedefs only for opaque handles and function pointer types that the public
  API already uses (`sem_t`, `mutex_t`, `irq_state_t`, `putc_fn`).
- Fixed-width integers (`uint32_t`) for hardware, on-disk and wire formats; `int` for counts, indexes, results.
- Limits are named constants next to the code that uses them (`MAX_TASKS`, `VPATH_MAX`), with a comment
  giving the unit.

Files:

- Every `.c` and `.h` starts with a comment that says what the file is for and anything a reader must know
  before changing it (locking, who calls it, limits). No author, date or licence lines.
- Public declarations live in exactly one header. Do not repeat `extern` or prototype lines in `.c` files;
  add the declaration to the right header instead.
- File state is grouped in one `static struct` or a few `static` variables at the top.

Errors:

- Functions that can fail return `int`: `0` (or a count, id or descriptor `>= 0`) on success, negative on
  failure. File and system-call style interfaces return negative errno values (`VE_*` in `include/vfs.h`).
  Interfaces with their own codes define them next to the prototype.
- Predicates return `bool`. Allocators return `NULL`.
- Check every allocation and every result that can fail. Release what was acquired on every exit path.
- Never trust input from outside the kernel (network, files, user arguments): check lengths before copying;
  use `strlcpy` and `ksnprintf`, never `strcpy` or unbounded formatting.
- The kernel does not panic for a recoverable error. A fault in a task ends that task (`task_fault`).
- Shell commands print `name: message` to their tty, return `USAGE` for a wrong call, `0` on success and
  non-zero on failure. Kernel log lines start with a tag: `[sched]`, `[net]`, `[fs]`.

Concurrency:

- Preemptive, on several cores: code with interrupts on runs at the same time as code on other cores.
  The rules are in [smp.md](../kernel/smp.md#rules-for-kernel-code).
- Data shared with an interrupt handler is protected with
  `irq_state_t f = arch_irq_save(); ... arch_irq_restore(f);` held for a few instructions only. It masks
  interrupts and takes the one kernel lock, so other cores wait for the whole section.
- Data shared between tasks uses a `sem_t` or `struct rmutex` (`include/ksync.h`). Never wait for one with
  interrupts masked or in an interrupt handler.
- Interrupt handlers do no work beyond acknowledging the device and waking a task (`sem_post`).
- Never busy-wait in a task: sleep or wait on a semaphore.

Memory and performance:

- No floating point in the kernel (it is built with `-mgeneral-regs-only`).
- No allocation in per-frame, per-packet or per-interrupt paths; allocate once at start-up.
- Large buffers are `static` or heap memory, not stack (default task stack is 8 KB).
- Kernel-lifetime allocations use `kmalloc_owner(n, OWNER_KERNEL)`; plain `kmalloc` memory belongs to the
  calling task and is freed when it ends.

## 4. Rust style

- `#![no_std]` with `extern crate alloc` wherever the app allows it.
- Dependencies are avoided by default: every one costs size, build time and review. An external crate, or a
  C/C++ library used from a Rust app, may be added when it comes with all four of:
  1. a stated reason, as a comment next to the dependency in `Cargo.toml` (what it is for, and why writing
     the code here would be worse);
  2. a pinned version, with `Cargo.lock` committed;
  3. a size figure: what it adds to the binary or system image, measured and written in the commit message
     and in the feature's doc;
  4. an entry in [third-party-notes.md](../project/third-party-notes.md) and in `NOTICE.md` (component, where, licence).

  No approval per library is needed; the notes are what gets reviewed. Today `c3apps` on `main` has no
  dependencies (`Cargo.lock` lists only the crate itself).
- `unsafe` and `extern "C"` declarations stay in the binding modules (`sys.rs`, `gfx.rs`, `fs.rs`, `net.rs`,
  `settings.rs`, `notify.rs`, `alarm.rs`, `random.rs`, `appicon.rs`). Apps and widgets use the safe wrappers. A new kernel call gets a
  safe wrapper there first.
- rustfmt layout with a line width of 120, but do not run `cargo fmt` over files you are not changing
  (the existing files are not fully formatted; a whole-crate reformat is listed in `docs/project/code-audit.md`).
- Standard Rust naming. Each module starts with a `//!` comment; public items have `///` comments.
- Fallible wrappers return `Result` or `Option`, never a raw negative integer. Apps do not `unwrap()` on
  anything that depends on files, the network or user input.
- An app is `pub fn main(args: Vec<String>)` in its own file, describes its interface inside
  `ui::run(...)`, and keeps its state in local variables (see `docs/ui/ui-guide.md`).
- Colors and metrics come from `ui::theme`; do not hard-code colors that must follow dark mode or the accent.

## 5. How to add things

**A device driver**

1. `drivers/<name>.c` with a header comment: device, transport, polled or interrupt driven, the QEMU option
   that provides it. Interface in `drivers/<name>.h` (or the subsystem header it implements).
2. Implement an existing interface where one exists: `struct blockdev` (`include/hal.h`) for storage,
   `struct netdev` (`include/netdev.h`, `docs/drivers/netif.md`) for network links. Do not call lwIP, the VFS or the
   display server from a driver.
3. Probe at start-up and return "not present" quietly; the system must boot without the device.
4. Machine constants (addresses, interrupt numbers) come from `soc/<soc>/soc.h`. Hook the driver up in
   `soc/<soc>/platform.c` (`platform_rootdev`, `platform_net_start`, `platform_entropy`, `platform_irq`).
   A network, input, USB class or sound driver ends with `DRIVER()` instead (`include/driver.h`) and can be a
   module (`docs/drivers/driver-modules.md`).
5. Document it in `docs/drivers/overview.md` and add the QEMU device to `soc/<soc>/soc.mk` if it needs one.

**A kernel API function or system call**

- A function for kernel code: add the prototype to the owning header in `include/`, implement it, and
  document it in that subsystem's doc.
- A function for apps is a system call (`docs/kernel/syscall-design.md`): a handler registered with `SYSCALL()`, a
  wrapper with the kernel function's name and prototype in `user/lib`, then a safe Rust wrapper in the binding
  module. Linux arm64 numbers and layouts for calls that Linux has; MeoOS-specific calls take numbers from
  `0x1000` upwards in the block of their subsystem (the registry table in that doc); results are negative
  errno values; the kernel never dereferences a user pointer (copy in and out); every call checks permissions
  in the kernel, never in the app.

**A shell command**

1. `static int cmd_<name>(struct tty *t, int argc, char **argv)` in the `shell/cmd_<area>.c` that fits.
2. Add a row to that file's `struct cmd` table: name, usage, one-line help, function, flags (`CMD_ROOT`).
3. A new table must be declared in `include/shell.h` and listed in `tables[]` in `shell/shell.c`.
4. Document it in `docs/system/shell.md`.

**A GUI app (Rust)**

A new system app is a folder that edits no other file: [app-layout.md](app-layout.md). The steps below describe
the older apps that are not in folders yet.

1. `rust/c3apps/src/apps/<name>.rs` with `pub fn main(args: Vec<String>)`.
2. `pub mod <name>;` in `rust/c3apps/src/apps/mod.rs`.
3. `rust/c3apps/src/bin/<name>.rs` with `meokit::app!(c3apps::apps::<name>::main);` (the program).
4. If users should find it among the first apps: a row in `start_apps[]`
   (the Start menu) in `gui/compositor.c` with its name in `rust/c3apps/src/app_names.rs`.
5. Add it to the app table in `docs/ui/ui-guide.md`.

**A setting and a System Settings pane**

1. A setting is a `group.name` key. If it needs a default or a range, add a row to `defs[]` in
   `kernel/settings.c` and to the table in `docs/system/settings.md`.
2. Code reads it with `setting_get_int/str` (C) or `settings::get_*` (Rust) and reacts to
   `settings_version()` changing; do not cache a value forever.
3. A pane is an entry in `PANES` and a `match` arm in `rust/c3apps/src/apps/prefs.rs`. A pane with more
   than a few controls gets its own function (as `network_pane`). A pane shows only what works: no controls
   without a driver or service behind them.

**A background service**: for a system service, a command plus a row in `svc_builtins[]`
(`kernel/svc_file.c`), or `SERVICE(name, help)` in C for the default "start at boot, always restart"; on a
running system, a file in `/etc/services.d` (`docs/system/services.md`). A service sleeps when idle and survives a
missing device or network. A service that listens on a port keeps a `struct net_listener`
(`net/net.h`).

## 6. Build system

- `Makefile` holds what every target shares; `arch/<arch>/arch.mk` the compiler flags and `RUST_TARGET`;
  `soc/<soc>/soc.mk` the toolchain prefix, linker script and run targets.
- Sources are found by wildcard per directory: a new `.c` file in an existing directory needs no Makefile
  change. A new directory is added to `SRCS` in `Makefile`.
- Always build into your own directory: `make SOC=qemu-virt BUILD=build-<name>`. Never commit build output.
- Host tools are Python 3 with the standard library only (`sdk/tools/genfont.py`, run by hand, needs Pillow).

## 7. Tests

- A branch is checked in QEMU before it is handed over: it boots to the shell, and the features it touches work.
- Host-side checks live in `tools/` (`tools/audio-test.sh`, `tools/update-test.py`, `tools/ssh-test.py`); a
  test runner is being built on the `tests` branch. New features add a check there when one is practical.
- Use host ports in your assigned range when starting QEMU, and stop only the QEMU you started.

## 8. Commits and branches

- Commit rarely: see the commit rules in `CONTRIBUTING.md`.
- One subject per commit. Messages and branch names follow
  [Commit messages](../../CONTRIBUTING.md#commit-messages) and
  [Branches and tags](../../CONTRIBUTING.md#branches-and-tags).
- Work in a worktree on your own branch; rebase onto `main` before it is merged. No history rewriting
  on shared branches. See `CONTRIBUTING.md`.

## 9. What each change must document

Whoever changes behaviour, an interface or a structure updates the page that describes it, and its diagram, in
the same feature, before asking for a merge. The first table says what to write by kind of change, the second
which page belongs to which source.

| Change | Update |
|---|---|
| New or changed public function in `include/` | the comment at its prototype, and the subsystem doc |
| New driver | `docs/drivers/overview.md`, QEMU options in `docs/platforms/arm64-qemu.md` if any |
| New shell command or option | `docs/system/shell.md` |
| New app, widget or toolkit behaviour | `docs/ui/ui-guide.md` |
| New setting key or pane | `docs/system/settings.md` |
| New file format, on-disk layout or protocol | the subsystem doc, with the exact layout |
| New limit or changed limit | the constant's comment and the doc that quotes it |
| Moved or renamed file | every doc and comment that names the path (`grep -rn` the old path) |
| New doc file | the folder of its subject under `docs/`, and a line in `docs/README.md` |
| Something designed but not built | marked **Planned** in the doc, never described as working |

Docs are written from the code, state limits and what is not implemented, and contain no personal names,
e-mail addresses or private network addresses.

### Which page describes which source

One row per folder or file; where several rows match a path, the longest one counts. A change in a row's path
belongs with a change to (at least one of) its pages, diagrams included. A row with "no page yet" has nothing
to update; write the page when you know the area, and change the row. [tools/docmap.py](../../tools/docmap.py)
reads this table.

<!-- doc-map begin -->
| Source | Page |
|---|---|
| `.github/` | [CONTRIBUTING.md](../../CONTRIBUTING.md) |
| `Makefile` | [build.md](build.md) |
| `apps/` | [apps.md](../apps/apps.md) |
| `arch/` | [arch-porting.md](arch-porting.md), [porting.md](porting.md) |
| `arch/arm64/` | [arm64-qemu.md](../platforms/arm64-qemu.md), [arch-porting.md](arch-porting.md) |
| `arch/x86_64/` | [amd64-qemu.md](../platforms/amd64-qemu.md), [arch-porting.md](arch-porting.md) |
| `arch/arm64/start.S` | [arm64-qemu.md](../platforms/arm64-qemu.md), [arch-porting.md](arch-porting.md), [kernel/system-call-path.md](../kernel/system-call-path.md), [kernel/boot.md](../kernel/boot.md), [kernel/interrupts-and-drivers.md](../kernel/interrupts-and-drivers.md) |
| `arch/arm64/trap.c` | [arm64-qemu.md](../platforms/arm64-qemu.md), [arch-porting.md](arch-porting.md), [kernel/system-call-path.md](../kernel/system-call-path.md), [kernel/interrupts-and-drivers.md](../kernel/interrupts-and-drivers.md), [kernel/signals.md](../kernel/signals.md) |
| `arch/arm64/mmu.c` | [arm64-qemu.md](../platforms/arm64-qemu.md), [arch-porting.md](arch-porting.md), [kernel/memory-and-exec.md](../kernel/memory-and-exec.md) |
| `arch/arm64/signal.c` | [arm64-qemu.md](../platforms/arm64-qemu.md), [kernel/signals.md](../kernel/signals.md) |
| `audio/` | [audio-design.md](../system/audio-design.md) |
| `drivers/` | [drivers.md](../drivers/overview.md) |
| `drivers/vgpu*` | [virtio-gpu.md](../graphics/virtio-gpu.md), [drivers.md](../drivers/overview.md) |
| `drivers/display*` | [display-interface.md](../graphics/display-interface.md) |
| `drivers/intel/` | [intel-gpu-design.md](../graphics/intel-gpu-design.md), [intel-render-design.md](../graphics/intel-render-design.md), [drivers.md](../drivers/overview.md) |
| `drivers/video/` | [display-interface.md](../graphics/display-interface.md), [drivers.md](../drivers/overview.md) |
| `drivers/usb/` | [usb.md](../drivers/usb.md) |
| `lib/espfs.c`, `lib/installwrite.c`, `arch/x86_64/slotload.c` | [installer-design.md](../system/installer-design.md) |
| `lib/diskreport.c`, `lib/diskseen.c` | [disks-design.md](../system/disks-design.md) |
| `drivers/storage/`, `lib/diskscan.c` | [internal-disks.md](../drivers/internal-disks.md), [drivers.md](../drivers/overview.md) |
| `drivers/vblk.c` | [drivers.md](../drivers/overview.md), [kernel/interrupts-and-drivers.md](../kernel/interrupts-and-drivers.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `fs/` | [filesystem.md](../system/filesystem.md) |
| `fs/senfs_drv.c` | [../senfs/docs/senfs-driver.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-driver.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `fs/fsnotify.c` | [filesystem.md](../system/filesystem.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `fs/locks.c` | [filesystem.md](../system/filesystem.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `proc/filelock.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `proc/inotify.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `fs/vfs.c` | [filesystem.md](../system/filesystem.md), [kernel/vfs-and-senfs.md](../kernel/vfs-and-senfs.md) |
| `gui/` | [gui.md](../graphics/gui.md) |
| `gui/notify*` | [notifications.md](../ui/notifications.md) |
| `gui/handoff*`, `proc/sys_handoff.c` | [handoff.md](../apps/handoff.md) |
| `gui/filepick*`, `proc/sys_filepick.c`, `sdk/include/filepick.h` | [sandbox-design.md](../security/sandbox-design.md) |
| `gui/switcher*`, `gui/winswitch*` | [window-switcher.md](../ui/window-switcher.md), [design-system.md](../ui/design-system.md) |
| `gui/privsign*` | [privacy-indicator.md](../ui/privacy-indicator.md) |
| `gui/session.c` | [login-lock.md](../ui/login-lock.md) |
| `gui/setup.c` | [login-lock.md](../ui/login-lock.md) |
| `gui/splash*` | [boot-screen.md](../ui/boot-screen.md) |
| `gui/inputmethod.c` | [text-input.md](../ui/text-input.md) |
| `gui/compositor.c` | [gui.md](../graphics/gui.md), [kernel/compositor-and-windows.md](../kernel/compositor-and-windows.md), [kernel/boot.md](../kernel/boot.md) |
| `gui/evqueue.c` | [gui.md](../graphics/gui.md), [kernel/compositor-and-windows.md](../kernel/compositor-and-windows.md) |
| `include/` | no page yet |
| `sdk/include/c3os_syscall.h` | [syscall-design.md](../kernel/syscall-design.md) |
| `include/hal.h` | [porting.md](porting.md) |
| `sdk/include/win.h` | [gui.md](../graphics/gui.md) |
| `sdk/include/settings.h` | [settings.md](../system/settings.md) |
| `sdk/include/pkg.h` | [packages.md](../packages/packages.md) |
| `sdk/include/notify.h` | [notifications.md](../ui/notifications.md) |
| `include/privacy.h` | [privacy-indicator.md](../ui/privacy-indicator.md) |
| `kernel/` | [kernel.md](../kernel/overview.md) |
| `languages/` | [packages.md](../packages/packages.md) |
| `kernel/camera*` | [camera-design.md](../apps/camera-design.md) |
| `proc/sys_cam.c` | [camera-design.md](../apps/camera-design.md), [syscall-design.md](../kernel/syscall-design.md) |
| `kernel/firmware.c`, `proc/sys_firmware.c`, `lib/firmware_name.c` | [firmware.md](../drivers/firmware.md), [syscall-design.md](../kernel/syscall-design.md) |
| `sdk/include/camera.h` | [camera-design.md](../apps/camera-design.md) |
| `kernel/alarm.c` | [alarms.md](../system/alarms.md) |
| `kernel/cacerts.c`, `lib/ca_data.S` | [https.md](../network/https.md) |
| `kernel/clock.c` | [time.md](../system/time.md) |
| `kernel/cron.c` | [time.md](../system/time.md) |
| `kernel/pkg*` | [packages.md](../packages/packages.md) |
| `kernel/privacy.c` | [privacy-indicator.md](../ui/privacy-indicator.md) |
| `kernel/sandbox*` | [sandbox-design.md](../security/sandbox-design.md), [kernel/sandbox-checks.md](../kernel/sandbox-checks.md) |
| `kernel/settings.c` | [settings.md](../system/settings.md) |
| `kernel/smp*` | [smp.md](../kernel/smp.md), [kernel/scheduler.md](../kernel/scheduler.md) |
| `kernel/svc*` | [services.md](../system/services.md) |
| `kernel/update.c` | [updates.md](../system/updates.md) |
| `kernel/users.c` | [login-lock.md](../ui/login-lock.md) |
| `kernel/watchdog.c` | [reliability.md](../system/reliability.md) |
| `kernel/crashrec.c` | [reliability.md](../system/reliability.md) |
| `kernel/main.c` | [kernel.md](../kernel/overview.md), [kernel/boot.md](../kernel/boot.md) |
| `kernel/init.c` | [kernel.md](../kernel/overview.md), [kernel/boot.md](../kernel/boot.md) |
| `kernel/irqstat.c` | [kernel/scheduler.md](../kernel/scheduler.md#counting-what-wakes-the-cores), [shell.md](../system/shell.md) |
| `kernel/schedstat.c` | [kernel/scheduler.md](../kernel/scheduler.md#measuring-smoothness) |
| `kernel/sched.c` | [kernel.md](../kernel/overview.md), [kernel/scheduler.md](../kernel/scheduler.md), [kernel/processes-and-threads.md](../kernel/processes-and-threads.md), [kernel/futex-and-waiting.md](../kernel/futex-and-waiting.md) |
| `kernel/ksync.c` | [kernel.md](../kernel/overview.md), [kernel/futex-and-waiting.md](../kernel/futex-and-waiting.md) |
| `kernel/poll.c` | [kernel.md](../kernel/overview.md), [kernel/futex-and-waiting.md](../kernel/futex-and-waiting.md) |
| `kernel/pipe.c` | [kernel.md](../kernel/overview.md), [kernel/pipes-and-sockets.md](../kernel/pipes-and-sockets.md) |
| `kernel/heap.c` | [kernel.md](../kernel/overview.md), [kernel/memory-and-exec.md](../kernel/memory-and-exec.md) |
| `lib/` | no page yet |
| `lib/ab.c` | [updates.md](../system/updates.md) |
| `lib/wifi/`, `lib/aes.c`, `include/wifi*.h`, `include/aes.h`, `kernel/wifi.c`, `drivers/wifi/` | [wifi.md](../drivers/wifi.md) |
| `lib/bt/`, `include/bt*.h`, `include/bluetooth.h`, `kernel/bluetooth.c`, `drivers/usb/usb_bt.c` | [bluetooth.md](../drivers/bluetooth.md) |
| `lib/ssh/` | [ssh-client-design.md](../network/ssh-client-design.md) |
| `lib/tz*` | [clock.md](../apps/clock.md) |
| `net/` | [network.md](../network/network.md) |
| `net/netdev*` | [netif.md](../drivers/netif.md) |
| `net/share.c` | [sharing.md](../network/sharing.md) |
| `rust/c3apps/src/share/` | [sharing.md](../network/sharing.md) |
| `proc/confine.c` | [sandbox-design.md](../security/sandbox-design.md) |
| `drivers/e1000e*` | [e1000e.md](../drivers/e1000e.md) |
| `net/firewall.c` | [firewall.md](../network/firewall.md) |
| `net/fw*` | [firewall.md](../network/firewall.md) |
| `net/ntp.c` | [time.md](../system/time.md) |
| `net/scp.c` | [scp.md](../network/scp.md) |
| `net/sshd*` | [ssh.md](../network/ssh.md), [ssh-security.md](../security/ssh-security.md) |
| `net/net_syscalls.c` | [network.md](../network/network.md), [kernel/pipes-and-sockets.md](../kernel/pipes-and-sockets.md), [kernel/sandbox-checks.md](../kernel/sandbox-checks.md) |
| `net/netsock.c` | [network.md](../network/network.md), [kernel/pipes-and-sockets.md](../kernel/pipes-and-sockets.md) |
| `proc/` | [syscall-design.md](../kernel/syscall-design.md) |
| `proc/gpu*` | [gpu-device.md](../graphics/gpu-device.md) |
| `proc/composer.c` | [gpu-compositor.md](../graphics/gpu-compositor.md) |
| `proc/syscall.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/system-call-path.md](../kernel/system-call-path.md), [kernel/sandbox-checks.md](../kernel/sandbox-checks.md) |
| `proc/umem.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/system-call-path.md](../kernel/system-call-path.md), [kernel/memory-and-exec.md](../kernel/memory-and-exec.md) |
| `proc/page.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/memory-and-exec.md](../kernel/memory-and-exec.md) |
| `proc/memfd.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/memory-and-exec.md](../kernel/memory-and-exec.md) |
| `proc/sysupdate.c` | [app-kernel-split.md](../system/app-kernel-split.md) |
| `proc/exec.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/processes-and-threads.md](../kernel/processes-and-threads.md), [kernel/memory-and-exec.md](../kernel/memory-and-exec.md) |
| `proc/proc.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/processes-and-threads.md](../kernel/processes-and-threads.md) |
| `proc/spawn.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/processes-and-threads.md](../kernel/processes-and-threads.md), [kernel/pipes-and-sockets.md](../kernel/pipes-and-sockets.md) |
| `proc/thread.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/processes-and-threads.md](../kernel/processes-and-threads.md) |
| `proc/signal.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/signals.md](../kernel/signals.md) |
| `proc/futex.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/futex-and-waiting.md](../kernel/futex-and-waiting.md) |
| `proc/poll.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/futex-and-waiting.md](../kernel/futex-and-waiting.md) |
| `proc/epoll.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/futex-and-waiting.md](../kernel/futex-and-waiting.md) |
| `proc/unix*` | [syscall-design.md](../kernel/syscall-design.md), [kernel/pipes-and-sockets.md](../kernel/pipes-and-sockets.md) |
| `proc/sockmsg.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/pipes-and-sockets.md](../kernel/pipes-and-sockets.md) |
| `proc/restrict.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/sandbox-checks.md](../kernel/sandbox-checks.md) |
| `proc/sys_c3.c` | [syscall-design.md](../kernel/syscall-design.md), [kernel/compositor-and-windows.md](../kernel/compositor-and-windows.md) |
| `rust/c3apps/` | [rust-apps.md](../apps/rust-apps.md), [ui-guide.md](../ui/ui-guide.md) |
| `sdk/rust/meokit/` | [ui-guide.md](../ui/ui-guide.md), [rust-apps.md](../apps/rust-apps.md) |
| `rust/searchcore/`, `rust/textfold/` | [search.md](../ui/search.md) |
| `rust/archive/` | [archives.md](../apps/archives.md) |
| `rust/audiodec/` | [audio-decoding.md](../apps/audio-decoding.md) |
| `rust/c3apps/src/bin/calculator/` | [calculator.md](../apps/calculator.md) |
| `rust/c3apps/src/bin/calendar/` | [calendar.md](../apps/calendar.md) |
| `rust/calcore/` | [calendar.md](../apps/calendar.md) |
| `rust/c3apps/src/bin/contacts/` | [contacts.md](../apps/contacts.md) |
| `rust/c3audio/` | [audio-design.md](../system/audio-design.md), [rust-apps.md](../apps/rust-apps.md) |
| `rust/c3container/` | [media-containers.md](../apps/media-containers.md) |
| `rust/c3pixel/` | [images.md](../apps/images.md) |
| `rust/c3video/` | [video.md](../apps/video.md) |
| `rust/capture-core/` | [capture-design.md](../apps/capture-design.md) |
| `rust/videoenc/` | [capture-design.md](../apps/capture-design.md) |
| `rust/fpprobe/` | no page yet |
| `rust/keyvault/` | [keyapp-design.md](../security/keyapp-design.md) |
| `rust/music/` | [music.md](../apps/music.md) |
| `rust/musiccore/` | [music.md](../apps/music.md) |
| `rust/photos-core/` | [images.md](../apps/images.md) |
| `rust/pkg-samples/` | [packages.md](../packages/packages.md) |
| `rust/playcheck/` | no page yet |
| `rust/song-helper/` | [audio-decoding.md](../apps/audio-decoding.md), [music.md](../apps/music.md) |
| `rust/songfile/` | [audio-decoding.md](../apps/audio-decoding.md), [music.md](../apps/music.md) |
| `rust/thumbs*` | [images.md](../apps/images.md) |
| `rust/video/` | [video.md](../apps/video.md) |
| `rust/video-core/` | [video.md](../apps/video.md) |
| `rust/video-decoder/` | [video.md](../apps/video.md) |
| `rust/video-thumbs/` | [video-decoding.md](../apps/video-decoding.md) |
| `rust/videodec/` | [video-decoding.md](../apps/video-decoding.md) |
| `sdk/` | [sdk.md](../sdk/sdk.md), [sdk-api.md](../sdk/sdk-api.md), [meoapp.md](../sdk/meoapp.md), [package-conf.md](../sdk/package-conf.md), [permissions.md](../sdk/permissions.md) |
| `senfs/` | [senfs-design.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-design.md), [senfs-format.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-format.md), [senfs-tool.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-tool.md) |
| `shell/` | [shell.md](../system/shell.md), [shell-commands.md](../system/shell-commands.md) |
| `soc/qemu-virt/` | [arm64-qemu.md](../platforms/arm64-qemu.md) |
| `soc/qemu-virt/boot/` | [updates.md](../system/updates.md) |
| `soc/qemu-pc/` | [amd64-qemu.md](../platforms/amd64-qemu.md) |
| `soc/qemu-virt/platform.c` | [arm64-qemu.md](../platforms/arm64-qemu.md), [kernel/interrupts-and-drivers.md](../kernel/interrupts-and-drivers.md) |
| `tests/` | [testing.md](testing.md) |
| `third_party/` | [third-party-notes.md](../project/third-party-notes.md) |
| `tools/` | no page yet |
| `tools/anv/` | [intel-render-design.md](../graphics/intel-render-design.md) |
| `tools/c3pkg*` | [packages.md](../packages/packages.md) |
| `codecs/`, `tools/codecs-list.py` | [codecs.md](../packages/codecs.md) |
| `devtools/`, `tools/devtools-list.py`, `rust/software/src/devtools.rs` | [developer-tools.md](../packages/developer-tools.md) |
| `tools/venus/` | [gpu-device.md](../graphics/gpu-device.md) |
| `user/` | [apps.md](../apps/apps.md), [syscall-design.md](../kernel/syscall-design.md) |
| `user/lib/` | [apps.md](../apps/apps.md), [syscall-design.md](../kernel/syscall-design.md), [kernel/system-call-path.md](../kernel/system-call-path.md) |
| `user/arch/` | [apps.md](../apps/apps.md), [syscall-design.md](../kernel/syscall-design.md), [kernel/system-call-path.md](../kernel/system-call-path.md) |
<!-- doc-map end -->

### Diagrams

Draw with Mermaid blocks (` ```mermaid `) inside the Markdown page they explain: flowchart, state, sequence or
class diagrams. No image files for diagrams. One subject per diagram, small enough to read without scrolling,
with the names of the code (functions, types, states), so that a search finds the diagram when the code changes.
