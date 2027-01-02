# Drivers

The device drivers in `drivers/`, the interfaces they implement and how they are hooked up. Machine-specific code
(interrupt controller, timer, console) is in `soc/<soc>/` and described in [arm64-qemu.md](../platforms/arm64-qemu.md) and
[amd64-qemu.md](../platforms/amd64-qemu.md); the HAL contract is in [porting.md](../development/porting.md). The recipe for a new driver is in
[coding-style.md](../development/coding-style.md#5-how-to-add-things). How an interrupt reaches a driver and wakes a task, with
diagrams: [kernel/interrupts-and-drivers.md](../kernel/interrupts-and-drivers.md).

## Model

- A driver is one `.c` file. It finds its device by probing at start-up and reports "not present" quietly, so
  the system boots on a machine without it.
- A driver implements an interface owned by the layer above and never calls that layer directly:

| Interface | Declared in | Implemented by | Used by |
|---|---|---|---|
| `struct blockdev` (read, write, sync; sector size and count) | `include/hal.h` | `drivers/vblk.c`, RAM disk in `soc/qemu-virt/platform.c`, the data partition view in `kernel/update.c` | `fs/vfs.c` and the file system driver, through `platform_rootdev()` |
| `struct netdev` + `netdev_register`, `netdev_rx`, `netdev_set_link`, `netdev_ipv4` | `include/netdev.h` | `drivers/vnet.c`, `drivers/e1000e.c` | `net/netdev.c` ([netif.md](netif.md)) |
| `platform_entropy()` | `include/hal.h` | `hw_entropy()` in `drivers/vrng.c` (virtio-rng XOR `arch_entropy()`), returned by both platforms | `lib/random.c` |
| `struct display` + `display_open` (present with damage rectangles, vsync wait, hardware cursor) | `sdk/include/display.h` | `drivers/display_core.c` (backend selection, plain framebuffer), `ramfb_display_open` in `drivers/display.c`, `drivers/video/bootfb.c`, `drivers/intel/` | `gui/compositor.c`, `gui/splash.c` ([display-interface.md](../graphics/display-interface.md)) |
| `struct snddev` + `snddev_register`, `snddev_wake` | `include/snddev.h` | `drivers/vsnd.c`, `drivers/hda_stream.c` | `audio/audio.c` ([audio-design.md](../system/audio-design.md)); only in a build with `AUDIO=1` |
| `vinput_init`, `vinput_poll`, `vinput_put`, `vinput_stats`, `vinput_set_notify`, `vinput_irq_driven` | `drivers/vinput.h` | the input layer `drivers/input.c` | `gui/compositor.c` |
| `struct input_source` + `input_add`, `input_event`, `input_moved`, `input_interrupt` | `drivers/vinput.h` | `drivers/input.c` | `drivers/vinput.c` |
| `struct usb_class` + `usb_class_add` | `drivers/usb/usb.h` | `drivers/usb/usb.c` | `usb_hid.c`, `usb_bt.c`, `usb_mt7601u.c`; mass storage is in the same table ([usb.md](usb.md)) |

- A virtio driver reaches its device only through `drivers/virtio.h`. The transports behind it are chosen by
  the platform (`SOC_SRCS` in `soc/<soc>/soc.mk`): `drivers/bus/virtio_mmio.c` and `virtio_pci.c` on ARM64
  `virt`, `virtio_pci.c` alone on the amd64 PC. `virtio_find()` looks on mmio where it is built, else on PCI;
  `virtio_find_pci()` looks on PCI only. Drivers contain no fixed address, port or interrupt number.
- PCI devices are found and set up through `include/pci.h` (`drivers/pci.c`, `drivers/dma.c`); the platform
  supplies the small host hook. See [arch-porting.md](../development/arch-porting.md) for both contracts.
- Interrupts: a virtio driver asks with `virtio_irq_request()`, a PCI driver with `pci_irq_request()`; both
  return "not available" on a platform that cannot deliver, and the driver then polls.

## The drivers

| File | Device | Mode | Notes |
|---|---|---|---|
| `virtio.c`, `virtio.h` | virtio, any transport | | split virtqueues and the transport interface: find a device by id, negotiate features, queues, interrupt request and acknowledge. Modern devices only (virtio-mmio version 2: QEMU needs `-global virtio-mmio.force-legacy=false`) |
| `bus/virtio_mmio.c`, `bus/virtio_pci.c` | the two transports | | each is a table of functions; PCI also gives a device's shared memory regions |
| `iommu.c` | the default answer to "is DMA remapping on?" | | weak `iommu_translation()` (`include/iommu.h`): `IOMMU_UNKNOWN` unless the platform implements it |
| `pci.c`, `dma.c` | PCI / PCI Express core, DMA memory | | enumeration that only reads, BARs, capabilities, interrupts (INTx; MSI on the amd64 PC, for the drivers that ask for it, [below](#message-signalled-interrupts); MSI-X **Planned**); `lspci` |
| `storage/nvme.c`, `storage/ahci.c`, `storage/report.c` | the internal NVMe and SATA disks, **read only** | polled, one page per command | amd64 PC only; listed at boot and by `lsdisk`; no write command is compiled without `DISK_INTERNAL_GRANT=1` or `DISK_INTERNAL_ERASE=1`. [internal-disks.md](internal-disks.md) |
| `vblk.c` | virtio-blk | by interrupt, one request at a time; polled before multitasking starts or without an interrupt | root filesystem disk, the only one driven ([which one](#which-disk-is-the-root)). 512-byte sectors, up to 128 KB in one request, straight from and to the caller's buffer; flush for a device with a write cache. A request with no answer (10 s of waiting, a flush 30 s) resets the device and is tried once more, then the disk is taken out of service. Also enforces the write protection of system slots (`vblk_protect_system`, `vblk_lock_readonly`) for [updates.md](../system/updates.md) |
| `vnet.c` | virtio-net | receive by interrupt (the ISR wakes the `vnet` task), transmit completions collected on the next send | 32 receive and 16 transmit buffers of 1536 bytes, no offloads; link state follows the device; the task also looks once a second |
| `e1000e.c` | Intel gigabit Ethernet: 82574L (QEMU) and I219-V (works on one real PC) | receive by MSI or INTx and by polling, since an interrupt may never arrive | never touches the non-volatile memory, which on a PC holds the firmware; [e1000e.md](e1000e.md) |
| `vrng.c` | virtio-rng | polled, on request | entropy for the kernel CSPRNG; returns 0 bytes when the device is absent. `hw_entropy()` combines it with the CPU's instruction |
| `input.c`, `inputring.c` | none: the input layer | | one ring of events for every keyboard and pointer; starts the `DRIVER_INPUT` drivers and USB in `vinput_init()` |
| `vinput.c` | virtio-input keyboard, tablet and mouse | by interrupt where the transport delivers one, else polled; the ISR moves events into a 256-event ring (`inputring.h`) that the display server reads with `vinput_poll()` | delivers Linux evdev events; `vinput_set_notify()` can register a function for the ISR to call (the display server registers `gui_wake()` and sleeps until it is called); other input drivers add events with `vinput_put()`; `-DVINPUT_POLLED` builds the polled path for testing |
| `keymap.c` | US keyboard layout (`include/keymap.h`): evdev code to key, text and modifier bits, the Leader key included | called by the display server | pure, tested on the host ([text-input.md](../ui/text-input.md)) |
| `vsnd.c` | virtio-sound | by interrupt (the ISR wakes the `audio` task); commands polled | **built only with `make AUDIO=1`**. Playback at 48 kHz 16-bit with two periods of 10 ms queued, tested in QEMU on ARM64 (`tools/audio-qemu-test.py`); capture is written and has never run. QEMU: `QEMU_AUDIO="-audiodev wav,id=a0,path=<file> -device virtio-sound-device,audiodev=a0"` (empty by default). See [audio-design.md](../system/audio-design.md) |
| `hda*.c` | Intel High Definition Audio, playback and recording | position polled every 5 ms while a stream runs; its interrupt (MSI or INTx) only wakes the `audio` task sooner; verbs polled | **built only with `AUDIO=1`** (the PC image has it). Takes 8086:43c8, 8086:9ca0 (MacBook Pro 2015) and 8086:293e only, and only with `iommu_translation()` off. Playback tested in QEMU on amd64 and on the speakers of a MacBook Pro 2015, recording in QEMU only; **not tried on the PC**. QEMU: `-device ich9-intel-hda -device hda-duplex,audiodev=a0`. See [audio-design.md](../system/audio-design.md#intel-hda-drivershdac) |
| `vgpu.c`, `vgpu_queue.c`, `vgpu_test.c` | virtio-gpu, 3D (PCI, optional) | by interrupt, up to 16 commands in flight | contexts, host-visible blobs, fenced submission; [virtio-gpu.md](../graphics/virtio-gpu.md) |
| `vgpu_display.c` | virtio-gpu screen (PCI, optional) | by interrupt, from its own task `scanout`; the display server never waits | a backend of the display interface: 2D resource, damage rectangles, hardware cursor |
| `display.c` | QEMU ramfb | set up once through fw_cfg DMA | XRGB8888 framebuffer in guest RAM at the size given at build time (`GUI_W`, `GUI_H`); a backend of the display interface |
| `display_core.c` | none | | the display interface: backend selection, shared rectangle copy, plain-framebuffer backend ([display-interface.md](../graphics/display-interface.md)) |
| `video/bootfb.c` | the framebuffer a boot loader handed over | set up once, no interrupt | a backend of the display interface; linked by no platform yet |
| `intel/` | Intel integrated graphics, Rocket Lake, 2D | polls the frame counter; by interrupt with `IGD_USE_IRQ=1` | **never run on hardware**, linked by no platform yet; take-over of the firmware's plane, no mode setting. [intel-gpu-design.md](../graphics/intel-gpu-design.md), which also has the rule for copying from i915 |
| `pl031.c`, `pl031.h` | ARM PL031 real-time clock | polled, two register accesses | seconds since 1970 in UTC; read at boot, written when the system clock is set and differs by more than 2 s. The address comes from the platform (`RTC_BASE` in `soc/qemu-virt/soc.h`) |

## Message-signalled interrupts

On the amd64 PC a function with the MSI capability can have an interrupt of its own instead of a legacy line,
which on a real machine often cannot be routed. A driver asks with `pci_msi_request()` and, if that fails,
`pci_irq_request()` (`include/pci.h`). `xhci_pci.c`, `e1000e.c` and `hda_stream.c` do. Every other driver keeps
INTx or polls.

- The message goes to the local APIC of the boot processor, which `platform_init()` enables before any driver
  starts (`soc/qemu-pc/lapic.c`). There are 16 vectors, `platform_irq()` lines 16 to 31 (`msi-0` to `msi-15`
  in `/proc/interrupts`).
- There is none without a local APIC, with an APIC ID above 254, with interrupt remapping left on by the
  firmware (VT-d), for a function without the MSI capability (MSI-X alone is not enough), in a build made with
  `MSI=0`, and on ARM64.
- A message is edge triggered: the handler has to clear every cause, or no other message follows.
- `pci_msi_release()` turns it off; `pci_stop_all()` does that for every function before a power-off or a
  kexec.
- No driver depends on it. Every wait keeps its time limit, and a controller whose interrupts go missing is
  polled again: USB says so in the log once ([usb.md](usb.md#waiting-for-a-transfer)), as does the network
  ([e1000e.md](e1000e.md)); sound is polled anyway.

## Which disk is the root

With one virtio-blk disk that disk is the root, whatever it holds. With several, the disk is chosen by what is on
it and never by its place on the bus: QEMU `virt` fills the virtio-mmio slots from the top, so the disk named last
on the command line is found first. `vblk.c` looks at each disk (reads only; with more than `ROOTDISK_MAX` = 8
disks it chooses none), logs what it found, and `rootdisk_pick()` (`lib/rootdisk.c`) decides:

1. Started by the stage loader: the one A/B disk.
2. Else: the one disk that holds a system, which is an A/B disk, or SenFS or littlefs over the whole disk
   (damaged or newer versions included). A disk that cannot be read may be the system, so then nothing is chosen.

More than one candidate, or none, means that **no disk is used**: the log says `CANNOT TELL`, and `virt` runs from
the RAM disk; no USB disk is taken instead. A blank-looking disk is never chosen among several, so a new system disk
is formatted by starting it alone. A partitioned disk is never a candidate. The stage loader applies the same test
for A/B disks (`ab_super_present()`, `include/ab.h`) and halts when two disks, or none of several, hold one.
A disk too small to hold a system (under 64 KiB) never counts.
`tools/rootdisk-test.py <build dir>` checks each case on QEMU with the disks in both orders.

**Limit, without the loader.** A new system disk is still blank, so it is no candidate. If exactly one other disk
holds SenFS or littlefs over the whole disk, that data disk is taken for the root, and the system's folders are
written into it. Start a new system disk alone, or through the loader.

## QEMU options each driver needs

All are part of `QEMU_ARGS` in `soc/qemu-virt/soc.mk` (ARM64, shown here) and `soc/qemu-pc/soc.mk` (amd64: the
same devices with the suffix `-pci` instead of `-device`, see [amd64-qemu.md](../platforms/amd64-qemu.md)):

    -device virtio-blk-device,drive=hd0 -drive file=<disk>,if=none,format=raw,id=hd0
    -netdev user,id=n0,... -device virtio-net-device,netdev=n0
    -device virtio-rng-device
    -device virtio-keyboard-device -device virtio-tablet-device
    -device ramfb
    -global virtio-mmio.force-legacy=false

The PL031 clock is part of the `virt` machine and needs no option; `-rtc base=2030-01-01T00:00:00` starts it
at another time (default: the host's time, in UTC).

## Known gaps

- The network, input, USB class and sound drivers are in a driver table (`DRIVER()` in `include/driver.h`) and are
  [modules](driver-modules.md) in a build with `MODULES=1` (amd64); that page lists what stays in the kernel and why.
  `platform.c` still calls the disk, entropy and screen drivers by name.
- USB (`drivers/usb/`: xHCI, hubs, keyboard and mouse, mass storage) has its own page, [usb.md](usb.md).
- **Planned / in progress on other branches:** wireless (`wireless`).
