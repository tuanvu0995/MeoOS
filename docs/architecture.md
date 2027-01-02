# Architecture overview

How MeoOS is put together today, and where each part lives. Each section links the doc
with the details. Things that are designed but not merged are marked **Planned**.

## The system in one picture

```mermaid
flowchart TB
    subgraph image["One kernel image (c3os.elf), one address space, EL1"]
        apps["Rust apps: Files, Editor, Terminal, Task Manager, System Settings<br/>rust/c3apps/src/apps"]
        ui["c3ui toolkit and safe bindings<br/>sdk/rust/meokit/src"]
        gui["Display server, gfx library, notifications<br/>gui/"]
        shell["Shell, commands, vi<br/>shell/"]
        net["lwIP glue, netdev layer, sshd, httpd, ntp, firewall<br/>net/"]
        fs["VFS: SenFS at /, /proc, /dev, /bin<br/>fs/"]
        kernel["Scheduler, heap, init, users, settings, clock, cron, updates, logs<br/>kernel/"]
        lib["string, printf, SHA-256, CSPRNG, A/B state<br/>lib/"]
        drivers["virtio-blk, virtio-net, virtio-rng, virtio-input, ramfb<br/>drivers/"]
        hal["HAL: arch/arm64 (entry, MMU, traps) and soc/qemu-virt (GIC, timer, UART)"]
    end
    apps --> ui --> gui
    ui --> fs
    ui --> net
    shell --> fs
    shell --> kernel
    gui --> kernel
    net --> kernel
    fs --> kernel
    kernel --> lib
    gui --> drivers
    net --> drivers
    fs --> drivers
    kernel --> hal
    drivers --> hal
    hal --> hw["QEMU virt machine (AArch64)"]
```

Key facts:

- **One image, two privilege levels.** Kernel, drivers, display server and shell commands are linked into one
  ELF and run in EL1 with a shared address space. Apps are programs inside that image's read-only system
  image; each runs as a user process (EL0) with its own address space and reaches the kernel through system
  calls ([syscall-design.md](kernel/syscall-design.md)), installed apps inside a permission sandbox
  ([sandbox-design.md](security/sandbox-design.md)). A fault ends the faulting process or task, not the system.
- **Up to 8 CPU cores** on ARM64, 32 on amd64, preemptive, 1 kHz tick, one run queue and one kernel lock
  ([smp.md](kernel/smp.md)).
- **C below, Rust above.** Kernel, drivers and display server are C (freestanding, no libc). Apps and the GUI
  toolkit are Rust (`no_std`), built by cargo as one program per app.
- **Two targets:** ARM64 on the QEMU `virt` machine (the reference, `SOC=qemu-virt`) and amd64 (`SOC=qemu-pc`) on
  the QEMU `q35` PC ([amd64-qemu.md](platforms/amd64-qemu.md)) and, from a USB stick, on one real PC so far
  ([pc-boot.md](platforms/pc-boot.md)). Shared code has no architecture `#ifdef`; the split
  is described in [arch-porting.md](development/arch-porting.md).
  An earlier ESP32-C3 (RISC-V) port was removed.

## Repository layout

