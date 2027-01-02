# AGENTS.md

Instructions for AI agents (and a fast orientation for people) working in this repository. Facts here are
checked against the code; details live in the linked docs and are not repeated.

## What this is

MeoOS is a small desktop OS written from scratch: C kernel, drivers and display server; Rust GUI toolkit and
apps. Two targets: ARM64 QEMU `virt` (the reference) and amd64 (`SOC=qemu-pc`: QEMU `q35`, also started on one
real PC, docs/platforms/pc-boot.md; docs/platforms/amd64-qemu.md).
Everything is linked into **one image**, on up to 8 cores on ARM64 (two by default) and 32 on amd64. The
kernel, drivers, display server and shell run in one address space at EL1; on ARM64 every app is a program
inside that image's read-only system image and runs as a **user process** (EL0, its own address space, system
calls). The same holds on amd64 (ring 3; docs/development/arch-porting.md, "User processes").
Default branch: `main`.

**Principle:** complete, light, compact, stable, fast. These win over adding features.

## Hard rules

1. **English only** in the repository: code, comments, docs, commit messages, text in the interface.
2. **No personal data** in files: no personal names, e-mail addresses, private IP addresses or home-directory
   paths. Examples use `<your-computer>`, `127.0.0.1` or QEMU's `10.0.2.x`.
