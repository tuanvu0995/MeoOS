# MeoOS

MeoOS is a small desktop operating system written from scratch. The kernel, the drivers and the display server
are C; the GUI toolkit and the apps are Rust. It boots to a graphical desktop with windows, apps, a Unix-style
shell, a network stack and signed A/B system updates.

<p align="center">
<img src="docs/screenshots/meoos-desktop.png" width="100%" alt="Light desktop with icons, the dock, the Files list view and a Terminal"><br>
Desktop, Files and Terminal
</p>

<p align="center">
<img src="docs/screenshots/meoos-editor.png" width="100%" alt="The Editor with a small Rust source file open on the light desktop"><br>
Editor
</p>

## Why MeoOS

Modern operating systems have grown heavy: they use a lot of memory and CPU before you have opened anything. MeoOS goes the other way. A small footprint and good performance come before more features.

I love macOS, but in my experience its recent releases have become heavy and less stable. MeoOS is my attempt at a system that stays small and quick.

## Performance

MeoOS is very light: **33.5 MB of RAM for the whole machine and 0.07% of the whole CPU (12 threads), with 12 windows open**.

**All figures were measured running from a USB 3.0 stick. Nothing has been measured running from an internal disk.**

| Measured on a real PC | Result | Build |
|---|---|---|
| RAM with 12 windows open | **33.5 MB** for the whole machine | 425295b |
| CPU with 12 windows open | **0.07% of the whole CPU** (12 threads) | 425295b |
| RAM on a bare desktop with 2 apps | **23.6 MB** for the whole machine | 425295b |
| Network address obtained | **7.7 s** after the kernel starts | 425295b |
| CPU at rest, desktop and the former Apps window open | under **0.3%** of one core | older |
| CPU while playing music | about 3.4% of one core | older |
| Desktop ready from USB | **2.5 s** after the kernel starts (firmware and boot loader not counted) | older |
| Kernel file, apps included | **11.4 MB** | older |
| File copy over SSH | 18.5 MB/s to the PC, 38 MB/s from it | older |

The 12 windows were Photos, Calendar, Files, Terminal, Editor, Task Manager, Key app, Music, Clock, Disks, PDF and the
desktop.

**Needs work:**

- Long music playback has a few very short gaps (11 to 12 in roughly 10 to 20 minutes).
- Copying to the PC is about half as fast as copying from it.
- USB read speed has not been measured yet.

All figures are from 2026-12-26, on an Intel i5-11400 with 32 GB of RAM. The rows marked 425295b were measured on the
released image of that commit, booted from USB. The rows marked older were not measured again: they come from development
builds (commits 5bb8201 to 9a25f17). The source has grown a lot since then, and none of these figures has been measured
again on the current tree.

<table>
<tr>
<td width="50%" align="center">
<img src="docs/screenshots/meoos-settings.png" width="100%" alt="Dark System Settings on the Appearance page beside Task Manager"><br>
System Settings and Task Manager, dark
</td>
<td width="50%" align="center">
<img src="docs/screenshots/meoos-apps.png" width="100%" alt="The list of all apps opened from the menu on the dark desktop"><br>
All apps, dark
</td>
</tr>
</table>

The pictures were taken from an amd64 build running in QEMU, at 1280x800.

The operating system is called MeoOS. Many names in the code still use the internal name `c3os` (the image
`c3os.elf`, header and crate names).

## Use at your own risk

MeoOS began as a project for learning and fun, and it is now aiming to be a system you can really use. It is
provided as is, with no warranty of any kind. If you download, build or run it, you do so at your own risk: the
authors take no responsibility for anything that happens as a result. QEMU is the safe place to try it. It has run
on only one real PC: if you run it on a real machine, back up your data first, because it may lose data.

## Why not just use Linux?

We know Linux exists, and it is better at almost everything. We write our own kernel because writing one is the
best way to understand how it works, and because we enjoy it. If you need a system for real work today, use Linux. If
you like seeing how an operating system is built, from the first instruction to the desktop, welcome.