| Path | Content |
|---|---|
| `arch/arm64/` | entry point, MMU setup, exception vectors, context switch, `arch_*` half of the HAL |
| `soc/qemu-virt/` | the machine: GICv2, timer, PL011 console, linker script, QEMU make targets, `platform_*` half of the HAL |
| `arch/x86_64/`, `soc/qemu-pc/` | the amd64 counterparts: Multiboot entry, long mode, traps; 8259, PIT, TSC, COM1, PCI host hook |
| `soc/qemu-virt/boot/` | stage loader for A/B system slots (a separate small program) |
| `drivers/` | drivers any machine with these devices can use: virtio (mmio and PCI transports in `bus/`), block, net, rng, input, ramfb, PCI core |
| `kernel/` | scheduler, heap, init, app runner, users, settings, clock, cron, pseudo-terminals, updates, app installer, logging, watchdog |
| `lib/` | freestanding helpers: string, printf, SHA-256/HMAC/PBKDF2, CSPRNG, A/B boot state |
| `fs/` | VFS and `/proc` |
| `net/` | lwIP port (`sys_arch.c`, `lwipopts.h`), network device layer, sshd, scp, httpd, ntp, firewall, `pack` |
| `audio/` | sound: mixer core, the `audio` task, alert tones. Built only with `AUDIO=1` ([audio-design.md](system/audio-design.md)) |
| `shell/` | shell language, pipelines, built-in commands, `vi` |
| `gui/` | display server (`compositor.c`), drawing library (`gfx.c`), notifications, registration of Rust apps |
| `sdk/rust/meokit/` | Rust crate: kernel bindings and the c3ui toolkit (`ui.rs`) |
| `rust/c3apps/` | Rust crate: the system apps (`src/apps/`), built on meokit |
| `rust/c3container/` | Rust crate: readers for MP4/MOV and Matroska/WebM files and text subtitles ([media-containers.md](apps/media-containers.md)) |
| `rust/c3video/` | Rust crate: decoded video pictures to screen pixels, and the playback clock ([video.md](apps/video.md)) |
| `rust/videodec/` | Rust crate: AV1, VP9 and VP8 decoding with dav1d and libvpx (C, compiled by its `build.rs`) ([video-decoding.md](apps/video-decoding.md)) |
| `rust/video-core/`, `rust/video/` | the Video app: the player without a window (tested on the host), and the program ([video.md](apps/video.md)) |
| `rust/video-thumbs/` | Rust crate: what the preview helper for videos (`video --previews`) answers, joining `rust/thumbs` and `rust/videodec` ([video-decoding.md](apps/video-decoding.md#previews)) |
| `rust/thumbs-helper/` | Rust crate: the pipes and the PNG decompressor of every preview helper ([images.md](apps/images.md#previews-thumbs)) |
| `rust/video-thumbs/` | Rust crate: what the preview helper for videos answers, joining `rust/thumbs` and `rust/videodec`; the helper program is **Planned** ([video-decoding.md](apps/video-decoding.md#previews)) |
| `rust/printkit/` | Rust crate: the Print dialog and the PDF file it writes ([print.md](apps/print.md)) |
| `rust/pdfrender/` | the PDF render helper, a program of its own built with `std` ([pdf.md](apps/pdf.md)) |
| `rust/c3audio/` | Rust crate: sound for apps: the device files, and the output a player feeds ([audio-design.md](system/audio-design.md)) |
| `rust/audiodec/` | Rust crate: decodes audio files and packets, no OS calls ([audio-decoding.md](apps/audio-decoding.md)) |
| `rust/songfile/` | Rust crate: any song file through one interface, tags and sound, no OS calls ([audio-decoding.md](apps/audio-decoding.md)) |
| `rust/song-helper/` | Rust crate: the work of the helper process that reads songs for Files and the Music scan, over `songfile` and `thumbs` ([audio-decoding.md](apps/audio-decoding.md)) |
| `rust/musiccore/` | Rust crate: the Music app's library, playlists and queue, no OS calls ([music.md](apps/music.md)) |
| `include/` | public C headers; `include/libc/` holds the few libc headers third-party code expects |
| `apps/` | C example apps and `syslogd` (see "Legacy" below) |
| `rust/pkg-samples/` | a sample third-party app, shipped as a signed package |
| `third_party/` | littlefs, lwIP, Monocypher, Symphonia, Opus, the video decoders dav1d (`dav1d/`) and libvpx (`libvpx/`), the Inter font licence (vendored; unmodified except Symphonia, which its `port.py` changes) |
| `tools/` | host scripts: update images and signing, font atlas generator, test and security scripts |
| `docs/` | documentation ([README.md](README.md) is the index) |

Layering rules and where new code goes: [coding-style.md](development/coding-style.md).

## Boot flow

1. **QEMU** loads `c3os.elf` directly (`make qemu`), or loads the stage loader `c3boot.elf` (`make qemu-ab`),
   which reads the A/B boot state from the disk, verifies the chosen system slot (Ed25519 signature and
   SHA-256), copies it to RAM and jumps to it. Details: [updates.md](system/updates.md).
2. **`_start`** (`arch/arm64/start.S`): drop from EL2 to EL1 if needed, set the stack, clear `.bss`, build an
   identity map (0-1 GB devices, 1-4 GB RAM, the first GB of it in 2 MB blocks; code and read-only data read-only, everything else
   non-executable), enable the MMU and caches, call `kmain`. Details: [immutable.md](system/immutable.md).
3. **`kmain`** (`kernel/main.c`): `platform_init` (GIC, UART), `heap_init`, `sched_init`, the boot screen
   (`splash_start`, [boot-screen.md](ui/boot-screen.md)), crash record check
   (`reliab_boot`), `vfs_init` (find the disk), start the tick, create the `init` task, start the
   watchdog supervisor, enable interrupts. `kmain` then becomes the idle task of the first core (`wfi`).
   Details: [kernel/boot.md](kernel/boot.md).
4. **`init`** (`kernel/init.c`, PID 1): create default accounts and `/etc` files on first boot (`users_init`), write the PEM file of the root certificates (`cacerts_init`, [https.md](network/https.md#the-pem-file)),
   start the network stack (`net_init`), load the service definitions (built in, `/etc/services.d`,
   `/etc/inittab`), run the `sysinit` entries of inittab (`sh /etc/rc`), then start and supervise services:
   the console (`getty`) and every `SERVICE()` compiled into the image (`gui`, `settingsd`, `syslogd`);
   `timesync` runs on a timer, and `sshd` and `httpd` start on demand once enabled.
   See [services.md](system/services.md).
5. **`gui`** (`gui/compositor.c`): take over the screen from the boot screen, find the input devices, draw the
   login screen and the desktop, serve windows.
   Without a display the service sleeps and the system stays usable from the serial console and ssh.

## Kernel

Details: [kernel.md](kernel/overview.md).

- **Tasks and scheduler** (`kernel/sched.c`): a fixed table of 128 tasks, plus slots for threads; priorities 0 (idle) to 3; the highest
  ready priority runs, equal priorities share by "longest not run first" with a boost for tasks that just woke;
  10 ms time slice. Sleep, counting semaphores with timeout, recursive mutexes (`kernel/ksync.c`). Details:
  [kernel/scheduler.md](kernel/scheduler.md).
- **Context switch**: every trap saves the full register frame on the task's stack and stores the stack pointer
  in `current_task->sp`; the handler runs on a separate interrupt stack; `sched_pick` may change `current_task`
  before the frame is restored (`arch/arm64/start.S`, `trap.c`). `svc` from the kernel means "yield"; from a
  process it is a system call ([kernel/system-call-path.md](kernel/system-call-path.md)).
- **Memory** (`kernel/heap.c`, `proc/page.c`): a first-fit kernel heap after the image, and a page pool above it
  for processes, each with its own page tables. Every heap block records the task that owns it; when a task
  ends, the `reaper` task frees its stack, its heap blocks and its open files. Threads allocate in the name of
  their app. Details: [kernel/memory-and-exec.md](kernel/memory-and-exec.md).
- **Faults**: a synchronous exception prints the registers, saves a crash record that survives a reset, and
  kills the task; a fault in the kernel itself resets the machine ([reliability.md](system/reliability.md)).
- **Apps and services** (`kernel/app.c`, `kernel/init.c`): a command registered with `APP()` runs as its own
  task; the shell waits for it and forwards keys and Ctrl-C. `SERVICE()` apps are started and restarted by init.
- **Users and permissions** (`kernel/users.c`): `/etc/passwd`, `/etc/shadow` (PBKDF2-SHA256), `/etc/group`;
  each task carries a uid and gid that the VFS checks. Root-only commands are flagged `CMD_ROOT`.
  These checks bind commands, not code: any code in the image can call any kernel function.
- **Settings** (`kernel/settings.c`): typed key/value registry saved in `/etc/settings.conf`
  ([settings.md](system/settings.md)).
- **Time** (`kernel/clock.c`, `kernel/cron.c`, `net/ntp.c`): [time.md](system/time.md).
- **Random numbers** (`lib/random.c`): ChaCha20 CSPRNG seeded from virtio-rng or the CPU; fails closed without
  entropy ([network.md](network/network.md)).

## Hardware abstraction and drivers

Details: [porting.md](development/porting.md), [drivers.md](drivers/overview.md), [arm64-qemu.md](platforms/arm64-qemu.md).

Portable code calls only `include/hal.h`: `arch_*` (idle, yield, initial stack frame, interrupt masking, CPU
entropy) and `platform_*` (console, timer, time, reboot, watchdog, root block device, network start, entropy).
Drivers implement small interfaces: `struct blockdev` for the root disk, `struct netdev` for network links
([netif.md](drivers/netif.md)), `struct display` ([display-interface.md](graphics/display-interface.md)) and `vinput_poll` for the
display server.

## Storage and filesystem

Details: [filesystem.md](system/filesystem.md).

One SenFS file system (`make FS=littlefs` builds with littlefs instead) on the virtio-blk disk is mounted at `/` (a RAM disk when QEMU has no disk). The VFS
(`fs/vfs.c`) adds the virtual directories `/proc` (generated text files), `/dev` (`null`, `zero`, `random`) and
`/bin` (one entry per command), a global table of open files sized to the RAM ([syscall-design.md](kernel/syscall-design.md#limits-of-open-descriptors)), and Unix owners and modes kept by the file system.
Details: [kernel/vfs-and-senfs.md](kernel/vfs-and-senfs.md). On an A/B disk the system slots are outside the filesystem and write-protected by the block driver.

## Network

Details: [network.md](network/network.md), [netif.md](drivers/netif.md), [ssh.md](network/ssh.md), [security.md](security/security.md).

lwIP (IPv4, DHCP, DNS, TCP, UDP) runs in its own task. Link drivers register a `struct netdev`; the device layer
(`net/netdev.c`) is the only code that talks to lwIP on their behalf. Services: `sshd` (with `scp -O`), `httpd`,
`timesync`; an inbound [firewall](network/firewall.md), on by default (`/etc/firewall.conf`). Apps use lwIP sockets (C) or `net::TcpStream`/`UdpSocket` (Rust).

## Shell

Details: [shell.md](system/shell.md).

`shell/shell.c` reads lines from a `struct tty` (serial console or an ssh channel), `sh_interp.c` implements the
language (variables, `if`/`while`/`for`, `&&`/`||`, scripts), `sh_pipe.c` pipelines. Commands are rows in
`struct cmd` tables (`shell/cmd_*.c`, `net/cmd_net.c`, ...) or `APP()` entries collected by the linker in the
`.apps` section. The Terminal app runs a shell session on a pseudo-terminal ([pty-design.md](system/pty-design.md)).

## GUI and app model

Details: [gui.md](graphics/gui.md) (display server), [ui-guide.md](ui/ui-guide.md) and [rust-apps.md](apps/rust-apps.md) (apps),
[notifications.md](ui/notifications.md), [terminal.md](apps/terminal.md).

```
Rust app --> c3ui (ui.rs, immediate mode) --> win_* / gfx_* (sdk/include/win.h, sdk/include/gfx.h)
                                                   |
                 display server task "gui" (gui/compositor.c): windows, top bar, menus, input routing
                                                   |
                 ramfb framebuffer (drivers/display.c), virtio keyboard and tablet (drivers/vinput.c)
```

- The display server owns the screen and composes as many windows as memory holds; an app owns the pixels of its window and
  receives events through `win_wait`. Windows of a task that ended are removed by the server.
- A Rust app is a function `main(args)` in `rust/c3apps/src/apps/`, built as a program of its own
  (`rust/c3apps/src/bin/`). It runs as a process; a panic ends only that process.
- The screen size is the display's, read once when the display server starts (800x600 by default on QEMU).

## Updates and integrity

Details: [updates.md](system/updates.md), [immutable.md](system/immutable.md).

The running system image is read-only in memory. With the stage loader, the disk holds two signed system slots
and a data partition; `update apply` writes the inactive slot, the loader boots it on trial and rolls back if
it does not confirm.

## Legacy

Still in the tree and candidates for removal (see [code-audit.md](project/code-audit.md)):

- `apps/*.c` other than `syslogd`: small C example apps.
- Words such as "flash", "board", "chip" and "firmware" in comments and older docs.
