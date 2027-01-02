# MacBook Pro 13 (Early 2015): full hardware bring-up plan (design, partly built)

**Status.** Built and run on a `MacBookPro12,1`:

| Part | Stage | What ran on the machine | Not yet tried on it |
|---|---|---|---|
| CPU clock and deep idle ([cpu-power.md](cpu-power.md)) | — | the system with this code | the clock range, MWAIT wake-ups and power figures are not recorded |
| Wi-Fi, BCM43602 (`drivers/wifi/bwfm*.c`) | `W2`, `W3` | scan, WPA2-PSK join, DHCP, SSH | long use, reconnect |
| Display, Gen8 (module `intel_gen8`) | `G2` | `screenflip test 10`: 601 frames at 60.05 Hz, none missed | interrupts, hardware cursor, power off back to Apple's picture |
| Sound, CS4208 (`drivers/hda*.c`) | `P3` | music through the built-in speakers | headphone jack, the built-in microphone (written, tested in QEMU only) |

Built and **not run on it**: the register dump of `G1` (`IGD_DUMP=1`), as far as recorded here, and the USB Ethernet
driver of `M0` item 3 (QEMU only). `W1` and `W4` were planned before the Wi-Fi service landed and are **done** in
`main`. Built and **not run on it** either: the backlight of `G2b`, and the Fn key and multitouch mode of the built-in
keyboard and trackpad (`P2`; in their boot protocol the two work on the machine). Everything else below is
**Planned**: RC6, the Gen8 render side and Mesa (`G3`–`G5`) and the remaining items of `M0`, `P1` and `P3`. The MT7601U driver (`drivers/usb/usb_mt7601u*.c`,
host-MAC) still receives nothing.

**Purpose.** Self-contained engineering specification for AI agents (and contributors) to bring MeoOS up natively on
an **Apple MacBook Pro 13-inch, Early 2015 (`MacBookPro12,1`)**, covering boot verification, Wi-Fi (`BCM43602`
FullMAC), 2D Retina display & 3D Vulkan GPU (`Intel Iris Graphics 6100`, Broadwell Gen8), built-in keyboard & Force
Touch trackpad (Apple USB), Bluetooth, and Cirrus Logic HDA sound.

---

## 1. Complete hardware map of `MacBookPro12,1`

