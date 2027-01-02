# MeoOS documentation

Every document, with one line on when to read it. Docs describe the code on branch `main` as it is;
anything not built is marked **Planned**. When code changes, the doc that describes it changes in the same
commit ([coding-style.md](development/coding-style.md#9-what-each-change-must-document)).

Branch names, commit ids and tags in design documents refer to the development history before publication.
That history is not part of the public repository.

The pages are grouped in folders by subject. A new page goes in the folder of its subject and gets a row here.

## Start here

| Document | Read it when |
|---|---|
| [../README.md](../README.md) | you want to know what MeoOS is, its status, and how to run it in two commands |
| [project/status.md](project/status.md) | you want to know what works today, what does not, and what has been measured |
| [architecture.md](architecture.md) | you need the map: layers, boot flow, where each subsystem lives |
| [build.md](development/build.md) | you build, run or test: prerequisites, make targets and variables, QEMU, troubleshooting |
| [roadmap.md](project/roadmap.md) | you want to know where the project is going and how far each goal is |
| [../CONTRIBUTING.md](../CONTRIBUTING.md) | you are about to commit: worktrees, branches, rebase, checks before merge |
| [../AGENTS.md](../AGENTS.md) | you are an AI agent working in this repository |

## Development

| Document | Read it when |
|---|---|
| [testing.md](development/testing.md) | you run the automated tests or the soak test, write a test, or add an architecture to the suite; [`tests/BUGS.md`](../tests/BUGS.md) lists the bugs the suite knows |
| [coding-style.md](development/coding-style.md) | you are about to write or review code: hard rules, layers, C and Rust style, recipes |
| [ci.md](development/ci.md) | you are about to push (`make check`), or change what CI runs on a pull request or a tag |
| [docs-site.md](development/docs-site.md) | you build the documentation site, or change how it is generated |
| [arch-porting.md](development/arch-porting.md) | you write code that must work on both architectures, a PCI or virtio driver, or merge a branch into the two-architecture layout |
| [porting.md](development/porting.md) | you add an architecture or a machine (the HAL contract) |
| [app-layout.md](development/app-layout.md) | you add an app: the app folder, what else adding something edits, and the plan to end merge conflicts |

## Project

| Document | Read it when |
|---|---|
| [releases.md](project/releases.md) | you cut a release or a fix release, or need the version numbering and what the code does with versions today |
| [code-audit.md](project/code-audit.md) | you look for cleanup work, or wonder whether an oddity is already known |
| [licensing.md](project/licensing.md) | you need to know which licence covers a file, or you add a file that apps link or include |
| [third-party-notes.md](project/third-party-notes.md) | you add a third-party component or prepare the repository for publication |
| [public-release-checklist.md](project/public-release-checklist.md) | you are about to make the project public or publish a release: what must be settled first |
| [../NOTICE.md](../NOTICE.md) | you need the list of third-party components and their licences |

## Platforms

| Document | Read it when |
|---|---|
| [arm64-qemu.md](platforms/arm64-qemu.md) | you need details of the ARM64 port and the QEMU `virt` machine |
| [amd64-qemu.md](platforms/amd64-qemu.md) | you build or run the amd64 port (QEMU `q35` PC), or need its limits |
| [pc-boot.md](platforms/pc-boot.md) | you work on booting a real PC: the UEFI stage, the boot stick, the early log and SSH on it (partly verified, on one PC) |
| [cpu-power.md](platforms/cpu-power.md) | you work on the processor clock, deep idle or the package energy, or add a backend for another chip |
| [mbp2015-plan.md](platforms/mbp2015-plan.md) | you bring MeoOS up on a MacBook Pro 13 Early 2015 (`MacBookPro12,1`): Wi-Fi (`BCM43602`), Intel Iris 6100 (`Gen8` 2D + Vulkan), built-in keyboard/trackpad, Bluetooth and HDA sound (partly built) |

## Kernel

| Document | Read it when |
|---|---|
| [overview.md](kernel/overview.md) | you touch tasks, the scheduler, traps, memory, init, services or commands |
| [system-call-path.md](kernel/system-call-path.md) | you are new to the kernel, or touch the path of a system call: entry, dispatch, permission checks, return |
| [boot.md](kernel/boot.md) | the system does not come up, or you add something that must run at start-up |
| [interrupts-and-drivers.md](kernel/interrupts-and-drivers.md) | a driver waits for its device, or you add an interrupt |
| [scheduler.md](kernel/scheduler.md) | you touch how tasks are picked, woken, put to sleep or preempted |
| [processes-and-threads.md](kernel/processes-and-threads.md) | you touch how a process or thread is started, ends, is reaped or waited for |
| [signals.md](kernel/signals.md) | you touch signals, the signal frame, or what a fault in an app does |
| [futex-and-waiting.md](kernel/futex-and-waiting.md) | you touch a kernel wait, or a task does not wake or does not end on a kill or signal |
| [pipes-and-sockets.md](kernel/pipes-and-sockets.md) | you change pipes, local sockets, descriptor passing, or the path from a socket call to the network driver |
| [compositor-and-windows.md](kernel/compositor-and-windows.md) | you follow a window from an app to the screen |
| [sandbox-checks.md](kernel/sandbox-checks.md) | you add a system call, or need to know why a process got EPERM or EACCES |
| [memory-and-exec.md](kernel/memory-and-exec.md) | you touch kernel or process memory, page faults or the program loader |
| [smp.md](kernel/smp.md) | you write code that shares data between tasks or with interrupt handlers, touch per-core data, start-up of the cores, or read the per-core figures in `/proc` |
| [kexec.md](kernel/kexec.md) | you work on starting a new kernel without the firmware |
| [syscall-design.md](kernel/syscall-design.md) | you work on processes or system calls: the process model, the calls, the number registry, `/proc/procs` |
| [syscall-performance.md](kernel/syscall-performance.md) | you measure or speed up the Linux system calls: the benchmark, the yardstick, what counts as too slow |

## Drivers

| Document | Read it when |
|---|---|
| [overview.md](drivers/overview.md) | you add or change a device driver |
| [driver-modules.md](drivers/driver-modules.md) | you build, install or sign a driver as a file of its own |
| [gpu-driver-module.md](drivers/gpu-driver-module.md) | you work on the Intel GPU driver as a module, or on choosing modules by hardware (**Planned**) |
| [missing-drivers.md](drivers/missing-drivers.md) | you work on the notice for a device without a driver, or on drivers in Software (**Planned**) |
| [firmware.md](drivers/firmware.md) | you write a driver that needs a firmware file, or work on adding one in Software |
| [internal-disks.md](drivers/internal-disks.md) | you work on the NVMe or SATA drivers, the `lsdisk` command, or what protects a disk from being erased |
| [usb.md](drivers/usb.md) | you touch USB: xHCI, hubs, keyboard and mouse, the system on a USB stick, the log file on the stick |
| [bluetooth.md](drivers/bluetooth.md) | you touch Bluetooth: the stack, a driver, the `bt` command |
| [wifi.md](drivers/wifi.md) | you touch the Wi-Fi core or write a Wi-Fi driver (not in the image yet) |
| [wireless-design.md](drivers/wireless-design.md) | you plan or add Wi-Fi or Bluetooth support |
| [netif.md](drivers/netif.md) | you write a network link driver (the `netdev` interface) |
| [e1000e.md](drivers/e1000e.md) | you work on the Intel gigabit Ethernet driver, or bring a PC onto the network |

## Graphics

| Document | Read it when |
|---|---|
| [ui-scale.md](graphics/ui-scale.md) | you touch drawing, fonts or icons, or the interface size (90 to 150 %): logical and real pixels, rounding, atlases |
| [virtio-gpu.md](graphics/virtio-gpu.md) | you work on the virtio-gpu driver or want Vulkan in a QEMU guest on a Mac |
| [libdrm.md](graphics/libdrm.md) | you work on the library between Mesa and `/dev/gpu0`, or port a program that uses it |
| [gpu-device.md](graphics/gpu-device.md) | you work on the GPU device for programs (`/dev/gpu0`, Vulkan through Mesa) |
| [gpu-compositor.md](graphics/gpu-compositor.md) | you work on composing the windows on the GPU |
| [gpu-window-buffers.md](graphics/gpu-window-buffers.md) | a program draws with the GPU and its window should show the buffer without a copy |
| [partial-redraw-design.md](graphics/partial-redraw-design.md) | you want c3ui to redraw only what changed (a design: nothing is implemented) |
| [gui.md](graphics/gui.md) | you change the display server, the drawing library or the window API |
| [compositor-perf.md](graphics/compositor-perf.md) | you change how the display server redraws, or measure it: damage, frames, transitions, the app present contract, `guiperf` |
| [frame-timing.md](graphics/frame-timing.md) | you want apps to know when a frame reached the screen, or windows that cannot tear |
| [pc-gpu-test.md](graphics/pc-gpu-test.md) | you are testing the GPU composer and the frame events on a real PC |
| [display-interface.md](graphics/display-interface.md) | you write a display driver or change how the display server reaches the screen (`struct display`) |
| [intel-gpu-design.md](graphics/intel-gpu-design.md) | you work on the Intel display driver or bring MeoOS up on a real PC (the driver in this tree has not run on hardware) |
| [intel-render-design.md](graphics/intel-render-design.md) | you work on the kernel side of Vulkan on the Intel GPU (memory, submission, the engine back end, the PC build) |
| [adding-an-intel-gpu.md](graphics/adding-an-intel-gpu.md) | you want MeoOS to drive an Intel GPU other than the UHD 730: what is fixed per chip, safe first tests, logs, licences |
| [vulkan-plan.md](graphics/vulkan-plan.md) | you plan 3D graphics: Vulkan, OpenGL on top, discrete cards (a plan: no code exists) |
| [vulkan-package.md](graphics/vulkan-package.md) | you work on shipping Vulkan as a package or using it from Rust (the first step is built) |

## System

| Document | Read it when |
|---|---|
| [vfs-and-senfs.md](kernel/vfs-and-senfs.md) | you change how a file call reaches the disk, or need to know what is durable and which lock is held |
| [installer-design.md](system/installer-design.md) | you work on the installer: which disks can be chosen, the layout of an installed disk, how it starts, the install stick |
| [stick-layout.md](system/stick-layout.md) | you change the partitions of the boot stick, what an update writes, or how the data partition is found and formatted (**Planned**) |
| [audio-design.md](system/audio-design.md) | you touch sound: the mixer, a sound driver, volume, alert tones, WAV files, Voice Recorder (parts of the design are **Planned**; the state table says what exists) |
| [reliability.md](system/reliability.md) | you touch the watchdog, crash record, reset reason or persistent log, or need to know which of them work on QEMU |
| [immutable.md](system/immutable.md) | you need to know what is writable at run time and how the system image is protected |
| [demand-loaded-system.md](system/demand-loaded-system.md) | you work on the memory the system image takes, or on how system programs are loaded on A/B systems |
| [app-kernel-split.md](system/app-kernel-split.md) | you work on building the kernel apart from the system apps, or on updating a system app on its own |
| [updates.md](system/updates.md) | you touch A/B slots, the stage loader, image signing or the `update` command |
| [services.md](system/services.md) | you use the `service` command or add a service with a file in `/etc/services.d` |
| [services-design.md](system/services-design.md) | you work on init, background services, timers or background tasks of apps (stages S1 to S4 are built; package services are **Planned**) |
| [filesystem.md](system/filesystem.md) | you touch the VFS, littlefs, `/proc`, permissions, or need to know where data lives |
| [links-design.md](system/links-design.md) | you work on symbolic or hard links (links written on a host are shown and can be resolved; the rest is **Planned**) |
| [trash.md](system/trash.md) | you delete files the user may want back, or work on the Trash and its layout |
| [../senfs/README.md](https://github.com/tuanvu0995/senfs/blob/main/README.md) | you first meet SenFS: what it is, what is built, how to test it |
| [senfs-design.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-design.md) | you work on SenFS, the copy-on-write file system (the default file system; a library with files, clones, checksums, scrub and repair, tested on the host) |
| [senfs-driver.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-driver.md) | you write or change the kernel driver that uses the SenFS library: environment, block adapter, probe and format, commits, open files, errors, memory settings |
| [senfs-tool.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-tool.md) | you put files into a disk image from the host, or check, rescue or repair one: the `senfs` tool, its commands and exit codes |
| [senfs-format.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-format.md) | you need the exact SenFS on-disk layout, the commit protocol or what `senfs check` verifies |
| [disks-design.md](system/disks-design.md) | you work on the Disks app, several drives or volumes, or partition tables (mostly **Planned**) |
| [msh.md](system/msh.md) | use or change the user-process shell |
| [shell.md](system/shell.md) | you use or change the shell language or a command; lists every limit |
| [shell-commands.md](system/shell-commands.md) | you want every shell command with its options, the conventions a new command follows, and the known gaps |
| [pty-design.md](system/pty-design.md) | you touch pseudo-terminals: how a program becomes the terminal of a shell session |
| [time.md](system/time.md) | you touch the wall clock, time zones, NTP time sync or cron |
| [alarms.md](system/alarms.md) | you touch alarms and reminders that fire while the app is not running |
| [settings.md](system/settings.md) | you add or read a system setting |
| [awk.md](system/awk.md) | you use or change `awk` (`rust/awk`) |
| [archive-commands.md](system/archive-commands.md) | you use or change `tar`, `gzip`, `gunzip`, `zcat`, `zip` or `unzip` |
| [text-tools.md](system/text-tools.md) | you use or change `diff`, `patch`, `cmp`, `expr`, `mktemp`, `base64`, `md5sum`, `pgrep` or `timeout` |

## Network

| Document | Read it when |
|---|---|
| [network.md](network/network.md) | you use the network from an app or touch lwIP, services or the random number generator |
| [https.md](network/https.md) | you fetch something over HTTP or HTTPS from a program, or use `wget` or the CA bundle |
| [https-design.md](network/https-design.md) | you work on the TLS client, its cryptography backend or the reasons behind them |
| [firewall.md](network/firewall.md) | you let something in from the network, or a connection from outside does not arrive |
| [sharing.md](network/sharing.md) | you share a folder on the local network, or change the sharing server |
| [ssh.md](network/ssh.md) | you use or configure the SSH server, or use the SSH client (`ssh`, `ssh-keygen`) |
| [ssh-client-design.md](network/ssh-client-design.md) | you work on the SSH library (`lib/ssh/`, `sdk/include/ssh.h`), build another program on it, or need the client's design |
| [ssh-server-package.md](network/ssh-server-package.md) | you plan the SSH server as an installable package that is off by default (**Planned**), or look for the SSH work that still waits for a build |
| [scp.md](network/scp.md) | you copy files with `scp` |

## Security

| Document | Read it when |
|---|---|
| [security.md](security/security.md) | you need the security model, the open findings, or the state of the sandbox, packages and vault work |
| [sandbox-design.md](security/sandbox-design.md) | you work on app permissions: the sandbox, the prompts, the grants |
| [sandbox-picker-plan.md](security/sandbox-picker-plan.md) | you plan a file dialog for sandboxed apps, paste without the clipboard permission (built), or helpers with fewer rights (**Planned**) |
| [developer-mark.md](security/developer-mark.md) | you work on what developer tools may do: the mark on their processes |
| [keyapp-design.md](security/keyapp-design.md) | you work on KeyApp, the encrypted vault for passwords, notes and keys, or on what it expects from logins, the sandbox and processes |
| [ssh-security.md](security/ssh-security.md) | you need the security review of the SSH server on ARM64 and the recommendation on running it by default |

## Desktop and interface

| Document | Read it when |
|---|---|
| [lifecycle.md](ui/lifecycle.md) | your app has unsaved work, or you touch closing windows, log out, restart or shut down |
| [ui-guide.md](ui/ui-guide.md) | you write a GUI app: toolkit model, layout, widget reference, menus |
| [text-input.md](ui/text-input.md) | you work on typing: keys, editing widgets, input latency |
| [design-system.md](ui/design-system.md) | you draw anything on screen: the one look: tokens, components, app patterns, checklist |
| [design-migration.md](ui/design-migration.md) | you own a part of the interface: what is applied, and what your part still has to change |
| [privacy-indicator.md](ui/privacy-indicator.md) | you capture the camera, the microphone or the screen, or touch the red signs of the top bar and lock screen |
| [boot-screen.md](ui/boot-screen.md) | you touch what the screen shows at boot, shutdown, restart or a kernel panic |
| [pointer.md](ui/pointer.md) | you work on the Mouse settings, a trackpad, a pointer device, scrolling or double clicks |
| [media-controls.md](ui/media-controls.md) | you want what plays in Quick controls, on the lock screen or on the media keys |
| [animations.md](ui/animations.md) | you work on window transitions: the timing module, its rules and the display server hooks (switched off: no GPU compositing yet) |
| [notifications.md](ui/notifications.md) | you post notifications or change how they are shown |
| [login-lock.md](ui/login-lock.md) | you touch the login or lock screen, log out, session events and hooks, or accounts, uids and home folders |
| [desktop.md](ui/desktop.md) | you work on desktop icons, shortcuts or the wallpaper |
| [dock.md](ui/dock.md) | you work on the dock or the space it takes |
| [window-switcher.md](ui/window-switcher.md) | you work on the Leader+Tab window switcher |
| [search.md](ui/search.md) | you use or change quick search: the box, its shortcut, the name index, matching and ranking |
| [screenshots/](screenshots/) | you need reference images of the desktop and apps |

## Apps

| Document | Read it when |
|---|---|
| [clock.md](apps/clock.md) | you touch the time zone table, its readers (`lib/tz.c`, `tz.rs`) or the Clock app |
| [pdf.md](apps/pdf.md) | you touch the PDF viewer or its render helper (`rust/pdfrender`) |
| [print.md](apps/print.md) | you touch the Print dialog (`rust/printkit`) or make an app print |
| [calendar.md](apps/calendar.md) | you touch the Calendar app, the `calcore` library or the `.ics` files |
| [contacts.md](apps/contacts.md) | you touch the Contacts app or the `.vcf` files |
| [calculator.md](apps/calculator.md) | you touch the Calculator app |
| [vcard.md](apps/vcard.md) | a program reads the contacts, or you touch the `vcard` library |
| `lara/docs/browser.md` (in [Lara's repository](https://github.com/tuanvu0995/Lara)) | you work on Lara, the web browser around WPE WebKit (submodule `lara`, not part of the system image) |
| [languages.md](apps/languages.md) | the Editor's language packages: the format of language.conf, what is colored |
| [taskmgr.md](apps/taskmgr.md) | you use or change the Task Manager |
| [images.md](apps/images.md) | you decode, edit or save pictures, or work on the Photos app |
| [rust-apps.md](apps/rust-apps.md) | you need the structure of the Rust crate, its kernel bindings and how an app is built and registered |
| [handoff.md](apps/handoff.md) | your app hands data or a file to another app, takes it, or reads the user's contacts |
| [camera-design.md](apps/camera-design.md) | you work on cameras: the camera core, the `meokit::camera` interface, the Camera app or the fake camera (the UVC driver is **Planned**) |
| [audio-decoding.md](apps/audio-decoding.md) | you play audio files or the sound track of a video: codecs, interface, limits, patents |
| [music.md](apps/music.md) | you work on the Music app: its parts, files, formats and rules |
| [terminal.md](apps/terminal.md) | you use or change the Terminal app |
| [notes.md](apps/notes.md) | you work on Notes or Sticky Notes: the two apps, the shared note store, its on-disk layout and API |
| [media-containers.md](apps/media-containers.md) | you open video, sound or subtitle files, or change `rust/c3container` |
| [video.md](apps/video.md) | you use or change the Video app: its structure, limits and cost, the decoder of the codec add-on (H.264, H.265, AAC), or the crate `rust/c3video` (colour conversion, scaling, timing) |
| [video-decoding.md](apps/video-decoding.md) | you decode AV1, VP9 or VP8 video, change `rust/videodec`, or update dav1d or libvpx |
| [capture-design.md](apps/capture-design.md) | you work on screenshots or screen recording, or need the pixel crate `c3pixel` (PNG, crop, downscale); sound is **Planned** |
| [apps.md](apps/apps.md) | you need the app model (what an app is today and where it is going) or the C app API: `APP()`, `SERVICE()`, threads, web routes |
| [archiver.md](apps/archiver.md) | you change the Archiver app, or start it from another program |
| [archives.md](apps/archives.md) | you list, extract or create zip, tar or gzip archives, change `rust/archive`, or add an archive format |

## Packages

| Document | Read it when |
|---|---|
| [packages.md](packages/packages.md) | you want to install, package or sign an app: the `pkg` command, the `.c3pkg` format, keys, the Software window |
| [repositories.md](packages/repositories.md) | you work on package repositories (`pkg refresh`, `pkg search`, `pkg install <id>`), third-party ones included, the signed list, downloading |
| [codecs.md](packages/codecs.md) | you work on the optional codec add-on from Debian: the pinned list, how it is downloaded, checked and installed |
| [developer-tools.md](packages/developer-tools.md) | you work on `devtools` (gcc, make, Python, git and bash from Debian, and Rust, on the computer), or on what `/bin/sh` is |
| [claude-code.md](packages/claude-code.md) | you want to run Claude Code on MeoOS, or know what it needs and what does not work yet |
| [helpers.md](packages/helpers.md) | you want an installed app to start programs of its own package, or give them fewer rights |

## App SDK

| Document | Read it when |
|---|---|
| [sdk.md](sdk/sdk.md) | you make an app with the App SDK: setup, a quick start, the files of an app, limits |
| [meoapp.md](sdk/meoapp.md) | you need a `meoapp` command, its JSON answer or exit code, or work with a running app |
| [package-conf.md](sdk/package-conf.md) | you write an app's manifest: the keys of `package.conf` and their rules |
| [permissions.md](sdk/permissions.md) | you need to know what an app may ask the user for, and how it is enforced |
| [sdk-tutorial.md](sdk/sdk-tutorial.md) | you write your first app, step by step |
| [sdk-api.md](sdk/sdk-api.md) | you need the API of the `meosdk` crate |
| [sdk-design.md](sdk/sdk-design.md) | you change the SDK, or need its decisions and the design of the on-device agent |
