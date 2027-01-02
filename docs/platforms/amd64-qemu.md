# amd64 port (QEMU PC)

`make SOC=qemu-pc` builds MeoOS for x86-64 on QEMU's `q35` machine. It is the same system as the ARM64 build:
the same kernel, display server, drivers for virtio devices and Rust apps. Only `arch/x86_64/` and
`soc/qemu-pc/` are specific to it ([arch-porting.md](../development/arch-porting.md) describes the split).

The minimum supported configuration is **2 GB of RAM**; that is what `make qemu` starts.

## Build and run

Needs QEMU, an `x86_64-elf` GCC and the Rust targets `x86_64-unknown-none` and `x86_64-unknown-linux-musl`:

    brew install qemu x86_64-elf-gcc
    rustup target add x86_64-unknown-none x86_64-unknown-linux-musl

    make SOC=qemu-pc BUILD=build-amd64                  # build-amd64/c3os.bin (and c3os.elf for debugging)
    make SOC=qemu-pc BUILD=build-amd64 qemu             # window with the GUI; the shell is on this terminal
    make SOC=qemu-pc BUILD=build-amd64 qemu-nographic   # shell only (Ctrl-A X quits)

On macOS the window of `qemu` gets `-display cocoa,full-grab=on` (`QEMU_WINDOW`, [arm64-qemu.md](arm64-qemu.md)),
so that the Cmd key, the system's Leader key, reaches the guest.

Variables: `QEMU_MEM` (default `2G`), `QEMU_CPU` (default `max`), `DISK` (default `build-amd64/disk.img`, a
64 MB raw image created on first use; delete it to start fresh), `QEMU_ACCEL` (`kvm` or `hvf` on an x86 host),
`SSH_PORT` and `HTTP_PORT` (default 2222 and 8080: ports on 127.0.0.1 forwarded to the guest's ssh and http
servers), `QEMU_NET` and `QEMU_RNG` (set empty to start without the network or the entropy device).
The first login is `root` with no password.

Entropy for the kernel generator comes from two sources that are XORed when both deliver (`hw_entropy()` in
`drivers/vrng.c`): the virtio-rng device and the CPU's RDSEED/RDRAND, which `-cpu max` exposes. Either one is
enough. With neither (`QEMU_RNG=` and a CPU model such as `qemu64`) the generator stays unseeded and ssh,
passwords and `/dev/random` refuse to work, as on ARM64. `rng` shows the state, `rng test` checks the output.

