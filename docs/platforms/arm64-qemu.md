# ARM64 port (QEMU virt)

`make SOC=qemu-virt` builds MeoOS for AArch64 (Cortex-A53/A57 class, EL1) on QEMU's `virt` machine. The machine-specific
code is in `arch/arm64/` and `soc/qemu-virt/`, behind the HAL in `include/hal.h` as described in
[porting.md](../development/porting.md). Use `BUILD=build-arm64` so a separate build directory is used.

## Layout

| Where | What |
|---|---|
| `arch/arm64/start.S` | entry (drops EL2 to EL1 if needed), identity-mapped MMU (device 0-1 GB in 2 MB blocks, RAM 1-2 GB in 2 MB blocks with the image's code and read-only data read-only, RAM 2-4 GB as two 1 GB blocks), vectors, context switch (272-byte frame, `current_task->sp` at offset 0), entry to and from user mode |
| `arch/arm64/trap.c`, `mmu.c` | `svc` of a kernel task = yield, IRQ dispatch, system calls and faults of user processes, fault report + `task_fault()` (a faulting task dies, the kernel continues), the kernel lock ([smp.md](../kernel/smp.md)); per-process page tables |
| `soc/qemu-virt/platform.c`, `gic.c`, `uart.c`, `pci_host.c` | GICv2 or GICv3 (chosen at boot from `ID_AA64PFR0_EL1`), generic virtual timer (1 kHz tick, frequency from `CNTFRQ_EL0`), RAM size and cores from the device tree, PL011 console, PSCI reset and power-off, RAM disk fallback, PCIe host |
| `soc/qemu-virt/boot/`, `update_port.c`, `update.mk` | stage loader and platform glue for A/B system updates ([updates.md](../system/updates.md)); `make qemu-ab` boots through the loader |
| `drivers/` | virtio-blk (the persistent root disk, interrupt driven), virtio-net ([netif.md](../drivers/netif.md)), virtio-rng, virtio-input keyboard and tablet, ramfb or virtio-gpu screen, PL031 clock: [drivers.md](../drivers/overview.md) |
| `proc/` | user processes, system calls ([syscall-design.md](../kernel/syscall-design.md)) |
| `gui/compositor.c` | display server, window API (`sdk/include/win.h`) |
| `sdk/gui/gfx.c`, `gfx_fontdata.c` | drawing library (`sdk/include/gfx.h`), JetBrains Mono glyph atlas |
| `lib/libc_shim.c`, `include/libc/*.h` | the few libc pieces the toolchain lacks |
| `sdk/rust/meokit/` | `no_std` Rust crate: kernel bindings, c3ui toolkit |
| `rust/c3apps/` | `no_std` Rust crate: the system apps |

The build assumes no more of the processor than ARMv8.0: it is compiled with `-mcpu=cortex-a53+nocrc`, so the
compiler never emits the CRC32 instructions, which that version makes optional. SenFS uses them where the boot
processor has them (`arch_has_crc32()`, assumed the same on every core) and says which it took in the log.
Programs see the real processor in `AT_HWCAP`.

## Cores

Every run target starts QEMU with `-smp $(QEMU_SMP)`, default 2:

    make BUILD=build-arm64 QEMU_SMP=4 qemu

The kernel reads the cores from the device tree, starts them with PSCI `CPU_ON` and uses up to 8 (`MAX_CPUS`, the
most a GICv2 can address); a machine with more (GICv3) runs on the first 8 and says so in the log. `QEMU_SMP=1` gives the one-core system. Most test tools in `tools/` (`*-test.py`,
`guiperf.py`) take `QEMU_SMP` from the environment. Each core has its own GIC CPU interface (GICv3: its own
redistributor) and its own virtual timer interrupt (PPI 27); device interrupts go to core 0; SGI 0 is the interrupt
between cores. An idle core other than core 0 stops its tick and waits in `wfi`. The model, the boot sequence and the
per-core figures (`/proc/cpus`) are in [smp.md](../kernel/smp.md).

## Running on an Apple Silicon Mac (HVF)

`make qemu` emulates the CPU (QEMU's TCG): it works on any computer and is what the tests use. On a Mac
with an Apple Silicon chip the guest can run on the real CPU through macOS's Hypervisor.framework instead:

    make BUILD=build-hvf qemu-hvf

This opens a 1280x800 window with 2 GB of RAM; the shell is on the terminal that ran `make`. The pointer is
an absolute device: the window takes the input while the pointer is over it. Quit by closing the window, or
with Cmd+Q while the pointer is outside it.

**The Cmd key on macOS.** Cmd is the system's Leader key ([text-input.md](../ui/text-input.md#global-shortcuts)).
While the window has the input, Cmd combinations go to the guest, Cmd+Q included. The window targets (`qemu`,
`qemu-hvf`, `qemu-ab`) add `-display cocoa,full-grab=on` (`QEMU_WINDOW` in the Makefile), so that Cmd+Space,
Cmd+Tab and the other combinations of macOS go to the guest too. QEMU needs the Accessibility permission for
that (System Settings, Privacy & Security, for the terminal that runs `make`); without it QEMU warns and macOS
keeps its own combinations. `QEMU_WINDOW=` turns it off.

| Variable | Default | Meaning |
|---|---|---|
| `HVF_MEM` | `2G` | RAM given to the guest |
| `HVF_W`, `HVF_H` | `1280`, `800` | screen size; it is fixed at build time, so changing it rebuilds the display server |
| `ACCEL` | `tcg` | `make ACCEL=hvf qemu` (or `qemu-ab`, `qemu-nographic`) uses HVF with the default 128 MB and 800x600 |

Use a build directory of its own (`BUILD=build-hvf`): the screen size is compiled in, so sharing a
directory with `make qemu` rebuilds the display server at every switch.

Requirements and what differs from emulation:

- macOS on Apple Silicon and a QEMU with HVF (`qemu-system-aarch64 -accel help` lists `hvf`). Tested with
  QEMU 11.2.0 on an M2 Pro, macOS 27.2.
- HVF has no GICv2, so the machine is started with `gic-version=3` and `-cpu host`. The kernel reads the GIC
  version at boot and drives either; emulation keeps GICv2 and the Cortex-A57.
- A hypervisor emulates a device access from the fault syndrome, which the CPU only gives for plain
  load/store instructions. All device registers are therefore read and written with `mmio_read*()` /
  `mmio_write*()` (`arch/arm64/arch.h`), never through a pointer. See [porting.md](../development/porting.md).
- The timer frequency comes from `CNTFRQ_EL0` (24 MHz on Apple Silicon).

Memory: the kernel uses the RAM QEMU reports in the device tree (`-m`). RAM starts at 1 GB; up to the
4 GB mark it is identity mapped, and what lies above (more than 3 GB of RAM) is reached through the upper half of
the address space, because programs start at 4 GB ([arch-porting.md](../development/arch-porting.md)). The kernel heap gets 16 MB after the image
and the page pool for processes the rest ([kernel/memory-and-exec.md](../kernel/memory-and-exec.md#physical-memory)).

Checked on HVF: boot to the desktop, pointer, keyboard, apps, `guistress`, a file saved in Editor is
still there after a reset and after restarting QEMU, `-m` 2G, 3G, 4G and 8G, virtio-net (DHCP address,
ping, http and ssh from the host), virtio-rng, and booting through the stage loader (`ACCEL=hvf qemu-ab`).

The guest's ssh and http ports are forwarded to `SSH_PORT` (2222) and `HTTP_PORT` (8080) on this computer, as with `make
qemu`. SSH and the web server are off until switched on in the guest ([services.md](../system/services.md#start-on-demand)). QEMU
does not start if another program, such as a second MeoOS, already listens there: give the second one other ports, for
example `make BUILD=build-hvf SSH_PORT=2223 HTTP_PORT=8081 qemu-hvf`.

Measured on an M2 Pro (QEMU 11.2.0, 2 GB, no window, median of 5 runs, while the Mac was busy with other
work, so read them as a ratio rather than as exact times):

| | HVF | TCG |
|---|---|---|
| QEMU start to the desktop (`[gui]` line on the console) | 1.3 s | 2.2 s |
| `guistress 200` | 1.4 s | 9.9 s |
| shell loop counting to 20000 | 0.03 s | 1.3 s |
| 200 one-line appends to a file | 13.2 s | 17.4 s |
| host CPU with the desktop idle | 1.2 % of a core | 5.2 % |

File writes are not faster. Why has not been investigated.

Limits:

- The window shows one guest pixel per point and does not scale. For a resizable window add
  `-display cocoa,zoom-to-fit=on` to the QEMU command (not checked on a Retina panel).

## Design notes

- Kernel in C, apps in Rust. Every Rust app is a program of its own that runs as a **user process** with a private
  address space ([syscall-design.md](../kernel/syscall-design.md)); the system apps are stored in the read-only kernel image as
  `/system/apps/<name>`, installed packages on the data partition ([packages.md](../packages/packages.md)). A panic, a bad pointer
  or a runaway allocation ends only that app; its memory and its window (removed by the display server when the owner is
  gone) are reclaimed. Verified: 80 open/close cycles leave the page pool unchanged.
- Everything the display server needs from the hardware is behind four small pieces: a framebuffer (`display_open`,
  [display-interface.md](../graphics/display-interface.md)), an input source (`vinput_poll`, evdev-style events), a block device
  (`blockdev`) and the tick. A phone port replaces those with its panel, touch controller and flash drivers; touch
  arrives as the same absolute-pointer events (finger = left button).
- Shell commands, built-in services and the display server (`apps/`, `shell/`, `gui/compositor.c`) are still
  kernel tasks and trusted. Only programs (Rust apps, C programs built with `user/`) are isolated.

## Not done / limits

> MeoOS is a hobby project, provided as is and used at your own risk; back up before running it on a real
> machine. See [the note in the README](../../README.md#use-at-your-own-risk).

- Not run on real hardware. Installing on a phone additionally needs, per device: a boot path (bootloader
  unlock, an Image/boot.img format), display panel, touch, storage and power-management drivers and, for
  portrait/touch use, a touch-first window manager (windows are floating and use a mouse model today).
- Networking is IPv4 only, through QEMU's user-mode network; see [network.md](../network/network.md) for what works.
- The random number generator needs a hardware entropy source: `make qemu` adds `-device virtio-rng-device`.
  Without one (and without a CPU that has RNDR) ssh, passwords and `/dev/random` refuse to work rather than
  use predictable numbers. A host key or password hash made by a build from before this generator existed
  used a weak generator: delete `/etc/ssh/ssh_host_ed25519_key` and set passwords again on such a disk.
- Keyboard layout is US only. Input methods for other languages have a plug-in point but none is
  implemented ([text-input.md](../ui/text-input.md)).
