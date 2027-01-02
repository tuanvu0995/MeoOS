# MeoOS

MeoOS is a small desktop operating system written from scratch. The kernel, the drivers and the display server
are C; the GUI toolkit and the apps are Rust. It boots to a graphical desktop with windows, apps, a Unix-style
shell, a network stack and signed A/B system updates.

<p align="center">
<img src="docs/screenshots/meoos-desktop.png" width="100%" alt="Light desktop with icons, the dock, the Files list view and a Terminal">
</p>

It aims to stay small and fast: **33.5 MB of RAM for the whole machine and 0.07% of the CPU with 12 windows
open**, measured on one real PC booted from a USB stick on 2026-12-26, not measured again since
([how it was measured](docs/project/status.md#performance)).

- **Desktop:** windows, dock, menus, notifications, quick search, login and lock screen.
- **Apps:** Files, Editor, Terminal, Task Manager, System Settings, Software, Photos, Music, Video, Calendar and more.
- **System:** its own kernel and file system ([SenFS](https://github.com/tuanvu0995/senfs)), a Unix-style shell,
  networking with SSH and HTTPS, sandboxed apps, signed A/B updates, and an [App SDK](https://github.com/tuanvu0995/meoos-sdk).

Still missing: a web browser and office apps in the system, Wi-Fi and Bluetooth, and testing on more than a few
machines. The full picture is in [docs/project/status.md](docs/project/status.md); where it is going is in the
[roadmap](docs/project/roadmap.md).

## Use at your own risk

MeoOS is provided as is, with no warranty of any kind. If you download, build or run it, you do so at your own
risk: the authors take no responsibility for anything that happens as a result. QEMU is the safe place to try
it. Real hardware has had little testing: back up your data first, because it may lose data.

## Get the source

```sh
git clone --recurse-submodules https://github.com/tuanvu0995/MeoOS.git
```

In an existing clone, or after an update, run `git submodule update --init sdk senfs`. A source archive
downloaded from GitHub does not contain the submodules.

## Build and run

On macOS (Apple Silicon), with GNU make, Python 3 and [rustup](https://rustup.rs/):

```sh
brew install qemu aarch64-elf-gcc
rustup target add aarch64-unknown-none-softfloat aarch64-unknown-none aarch64-unknown-linux-musl

make SOC=qemu-virt BUILD=build-arm64         # build-arm64/c3os.elf
make SOC=qemu-virt BUILD=build-arm64 qemu    # the desktop in a QEMU window, the shell in this terminal
```

The first build compiles every app and downloads Rust crates. Log in as `root`; a fresh disk has no password.
Linux, amd64, PC images, SSH access and troubleshooting: [docs/development/build.md](docs/development/build.md).

## Documentation

[docs/README.md](docs/README.md) is the index of every document.

| To | Read |
|---|---|
| understand how the system fits together | [docs/architecture.md](docs/architecture.md) |
| build, run and test | [docs/development/build.md](docs/development/build.md) |
| change code | [CONTRIBUTING.md](CONTRIBUTING.md), [docs/development/coding-style.md](docs/development/coding-style.md) |
| work on the code as an AI agent | [AGENTS.md](AGENTS.md) |
| write an app | [docs/sdk/sdk.md](docs/sdk/sdk.md) |
| report a bug, security ones included | [SECURITY.md](SECURITY.md) |

## Why

I love macOS, but in my experience its recent releases have become heavy and less stable. MeoOS is my attempt at
a system that stays small and quick. Writing a kernel is also the best way to understand one. It is not a Linux
clone and takes no code from the Linux kernel; if you need a system for real work today, use Linux. MeoOS is
built with a lot of help from Claude, an AI model made by Anthropic.

## Licence

Copyright (C) 2026 Pixalab Team.

MeoOS is free software under the **GNU Affero General Public License, version 3 or any later version**
([LICENSE](LICENSE)). In short: **this repository is AGPL, the [App SDK](https://github.com/tuanvu0995/meoos-sdk) for
your own apps is MIT, and [SenFS](https://github.com/tuanvu0995/senfs) is LGPL-2.1-or-later** (the `senfs/`
submodule, [senfs/LICENSE](https://github.com/tuanvu0995/senfs/blob/main/LICENSE)). Build your apps from the SDK
repository, and their licence is your choice. [docs/project/licensing.md](docs/project/licensing.md) says which file is under which.
**The logo and the name MeoOS are not under these licences**: a changed version uses its own
([NOTICE.md](NOTICE.md#the-meoos-name-and-logo)). Third-party code keeps its own licences: [NOTICE.md](NOTICE.md),
[docs/project/third-party-notes.md](docs/project/third-party-notes.md).
