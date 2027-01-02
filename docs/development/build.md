# Building, running and testing

Everything needed to get from a checkout to a running system, and to check a change. The main target is
ARM64 on the QEMU `virt` machine (`SOC=qemu-virt`); amd64 (`SOC=qemu-pc`) is described in [amd64-qemu.md](../platforms/amd64-qemu.md).

## Get the source

`sdk/` (the App SDK) and `senfs/` are git submodules. Clone with `git clone --recurse-submodules`, or run `git submodule update --init` in
an existing clone, also after pulling. The build stops with a message while either is empty.

## Prerequisites

| Tool | Used for | macOS (Homebrew) |
|---|---|---|
| GNU make | the build | preinstalled |
| `aarch64-elf-gcc` and binutils | kernel, drivers, display server, stage loader | `brew install aarch64-elf-gcc` |
| Rust (rustup) with target `aarch64-unknown-none-softfloat` | `sdk/rust/meokit`, `rust/c3apps` | `rustup target add aarch64-unknown-none-softfloat` |
| the Rust target `aarch64-unknown-none` | the ARM64 apps in crates of their own, such as `rust/music`, `rust/video` and `rust/wget` (vector code) | `rustup target add aarch64-unknown-none` |
| the Rust target `aarch64-unknown-linux-musl` | the PDF render helper, `rust/pdfrender` ([pdf.md](../apps/pdf.md)) | `rustup target add aarch64-unknown-linux-musl` |
| the Rust target `x86_64-unknown-linux-musl` | the same on amd64: `rust/music`, `rust/wget`, `rust/awk`, `rust/software`, `rust/video` (compile target only, [https-design.md](../network/https-design.md#the-amd64-target)) | `rustup target add x86_64-unknown-linux-musl` |
| `qemu-system-aarch64` | running | `brew install qemu` |
| Python 3 (standard library only) | signing and update images (`tools/c3update.py`, `sdk/tools/c3sign.py`) | preinstalled |

Optional: `ccache` (`brew install ccache`), see [Compiler cache](#compiler-cache).

`sdk/tools/genfont.py` (regenerates the font atlas, run by hand) also needs Pillow.

On Linux the build is **not tested**. It uses only tools that exist there; distributions often ship only
`aarch64-linux-gnu`, and the Arm GNU toolchain's `aarch64-none-elf` can be passed with `CROSS=`. A PC (amd64)
build on macOS also needs `brew install x86_64-elf-gcc`.

## Build

```sh
make SOC=qemu-virt BUILD=build-<name>
```

- `SOC=qemu-virt` is the default and may be omitted.
- **Always pass your own `BUILD` directory.** Several checkouts and worktrees build side by side; a shared
  `build/` directory mixes their objects. Every `build-*/` directory is ignored by git.
- Output: `$(BUILD)/c3os.elf` (what QEMU loads) and `c3os.map`. The last lines of the build are the section
  sizes from `size`. The raw `c3os.bin` is only made for the update image (`make ab`).
- The default goal is the ELF. `make all` makes the raw `c3os.bin`. App packages have targets of their own
  (`pkg`, `pkg-disk`, `pkg-test`, `pkg-test-samples`: [packages.md](../packages/packages.md)).
- The Rust crate is built by cargo into `$(BUILD)/rust/`: one program per app, linked against the C library
  for apps (`$(BUILD)/user/libc3.a`) and placed in the system image (`user/user.mk`). Cargo runs on every
  `make` and does nothing when the crate is unchanged.
- The language packages in `languages/` are built and signed by the same build and linked into the image as
  `/system/packages` (`$(BUILD)/pkgs/system/`, [packages.md](../packages/packages.md#languages-that-come-with-the-system)).

What happens: `Makefile` includes `soc/$(SOC)/soc.mk` (toolchain prefix, linker script, QEMU targets) and
`arch/$(ARCH)/arch.mk` (CPU flags, Rust target), compiles every `.c` and `.S` file found by wildcard in
`kernel fs shell lib net apps gui drivers arch/$(ARCH) soc/$(SOC)` plus the listed third-party sources, builds
the Rust library, and links everything with `soc/qemu-virt/link.ld`.

amd64 is the same command with `SOC=qemu-pc` and its own build directory; it needs `x86_64-elf-gcc` and the
Rust target `x86_64-unknown-none`, produces `c3os.bin` (what QEMU loads there) and has the `qemu` and
`qemu-nographic` targets, `qemu-uefi` and `qemu-uefi-nographic` (the same image started by UEFI firmware),
but not the A/B ones. Details: [amd64-qemu.md](../platforms/amd64-qemu.md). **A change to shared
code should build for both targets**:

```sh
make SOC=qemu-pc BUILD=build-<name>-amd64
```

Cargo does not see the C libraries (`libc3.a`, `libssh.a`) or `sdk/user/app.ld`, which the programs are linked with.
The Makefile therefore links a program again when one of them is newer than its last link, by cleaning that
package's own cargo output first; app packages (`make pkg`) are treated the same way. `tools/relink-test.sh`
checks it: it changes the C library for a moment and looks for the change in every program and in the image.

## Kernel changes

In a build directory that has a full build, `make` after a change to a kernel `.c` file compiles that file and
links the image; no program is built again. The programs are built again, all of them, when:

- the build directory is new (Rust is not cached, [below](#compiler-cache));
- a source of the C library or of libssh is compiled again (`lib/`, parts of `gui/` and `kernel/`, listed as
  `USER_SRCS` and `USER_SSH_SRCS`, or a header they include), even if only its time changed, as after a checkout:
  the new library makes every program link again with link-time optimisation.

`APPS_FROM=<build directory>` takes the programs from an earlier full build and builds none of them. The image has
the desktop and the apps as usual:

```sh
make SOC=qemu-virt BUILD=build-<name>                                                   # once, in any checkout
make SOC=qemu-virt BUILD=build-<name>-k APPS_FROM=<path>/build-<name> qemu-nographic    # after each kernel change
```

- It is for development. Nothing about signing, updates or PC images changes.
- The programs are used only if this tree would build the same ones. Every full build records in
  `$(BUILD)/apps.manifest` the options and a SHA-256 of each source the programs read; `tools/appreuse.py` compares
  them with the tree and names what differs. A change to anything the programs are made of, the interface between
  kernel and programs included, needs a full build. A header that only the kernel includes does not.
- `APPS_FROM=$(BUILD)` reuses the programs of the same directory, also after times changed but contents did not.
- A build with `ONLY=` removes the record, because its other programs are out of date.

## One system app as an update

The apps listed in `rust/c3apps/updatable.conf` can be updated without the kernel
([app-kernel-split.md](../system/app-kernel-split.md)). After raising the app's version there:

```sh
make SOC=qemu-virt BUILD=build-<name> sysapp APP=editor ONLY=editor   # ONLY= needs one full build before
```

It writes `$(BUILD)/sysapps/editor/app.elf` and `app.sys`, signed with the vendor **test** key of the build unless
`SYSAPP_KEY=` names another; `SYSAPP_FLOOR=x.y.z` marks older versions as unsafe. Putting the two files into a
package and installing it is **Planned**.

A kernel runs updated copies only when it was built with a release key (`PKG_PUBKEY`) or, for development, with
`SYSAPP_TEST=1`.

`make abi-check` fails when a header of the interface between kernel and programs changed: decide whether
`C3_ABI_VERSION` (`sdk/include/c3os_abi.h`) needs a new number, then run `python3 sdk/tools/abi-check.py --update`.

## Working on one app

A change to an app does not recompile the C code, but all apps live in one crate, so a plain `make` then links
every program again. `ONLY=<app>` builds that one program (the file name in `rust/c3apps/src/bin/`), keeps the
others and relinks the image:

```sh
make SOC=qemu-virt BUILD=build-<name>                                   # once
make SOC=qemu-virt BUILD=build-<name> ONLY=explorer qemu-nographic      # after each change
```

`ONLY=` stops with a message if the build directory has no full build yet, or if a file under `include`, `user`,
`lib`, `sdk/rust/meokit`, `rust/keyvault` or `rust/c3apps/Cargo.toml` is newer than the last full build: the other
programs would be out of date. The other programs also keep their old copy of the shared modules in
`rust/c3apps/src`, so **build without `ONLY=` before you hand the branch over**. A change to the kernel or display server is
compiled as usual; only the programs are limited.

## App folders

Every build reads the app folders (`rust/c3apps/src/bin/<name>/`, [app-layout.md](app-layout.md)) and writes their
lists to `$(BUILD)/gen` (`tools/genapps.py`). It stops when a folder lacks its `system` file or takes a name that
exists. A folder marked `test-only` is in the image only with `TESTS=1`.

## Compiler cache

If `ccache` is installed, the C compiler runs through it (`tools/ccache.mk`), and every checkout on the
computer shares the results. Without it nothing changes. It covers C and assembly only:

- **Rust is not cached.** Each app is linked with link-time optimisation, which a compiler cache cannot store,
  and `sccache` got no hits across two checkouts in different directories, so the build does not use it.
- Files with `.incbin` (the time zone table, the system image) are always compiled.
- Debug information names the compile directory `.`: start the debugger in the root of the checkout.

The cache is ccache's own directory, outside the repository, limited to 5 GB by default (`ccache -M <size>`
changes it, `ccache -s` shows hits). `make ... CCACHE=` builds without it.

## Variables

| Variable | Default | Meaning |
|---|---|---|
| `BUILD` | `build` | output directory |
| `ONLY` | empty | build only this app's program, [above](#working-on-one-app) |
| `APPS_FROM` | empty | take the programs from that build directory and build none, [above](#kernel-changes) |
| `CCACHE` | `ccache` if installed | compiler cache for C; empty turns it off |
| `OPT` | `-O2` | optimisation flags; also the place for one-off `-D` test switches |
| `CROSS` | `aarch64-elf-` | toolchain prefix |
| `SOC_CFLAGS` | empty | extra flags, for example `-DGUI_W=1024 -DGUI_H=768` for another screen size |
| `QEMU_SMP` | `2` | cores of the virtual machine (`-smp`); the kernel uses up to 8, and 1 works ([smp.md](../kernel/smp.md)) |
| `QEMU_MEM` | `128M` | guest RAM. The linker script gives the image and heap 118 MB, so more RAM is not used today |
| `DISK`, `DISK_MB` | `$(BUILD)/disk.img`, `4096` | root filesystem disk image and its size in MB; created sparse on the first run, and never replaced or resized by a build ([growing](#growing-a-disk-image)) |
| `TEST_IMAGE` | empty | `1`: every test switch at once, the image a test round runs on ([testing.md](testing.md#a-test-round)). Never for a release |
| `AUDIO` | empty (`1` for `pc-image`) | `1` builds the sound layer (`audio/`, `drivers/vsnd.c`, `drivers/hda*.c`, and on the PC the VT-d query); test it with `tools/audio-qemu-test.py <build dir>` and `tools/audio-stall-test.py <build dir>` (both need `TESTS=1` too) ([audio-design.md](../system/audio-design.md)) |
| `MODULES` | `1` on amd64, else empty | `1` (amd64 only; `MODULES=` turns it off): the network, input, USB keyboard, mouse and Bluetooth drivers, and with `AUDIO=1` the sound drivers, and with `IGD=1`, `IGD_RENDER=1` or `IGD_AUDIO=1` the Intel GPU driver, are signed files in the image that can be replaced without a new kernel ([driver-modules.md](../drivers/driver-modules.md)) |
| `KMOD_KEY` | test key | private vendor key that signs the driver modules; required with `PKG_PUBKEY`, unless `MODULES=` |
| `DRIVER_REPO`, `DRIVER_REPO_PUBKEY` | empty, the vendor's key | address of the MeoOS repository that offers driver modules (`drivers.list`) and the graphics package (`repo.list`), and the public key of both lists ([missing-drivers.md](../drivers/missing-drivers.md)). Empty: Software cannot check for drivers and offers no graphics package |
| `QEMU_AUDIO` | empty | QEMU options for a sound device, for example `-audiodev wav,id=a0,path=out.wav -device virtio-sound-device,audiodev=a0` |
| `SSH_PORT`, `HTTP_PORT` | `2222`, `8080` | host ports (on 127.0.0.1) forwarded to the guest's ports 22 and 80 |
| `SSHD` | `1` | `0` builds an image without the SSH server (no `sshd` command, no `sshd` line in a fresh `/etc/inittab`); the SSH client stays. Plan behind it: [ssh-server-package.md](../network/ssh-server-package.md) |
| `QEMU_NET`, `QEMU_RNG` | user-mode network, virtio-rng | set empty to run without the device |
| `VERSION` | `0.1.0` | system version `X.Y.Z`: `uname`, About and the update image, see [updates.md](../system/updates.md#version-numbers) |
| `UPDATE_PUBKEY`, `UPDATE_SIGN_KEY` | test key, test key | update signing, see [updates.md](../system/updates.md) |

## Run

> MeoOS is a hobby project, provided as is and used at your own risk; back up before running it on a real
> machine. See [the note in the README](../../README.md#use-at-your-own-risk).

| Target | What it does |
|---|---|
| `make BUILD=... qemu` | QEMU window with the desktop; the serial console (login and shell) is on the terminal. On macOS the window has `full-grab=on` (`QEMU_WINDOW`), so that Cmd combinations reach the guest ([arm64-qemu.md](../platforms/arm64-qemu.md#running-on-an-apple-silicon-mac-hvf)) |
| `make BUILD=... qemu-nographic` | no window, serial console only. `Ctrl-A X` quits QEMU |
| `make BUILD=... qemu-venus` | the desktop with a virtio-gpu that has Vulkan, on an Apple Silicon Mac; needs a patched QEMU ([virtio-gpu.md](../graphics/virtio-gpu.md)) |
| `make BUILD=... ab` | build the stage loader, a signed system image and an A/B disk |
| `make BUILD=... qemu-ab`, `qemu-ab-nographic` | boot through the stage loader from the A/B disk |
| `make BUILD=... clean` | delete the build directory, including its disk images |

- First login: `root`, no password. Set one with `passwd`; `sshd` refuses accounts without a password.
- SSH is off by default: `service enable sshd` and `service start sshd` on the console, once per disk image.
- From the host: `ssh -p $(SSH_PORT) root@127.0.0.1`, `http://127.0.0.1:$(HTTP_PORT)/` after `service enable httpd` and `service start httpd`.
- The disk image keeps files between runs. Delete it to start from an empty disk.
- When several QEMU instances run on one host, give each its own `SSH_PORT` and `HTTP_PORT`, and stop only the
  instance you started.
- Without `-device ramfb` the display server stays idle and the system is used from the console and ssh.
  Without virtio-rng (and without a CPU random instruction) ssh, passwords and `/dev/random` refuse to work.

The QEMU machine and device options are explained in [arm64-qemu.md](../platforms/arm64-qemu.md) and
[drivers.md](../drivers/overview.md).

## Growing a disk image

An image keeps the size it was created with. `make disk-grow` makes an existing one `DISK_MB` large (4096
unless given) with its files kept. Stop the virtual machine first. Only SenFS volumes can grow, and nothing is
ever made smaller.

```sh
make disk-grow                                  # $(BUILD)/disk.img
make disk-grow DISK=build/ab-disk.img DISK_MB=4096
```

`make disk-grow` changes the data partition only. The system slots of an A/B disk are enlarged by writing a new
disk file, [updates.md](../system/updates.md#slot-size-and-disks-with-16-mb-slots).

A grown disk is refused by a MeoOS build from before this feature, also one started by a rollback to the other
system slot ([senfs-tool.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-tool.md) section 2.1). `make disk-grow` therefore looks first and
changes nothing if such a build could boot the disk (`tools/disk-grow.py`):

* A/B disk: every slot that holds a complete system must be able to read a grown volume. If one cannot, install a
  current update twice, so that both slots hold one.
* Other disks: the kernel the disk is run with must be able to, `$(BUILD)/c3os.elf` unless `KERNEL=` names another.

A build shows that it can by a string in its image; builds made before the check was added do not have it and
are refused too. `senfs grow` by itself checks none of this. Tests: `make disk-grow-test`.

## Copying files to and from the disk

With the virtual machine stopped:

```sh
make put FILE=notes.txt                     # to /data/inbox/notes.txt on $(BUILD)/disk.img
make put FILE=notes.txt TO=/root/notes.txt
make get FILE=/root/notes.txt TO=copy.txt   # without TO: notes.txt in the current directory
```

`DISK=` names another image, also an A/B disk. A file that is put belongs to root with mode 0644 and replaces
what has that name. Both refuse while any process has the image open (`tools/disk-file.py`), because two writers
destroy a volume. For trees, owners and modes use the [senfs tool](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-tool.md) directly.

## Check a change

`tests/run.sh` builds and runs the QEMU test cases, and `tools/test-round.py` runs a whole test round
([testing.md](testing.md)). Before a branch is handed over:

1. `make SOC=qemu-virt BUILD=build-<name>` finishes with no new compiler warning. A clean build is free of C
   warnings and prints one known Rust warning ([code-audit.md](../project/code-audit.md)). Warnings only show when a
   file is recompiled, so check with a clean build directory.
2. `make ... qemu-nographic` boots to the login prompt, and the feature you touched works.
3. For GUI changes, run `make ... qemu` and try the affected app; `gtest` and `guistress` are smoke tests.
   For changes to the display server or `win.h`, also run `tools/gui-headless-test.py` with and without
   `--display`.
4. For scheduler, locking or interrupt changes, run `smptest` in the guest with `QEMU_SMP=4`
   ([smp.md](../kernel/smp.md#testing)).

Host-side scripts:

| Script | Checks | State |
|---|---|---|
| `tools/update-test.py` | A/B update, verification and rollback through QEMU | ARM64 |
| `tools/module-qemu-test.py` | driver modules: replaced without a new kernel, refused files, faulty drivers, every module's device used ([driver-modules.md](../drivers/driver-modules.md)); wants `MODULES=1` (with `AUDIO=1` for the sound part) `MODULES_ALSO=usb_hid` and the target `module-tests` | amd64 |
| `tools/gpu-lost-test.py` | a GPU driver that faults with work open and memory mapped ([gpu-driver-module.md](../drivers/gpu-driver-module.md#tests)); wants `MODULES=1 IGD=1 IGD_RENDER=1 IGD_AUDIO=1 AUDIO=1 KEXEC=1 TESTS=1` and `module-tests`; no Intel GPU is used | amd64 |
| `tools/gpu-window-test.py` | windows that show GPU buffers, drawn by the kernel, by a composer and with page flips ([gpu-window-buffers.md](../graphics/gpu-window-buffers.md#tests)); wants the same build as `gpu-lost-test.py`; no GPU is used | amd64 |
| `tools/gpudesktop-order-test.py` | the GPU desktop service waits for a driver whose screen opens slowly ([gpu-driver-module.md](../drivers/gpu-driver-module.md#tests)); wants the same build as `gpu-lost-test.py`; no Intel GPU is used | amd64 |
| `tools/graphics-package-test.py` | the graphics package on the Drivers tab, from offering it to removing it ([missing-drivers.md](../drivers/missing-drivers.md#the-graphics-package)); the build of `gpu-lost-test.py` plus `KEXEC=1 TEST=1 DRIVER_REPO=/data/drivers`; no Intel GPU is used | amd64 |
| `tools/sysapp-qemu-test.py` | one system app updated without the kernel: install, restart, revert, a damaged and a crashing copy ([app-kernel-split.md](../system/app-kernel-split.md)); wants a `SYSAPP_TEST=1` build | ARM64, amd64 |
| `tools/sysapp-test.py` | the list and the signed record of `tools/sysapp.py`; needs Python only | host only |
| `tools/appreuse-test.py` | what `APPS_FROM=` accepts and refuses, on a made-up checkout ([above](#kernel-changes)); needs Python only | host only |
| `tools/syscall-bench.py` | cost of the Linux system calls, on MeoOS and on Linux side by side ([syscall-performance.md](../kernel/syscall-performance.md)) | ARM64, Apple Silicon Mac |
| `tools/rtc-test.py` | hardware clock: time at boot without a network, `-rtc base=`, write-back, a clock that cannot be right ([time.md](../system/time.md#commands)) | ARM64 |
| `tools/guiperf.py` | display server: CPU, frame times and memory per scenario, pace of transitions, soak test, reference screenshots ([compositor-perf.md](../graphics/compositor-perf.md)). The soak test compares pictures with Pillow if it is installed | ARM64 |
| `tools/alarm-test.py` | alarm table: relative, wall-clock and daily alarms, clock set, zone change, reboot, missed alarms ([alarms.md](../system/alarms.md)); about three minutes | ARM64 |
| `tools/svc-test.py` | service manager: files, order, restart delays, the `service` command ([services.md](../system/services.md)); about six minutes | ARM64 |
| `tools/net-test.py` | DHCP, DNS, random numbers, TCP and UDP from a Rust app, ssh login; the socket system calls once processes exist ([network.md](../network/network.md)). Needs Internet access | ARM64 |
| `tools/gui-headless-test.py` | the window API when there is no display server: boots without a framebuffer, runs `gtest api` (every `win_*` call returns its error value at once), a GUI app ends with `no display`, no restart, no fault. `--display`: the same calls next to a running display server, and a GUI app starts. No network, no ports | ARM64 |
| `tools/inject-test.py` | injected input, trusted windows and screenshots ([gui.md](../graphics/gui.md#injected-input-and-trusted-windows)): the injected flag on every event type and its absence on real input sent through QEMU, the drop rules, the stacking band, the power menu, the screenshot shield, the wiped event queue. Needs a test image in its own build directory: `make SOC=qemu-virt BUILD=build-inject-test SOC_CFLAGS=-DINPUT_INJECT_TEST`. With `--normal` and the build directory of a normal image: it has no test command and real clicks and keys reach GUI apps. No network, no ports | ARM64 |
| `tools/fullscreen-test.py` | full screen windows ([gui.md](../graphics/gui.md#full-screen)): entering and each refusal, the line after entry, Super, focus loss, a prompt, the lock, place and size coming back. Needs `TEST=1` | ARM64 |
| `tools/restrict-qemu-test.py` | a process that restricts itself ([sandbox-design.md](../security/sandbox-design.md#restricted-processes)): every system call number, what still works, a resize of its window; builds its own image (`TESTS=1 AUDIO=1`). No network, no ports | ARM64 |
| `tools/ssh-test.py` | SSH server security regression test: logins, packets before login, limits, privileges, session end ([ssh-security.md](../security/ssh-security.md)); uses `tools/security/sshlib.py` | ARM64 |
| `tools/ssh-host/run.py` | the SSH library (`lib/ssh/`) built as a program on this computer and tested in both roles against stock OpenSSH; no QEMU ([ssh-client-design.md](../network/ssh-client-design.md)) | host |
| `tools/ssh-term-test.py` | a login session with the OS's `ssh` typed into the Terminal app (`top`, `vi`, window resize, `exit`) against an OpenSSH server on this computer; screenshots in `<build>/term-test/` | ARM64 |
| `tools/arctool-test.sh` | command lines, paths and system folders of the archive commands ([archive-commands.md](../system/archive-commands.md)). Needs rustc only | host only |
| `tools/archive-test.py` | the archive library against Python's `zipfile` and `tarfile` and the host's `tar`, `zip`, `unzip`, in both directions; `--large` adds an archive over 4 GB ([archives.md](../apps/archives.md)). Needs cargo, no QEMU | host only |
| `make senfs-test` | the SenFS library and `senfs` tool: unit, file, model, crash, corruption, I/O error, out-of-space and golden-image tests, built normally and with sanitizers into `senfs/build/` ([senfs-design.md](https://github.com/tuanvu0995/senfs/blob/main/docs/senfs-design.md)). Needs only the build machine's C compiler; no QEMU | host only |

## Troubleshooting

| Symptom | Cause |
|---|---|
| `aarch64-elf-gcc: command not found` | toolchain not installed, or pass `CROSS=<prefix>` |
| cargo: `can't find crate for core` | `rustup target add aarch64-unknown-none-softfloat`; the build uses rustup's cargo from `~/.cargo/bin` |
| `[gui] no display` | QEMU started without `-device ramfb` or `-device virtio-gpu-pci` (expected with a custom `QEMU_ARGS`) |
| QEMU: `Could not set up host forwarding rule` | `SSH_PORT` or `HTTP_PORT` is in use: another instance is running, choose other ports |
| ssh: connection refused or closed at once | root has no password yet, or the generator has no entropy (`rng` command) |
| the old files are back after a rebuild | the disk image persists on purpose; delete `$(BUILD)/disk.img` |