3. **Licences.** Everything here is under the GNU AGPL version 3 or later, except SenFS (LGPL-2.1-or-later), the
   App SDK in `sdk/` (MIT) and third-party code, which keeps its own notices. Add no MIT mark or licence file of our
   own outside the submodules. A header or source that apps link or include belongs in the SDK repository, and
   nothing there depends on a file of this one ([docs/project/licensing.md](docs/project/licensing.md#the-app-sdk-sdk)). Do not add
   licence headers yet.
4. **Describe what exists.** Docs are written from the code. Anything not built is marked **Planned**.
5. **Docs change with code.** Whoever changes behaviour, an interface or a structure updates the matching
   page and its diagram in the same feature, before asking for a merge. Which page belongs to which folder:
   [docs/development/coding-style.md, "Which page describes which source"](docs/development/coding-style.md#which-page-describes-which-source);
   what to write: [section 9](docs/development/coding-style.md#9-what-each-change-must-document).
6. **Stay in your lane.** Work in your own worktree and branch. Do not touch other worktrees or branches, do
   not rewrite merged history, do not push unless asked.
7. **No wide reformatting, renames or interface changes inside a feature change.** Propose them (see
   [docs/project/code-audit.md](docs/project/code-audit.md)) and do them as their own change, coordinated with the owners.
8. **Kernel, drivers and display server are C; apps are Rust.** No new C apps in `apps/`.
9. **Dependencies are avoided by default** and need a reason, a pinned version, a size figure and a
   third-party entry: [docs/development/coding-style.md section 4](docs/development/coding-style.md#4-rust-style).
10. **Build into your own directory** and never commit build output. Use only your assigned host ports for QEMU
    and stop only the processes you started.
11. **Git config: never write the repository's config.** Read one key at a time with `git config --get <key>`;
    passing two arguments to `git config` writes.
12. **Commit rarely.** Work uncommitted until a part is finished and works, then make one commit with its tests
    and docs. A feature is usually 1 to 3 commits. 10 is the hard limit, not a target.
    Subjects are `type(scope): summary`, branches `type/short-name`: see
    [CONTRIBUTING.md](CONTRIBUTING.md#commit-messages).
13. **Clean up when the work is done.** Once it has landed, delete its logs, build folders and worktrees, to
    spare the disk. Remove a worktree without `--force` and a branch only with `git branch -d`; never remove one
    with uncommitted work, somebody else's, or anything that has no other copy and may still be needed.

The full rule set, with layering and style, is [docs/development/coding-style.md](docs/development/coding-style.md).

## Build, run, check

```sh
make SOC=qemu-virt BUILD=build-<name>                  # build; must finish without new warnings
make SOC=qemu-virt BUILD=build-<name> ONLY=<app>       # after one full build: rebuild one app only
make SOC=qemu-virt BUILD=build-<name> APPS_FROM=<dir>  # kernel work: reuse the programs built in <dir>
make SOC=qemu-virt BUILD=build-<name> qemu-nographic   # boot; serial console on stdio, Ctrl-A X quits
make SOC=qemu-virt BUILD=build-<name> qemu             # with the desktop window
make SOC=qemu-virt BUILD=build-<name> SSH_PORT=<p> HTTP_PORT=<p> qemu-nographic   # when ports 2222/8080 are taken
```

**Before every push run `make check`** ([docs/development/ci.md](docs/development/ci.md)): it type checks C and Rust without linking, in
seconds after its first run, so that CI is not used to find what your computer can.

Login is `root` with no password on a fresh disk. There is no unit-test command; a change is checked by
building and by booting QEMU and exercising the feature. Details and troubleshooting:
[docs/development/build.md](docs/development/build.md).

While working on an app use `ONLY=<app>`; do a full build before you hand the branch over
([docs/development/build.md, "Working on one app"](docs/development/build.md#working-on-one-app)).

## Layout facts

| Path | Content | Language |
|---|---|---|
| `arch/arm64/`, `arch/x86_64/` | entry, MMU, traps, context switch | C, assembly |
| `soc/qemu-virt/` | GIC, timer, UART, linker script, make fragments, stage loader in `boot/` | C |
| `soc/qemu-pc/` | amd64 PC: 8259, PIT, TSC, COM1, PCI host hook, linker script | C |
| `drivers/` | virtio blk/net/rng/input (transports in `bus/`), PCI core, ramfb, virtio-gpu | C |
| `kernel/` | scheduler, heap, init, apps, users, settings, clock, cron, updates, logs | C |
| `lib/` | string, printf, SHA-256, CSPRNG, A/B state, time zone table reader; `lib/ssh/`: the SSH library (`sdk/include/ssh.h`) | C |
| `fs/` | VFS, `/proc` | C |
| `sdk/` | the App SDK, a git submodule (its own repository, MIT): the app toolkit and C library, the headers of the system interface, shared helper code, `meoapp`, templates. The system builds from it; change it there | Rust, C, Python |
| `senfs/` | SenFS, a git submodule (its own repository): library, host tool, tests and docs; self-contained, includes nothing from outside; host-built with `make senfs-test` | C |
| `net/` | lwIP port, netdev layer, sshd, scp, httpd, ntp, firewall | C |
| `shell/` | shell, commands, vi | C |
| `gui/` | display server, gfx library, notifications | C |
| `proc/` | user processes: page pool, ELF loader, file descriptors, system calls, permission hooks | C |
| `user/` | what a program is linked with: the C library for apps (`libc3.a`), `crt0`, the app linker script; C test programs | C, assembly |
| `sdk/rust/meokit/src/` | what an app is built from: entry point, bindings (`sys fs gfx net settings notify alarm random sandbox ssh process`), time zone table reader (`tz`), toolkit (`ui.rs`, `editor.rs`) | Rust `no_std` |
| `rust/c3https/src/` | HTTPS for programs: TLS and an HTTP/1.1 client ([docs/network/https.md](docs/network/https.md)) | Rust `no_std` |
| `rust/c3apps/src/` | the system apps: `apps/`, one entry file per program in `bin/`, the `pty` binding | Rust `no_std` |
| `lara/` | Lara, the web browser (submodule of the development tree, its own repository, LGPL-2.1-or-later; <https://github.com/tuanvu0995/Lara>): its window and WebKit engine process; not in the image (`lara/docs/browser.md`) | Rust `std`; C with GLib and WPE WebKit |
| `include/` | public headers; `hal.h` is the hardware boundary | C |
| `rust/textfold/`, `rust/searchcore/` | host-tested libraries: the logic of quick search (docs/ui/search.md) and text without case and accents | Rust `no_std` |
| `rust/vcard/` | the contacts folder: vCard reading and writing, search, address lookup; used by Contacts and by programs outside this repository (docs/apps/vcard.md) | Rust `no_std`, `std` optional |
| `third_party/` | littlefs, lwIP, Monocypher, tzdata: vendored, do not edit | C, data |
| `rust/pkg-samples/` | a sample third-party app, shipped as a signed package | Rust `no_std` |
| `languages/` | the language packages of the system image, one folder each (docs/packages/packages.md) | data |
| `apps/` | `syslogd` and a few C example apps; new apps are Rust, do not add more | C |

Things that surprise newcomers:

- Sources are picked up by wildcard: a new `.c` file in an existing directory needs no Makefile change.
- `tools/ssh-host/` builds `lib/ssh/` as a program on the development computer and tests it against stock
  OpenSSH, together with the Rust SSH client on a stand-in for the system (`python3 tools/ssh-host/run.py`):
  the one part of the system that has tests without QEMU.
- An app is a user process and reaches the kernel only through system calls (`svc` from EL0; Linux arm64
  numbers, MeoOS's own from 0x1000). Shell commands and services are kernel tasks; `svc` from the kernel only
  means "yield". A function an app calls must exist in `user/lib` with the kernel function's name, on top of a
  system call: see [docs/apps/apps.md](docs/apps/apps.md) and [docs/kernel/syscall-design.md](docs/kernel/syscall-design.md).
- The kernel never dereferences a pointer that came from a process: `copy_from_user` / `copy_to_user`.
- No floating point anywhere: C is built with `-mgeneral-regs-only`, Rust for the soft-float target. The one
  exception is `sdk/user/lib/gfx_simd.c` (user space only): integer vector loops of the drawing library.
- There is no libc. `include/libc/` holds a few headers for third-party code; use `kernel.h` functions.
- In the kernel, `kmalloc` memory belongs to the calling task and is freed when the task ends; use
  `kmalloc_owner(n, OWNER_KERNEL)` for anything that must outlive it. In an app, `kmalloc` is the heap of
  its own process.
- Fixed limits: 128 tasks (kernel tasks and processes together; threads of processes have up to 896 more), one open file per 128 KB of RAM system-wide (64 to 4096) and 256 descriptors (up to 1024 when asked)
  per process, windows limited by memory only (a quarter of RAM for each app, docs/graphics/gui.md "How many windows"), one screen (800x600 by default), 128-byte paths. The kernel heap
  is 16 MB; the rest of RAM is the page pool of processes.
- Default task stack is 8 KB: no large arrays on the stack.
- Tasks run on several cores at once. `arch_irq_save()` is also the kernel lock; data shared between tasks
  needs a semaphore or an rmutex ([docs/kernel/smp.md](docs/kernel/smp.md)).
- Some comments still name old paths (`soc/qemu-virt/compositor.c` is now `gui/compositor.c`); the moves are
  listed in [docs/development/porting.md](docs/development/porting.md).

## Which doc for which task

| Task | Read first |
|---|---|
| Anything, first time | [README.md](README.md), [docs/architecture.md](docs/architecture.md), [docs/development/coding-style.md](docs/development/coding-style.md) |
| Scheduler, tasks, memory, traps, init, services | [docs/kernel/overview.md](docs/kernel/overview.md) |
| Locking, several cores, per-core data | [docs/kernel/smp.md](docs/kernel/smp.md) |
| A driver | [docs/drivers/overview.md](docs/drivers/overview.md), [docs/platforms/arm64-qemu.md](docs/platforms/arm64-qemu.md); for network links [docs/drivers/netif.md](docs/drivers/netif.md) |
| Files, permissions, `/proc` | [docs/system/filesystem.md](docs/system/filesystem.md) |
| SenFS (copy-on-write file system; the kernel's default, `fs/senfs_drv.c`) | [senfs/README.md](https://github.com/tuanvu0995/senfs/blob/main/README.md), [docs/system/filesystem.md](docs/system/filesystem.md) |
| A shell command or shell behaviour | [docs/system/shell.md](docs/system/shell.md), recipe in [docs/development/coding-style.md section 5](docs/development/coding-style.md#5-how-to-add-things) |
| A GUI app or widget | [docs/ui/ui-guide.md](docs/ui/ui-guide.md), [docs/apps/rust-apps.md](docs/apps/rust-apps.md) |
| The look of anything on screen: colors, sizes, components | [docs/ui/design-system.md](docs/ui/design-system.md), [docs/ui/design-migration.md](docs/ui/design-migration.md) |
| The app model, a service, the C app API | [docs/apps/apps.md](docs/apps/apps.md) |
| Installing apps, packages | [docs/packages/packages.md](docs/packages/packages.md) |
| Anything that crosses a trust boundary (users, network, files of other users) | [docs/security/security.md](docs/security/security.md) |
| Display server, window API, drawing | [docs/graphics/gui.md](docs/graphics/gui.md), [docs/ui/notifications.md](docs/ui/notifications.md) |
| Boot, shutdown and panic screens | [docs/ui/boot-screen.md](docs/ui/boot-screen.md) |
| Quick search (apps, settings pages, files by name) | [docs/ui/search.md](docs/ui/search.md) |
| Terminal app, pseudo-terminals | [docs/apps/terminal.md](docs/apps/terminal.md), [docs/system/pty-design.md](docs/system/pty-design.md) |
| Sound: mixer, sound drivers, alert tones, WAV (**mostly Planned**, built only with `AUDIO=1`) | [docs/system/audio-design.md](docs/system/audio-design.md) |
| Login and lock screen, log out, session events, accounts and uids | [docs/ui/login-lock.md](docs/ui/login-lock.md) |
| Settings | [docs/system/settings.md](docs/system/settings.md) |
| Network code, sockets, random numbers | [docs/network/network.md](docs/network/network.md) |
| SSH, scp | [docs/network/ssh.md](docs/network/ssh.md), [docs/network/scp.md](docs/network/scp.md), [docs/security/ssh-security.md](docs/security/ssh-security.md) |
| Updates, boot loader, read-only image | [docs/system/updates.md](docs/system/updates.md), [docs/system/immutable.md](docs/system/immutable.md) |
| Clock, NTP, cron | [docs/system/time.md](docs/system/time.md) |
| Alarms and reminders | [docs/system/alarms.md](docs/system/alarms.md) |
| Time zone table, Clock app | [docs/apps/clock.md](docs/apps/clock.md) |
| Watchdog, crash record, logs | [docs/system/reliability.md](docs/system/reliability.md) |
| A new architecture or machine | [docs/development/porting.md](docs/development/porting.md) |
| Processes, system calls | [docs/kernel/syscall-design.md](docs/kernel/syscall-design.md); per architecture: [docs/development/arch-porting.md](docs/development/arch-porting.md) |
| App permissions (sandbox) | [docs/security/sandbox-design.md](docs/security/sandbox-design.md) |
| Services, init, the `service` command | [docs/system/services.md](docs/system/services.md), [docs/kernel/overview.md](docs/kernel/overview.md) |
| Start on demand, timers, services as processes, app background tasks, package services (**Planned**) | [docs/system/services-design.md](docs/system/services-design.md) |
| A third-party component | [docs/project/third-party-notes.md](docs/project/third-party-notes.md), [NOTICE.md](NOTICE.md) |
| Cleanup or refactoring | [docs/project/code-audit.md](docs/project/code-audit.md) |
| Committing and merging | [CONTRIBUTING.md](CONTRIBUTING.md) |

Every doc is indexed in [docs/README.md](docs/README.md).

## Before you finish

- Build and test a branch once, on its last commit, not after each commit; after a failure rerun only what failed.
- A merge round builds one test image and runs everything on it with `tools/test-round.py`; the PC and release
  checks are apart ([docs/development/testing.md](docs/development/testing.md#a-test-round)).
- `make check` passes, before every push.
- The build passes in your own `BUILD` directory with no new warning.
- The system boots in QEMU and the changed feature works; say so only if you ran it.
- Docs that describe what you changed are updated; a new doc has a line in `docs/README.md`.
- `git status` shows only files you meant to change (no file-mode noise, no build output).
- Report what you could not verify.