Sound is built with `AUDIO=1` (the `pc-image` goal sets it). The device is Intel HDA, `-device ich9-intel-hda
-device hda-duplex,audiodev=a0` with an `-audiodev` of your choice ([audio-design.md](../system/audio-design.md#intel-hda-drivershdac));
no make variable adds it, so give the options to QEMU yourself or use `tools/audio-qemu-test.py <build>`.

## Speed

On a Mac with an Apple chip, x86-64 code is emulated instruction by instruction (QEMU TCG). The system is
usable, but everything is several times slower than the ARM64 build on the same Mac and than it would be on a
real PC. Timings taken this way say nothing about amd64 hardware, so none are given here. The boot log's
"cpu N MHz" is the emulated TSC rate, not a measure of speed.

## How it boots

QEMU loads `c3os.bin` itself (`-kernel`), using the **Multiboot 1** header at the start of the image with
explicit load addresses, so a flat binary is enough and no boot loader has to be installed. Chosen because it
is the shortest path that is also stable: QEMU's built-in loader, about 60 lines of entry code, and the same
image also boots from GRUB. The loader enters in 32-bit protected mode at 2 MB; `arch/x86_64/start.S` checks
for long mode and no-execute support, enters long mode on a throw-away identity map and reaches `start64`,
the 64-bit entry every loader uses. From there `early_paging()` (`early.c`, position independent) builds the
kernel's page tables for wherever the image is, and the kernel continues at its link address.

### UEFI

The same file is also an EFI application: it starts with a PE/COFF header, so UEFI firmware loads it as
`\EFI\BOOT\BOOTX64.EFI` and calls `efi_entry`. There is no separate boot loader. `efi_main()`
(`arch/x86_64/efi.c`, position independent like `early.c`) fills a `struct boot_info` from the firmware:

- the memory map with its types (only free RAM becomes usable; ACPI, ACPI NVS, runtime and reserved ranges
  never reach an allocator)
- the framebuffer the firmware left on screen (GOP) and, where the adapter is a PCI device, which one
- the ACPI RSDP
- the GPT disk GUID and the partition GUID of the device the file was read from

It then copies the image to a 2 MB aligned address below 4 GB, leaves boot services and jumps to `start64`.

    make SOC=qemu-pc BUILD=build-amd64 qemu-uefi             # under OVMF, the firmware that comes with QEMU
    make SOC=qemu-pc BUILD=build-amd64 qemu-uefi-nographic

These present `build-amd64/esp/` to the firmware as a FAT disk. For a disk image shaped like a boot stick,
`tools/mkesp.py <image> EFI/BOOT/BOOTX64.EFI=build-amd64/c3os.bin` formats the EFI system partition of a GPT
image (made by `tools/mkgpt.py`) as FAT32 and puts the file there.

What the kernel does with the handover today: it uses the memory map, keeps a framebuffer that lies in RAM
out of the heap, prints the rest at boot (`[boot] UEFI: ...`) and offers it to drivers through
`platform_boot_fb()` and `boot_disk_guid()`. The screen is still QEMU's ramfb; drawing to the firmware
framebuffer and reading the ACPI tables are **Planned**.

## Layout

| Where | What |
|---|---|
| `arch/x86_64/start.S` | PE/COFF and Multiboot headers, UEFI and 32-bit entries, the common 64-bit entry, trap stubs, context switch (22-word frame, `current_task->sp` at offset 0 as on ARM64) |
| `arch/x86_64/efi.c` | UEFI entry: firmware calls, `struct boot_info`, exit from boot services |
| `arch/x86_64/arch.c` | GDT/TSS/IDT setup, first frame of a task, `arch_entropy()` (RDSEED, else RDRAND) |
| `arch/x86_64/trap.c` | interrupt dispatch, `int $0x80` = yield, fault report + `task_fault()` |
| `arch/x86_64/layout.h` | the address space layout: `KERNEL_VMA`, `DMAP_BASE` |
| `arch/x86_64/early.c` | the first page tables, built before the kernel runs at its link address |
| `arch/x86_64/mmu.c` | final page tables and protections, page attribute table, `arch_map_io()` |
| `arch/x86_64/mmu_user.c`, `user.c`, `user.S`, `signal.c`, `abi.h` | user processes: address spaces, ring 3, system calls, signals ([arch-porting.md](../development/arch-porting.md#amd64)) |
| `arch/x86_64/bootinfo.h`, `boot.c` | `struct boot_info`, the one structure a loader hands over (memory map, framebuffer, ACPI RSDP, boot disk GUIDs); conversion from Multiboot; choice of the heap's RAM |
| `soc/qemu-pc/cmos_rtc.c`, `cmos_time.c` | the CMOS clock, read only ([time.md](../system/time.md#the-pcs-cmos-clock)) |
| `soc/qemu-pc/cpuclock.c`, `cpuclock_hwp.c`, `cpuclock_eist.c`, `cpuidle_mwait.c`, `rapl.c`, `hwp.c`, `pstate.c`, `cstate.c` | the Intel backends of clock (HWP, Enhanced SpeedStep), deep idle (MWAIT) and package energy (RAPL) for the shared front `kernel/cpupower.c`; logs what the cores run at ([pc-boot.md](pc-boot.md#processor-clock), [cpu-power.md](cpu-power.md)) |
| `soc/qemu-pc/platform.c` | 8259 interrupt controller, PIT tick (1 kHz), TSC clock, reset, power-off, PCI host hook |
| `soc/qemu-pc/uart.c` | 16550 console on COM1 |
| `drivers/pci.c`, `drivers/bus/virtio_pci.c` | PCI core, virtio over PCI |
| `drivers/vblk.c`, `vnet.c`, `vrng.c`, `vinput.c`, `display.c` | shared with ARM64: disk, network, entropy, keyboard and tablet, ramfb screen |
| `drivers/e1000e.c` | shared with ARM64: Intel gigabit Ethernet, for the PC's onboard port ([e1000e.md](../drivers/e1000e.md)) |

## Design notes

- Address space (`layout.h`): the kernel is a higher-half kernel. The image is linked at
  `0xffffffff80000000` and may sit at any 2 MB aligned physical address below 4 GB (Multiboot: 2 MB). All
  usable RAM and all device memory appear in a direct map at `0xffff800000000000` + physical address. The
  lower half is each user process's own (the kernel's tables map nothing there: a NULL pointer faults).
- Protections: nothing is both writable and executable. The image is mapped with 4 KB pages in three
  parts: code read-only and executable, constants read-only, data and `.bss` read/write; only code is
  executable. The image is not in the direct map, so there is no second, writable view of it. The linker
  script declares the three parts as separate segments (`soc/qemu-pc/link.ld`).
- Pointers are not physical addresses. Drivers convert with `virt_to_phys()` before giving an address
  to a device, and reach firmware tables and BARs with `arch_map_io()` (`include/hal.h`).
- Heap: all usable RAM above 1 MB that the boot loader's memory map reports, except the image: first the
  largest range below 4 GB (`platform_ram()`), then the other ranges, those above 4 GB last
  (`platform_ram_more()`). The boot log lists the large ranges and the totals (`[mem]`).
- Device memory: `arch_map_io()` maps any physical range below 64 TB into the direct map, with 2 MB pages
  where the range allows and 4 KB pages otherwise. `IO_UNCACHED` and `IO_WRITE_COMBINE` are set in the page
  attributes (the page attribute table has a write-combining entry), independent of the firmware's MTRRs.
- The kernel uses no SSE/x87 and no red zone; `libgcc` is not linked. Rust apps are built for the soft-float
  `x86_64-unknown-none` target and reach C through the GOT, which the linker script keeps read-only.
- A double fault, NMI or machine check runs on its own stack (TSS IST 1), so a kernel stack overflow is
  reported instead of resetting the machine.
- A PCI line is set to level triggered at the 8259 when a driver asks for it, and the devices on the line that
  have no handler get INTx switched off ([e1000e.md](../drivers/e1000e.md#the-shared-interrupt-line)).
- Interrupts: virtio-net and virtio-input use the legacy INTx line that the firmware routed to the 8259
  (`pci_irq_request()`, lines may be shared); disk and entropy device are polled, as on ARM64. xHCI, e1000e
  and HDA use MSI through the local APIC where they offer it
  ([drivers.md](../drivers/overview.md#message-signalled-interrupts)). MSI-X is **Planned**.
- Network: QEMU's user-mode NAT, the same as on ARM64 ([network.md](../network/network.md)).

## Verified

In QEMU 11.2 (TCG on an Apple-silicon Mac), headless, driven through the serial console and QMP, on a fresh
disk, with the default devices:

- boot to the login prompt, root shell, a file written to and read back from the file system on the virtio disk
- `rng test` passes with virtio-rng and the CPU source both present
- network: DHCP address, `ping` of the gateway, NTP time through DNS, a file fetched from the guest's `httpd`
  and the banner of its `sshd` through the forwarded host ports
- the display server; Start menu opened with a mouse click; Files, Terminal, Task Manager, Applications,
  System Settings and Editor opened from it; text typed into Editor through the virtio keyboard (mouse and
  keyboard events arrive by interrupt)
- no fault or driver error in the console log of that run
- UEFI: under OVMF (edk2 firmware shipped with QEMU 11.2) the image boots to the login prompt and the
  display server, from a FAT directory disk and from a GPT image on an emulated USB stick (xHCI); the disk
  GUID printed at boot equals the one `mkgpt.py` wrote; with a PCI display adapter (`-device VGA`) the
  framebuffer is reported with its owner (`1280x800 ... of PCI 00:01.0`); 2 GB and 6 GB of RAM

- the same script with 8 GB of RAM and `-cpu qemu64` (no RDSEED/RDRAND: virtio-rng alone seeds the generator)
- `sandbox list` shows the built-in apps (the linker tables of the image are read correctly)

`lspci` listing the machine's devices and a 4 GB machine were checked earlier on this branch.

Checked again after a long gap, on 2026-12-25 (QEMU TCG on an x86-64 Linux host, `-smp 4`, fresh 2 GB disk):
boot to the login prompt and a root shell, a file written and read back on SenFS, DHCP and `ping` of the
gateway, `lspci`, and the first-account screen of the desktop. Only one core runs. The apps listed above were
not opened again.

## Not done / limits

- **MSI is tested in QEMU only** (not yet on a real PC), and there is no MSI-X: QEMU's `qemu-xhci` offers
  nothing else, so it gets an INTx line. `nec-usb-xhci` offers MSI, as the tried PC's controller is expected to.
- **Little run on real hardware, and on one PC only** (i5-11400, from a USB stick): the desktop, all 12 threads, USB
  hubs, keyboard and mouse ([usb.md](../drivers/usb.md#on-a-real-pc-what-was-reviewed-and-what-to-expect)), the onboard
  Ethernet ([e1000e.md](../drivers/e1000e.md)), SSH and shut down have been observed ([pc-boot.md](pc-boot.md)); restart is
  untested there. The rest of the UEFI path is tested with OVMF only. There is no driver for internal drives, and
  the Intel graphics code is not part of a normal build ([intel-gpu-design.md](../graphics/intel-gpu-design.md)).
- UEFI: Secure Boot must be off (the image is not signed). The firmware's memory map is taken as it is; no
  runtime services are used after boot (no UEFI variables, clock or reset through the firmware).
- The run targets start one CPU core. The kernel uses up to 32 ([smp.md](../kernel/smp.md#amd64)): add `-smp` to QEMU by hand.
- The run targets use no stage loader for A/B system updates: the kernel is started directly, `update status` says
  so, and updates cannot be applied. A disk written by the installer has its own loader and takes updates
  ([updates.md](../system/updates.md#the-pc-an-installed-disk)). An A/B disk made for ARM64 is still recognised and
  write-protected.
- The crash record does not survive a reboot: QEMU reloads the whole image, including the `.noinit` area.
- No hardware watchdog (the boot message "hardware watchdog armed" comes from shared code; the platform's
  watchdog functions are empty) and the reset reason is always reported as power-on.
- Apps run as user processes, but not everything about them is checked yet, and programs of other toolchains
  do not run ([arch-porting.md](../development/arch-porting.md#amd64)).
- Power-off and restart read the ACPI tables of a UEFI start ([pc-boot.md](pc-boot.md#power-off-and-restart));
  with QEMU's own loader, which passes none, QEMU's ACPI port is used.
- Keyboard layout US only, fixed 800x600 screen (shared limits).
- Installed apps (packages) are not checked on amd64 ([packages.md](../packages/packages.md)).