| Subsystem | Hardware on `MacBookPro12,1` | Bus & expected IDs | MeoOS baseline in `main` | Stage |
|---|---|---|---|---|
| CPU & Platform | Intel Core i5-5257U / i5-5287U / i7-5557U (Broadwell-U, 14 nm, 2C/4T) | x86_64, 64-bit Apple EFI 1.10+ (`Option` boot menu), no T2 chip | `arch/x86_64/`, `soc/qemu-pc/` | Works (`M0` verifies) |
| CPU clock and idle | Broadwell has no HWP (CPUID leaf 6 EAX bit 7 = 0): Enhanced SpeedStep, a ratio per core by load in `IA32_PERF_CTL`; deep idle with MWAIT (ARAT and invariant TSC present, so the deepest C-state leaf 5 reports, on by default); package energy from RAPL in `/proc/power` | MSRs `0xCE`, `0x199`, `0x1A0`, `0x1AD`, `0x606`, `0x611` (the last four read only) | `kernel/cpupower.c`; `soc/qemu-pc/cpuclock_eist.c`, `cpuidle_mwait.c`, `rapl.c` ([cpu-power.md](cpu-power.md), [pc-boot.md](pc-boot.md#processor-clock)) | Built, host- and QEMU-tested (QEMU takes the "none" way for all three); the system has run on the MacBook with it, the measurements are not recorded |
| USB 3.0 Host | Intel Wildcat Point-LP xHCI (`8086:9CB1`) | PCI `00:14.0` class `0c.03.30`, 2x USB-A 3.0 + internal Bluetooth | `drivers/usb/xhci.c`, `usb_msc.c`, `usb_hid.c` | Works (`M0` verifies) |
| Retina Screen & GPU | **Intel Iris Graphics 6100** (Broadwell GT3, **Gen8**, 48 EUs, 128 MB eDRAM), 13.3" eDP **2560x1600** @ 60 Hz | PCI `00:02.0`, `8086:162B` (siblings: `1616`, `161E`, `1626`) | EFI GOP works (`bootfb.c`); `drivers/intel/` has Gen12 `4C8B` and a display-only `intel_gen8` for `162B`; `gpudesktop.c` is on by default (`a6b192ac4`) | `G1`–`G5` |
| Wi-Fi | **Broadcom BCM43602** 802.11ac 3x3 **FullMAC** PCIe (`brcmfmac`) | PCI `03:00.0`, `14E4:43BA` (subvendor `106B:0133`) | `lib/wifi/` + Wi-Fi service `kernel/wifi.c` (`WIFI_FULLMAC` in `include/wifi_drv.h`), in the kernel; `drivers/wifi/bwfm*.c` (module `bwfm`) | `W2`–`W3` |
| Bluetooth | Broadcom BCM20703A1 (Apple USB internal hub / xHCI port) | USB `05AC:8290` (vendor class `FF/01/01`) | `drivers/usb/usb_bt.c` already matches `05AC` `FF/01/01` and boots from ROM! | `P1` |
| Internal Keyboard & Trackpad | Apple keyboard + Force Touch Trackpad, one USB device | USB `05AC:0272`-`0274` (HID, xHCI) | `drivers/usb/usb_hid.c`: boot protocol works; Fn and multitouch in `usb_hid_apple.c`, not run on the machine | `P2` |
| Audio | Wildcat Point-LP HD Audio (`8086:9CA0`, HDMI audio `8086:160C`) + **Cirrus Logic CS4208** (`1013:4208`) | PCI `00:1B.0` (`9CA0`), PCI `00:03.0` (`160C`), HDA codec CAD 0 | `drivers/hda.c`, `drivers/hda_policy.c` (`43C8`, `9CA0` & `293E` listed; CS4208 set up) | `P3` |
| Internal SSD | Apple AHCI PCIe SSD (Samsung `S4LN053X01` / `SM0128G`..`SM0512G`) | PCI `04:00.0` class `01.06.01` (AHCI) | `drivers/storage/ahci.c` (compile-time read-only; locked by `diskscan.c` on Apple partitions) | Keep **read-only** |

---

## 2. Hard invariants & safety rules for every stage

Any AI agent implementing a stage from this document **must** obey all rules below:

1. **Zero internal SSD writes:** Never build or run an image on this MacBook with `DISK_INTERNAL_GRANT=1` or
   `DISK_INTERNAL_ERASE=1`. Always boot from an external USB 3.0 stick (`make SOC=qemu-pc BUILD=build-<stage> pc-image`).
   `drivers/storage/ahci.c` must remain compile-time read-only so macOS and Apple's EFI partition cannot be touched.
2. **IOMMU / VT-d gate (`iommu_translation`):** Every DMA-capable PCI driver (`bwfm`, `intel_gpu`, `hda`)
   **must** check `iommu_translation(0, d->bus, d->devfn) == IOMMU_OFF` (`soc/qemu-pc/dmar.c`) before enabling bus
   mastering (`pci_set_master`) or touching DMA rings. Never bypass an active DMAR unit.
3. **Signed driver modules & symbol exports (`MODULES=1`):**
   - `amd64` builds device drivers as `.kmod` modules (`include/driver.h`, `kernel/module_exports.c`).
   - A module may call **only** functions listed in `kernel/module_exports.c` and include **only** headers covered by
     its interface hash. Any new kernel helper needed by a module must be added to `kernel/module_exports.c` in the
     same commit.
   - Every PCI driver must register a `pci_set_stop(d, stop)` hook (`no sleeping, no lock`) so `poweroff`, `reboot`
     and `kexec` quiesce DMA cleanly.
4. **Licences & firmware blobs ([AGENTS.md](../../AGENTS.md) rule 3):**
   - **Never copy GPL-only code** (no Linux `drivers/net/wireless/broadcom/` GPL files).
     Linux `sound/pci/hda/patch_cirrus.c` is GPL-2.0-or-later: none of its code is copied either, only the CS4208's
     register values are restated in `drivers/hda_verbs.h` and `hda_out.c` ([NOTICE.md](../../NOTICE.md)).
   - **Broadcom `BCM43602` (`bwfm`):** write from **OpenBSD `sys/dev/pci/if_bwfm_pci.c`, `sys/dev/ic/bwfm.c`,
     `bwfmreg.h`, `bwfmvar.h`** (**ISC licence**, compatible with AGPL-3.0-or-later). Record the ISC copyright and file
     names in `NOTICE.md` and `docs/project/third-party-notes.md` in the same commit.
   - **Intel Gen8 GPU (`intel_gpu`):** write from Intel's public **Broadwell Programmer's Reference Manuals (2014–2015)**
     (`[BDW]`) and MIT-licensed files of Mesa (`src/intel/vulkan_hasvk`) or MIT-header files of Linux i915
     (`i915_reg.h`, `gt/intel_gt_regs.h`), updating `NOTICE.md` and `docs/project/third-party-notes.md`.
   - **Apple keyboard and trackpad:** Linux `drivers/hid/hid-apple.c` and `drivers/input/mouse/bcm5974.c` are
     GPL-2.0-or-later, which AGPL-3.0-or-later can be combined with; what is taken from them is recorded in
     [NOTICE.md](../../NOTICE.md).
   - **No binary firmware in git:** `brcmfmac43602-pcie.bin` is placed by the user on the USB stick's SenFS data
     partition at `/data/firmware/brcm/brcmfmac43602-pcie.bin`. Without it, `bwfm` logs one clear line and declines the
     device cleanly.
5. **No FPU/SIMD in kernel or modules** (`-mgeneral-regs-only`) and **8 KB stack limit** (no large arrays or
   block-sized buffers on the stack).

---

## 3. Execution roadmap

Implement **one stage per branch** (`1` to `3` commits, with host unit tests and doc updates in the same commit).
After `Stage M0`, the **Wi-Fi track (`W1`–`W4`)**, **GPU track (`G1`–`G5`)**, and **Laptop Peripherals track
(`P1`–`P3`)** are independent and can be built in parallel worktrees.

```mermaid
flowchart TD
    M0["Stage M0: Bare-metal probe & USB CDC-ECM Ethernet<br/>Boot stick on MacBookPro12,1, verify VT-d/PCI/Retina GOP,<br/>enable wired USB-Ethernet SSH & kexec"]
    subgraph wifi["Track W: Wi-Fi (BCM43602 FullMAC)"]
        W1["W1 (done): Wi-Fi service kernel/wifi.c,<br/>'wifi' command, host-tested full-MAC simulator"]
        W2["W2 (built): bwfm PCIe AXI backplane, EROM scan,<br/>ARM CR4 reset, VFS firmware upload & shared-RAM boot"]
        W3["W3 (built): bwfm MsgBuf DMA rings, BCDC/iovar control,<br/>escan + WPA2 host handshake + CCMP hardware offload"]
        W4["W4 (done): remembered networks, rejoin,<br/>System Settings Wi-Fi page & bar icon"]
        W1 --> W2 --> W3 --> W4
    end
    subgraph gpu["Track G: Intel Iris 6100 (Gen8 Broadwell 2D + Vulkan)"]
        G1["G1: Per-generation dispatch in drivers/intel/ (0 diff on 4C8B)<br/>+ Gen8 read-only IGD_DUMP=1 (eDP + GTT + fuses)"]
        G2["G2: Gen8 2D display takeover (2560x1600 Retina),<br/>DSPCNTR/DSPSURF page flips, Gen8 DE VBlank IRQ, cursor"]
        G3["G3: Gen8 48-bit PPGTT, forcewake/reset,<br/>20-page Render LRC, 6-entry CSB execlists & igdiso"]
        G4["G4: Mesa 'intel_hasvk' build in tools/anv/,<br/>dual-ICD meo-vulkan.c3pkg & gpudesktop.c ICD list"]
        G5["G5: Iris 6100 hardware validation:<br/>vkcompute, vk-triangle, 2560x1600 GPU desktop"]
        G1 --> G2 --> G3 --> G4 --> G5
    end
    subgraph laptop["Track P: MacBook Peripherals (BT, Keyboard/Trackpad, Audio)"]
        P1["P1: Internal Apple Bluetooth (05AC:8290) verify & HID pairing"]
        P2["P2: Internal Apple USB keyboard and trackpad"]
        P3["P3: Broadwell HDA (8086:9CA0) + Cirrus CS4208 analog audio"]
    end
    M0 --> W1
    M0 --> G1
    M0 --> P1
    P1 --> P2 --> P3
```

---

## 4. Stage M0 — Hardware Probe & USB CDC-ECM Ethernet (`drivers/usb/usb_cdc_ecm.c`)

**Goal.**
1. Boot `make SOC=qemu-pc BUILD=build-m0 IGD_DUMP=1 IGD_AUDIO= AUDIO= pc-image` from a USB 3.0 stick on the MacBook
   Pro 2015 (hold `Option` at chime -> `EFI Boot`), using an external wired USB mouse/keyboard.
2. Shut down cleanly and read `SENOS/BOOT.LOG` and `SENOS/KERNEL.LOG` to confirm:
   - `[efi] screen:` selected `2560x1600` 32-bit GOP (`pitch 10240`) and named PCI owner `00:02.0`.
   - `[vtd]` reports DMA remapping `off` (if `on`, record the exact `DMAR` unit status before enabling any PCI DMA
     driver).
   - `[pci]` lists `8086:162B` (`00:02.0`), `14E4:43BA` (`03:00.0`), `8086:9CB1` (`00:14.0`), `8086:9CA0` (`00:1B.0`),
     `8086:9CE6` (`00:15.4` GSPI).
   - `[igd-dump]` completes all read-only steps cleanly.
3. **Done in `main`**: `drivers/usb/usb_cdc_ecm*.c` and `usb_set_interface()`, tested in QEMU with
   `tools/usb-ecm-test.py`, not yet on a real adapter ([usb.md](../drivers/usb.md#usb-ethernet-cdc-ecm)). The plan as written:
   Build a small **USB CDC-ECM Ethernet class module** (`drivers/usb/usb_cdc_ecm.c`, ~350 lines) so any generic USB
   Ethernet adapter that speaks the CDC-ECM class gives `en0` DHCP, `ssh`, and `kexec` on the MacBook (eliminating
   USB-stick swapping during `W2`–`W3` and `G2`–`G5`). Not every adapter does: ASIX AX88179 needs its own driver, and a
   Realtek RTL8153 offers ECM only as its second configuration, which the driver must select. The MacBook has USB-A
   ports only (and Thunderbolt 2; Apple's Thunderbolt Ethernet adapter is a Broadcom PCIe card, not USB):
   - The USB core needs work first: `parse_config()` (`drivers/usb/usb.c`) keeps only alternate setting 0 of each
     interface and configures endpoints once, before any driver attaches. An ECM data interface (`class 0x0A`) has no
     endpoints in setting 0; its bulk pair is in setting 1. The core must let the driver claim the data interface
     named by the Union descriptor, open the endpoints of its setting 1 and send `SET_INTERFACE`.
   - A class driver (`usb_class_add()`, `drivers/usb/usb.h`, as `usb_bt.c` and `usb_mt7601u.c`) matching interface
     class `0x02`, subclass `0x06`, protocol `0x00`.
   - Parse the CDC Union (`0x06`) and Ethernet Networking (`0x0F`, `iMACAddress` 12-hex UTF-16 string) functional
     descriptors from the active configuration descriptor; activate alternate setting `1` (`SET_INTERFACE`) on the
     companion data interface (`class 0x0A`) to enable bulk-IN and bulk-OUT endpoints.
   - Allocate `usb_buf_alloc(2048)` Rx/Tx buffers, register `struct netdev` (`NET_TYPE_ETHERNET`), pass received frames
     to `netdev_rx()`, and transmit `netdev_ops.send` frames via `usb_bulk()`. (All needed symbols are already in
     `kernel/module_exports.c`!)
   - Test in QEMU with `-device usb-net,netdev=u0`.

---

## 5. Track W — Wi-Fi Stack & Broadcom `BCM43602` (`W1`–`W4`)

### Stage W1: Wi-Fi service, `wifi` command & tests — **done in `main`**

What this stage planned exists under other names; a Broadcom driver uses it as the MT7601U does:
- the service: `wifi_service_add()`, `wifi_service_remove()`, `wifi_service_rx()` (`include/wifi_service.h`,
  `kernel/wifi.c`), one adapter at a time, its own task, the `wl` interface; there is no `DRIVER_WIFI` kind: a PCI
  Wi-Fi driver is a `DRIVER_NET` driver that hands its adapter to the service;
- the operations a driver provides: `struct wifi_ops` (`include/wifi_drv.h`), `kind = WIFI_FULLMAC` for the BCM43602;
- exported to modules already: `wifi_service_add`, `wifi_service_remove`, `wifi_service_rx`, `dma_alloc`,
  `iommu_translation`, `pci_msi_request`, and since `W2` `pci_cfg_r32`, `pci_cfg_w32`, `vfs_load` (a whole file, for
  firmware) and `wifi_service_report` (`kernel/module_exports.c`);
- the `wifi` command (`scan`, `join`, `leave`, `forget`) and full-MAC joins against a simulated network in
  `tests/host/wifi_test.c`.

---

### Stage W2: `bwfm` PCIe module part 1 — AXI Silicon Backplane, EROM & Firmware upload — **built; scan, WPA2 join and DHCP run on the MacBook**

**What exists.** `drivers/wifi/bwfm.c` (PCI, start, firmware upload), `drivers/wifi/bwfm_chip.c` (EROM walk, core
resets, CR4 RAM size, NVRAM packing), `drivers/wifi/bwfm.h` (registers); one module `bwfm.kmod`, loaded only on a
machine with `14E4:43BA`; host tests in `tests/host/bwfm_test.c`. Differences from the text below, found in the
OpenBSD source: the mailbox doorbells are PCIe core registers `0x140`/`0x144` (BAR0 `0x2140`/`0x2144`, not
`0x2040`/`0x2044`); `ARM_CR4` is core `0x83E` (`0x825` is the older ARM CM3); bank sizes are `(bankinfo & 0x7F) + 1`
blocks of 8 KB, or 1 KB when bit `0x200` is set; the CPU is started by writing the reset vector to RAM offset 0 and
resetting the CR4 core without `CPUHALT`, after the internal memory core is reset; shared versions 5 to 7 are taken.
Upload goes through BAR2 only (no sliding-window fallback): a BAR2 smaller than `rambase + ramsize` is reported and
the chip left alone. What to look for on the MacBook (with the firmware in `/data/firmware/brcm/`):
`[bwfm] BCM43602 (14e4:43ba) at 03:00.0`, `[bwfm] chip aa52 rev N, M cores, RAM 512 KB at 180000, ...`, then when the
Wi-Fi service starts it `[bwfm] shared structure at ...: version ..., max_rxbufpost ..., ring_info_addr ...,
console_addr ...`. Without the firmware: `[bwfm] firmware /data/firmware/brcm/brcmfmac43602-pcie.bin not found: the
Wi-Fi chip is left alone`. The RAM size in the plan (`768 KB`) is not confirmed; the log line gives it.

**Reference (ISC licence):** OpenBSD `sys/dev/pci/if_bwfm_pci.c`, `sys/dev/ic/bwfmreg.h`.

**Hardware details for `BCM43602` (`14E4:43BA`).**
- **BAR0 (`32 KB` MMIO):**
  - `0x0000..0x0FFF` is a movable 4 KB window onto the chip's internal 32-bit AXI Silicon Backplane, positioned by
    writing `addr & ~0xFFFu` to **PCI configuration register `0x80` (`BRCMF_PCIE_BAR0_WINDOW`)** via `pci_cfg_w32` and
    reading back `pci_cfg_r32` to flush posted PCI writes.
  - `0x2000..0x2FFF` maps PCIe2 core registers directly (`H2D_MAILBOX_0 = 0x2040`, `H2D_MAILBOX_1 = 0x2044`,
    `INTMASK = 0x2024`, `MAILBOXINT = 0x2048`, `MAILBOXMASK = 0x204C`).
- **BAR2 (TCM RAM window):** maps on-chip RAM directly (or write via sliding `BAR0_WINDOW` in 4 KB pages — implement
  sliding `BAR0_WINDOW` helper `bp_read32`/`bp_write32`/`bp_write_block` so firmware upload works regardless of BAR2
  aperture size).
- **Dynamic Core Discovery (`EROM`):**
  1. Point `BAR0_WINDOW` at `0x18000000` (`CHIPCOMMON`): verify chip ID (`reg 0x000 & 0xFFFF == 0xAA52` = `43602`) and
     read `EROMPTR` (`reg 0x0FC`).
  2. Walk 32-bit EROM entries until `EROM_END` (`0x0F`) to find the base and DMP wrapper (`agent`) addresses of:
     - `CORE_CHIPCOMMON` (`0x800`)
     - `CORE_ARM_CR4` (`0x825`)
     - `CORE_PCIE2` (`0x83C`)
  3. Compute TCM RAM base (`0x180000` on `43602`) and exact size (`768 KB`) by iterating `ARM_CR4` memory banks
     (`CR4_CAP` `0x004`, `BANKIDX` `0x040`, `BANKINFO` `0x044`: `(bankinfo & 0x3F) + 1` × `8192` bytes per bank).
- **ARM CR4 Reset & Firmware Boot:**
  1. Check `iommu_translation(0, d->bus, d->devfn) == IOMMU_OFF`.
  2. Read `/data/firmware/brcm/brcmfmac43602-pcie.bin` via `vfs_open` / `vfs_read` into a temporary heap buffer (capped
     at `1 MiB`); if missing, log `[bwfm] firmware /data/firmware/brcm/brcmfmac43602-pcie.bin not found` and return
     `false` without touching the device.
  3. Put `ARM_CR4` into halted reset (`DMP_IOCTL` `wrap + 0x408` = `SICF_FGC | SICF_CLOCK_EN | SICF_CPUHALT (0x20)`,
     toggle `DMP_RESETCTRL` `wrap + 0x800` = `1` then `0`).
  4. Zero `ram_base + ram_size - 4` (the shared-RAM handshake slot).
  5. Upload the `.bin` image to `ram_base`, holding the first 32-bit word (`reset_vector`) to write last.
  6. Optional NVRAM: check `/data/firmware/brcm/brcmfmac43602-pcie.txt`; if present, pack `key=val\0` entries + 4-byte
     token `((~words & 0xFFFF) << 16) | (words & 0xFFFF)` at the top of RAM below the last 4 bytes. If absent, upload
     no NVRAM — Apple `BCM43602` cards read calibration and MAC directly from on-chip OTP!
  7. Write `reset_vector` to `0x0` (via `ARM_CR4` bank 0 / `ram_base`), clear `SICF_CPUHALT` in `DMP_IOCTL`, and poll
     `ram_base + ram_size - 4` every `5 ms` up to `2000 ms` until non-zero (`shared_addr`).
  8. Read `struct bwfm_pcie_shared` at `shared_addr`: verify `(flags & 0xFF)` version is `5` or `6`, and log
     `max_rxbufpost`, `ring_info_addr`, and `console_addr`.

**Files to create.**
- `drivers/wifi/bwfm_regs.h`, `drivers/wifi/bwfm_pci.c` (`DRIVER(bwfm, DRIVER_NET, 20, bwfm_start, devices)`, handing the adapter to `wifi_service_add()`).
- `tests/host/bwfm_test.c` (host tests for EROM parser, NVRAM packer, and shared-RAM validation).
- `tools/kmod.mk` / `Makefile` module entry + `NOTICE.md` / `docs/project/third-party-notes.md` ISC entry.

---

### Stage W3: `bwfm` PCIe module part 2 — `MsgBuf` DMA rings, Scan, WPA2 & Data path — **built; scan, WPA2 join and DHCP run on the MacBook**

**What exists.** The rings, buffers, interrupt and operations are in `drivers/wifi/bwfm.c`; the message layouts,
ring index arithmetic, `iovar` packing, escan parsing, chanspec conversion and event decoding in
`drivers/wifi/bwfm_msg.c` (host-tested). The driver's reports (scan results, scan done, joined, join failed, link
lost) go through the new `wifi_service_report()` (`include/wifi_service.h`), which queues them for the service's
task as the single-task contract of `include/wifi_drv.h` asks. Changes from the text below: 63 receive buffers, 8
event buffers, 63 send buffers and one 8 KB buffer for command answers (`pktid` checked on every completion); the
flow ring is created when the link event comes (not in `.connect`), and the join is reported once it exists;
`sup_wpa = 0` and infrastructure mode are set at start, the join uses the `join` variable (falling back to
`SET_SSID`); the group key is the one marked primary (OpenBSD). The core no longer drops a full-MAC link after 8 s
without beacons (`lib/wifi/core.c`, only host-MAC chips hand beacons to the core). What to look for on the MacBook:
`[bwfm] firmware: <version>`, `[bwfm] ready: interrupt and poll, mac ...`, `[wifi] bwfm ready`, then `wifi scan`
listing networks, and a join that ends with a DHCP address on `wl`. Failures log `no answer to command N`, `join
failed: event E, status S, reason R`, `link lost`, `the firmware stopped`.

**Exact `MsgBuf` implementation (`drivers/wifi/bwfm_msgbuf.c`).**
1. **Bounded DMA allocation (`dma_alloc`, zero dynamic `kmalloc` on packet path):**
   - Read `ring_info` at `shared.ring_info_addr` to obtain TCM addresses of the ring descriptors and `H2D`/`D2H`
     read/write index arrays (`DMA_INDEX` in host memory if `BRCMF_PCIE_SHARED_DMA_INDEX` flag is set, else in TCM).
   - Allocate 4 KB-aligned `dma_alloc` regions for:
     - Common rings: `H2D_CTRL_SUBMIT` (32 × 40 B), `H2D_RXPOST` (64 × 32 B), `D2H_CTRL_COMPLETE` (32 × 24 B),
       `D2H_TX_COMPLETE` (64 × 16 B), `D2H_RX_COMPLETE` (64 × 32 B).
     - Dynamic `H2D` Tx Flowring `0` (64 × 48 B) + fixed Tx bounce pool (`64 × 2048 B` = `128 KB`).
     - Fixed Rx/Event DMA buffer pool (`72 × 2048 B` = `144 KB`: 64 data Rx buffers + 8 ioctl/event buffers), indexed by
       32-bit `pktid` (`0..71` — **never store raw host pointers in firmware `pktid` fields!** Validate `pktid < 72`
       on every D2H completion so buggy/malicious firmware cannot corrupt kernel memory!).
     - One `8 KB` DMA buffer for `BCDC` / `iovar` control payloads.
2. **Interrupts + fallback poll:**
   - Request MSI via `pci_msi_request` (or `pci_irq_request`); the ISR masks `MAILBOXMASK`, writes the ack and wakes
     the driver's own task, which drains the D2H rings and passes frames to `wifi_service_rx()` (the service has no
     wake call for drivers; the MT7601U also runs its own receive path). Keep a `100 ms` poll in that task (`10 ms`
     while joined or scanning when no MSI was given) so a missing interrupt never stalls traffic. Events that
     `include/wifi_drv.h` wants reported from the service's task (scan results, joined, link lost) must be queued
     and handed over the way that header describes.
3. **`struct wifi_ops` (`WIFI_FULLMAC`) mapping:**
   - Attach: read MAC via `iovar_get("cur_etheraddr")`, enable `event_msgs` (`SET_SSID`, `LINK`, `AUTH`, `ASSOC`,
     `DEAUTH`, `DEAUTH_IND`, `DISASSOC`, `DISASSOC_IND`, `ESCAN_RESULT`), set `mpc = 0`, issue `BRCMF_C_UP`, register
     with `wifi_service_add()`; received frames go to `wifi_service_rx()`.
   - `.scan`: send `escan` iovar (`version = 1`, `action = 1`), feed `BRCMF_E_ESCAN_RESULT` partial BSS records
     (converting Broadcom `chanspec` 2.4/5 GHz channel + bandwidth offset to center control channel MHz!) into
     `wifi_scan_result()`, and final event into `wifi_scan_done()`.
   - `.connect`: set `sup_wpa = 0` (**critical:** disables firmware internal supplicant so `lib/wifi/wpa.c` runs the
     host 4-way WPA2-CCMP handshake!), `mfp = 0`, `INFRA = 1`, `AUTH = 0`, `WSEC = rsn_len ? 4 (AES) : 0`,
     `wpa_auth = rsn_len ? 0x80 (WPA2_PSK) : 0`, `wpaie = rsn`, open Tx flowring `0` (`MSGBUF_TYPE_FLOW_RING_CREATE`),
     and issue `BRCMF_C_SET_SSID`. Report join completion via `wifi_connected()` and link drop via `wifi_link_lost()`.
   - `.set_key`: send `wsec_key` iovar (`algo = CRYPTO_ALGO_AES_CCM (4)`, `flags = group ? 0 : BRCMF_PRIMARY_KEY (2)`,
     16-byte key + 6-byte `rsc` IV) so hardware encrypts/decrypts CCMP at full 802.11ac speed.
   - `.tx` & Rx: transmit Ethernet II frames (`0x888E` EAPOL included) on Flowring 0 (`MSGBUF_TYPE_TX_POST`), deliver
     `MSGBUF_TYPE_RX_CMPLT` Ethernet II frames to `wifi_rx()`, and repost Rx `pktid` immediately.

---

### Stage W4: Saved Wi-Fi networks, rejoin & interface — **done in `main`**

Remembered networks (root only, under `/data/system`), looking for them again every 30 s, the System Settings page
(`rust/c3apps/src/apps/prefs/wifi.rs`) and the bar and Quick controls (`gui/wifi.c`) exist ([wifi.md](../drivers/wifi.md)).

---

## 6. Track G — Intel Iris Graphics 6100 (`Gen8` Broadwell 2D + Vulkan, `G1`–`G5`)

### Exact hardware differences: Rocket Lake Gen12 (`4C8B`) vs Broadwell Gen8 (`162B`)

Every place where `drivers/intel/` and `kernel/gpudesktop.c` assume Gen12 today (`[BDW]` = Intel Broadwell PRM):

| Hardware block | Gen12 (`4C8B`, Rocket Lake) | Gen8 (`162B`, Broadwell Iris 6100 GT3) |
|---|---|---|
| **BAR0 & Global GTT** | 16 MB BAR0, GTT at `+0x800000`, `GGC` (`0x50`) bits `7:6` (`2/4/8 MB`), 64-bit PTEs | **Identical!** (16 MB BAR0, GTT at `+0x800000`, `GGC` bits `7:6`, 64-bit PTEs) |
| **Power wells** | `PWR_WELL_CTL1/2` (`0x45400`/`0x45404`), per-pipe well bits | `HSW_PWR_WELL_BIOS/DRIVER` (`0x45400`/`0x45404`): Pipe A, its panel fitter and the eDP transcoder are **always on**; bit `31` request / bit `30` state covers the shared display well (Pipes B/C, their panel fitters, Transcoders A/B/C) |
| **eDP Transcoder** | `TRANS_CONF(p)` at `0x70008 + p*0x1000` (`p = 0..2`) | **Critical MacBook difference:** Retina eDP panel uses **Transcoder eDP** at **`0x7F008` (`PIPECONF_EDP`)** and **`0x6F000` (`HTOTAL_EDP`..`VSYNC_EDP`)**! Bits `14:12` of `TRANS_DDI_FUNC_CTL_EDP` (`0x6F400`) tell which pipe feeds eDP (`000` = Pipe A `always-on`, `101` = Pipe B, `110` = Pipe C), while `PIPESRC(p)` (`0x6001C + p*0x1000`), `PIPE_FRMCNT(p)` (`0x70040 + p*0x1000`), Primary Plane (`0x70180 + p*0x1000`) and Cursor (`0x70080 + p*0x1000`) still index by **pipe `p = 0..2`**! |
| **Primary plane (`0x70180 + p*0x1000`)** | Universal `PLANE_CTL`: bit 31 enable, bits `27:23` fmt (`0x08<<23` XRGB8888), bits `12:10` tile (`0` linear); `PLANE_STRIDE` (`0x70188`) in **64-byte units**; `PLANE_SIZE` (`0x70190`) | `DSPCNTR(p)`: bit 31 enable, bits `29:26` fmt (**`0x6 << 26`** = 32-bit `BGRX8888`, i.e. `DISPLAY_XRGB8888`), bit `10` tile (`0` = linear, `1` = X-tiled); `DSPSTRIDE(p)` (`0x70188`) in **bytes** (`10240` for `2560*4`, **not** 64-byte units!); `DSPLINOFF(p)` (`0x70184`) == 0; `DSPTILEOFF(p)` (`0x701A4`) == 0; `DSPSURF(p)` (`0x7019C`); `DSPSURFLIVE(p)` (`0x701AC`). *(No `PLANE_SIZE` register: primary plane always equals `PIPESRC(p)`!)* |
| **Cursor plane** | `CUR_CTL` (`0x70080`), needs `PLANE_BUF_CFG` DBUF blocks carved out | `CURCNTR(p)` (`0x70080`: mode `0x27` 64x64 ARGB; no pipe-select bits, each pipe has its own cursor), `CURBASE(p)` (`0x70084`), `CURPOS(p)` (`0x70088`). Dedicated cursor FIFO — **do not touch `PLANE_BUF_CFG`** (does not exist on Gen8); the level-0 watermark is `WM0_PIPE(p)` (`0x45100`/`0x45104`/`0x45200` for A/B/C; `0x45108` is `WM1_LP`; cursor bits `7:0`) |
| **Interrupt tree** | `GFX_MSTR_IRQ` (`0x190010`) -> `DISPLAY_INT_CTL` (`0x44200`) -> `DE_PIPE_ISR(p)` | **`GEN8_MASTER_IRQ` (`0x44200`)** bit 31 master enable, bits `18:16` Pipe C/B/A, bits `0..6` GT -> **`GEN8_DE_PIPE_ISR/IMR/IIR/IER(p)` (`0x44400 + p*0x10`)**, VBlank is bit `0`! |
| **Forcewake & Video bases** | `0xA188` + `0xA278`, video engines at `0x1C0000`+ | `FORCEWAKE_MT` (`0xA188`, masked `(1<<16)|1`) + `FORCEWAKE_ACK_HSW` (`0x130044` bit 0); engines: `RCS0` `0x2000`, `BCS0` `0x22000`, `VCS0` `0x12000`, `VCS1` `0x1C000`, `VECS0` `0x1A000` |
| **Execlists CSB & LRC** | 12-entry CSB (`% 12`), 22-page Render LRC, `GEN12_PAT_INDEX` (`0x4800`) | **6-entry CSB (`% 6`)** (`RING_CONTEXT_STATUS_PTR` `+0x3A0` bits `10:8` read, `2:0` write); **20-page Render LRC** (2-page Blitter LRC); 48-bit 4-level PML4 (`CTX_PDP0_UDW/LDW` at `0x274`/`0x270`, descriptor bits `4:3` = `3`); `GEN8_PRIVATE_PAT_LO/HI` (`0x40E0`/`0x40E4`) |
| **Fuses & CS Clock** | `0x9134..0x913C`, `0x0D00` crystal -> `12.0 MHz` | `GEN8_FUSE2` (`0x9120`: slice enable bits `27:25`, subslice disable `23:21`), `GEN8_EU_DISABLE0..2` (`0x9134..0x913C`): Iris 6100 GT3 = **2 slices × 3 subslices × 8 EUs = 48 EUs**; CS timestamp = **`12.5 MHz`** (`12500000` Hz, `80 ns` tick) |
| **Mesa Driver & `gpudesktop.c`** | `libvulkan_intel.so` (`intel_icd.json` hardcoded in `kernel/gpudesktop.c:42`) | **`libvulkan_intel_hasvk.so`** (`intel_hasvk_icd.x86_64.json`, same Mesa 26.3.2 tree, same `i915` ioctl ABI!). **Must update `kernel/gpudesktop.c:42` and `sdk/tools/venus/meoos.h`** to pass both ICD JSONs in `VK_DRIVER_FILES`! |

---

### Stage G1: Per-generation split in `drivers/intel/` + Gen8 read-only `IGD_DUMP=1` — **built and host-tested, no run on hardware recorded**

What exists (branch `feat/igd-gen8`; design in [intel-gpu-design.md](../graphics/intel-gpu-design.md), "Generations"):

1. `drivers/intel/igd_gen.h` defines `struct igd_gen`, the per-generation table of the display core: pipe power
   wells, `inspect()` (which transcoder and plane the firmware lit, sizes, stride), `plane_bytes()`, the stride
   unit and mask, cursor set-up and release, the interrupt tree, the GT forcewake and engine layout the GTT search
   reads (`struct ggtt_layout`, `ggtt.h`), and the render hooks. `igd_gen12.c` holds the Rocket Lake table,
   `igd_gen8.c` the Broadwell one; each defines `igd_gen_for()` and a build links exactly one of them.
2. A machine loads one generation's code: the `intel_gpu` module (Gen12 ids, display + render + HDMI sound) is the
   shared core with `igd_gen12.c`; the new `intel_gen8` module (id `0x162B` only, display only) is the same core with
   `igd_gen8.c` and none of the Gen12 files. `modules_init()` loads only the module whose device list holds the
   GPU at `00:02.0`. `intel_gen8` exists only with `MODULES=1` (the amd64 default): a `MODULES=0` kernel links the
   Gen12 table and does not drive Broadwell.
3. `drivers/intel/igd_dump.c` reads every `0x16xx` id as Gen8 (`igd_gen8_regs.h`, still poisoned against writes):
   power wells, fuses (`0x9120`, `0x9134..0x913C`), `0x44200` and the DE port/misc blocks, watermarks
   (`WM0_PIPE`, `WM1..3_LP`), the eDP transcoder (`0x6F000..0x6F014`, `0x6F400`, `0x7F008`) and which pipe it takes,
   each powered pipe's transcoder, `PIPESRC`, `DSPCNTR..DSPSURFLIVE`, sprite and cursor, panel fitter, and the GTT
   entries under `DSPSURF`. The stepping is the PCI revision on the `pci` line.
4. Rocket Lake is unchanged: the existing host tests pass without edits and with the same check counts;
   `tests/host/igd_gen_test.c` checks that every Gen12 id, `0x4C8B` above all, gets the Gen12 table and its values.

**On the MacBook** (`make SOC=qemu-pc IGD_DUMP=1`, boot the stick, wait for `done:`): the lines to check are

    [igd-dump] Gen8 (Broadwell): listed by the module intel_gen8
    [igd-dump] eDP transcoder ... DDI_FUNC_CTL=8000xxxx ... PIPECONF=8xxxxxxx  -> takes pipe A
    [igd-dump] pipe A ... PIPESRC=09ff063f   (2559 << 16 | 1599)
    [igd-dump] ... DSPCNTR=98000000 (enable, format 6, linear)  DSPSTRIDE=00002800 (10240)  DSPLINOFF=0  DSPTILEOFF=0
    [igd-dump] ... GTT entries under DSPSURF: present, one contiguous run, matching the boot framebuffer
    [igd-dump] done: ... nothing was written

Anything else (a tiled plane, a non-zero offset, eDP fed by pipe B or C, a power well off, fuses reading 0) is to be
sent back before G2 runs: G2 refuses a tiled or offset plane and says so.

---

### Stage G2: Gen8 2D display driver (`2560x1600` Retina VBlank, page flips & hardware cursor) — **built; page flips run on the MacBook, interrupts and cursor not tried**

What exists (`igd_gen8.c` with the shared `igd.c`, `igd_c3os.c`, `ggtt.c`, tested by `tests/host/igd8_test.c`):

1. Takeover at the firmware's mode: the eDP transcoder (`TRANS_DDI_FUNC_CTL_EDP` input `A_ON`/`A_ONOFF`/`B_ONOFF`/
   `C_ONOFF`) or the pipe's own; `PIPECONF` and `DSPCNTR` enabled, format `6 << 26` linear, not rotated, stride in
   bytes (`DSPSTRIDE & 0xffc0`), `DSPOFFSET` 0, size from `PIPESRC`, panel fitter noticed. Nothing is written at
   attach. The vertical total is read from the transcoder actually used (`0x6F00C` for eDP).
2. Page flips write `DSPSURF` once a frame and wait on `DSPSURFLIVE`; the two buffers are placed by the shared GTT
   search, which reads the Gen8 engines (`RCS 0x2000`, `BCS 0x22000`, `VCS 0x12000`, `VCS2 0x1C000`,
   `VECS 0x1A000`, under the one `FORCEWAKE_MT` domain) and the fences before taking a range.
3. Interrupts: `0x44200` is the master (enable bit 31, pipe A/B/C bits 16..18); vblank bit 0, flip done bit 4,
   underrun bit 31 in `0x44400 + p*0x10`. Quiesce switches off the four GT blocks (`0x44300..`), DE port, DE misc,
   PCU and the PCH display block; `0x190010` (the Gen12 master) is never touched.
4. Cursor: `CURCNTR/CURBASE/CURPOS` as on Gen12, no buffer blocks; the level-0 watermark's cursor field is raised to
   8 if the firmware left it lower and restored on the final release. Low power watermarks are left alone.
5. Render: none. The `intel_gen8` module registers only the display; `/dev/gpu0` stays absent until G3.

**On the MacBook** (`make SOC=qemu-pc IGD=1`; the bring-up switches `IGD_USE_FLIP`, `IGD_USE_IRQ`,
`IGD_USE_CURSOR` in `igd_c3os.c` are off by default, as for Rocket Lake, and are turned on one at a time; page flips
are on all the same, because the Gen8 table asks for them):

    [modules] intel_gen8 ...                         (loaded; intel_gpu not loaded)
    [igd] 162b pipe A: 2560x1600 at 59.9xx Hz, ...   (any refusal prints "[igd] 162b: <reason>: not started")
    screenflip test 10   ->  screenflip: PASS
    (with IGD_USE_IRQ=1)  vsync by interrupt, no "[igd] interrupts given up"
    (with IGD_USE_CURSOR=1) the arrow moves with the trackpad/mouse, no flicker or garbage at the top lines
    poweroff / reboot    ->  Apple's boot picture comes back

Open for the MacBook: whether the firmware's cursor watermark and the `WM1..3_LP` levels let a 64x64 cursor run
without underruns (the dump shows them), and whether `0xA188`/`0x130044` wake the GT for the GTT search.

---

### Stage G2b: Battery — Gen8 RC6 and eDP backlight — **backlight built, RC6 not started**

Two parts for running on battery. Neither touches Gen12 code: both go into `igd_gen8.c` (or a Gen8-only file of
the `intel_gen8` module), and nothing changes on `4C8B`.

1. **RC6 (render standby when idle).** The GT stays awake while nothing renders unless RC6 is on; on Broadwell it is
   enabled by the driver, not the firmware. Needed: the RC6 thresholds and evaluation interval (`GEN6_RC6_THRESHOLD`
   `0xA0B8`, `GEN6_RC_EVALUATION_INTERVAL` `0xA0A8`, `GEN6_RC_IDLE_HYSTERSIS` `0xA0AC`, wake rate limit `0xA09C`),
   then `GEN6_RC_CONTROL` (`0xA090`) with RC6 enable and EI mode, all under forcewake; the residency counter
   `GEN6_GT_GFX_RC6` (`0x138108`) to read it back. Forcewake must be released after use, or the GT never sleeps.
   Only after G3, since the render driver must hold forcewake correctly around its own work. **Test on the MacBook:**
   a `gpurc6` shell command that prints the residency counter twice, 5 s apart, while the desktop is idle: it must
   grow; battery drain at idle desktop (`ioreg`-free: read the battery's `BAT0` rate through ACPI, or compare 30 min
   runs) is compared with RC6 off.
2. **eDP backlight — built, not run on the MacBook.** The panel's backlight is a PWM
   in the PCH (Wildcat Point LP, which i915 drives as Lynx Point): `BLC_PWM_PCH_CTL1` (`0xC8250`: enable bit 31,
   override bit 30, active low bit 29) and `BLC_PWM_PCH_CTL2` (`0xC8254`, period in the upper 16 bits, duty in the
   lower 16). While the CPU PWM is on (`BLC_PWM_CPU_CTL2` `0x48250` bit 31) and the override bit off, the PCH takes
   its duty from `BLC_PWM_CPU_CTL` (`0x48254`, bits 15:0) [i915 `lpt_setup_backlight()`]. Linux drives this
   machine's backlight through this PWM, not `gmux` (the 13" has no second GPU) nor ACPI: `drivers/acpi/video_detect.c`
   forces `native` for `MacBookPro12,1`. What is built: `igd_brightness()` reads the period the firmware set, writes
   the duty only, into whichever of the two registers the PWM takes it from, never below 5 %, and refuses (changes
   nothing) when the PWM is off or its period is 0; `display_brightness()` in `sdk/include/display.h`; the `brightness
   [0-100]` command. The level is not kept and not restored on the final release: after a restart the firmware sets
   its own. The keys: the display server steps it by 6 % on the brightness codes (224, 225), which only
   the MacBook keyboard sends for F1/F2 without Fn (Stage P2); other keyboards keep plain F1/F2. Not built: a slider
   in Settings (the Display page of
   `docs/ui/design-system.md`). **Test on the MacBook:** the boot log line `[igd] backlight: duty from the PCH|CPU PWM
   (c8254|48254), period P, duty D: N%` (which register block the firmware uses, and its period, are what is not known
   yet; `N` should match the level macOS left); `brightness 10`, `50`, `100` visibly change the panel without flicker,
   `brightness 0` leaves it dim but lit, and a reboot brings back the firmware's level.

---

### Stage G3: Gen8 3D Render Engine (`PPGTT`, `LRC`, `Execlists` & Security Tests)

1. Implement Gen8 `GEN8_PRIVATE_PAT` (`0x40E0`/`0x40E4`), 48-bit 4-level PML4 PPGTT descriptors (`bits 4:3 = 3`,
   `CTX_PDP0_UDW/LDW`), 20-page Render LRC, 6-entry CSB ring handling, `RING_RESET_CTL` + `GEN6_GDRST` engine reset,
   Broadwell GT3 workarounds in `gt.c`, and `0x162B` topology/clock answers (`48 EUs`, `12.5 MHz`) in `query.c`.
2. Add Gen8 register lists to `privtest.c`, `isotest.c`, `spectest.c`, `hangtest.c`, and extend
   `tests/host/execlists_test.c` + `render_test.c` with a Gen8 mock.
3. Verify on MacBook Pro 2015: `ggttdump`, `gpurender`, `gpurender copy`, and in `igdmode guarded`: `igdperm`,
   `igdhang`, `igdiso`, `igdspec`, `igddeny` all print `PASS`.

---

### Stage G4: Build Mesa `intel_hasvk` & dual-ICD `meo-vulkan` (`tools/anv/` & `kernel/gpudesktop.c`)

1. In the Mesa 26.3.2 build container (`senos-mesa-build`) and `tools/anv/build.sh`:
   - Build Mesa with `-Dvulkan-drivers=intel,intel_hasvk` (zero LLVM needed).
   - Package both `libvulkan_intel.so` (`intel_icd.json`) and `libvulkan_intel_hasvk.so` (`intel_hasvk_icd.json`) into
     `meo-vulkan.c3pkg`.
2. Update **both** `sdk/tools/venus/meoos.h` **and** `kernel/gpudesktop.c:42-51` (`package_start.env` `VK_DRIVER_FILES`) to
   list both ICD JSON paths separated by `:`, so `gpudesktop` (now enabled by default since commit `a6b192ac4`!)
   automatically picks `anv` on Gen9+/Gen12 PCs and `intel_hasvk` on the Gen8 MacBook Pro 2015!
3. Check `intel_hasvk` startup ioctls against a stub `0x162B` device in QEMU `SOC=qemu-pc` (add `I915_GEM_GET_APERTURE`
   returning `1ull << 48` in `drivers/intel/render.c` if `hasvk` queries it).

---

### Stage G5: End-to-end Vulkan & `2560x1600` Retina GPU Desktop validation

1. Run `vktest`, `tri`, and `vkcompute` on Iris 6100 -> require `PASS` (0 pixel mismatches).
2. Check memory/buffer caps at Retina `2560x1600` (`16.38 MB` per frame):
   - In `proc/composer.c` / `tools/venus/composer.c`: `COMPOSE_ROWS_MAX(1600)` is `6400` rows (`65.5 MB` for `buffer 1`)
     + `2 × 16.4 MB` output buffers = `~98 MB` (fits inside `COMPOSER_MEM_MB = 256 MB` and `max_file_bytes >= 192 MB`).
   - Verify `screen_alloc()` / page-pool contiguous allocation limit supports `16.4 MB` (`4096` pages) and `65.5 MB`
     (`16384` pages) on an 8 GB / 16 GB machine! If `page_alloc` caps single contiguous allocations lower, raise the
     max order or back `export` (`buffer 1`) by scattered pages (`vma_ops` page table, since `export` is read only by
     CPU/`mmap` and never by hardware DMA!).
3. Enable `meo-vulkan` on the stick: verify `gpudesktop` passes its VBlank check and `composer selftest`, removes
   `/data/system/gpu-desktop.mark` after 60 s, and renders the `2560x1600` Retina desktop at 60 FPS!

---

## 7. Track P — Laptop Peripherals for Standalone Daily Use (`P1`–`P3`)

With Wi-Fi (`Track W`) and GPU (`Track G`) working, these three small stages make the MacBook Pro 2015 completely
self-contained without external USB dongles:

### Stage P1: Internal Apple Bluetooth (`05AC:8290`)
- `drivers/usb/usb_bt.c` **already** matches `DEVICE_USB_VENDOR_CLASS(0x05AC, 0xFF, 1, 1)`!
- Verify `lsusb` and `bt status` / `bt scan` on `MacBookPro12,1` (`05AC:8290` sits on an internal USB port behind the
  Broadcom Bluetooth hub `0A5C:4500`, which `usb_hub.c` enumerates as a standard USB 2.0 hub!). If `0A5C:4500` presents
  integrated boot-HID keyboard/mouse proxy interfaces before OS SPI handover, verify `usb_hid.c` attaches or ignores
  them cleanly.

### Stage P2: Built-in Keyboard & Force Touch Trackpad (USB `05AC:0273`, written, not yet run on the MacBook)
- On `MacBookPro12,1` the keyboard and trackpad are one USB device, `05AC:0273` (ISO; `0272` ANSI, `0274` JIS), not
  SPI (that came with the 2016 models). Linux drives it with `hid-apple.c` and `bcm5974.c` ("wellspring 9").
- `drivers/usb/usb_hid.c` with `drivers/usb/usb_hid_apple.c`: the keyboard in report protocol for the Fn key, mapped as
  macOS does (F1/F2 brightness in 6 % steps through `display_brightness()`, F7-F9 media, F10-F12 mute and volume as
  the `volume` command sets them, Fn+F-key the plain key, F3-F6 plain keys, `keyboard.fn_keys` for the other way
  round); the trackpad switched to its multitouch mode: pointer with its own acceleration, click, right click with two
  fingers, two-finger scroll with momentum, tap to click, three-finger swipes between windows, a resting thumb
  ignored ([pointer.md](../ui/pointer.md#trackpads)). No horizontal scroll, pinch or rotate. Tested in QEMU with a pretend
  device (`tests/cases/56_apple_usb.py`); whether the machine's reports match is not yet known.
- In the boot log: `[apple-kbd] report protocol, Fn at bit ...` and `[bcm5974] wellspring mode on, 16 fingers max`;
  a failure names its reason and leaves the boot keyboard or mouse.

### Stage P3: Built-in Speakers & Headphone Jack (`8086:9CA0` HDA + Cirrus `CS4208`)
- Add `DEVICE_PCI(0x8086, 0x9CA0)` (Wildcat Point-LP HD Audio, **not** `8086:160C` which is the Broadwell HDMI display
  audio controller) to `drivers/hda_policy.c` (increasing `hda_devices[]` array size).
- Boot with `AUDIO=1`: `drivers/hda.c` will automatically log every widget and pin configuration (`[hda] pin ...`) of
  the Cirrus Logic `CS4208` (`1013:4208`) codec. Connect the first analog speaker/headphone output path and enable EAPD
  pin power via standard HDA verbs (zero GPL code).

---

## 8. Acceptance checklist before merging each stage

- [ ] No personal names, MAC addresses, serial numbers, IP addresses or raw `ggtt.bin` dumps in files or commit messages
      ([AGENTS.md](../../AGENTS.md) rule 2).
- [ ] `NOTICE.md` and `docs/project/third-party-notes.md` updated in the same commit for any OpenBSD ISC (`bwfm`, `aplspi`) or
      MIT (`i915`, Mesa `intel_hasvk`) or GPL-2.0-or-later (`hid-apple.c`, `bcm5974.c`) references.
- [ ] Host unit tests (`make -C tests/host`) and full builds (`SOC=qemu-virt` and `SOC=qemu-pc`, with and without
      `MODULES=1`) pass with zero warnings.
- [ ] Matching live docs (`wifi.md`, `adding-an-intel-gpu.md`, `intel-gpu-design.md`, `intel-render-design.md`,
      `vulkan-package.md`, `driver-modules.md`, `usb.md`) updated in the same commit as each stage lands.