MeoOS is not a Linux clone. System calls that Linux also has use Linux's ARM64 numbers and layouts
([docs/syscall-design.md](docs/syscall-design.md)), so on ARM64 a Linux program built as a static-PIE can run if
it needs only the calls that exist here. Most Linux programs do not run. No code is taken from the Linux kernel;
the Intel graphics driver restates hardware facts from its MIT-licensed files, and the third-party libraries we
use are listed in [NOTICE.md](NOTICE.md).

MeoOS is built with a lot of help from Claude, an AI model made by Anthropic. Learning how to build something
this big together with an AI is part of the experiment.

## What works

| Area | Today |
|---|---|
| Machines | ARM64 in QEMU (the `virt` machine, the main target); amd64 in QEMU (the `q35` PC) and on one real PC (Intel i5-11400, from a USB stick, and in a development build from its internal disk): [docs/amd64-qemu.md](docs/amd64-qemu.md), [docs/pc-boot.md](docs/pc-boot.md) |
| Kernel | preemptive scheduler on up to 8 cores (ARM64) or 32 (amd64), apps as isolated user processes, a permission sandbox for installed apps |
| Desktop | display server with windows, a dock, top bar, menus, notifications and full screen; [quick search](docs/search.md), clipboard history; login and lock screen |
| Apps | Files, Editor, Terminal, Task Manager, System Settings, Software, Disks, Clock, Calendar, Calculator, Notes, Photos, Music, Video, Archiver, [Contacts](docs/contacts.md), a [PDF viewer](docs/pdf.md), [Capture](docs/capture-design.md) (screenshots; screen recording without sound, ARM64 only), [Camera](docs/camera-design.md) (no USB camera driver yet, so it shows no camera), KeyApp (passwords) and more |
| Printing | a Print dialog that saves PDF files ([docs/print.md](docs/print.md)); no printer support |
| Installing | an [installer](docs/installer-design.md) that writes MeoOS onto a whole disk and **erases it**: tried in QEMU, and once on the real PC's internal NVMe disk (see below) |
| Storage | SenFS, our copy-on-write file system, on a virtio disk or a USB stick; littlefs as an option |
| Network | virtio-net, IPv4, DHCP, DNS, TCP, UDP, `wget` with HTTPS, SSH server and client, `scp`, `httpd`, NTP, firewall, [folder sharing](docs/sharing.md) over HTTP and WebDAV (not encrypted; for networks you trust) |
| Shell | pipes, variables, `if`/`while`/`for`, scripts, many built-in commands and `vi` |
| Updates | two signed system slots, checked at boot, automatic rollback; the system image is read-only |

## What does not work, or is not finished

- **Real hardware has had little testing.** Most testing is in QEMU. A real PC has been tried once: one machine
  (Intel i5-11400), with an amd64 build booted from a USB 3.0 stick. The desktop runs there; USB
  hubs, a keyboard and a mouse, the onboard Intel Ethernet, SSH and file copies over it work, and shut down works
  (restart is untested there) ([docs/usb.md](docs/usb.md#on-a-real-pc-what-was-reviewed-and-what-to-expect),
  [docs/e1000e.md](docs/e1000e.md)). Music was played there, and on 2026-12-26 sound was heard on the monitor over HDMI,
  both with development builds. A build of the Intel graphics drivers, started with `kexec`, has drawn the desktop
  there ([docs/intel-render-design.md](docs/intel-render-design.md), "State"); not all that is in this tree has been run.
  Other machines are untried; the drivers and the boot image are unfinished and may lose data.
- **Running from an internal disk is new.** On 2026-12-27 a development build was installed on the internal NVMe
  disk of that PC, started from it, and took one signed A/B update there. It carried installer and boot loader changes
  that are not in this tree. This tree itself has not been run on a real machine, and rollback after a bad update is
  tried in QEMU only.
- **The newest features are tried in QEMU at most**, and some automated tests still fail
  ([tests/BUGS.md](tests/BUGS.md) lists known bugs).
- **The amd64 build is less tested** than the ARM64 one. On amd64, only a disk written by the installer gets A/B
  updates ([docs/updates.md](docs/updates.md#the-pc-an-installed-disk)).
- **No AAC, H.264 or H.265 of its own.** `.m4a` files do not play in Music. In Video a film with AAC sound plays
  without sound, and a film with H.264 video (most `.mp4` files) or H.265 does not show; films in AV1, VP9 and VP8
  play. On amd64 an optional [codec download](docs/codecs.md) (Debian's own FFmpeg, fetched by your computer from
  Debian) lets the Video app play H.264 and H.265 pictures and AAC sound; this is tried in QEMU with test films, not
  on a real PC. On ARM64 Software offers the download too, but Video does not use it there.
- **No sound by default.** Sound is built only with `AUDIO=1` (on for the PC image) and uses virtio-sound or
  Intel HDA, both tried in QEMU ([docs/audio-design.md](docs/audio-design.md)).
- No working wireless: the [Bluetooth](docs/bluetooth.md) and [Wi-Fi](docs/wifi.md) code is tested against
  simulated hardware only, and there is no Wi-Fi driver. No IPv6, US keyboard layout.
- No web browser in the system and no office apps. A browser, Lara (on WebKit), is being built in a [repository of its
  own](https://github.com/tuanvu0995/Lara); it is not part of the system image.
- The Linux build instructions below have not been tried.
- Security has had an internal review only ([docs/security.md](docs/security.md)). Do not expose MeoOS to an
  untrusted network.
- Design documents describe some things that are **Planned** and not built.

## Roadmap

MeoOS aims to be a system you can use every day that stays small and fast.

**Always: stay light.** Idle RAM under 64 MB, desktop ready within 3 s of the kernel starting, idle CPU under 1%. A change that breaks a budget is a bug.

1. **Now: trustworthy on one real PC.** Done when it installs to an internal disk, restarts, shuts down and sleeps, plays sound without gaps, and survives a week of daily use without a crash.
2. **Next: a day's work without another computer.** Done when you can browse common sites (Lara), manage files, read documents, play media, type your language and install an app in one click. An office suite comes last.
3. **Next: others can join.** Done when a stranger builds MeoOS from the README, and a new developer makes and shares an app with the SDK.
4. **Later: more machines.** Done when it runs well on several different PCs, including one with 2 GB of RAM and 2 cores. After that, mobile.

The detail is in [docs/roadmap.md](docs/roadmap.md).

## Get the source

Two parts live in repositories of their own and are git submodules: the [App SDK](https://github.com/tuanvu0995/meoos-sdk)
(MIT) at `sdk/`, and [SenFS](https://github.com/tuanvu0995/senfs), the file system, at `senfs/`. Clone with them:

```sh
git clone --recurse-submodules https://github.com/tuanvu0995/MeoOS.git
```

If you cloned without them, or `sdk/` or `senfs/` is empty, fetch them (also after every update of the repository):

```sh
git submodule update --init
```

The web browser [Lara](https://github.com/tuanvu0995/Lara) (LGPL-2.1-or-later) is a third submodule, at `lara/`. The system builds without it;
`git submodule update --init sdk senfs` fetches what the build needs.

A source archive downloaded from GitHub does not contain the submodules.

## Build and run on macOS (Apple Silicon)

The system is built and run on ARM64 in QEMU this way. The first build compiles every app and takes a while.

You need GNU make, Python 3, QEMU, an `aarch64-elf` GCC toolchain and Rust from
[rustup](https://rustup.rs/).

```sh
brew install qemu aarch64-elf-gcc
rustup target add aarch64-unknown-none-softfloat aarch64-unknown-none
rustup target add aarch64-unknown-linux-musl   # the PDF render helper
```

The first build downloads Rust crates, so it needs network access.

```sh
make SOC=qemu-virt BUILD=build-arm64         # build-arm64/c3os.elf
make SOC=qemu-virt BUILD=build-arm64 qemu    # a QEMU window with the desktop; the shell is on this terminal
```

`make ... qemu-nographic` boots with the serial console only (Ctrl-A X quits). On the serial console, log in as
`root`; a fresh disk has no password, so set one with `passwd`.

To reach the system from the host, set a root password, then run `service enable sshd` and
`service start sshd`; `ssh -p 2222 root@127.0.0.1` then works. `httpd` is switched on the same way and answers
on `http://127.0.0.1:8080/`.

## Build and run on Linux

**Not tested.** The build uses only tools that exist on Linux: GNU make, Python 3, `qemu-system-aarch64`, a bare
metal `aarch64-elf` GCC toolchain (distributions often ship only `aarch64-linux-gnu`; the Arm GNU toolchain's
`aarch64-none-elf` can be passed with `CROSS=`) and Rust from rustup with the same two targets. The commands
are the same as above. If you try it, please report what you needed.

## Build for a PC (amd64)

The PC build also needs an `x86_64-elf` GCC and two more Rust targets:

```sh
brew install x86_64-elf-gcc
rustup target add x86_64-unknown-none x86_64-unknown-linux-musl
```

```sh
make SOC=qemu-pc BUILD=build-amd64           # build-amd64/c3os.bin
make SOC=qemu-pc BUILD=build-amd64 qemu      # run it in QEMU (needs qemu-system-x86_64)
make SOC=qemu-pc BUILD=build-amd64 pc-image  # build-amd64/senos-pc.img, an image of a whole USB stick
```

The image has been used on one PC only ([docs/pc-boot.md](docs/pc-boot.md)), and the tool that wrote it to the
stick is not part of this repository, so starting a real PC from your own build is not a supported path yet. No
ready-made images are published.

Other targets, build options and troubleshooting: [docs/build.md](docs/build.md).

## Repository layout

| Path | Content |
|---|---|
| `arch/`, `soc/` | architecture code (ARM64, x86_64) and the two QEMU machines |
| `kernel/`, `proc/`, `fs/`, `senfs/` | kernel, user processes and system calls, file systems |
| `drivers/`, `net/`, `shell/` | drivers, network, shell and commands |
| `gui/`, `audio/` | display server, sound |
| `sdk/rust/meokit/` | the toolkit and system bindings that apps are built from |
| `rust/` (the rest) | the system's apps and their libraries |
| `sdk/` | the SDK for apps of your own ([docs/sdk.md](docs/sdk.md)) |
| `include/`, `lib/`, `user/` | headers, helper code, the C library for apps |
| `third_party/` | code by others, under its own licences |
| `tools/`, `tests/` | host tools and tests |
| `docs/` | documentation |

## Documentation

Start with [docs/README.md](docs/README.md), the index of every document.

| To | Read |
|---|---|
| understand how the system fits together | [docs/architecture.md](docs/architecture.md) |
| build, run and test | [docs/build.md](docs/build.md) |
| change code | [CONTRIBUTING.md](CONTRIBUTING.md), [docs/coding-style.md](docs/coding-style.md) |
| work on the code as an AI agent | [AGENTS.md](AGENTS.md) |
| write an app | [docs/sdk.md](docs/sdk.md), [docs/ui-guide.md](docs/ui-guide.md) |
| port to another machine | [docs/porting.md](docs/porting.md) |
| report a bug, security ones included | [SECURITY.md](SECURITY.md) |

## Licence

Copyright (C) 2026 Pixalab Team.

MeoOS is free software under the **GNU Affero General Public License, version 3 or any later version**
([LICENSE](LICENSE)). In short: **this repository is AGPL, the [App SDK](https://github.com/tuanvu0995/meoos-sdk) for
your own apps is MIT, and [SenFS](https://github.com/tuanvu0995/senfs) is LGPL-2.1-or-later** (the `senfs/`
submodule, [senfs/LICENSE](https://github.com/tuanvu0995/senfs/blob/main/LICENSE)). Build your apps from the SDK
repository, and their licence is your choice. [docs/licensing.md](docs/licensing.md) says which file is under which.
**The logo and the name MeoOS are not under these licences**: a changed version uses its own
([NOTICE.md](NOTICE.md#the-meoos-name-and-logo)). Third-party code keeps its own licences: [NOTICE.md](NOTICE.md),
[docs/third-party-notes.md](docs/third-party-notes.md).
