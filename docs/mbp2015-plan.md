# MacBook Pro 13 (Early 2015): full hardware bring-up plan (design, **Planned**)

**Status.** Nothing MacBook-specific in this document is built in `main`. The Wi-Fi side already exists
([wifi.md](wifi.md)): the core (`lib/wifi/`, full-MAC and host-MAC chips, host-tested against simulated networks), the
Wi-Fi service that owns one adapter (`kernel/wifi.c`, `include/wifi_service.h`), the `wifi` command, the bar and Quick
controls (`gui/wifi.c`), the System Settings page (`prefs/wifi.rs`) and remembered networks; the MT7601U driver
(`drivers/usb/usb_mt7601u*.c`, host-MAC) receives nothing yet, and the BCM43602 driver (`drivers/wifi/bwfm*.c`, `W2`
and `W3`) is built and host-tested but has not run on a MacBook. The Intel GPU driver (`drivers/intel/`,
[adding-an-intel-gpu.md](adding-an-intel-gpu.md)) drives one Gen12 chip (`8086:4C8B`, Rocket Lake UHD 730) only; the
HDA driver (`drivers/hda.c`) lists two PCI IDs (`8086:43C8`, `8086:293E`); and there is no Apple SPI input driver.
Every stage below (`M0`, `G1`–`G5`, `P1`–`P3`) is **Planned**; `W1` and `W4` were planned before the Wi-Fi
service landed and are **done** in `main`; `W2` and `W3` are **built and host-tested, not run on hardware** (see their
sections).

**Purpose.** Self-contained engineering specification for AI agents (and contributors) to bring MeoOS up natively on
an **Apple MacBook Pro 13-inch, Early 2015 (`MacBookPro12,1`)**, covering boot verification, Wi-Fi (`BCM43602`
FullMAC), 2D Retina display & 3D Vulkan GPU (`Intel Iris Graphics 6100`, Broadwell Gen8), built-in keyboard & Force
Touch trackpad (Apple SPI), Bluetooth, and Cirrus Logic HDA sound.

---

## 1. Complete hardware map of `MacBookPro12,1`

| Subsystem | Hardware on `MacBookPro12,1` | Bus & expected IDs | MeoOS baseline in `main` | Stage |
|---|---|---|---|---|
| CPU & Platform | Intel Core i5-5257U / i5-5287U / i7-5557U (Broadwell-U, 14 nm, 2C/4T) | x86_64, 64-bit Apple EFI 1.10+ (`Option` boot menu), no T2 chip | `arch/x86_64/`, `soc/qemu-pc/` | Works (`M0` verifies) |
| USB 3.0 Host | Intel Wildcat Point-LP xHCI (`8086:9CB1`) | PCI `00:14.0` class `0c.03.30`, 2x USB-A 3.0 + internal Bluetooth | `drivers/usb/xhci.c`, `usb_msc.c`, `usb_hid.c` | Works (`M0` verifies) |
| Retina Screen & GPU | **Intel Iris Graphics 6100** (Broadwell GT3, **Gen8**, 48 EUs, 128 MB eDRAM), 13.3" eDP **2560x1600** @ 60 Hz | PCI `00:02.0`, `8086:162B` (siblings: `1616`, `161E`, `1626`) | EFI GOP works (`bootfb.c`); `drivers/intel/` is Gen12 `4C8B` only; `gpudesktop.c` is on by default (`a6b192ac4`) | `G1`–`G5` |
| Wi-Fi | **Broadcom BCM43602** 802.11ac 3x3 **FullMAC** PCIe (`brcmfmac`) | PCI `03:00.0`, `14E4:43BA` (subvendor `106B:0133`) | `lib/wifi/` + Wi-Fi service `kernel/wifi.c` (`WIFI_FULLMAC` in `include/wifi_drv.h`), in the kernel; no Broadcom driver | `W2`–`W3` |
| Bluetooth | Broadcom BCM20703A1 (Apple USB internal hub / xHCI port) | USB `05AC:8290` (vendor class `FF/01/01`) | `drivers/usb/usb_bt.c` already matches `05AC` `FF/01/01` and boots from ROM! | `P1` |
| Internal Keyboard & Trackpad | Apple SPI Keyboard + Force Touch Trackpad behind Wildcat Point-LP GSPI (`8086:9CE6` / ACPI `APP000D`) | LPSS SPI DMA/PIO controller, CS 0, Apple SPI HID framing (`256`-byte packets) | None (requires external USB mouse/keyboard until built) | `P2` |
| Audio | Wildcat Point-LP HD Audio (`8086:9CA0`, HDMI audio `8086:160C`) + **Cirrus Logic CS4208** (`1013:4208`) | PCI `00:1B.0` (`9CA0`), PCI `00:03.0` (`160C`), HDA codec CAD 0 | `drivers/hda.c`, `drivers/hda_policy.c` (only `43C8` & `293E` whitelisted) | `P3` |
| Internal SSD | Apple AHCI PCIe SSD (Samsung `S4LN053X01` / `SM0128G`..`SM0512G`) | PCI `04:00.0` class `01.06.01` (AHCI) | `drivers/storage/ahci.c` (compile-time read-only; locked by `diskscan.c` on Apple partitions) | Keep **read-only** |

---

## 2. Hard invariants & safety rules for every stage

Any AI agent implementing a stage from this document **must** obey all rules below:

1. **Zero internal SSD writes:** Never build or run an image on this MacBook with `DISK_INTERNAL_GRANT=1` or
   `DISK_INTERNAL_ERASE=1`. Always boot from an external USB 3.0 stick (`make SOC=qemu-pc BUILD=build-<stage> pc-image`).
   `drivers/storage/ahci.c` must remain compile-time read-only so macOS and Apple's EFI partition cannot be touched.
2. **IOMMU / VT-d gate (`iommu_translation`):** Every DMA-capable PCI driver (`bwfm`, `intel_gpu`, `hda`, `apple_spi`)
   **must** check `iommu_translation(0, d->bus, d->devfn) == IOMMU_OFF` (`soc/qemu-pc/dmar.c`) before enabling bus
   mastering (`pci_set_master`) or touching DMA rings. Never bypass an active DMAR unit.
3. **Signed driver modules & symbol exports (`MODULES=1`):**
   - `amd64` builds device drivers as `.kmod` modules (`include/driver.h`, `kernel/module_exports.c`).
   - A module may call **only** functions listed in `kernel/module_exports.c` and include **only** headers covered by
     its interface hash. Any new kernel helper needed by a module must be added to `kernel/module_exports.c` in the
     same commit.
   - Every PCI driver must register a `pci_set_stop(d, stop)` hook (`no sleeping, no lock`) so `poweroff`, `reboot`
     and `kexec` quiesce DMA cleanly.
4. **Licences & firmware blobs ([AGENTS.md](../AGENTS.md) rule 3):**
   - **Never copy GPL-only code** (no Linux `drivers/net/wireless/broadcom/` GPL files, no Linux `sound/pci/hda/patch_cirrus.c`, no GPL `applespi.c`).
   - **Broadcom `BCM43602` (`bwfm`):** write from **OpenBSD `sys/dev/pci/if_bwfm_pci.c`, `sys/dev/ic/bwfm.c`,
     `bwfmreg.h`, `bwfmvar.h`** (**ISC licence**, compatible with AGPL-3.0-or-later). Record the ISC copyright and file
     names in `NOTICE.md` and `docs/third-party-notes.md` in the same commit.
   - **Intel Gen8 GPU (`intel_gpu`):** write from Intel's public **Broadwell Programmer's Reference Manuals (2014–2015)**
     (`[BDW]`) and MIT-licensed files of Mesa (`src/intel/vulkan_hasvk`) or MIT-header files of Linux i915
     (`i915_reg.h`, `gt/intel_gt_regs.h`), updating `NOTICE.md` and `docs/third-party-notes.md`.
   - **Apple SPI input (`apple_spi`):** write from clean protocol specs or BSD/ISC-licensed OpenBSD `sys/dev/acpi/aplspi.c` / `aplkbd.c` / `aplms.c` (**ISC licence**!), recording notices in `NOTICE.md`.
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
        P2["P2: Internal Apple SPI Keyboard & Force Touch Trackpad (ISC)"]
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
3. Build a small **USB CDC-ECM Ethernet class module** (`drivers/usb/usb_cdc_ecm.c`, ~350 lines) so any generic USB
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

### Stage W2: `bwfm` PCIe module part 1 — AXI Silicon Backplane, EROM & Firmware upload — **built, not run on hardware**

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
- `tools/kmod.mk` / `Makefile` module entry + `NOTICE.md` / `docs/third-party-notes.md` ISC entry.

---

### Stage W3: `bwfm` PCIe module part 2 — `MsgBuf` DMA rings, Scan, WPA2 & Data path — **built, not run on hardware**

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
(`rust/c3apps/src/apps/prefs/wifi.rs`) and the bar and Quick controls (`gui/wifi.c`) exist ([wifi.md](wifi.md)).

---

## 6. Track G — Intel Iris Graphics 6100 (`Gen8` Broadwell 2D + Vulkan, `G1`–`G5`)

### Exact hardware differences: Rocket Lake Gen12 (`4C8B`) vs Broadwell Gen8 (`162B`)

Every place where `drivers/intel/` and `kernel/gpudesktop.c` assume Gen12 today (`[BDW]` = Intel Broadwell PRM):

| Hardware block | Gen12 (`4C8B`, Rocket Lake) | Gen8 (`162B`, Broadwell Iris 6100 GT3) |
|---|---|---|
| **BAR0 & Global GTT** | 16 MB BAR0, GTT at `+0x800000`, `GGC` (`0x50`) bits `7:6` (`2/4/8 MB`), 64-bit PTEs | **Identical!** (16 MB BAR0, GTT at `+0x800000`, `GGC` bits `7:6`, 64-bit PTEs) |
| **Power wells** | `PWR_WELL_CTL1/2` (`0x45400`/`0x45404`), per-pipe well bits | `HSW_PWR_WELL_BIOS/DRIVER` (`0x45400`/`0x45404`): Pipe A is **always on**; bit `31` request / bit `30` state covers the shared display well (Pipes B/C) |
| **eDP Transcoder** | `TRANS_CONF(p)` at `0x70008 + p*0x1000` (`p = 0..2`) | **Critical MacBook difference:** Retina eDP panel uses **Transcoder eDP** at **`0x7F008` (`PIPECONF_EDP`)** and **`0x6F000` (`HTOTAL_EDP`..`VSYNC_EDP`)**! Bits `14:12` of `TRANS_DDI_FUNC_CTL_EDP` (`0x6F400`) tell which pipe feeds eDP (`000` = Pipe A `always-on`, `101` = Pipe B, `110` = Pipe C), while `PIPESRC(p)` (`0x6001C + p*0x1000`), `PIPE_FRMCNT(p)` (`0x70040 + p*0x1000`), Primary Plane (`0x70180 + p*0x1000`) and Cursor (`0x70080 + p*0x1000`) still index by **pipe `p = 0..2`**! |
| **Primary plane (`0x70180 + p*0x1000`)** | Universal `PLANE_CTL`: bit 31 enable, bits `27:23` fmt (`0x08<<23` XRGB8888), bits `12:10` tile (`0` linear); `PLANE_STRIDE` (`0x70188`) in **64-byte units**; `PLANE_SIZE` (`0x70190`) | `DSPCNTR(p)`: bit 31 enable, bits `29:26` fmt (**`0x6 << 26`** = 32-bit `BGRX8888`, i.e. `DISPLAY_XRGB8888`), bit `10` tile (`0` = linear, `1` = X-tiled); `DSPSTRIDE(p)` (`0x70188`) in **bytes** (`10240` for `2560*4`, **not** 64-byte units!); `DSPLINOFF(p)` (`0x70184`) == 0; `DSPTILEOFF(p)` (`0x701A4`) == 0; `DSPSURF(p)` (`0x7019C`); `DSPSURFLIVE(p)` (`0x701AC`). *(No `PLANE_SIZE` register: primary plane always equals `PIPESRC(p)`!)* |
| **Cursor plane** | `CUR_CTL` (`0x70080`), needs `PLANE_BUF_CFG` DBUF blocks carved out | `CURCNTR(p)` (`0x70080`: mode `0x27` 64x64 ARGB, bits `29:28` = pipe `p`), `CURBASE(p)` (`0x70084`), `CURPOS(p)` (`0x70088`). Dedicated cursor FIFO — **do not touch `PLANE_BUF_CFG`** (does not exist on Gen8)! |
| **Interrupt tree** | `GFX_MSTR_IRQ` (`0x190010`) -> `DISPLAY_INT_CTL` (`0x44200`) -> `DE_PIPE_ISR(p)` | **`GEN8_MASTER_IRQ` (`0x44200`)** bit 31 master enable, bits `18:16` Pipe C/B/A, bits `0..6` GT -> **`GEN8_DE_PIPE_ISR/IMR/IIR/IER(p)` (`0x44400 + p*0x10`)**, VBlank is bit `0`! |
| **Forcewake & Video bases** | `0xA188` + `0xA278`, video engines at `0x1C0000`+ | `FORCEWAKE_MT` (`0xA188`, masked `(1<<16)|1`) + `FORCEWAKE_ACK_HSW` (`0x130044` bit 0); engines: `RCS0` `0x2000`, `BCS0` `0x22000`, `VCS0` `0x12000`, `VCS1` `0x1C000`, `VECS0` `0x1A000` |
| **Execlists CSB & LRC** | 12-entry CSB (`% 12`), 22-page Render LRC, `GEN12_PAT_INDEX` (`0x4800`) | **6-entry CSB (`% 6`)** (`RING_CONTEXT_STATUS_PTR` `+0x3A0` bits `10:8` write, `2:0` read); **20-page Render LRC** (2-page Blitter LRC); 48-bit 4-level PML4 (`CTX_PDP0_UDW/LDW` at `0x274`/`0x270`, descriptor bits `4:3` = `3`); `GEN8_PRIVATE_PAT_LO/HI` (`0x40E0`/`0x40E4`) |
| **Fuses & CS Clock** | `0x9134..0x913C`, `0x0D00` crystal -> `12.0 MHz` | `GEN8_FUSE2` (`0x9120`: slice enable bits `27:25`, subslice disable `23:20`), `GEN8_EU_DISABLE0..2` (`0x9134..0x913C`): Iris 6100 GT3 = **2 slices × 3 subslices × 8 EUs = 48 EUs**; CS timestamp = **`12.5 MHz`** (`12500000` Hz, `80 ns` tick) |
| **Mesa Driver & `gpudesktop.c`** | `libvulkan_intel.so` (`intel_icd.json` hardcoded in `kernel/gpudesktop.c:42`) | **`libvulkan_intel_hasvk.so`** (`intel_hasvk_icd.x86_64.json`, same Mesa 26.3.2 tree, same `i915` ioctl ABI!). **Must update `kernel/gpudesktop.c:42` and `tools/venus/meoos.h`** to pass both ICD JSONs in `VK_DRIVER_FILES`! |

---

### Stage G1: Per-generation table split in `drivers/intel/` + Gen8 read-only `IGD_DUMP=1`

1. Refactor `drivers/intel/` (`chip.h`, `chip.c`, `igd.h`, `execlists.h`) so every chip entry carries `uint8_t gen`
   (`8` or `12`) and generation parameters (`csb_entries`, `rcs_lrc_pages`, `stride_in_bytes`, `has_edp_transcoder`,
   `master_irq_reg`, forcewake & video engine offsets). Verify `0x4C8B` behavior is 100% unchanged across all host
   tests.
2. Extend `drivers/intel/igd_dump.c` (keeping `#pragma GCC poison` against all writes!) so Broadwell (`0x16xx`) dumps
   `PIPECONF_EDP` (`0x7F008`), `TRANS_DDI_FUNC_CTL_EDP` (`0x6F400`), `HTOTAL_EDP..VSYNC_EDP` (`0x6F000..0x6F014`),
   `PIPESRC(0..2)`, `DSPCNTR/DSPSTRIDE/DSPSURF/DSPLINOFF/DSPTILEOFF(0..2)`, `GEN8_MASTER_IRQ` (`0x44200`), and the GTT
   entries backing `DSPSURF`.
3. Run on MacBook Pro 2015 and record the read-only dump values before writing any Gen8 GPU register.

---

### Stage G2: Gen8 2D display driver (`2560x1600` Retina VBlank, page flips & hardware cursor)

1. Add `0x162B` to `IGD_DEVICE_IDS` (`drivers/intel/igd.h`) and `devices[]` of the `intel_gpu` module.
2. Implement Gen8 pipe & eDP transcoder matching, `DSPCNTR` format (`0x6 << 26` linear BGRX8888) and byte-stride
   validation, `DSPSURF` page flips (`2 × 16.38 MB` buffers placed in GGTT below `0x20000` by `ggtt.c` using Gen8
   engine offsets), `GEN8_MASTER_IRQ` (`0x44200`) VBlank interrupt handling, and 64x64 ARGB hardware cursor (`CURCNTR`
   without Gen12 DBUF writes).
3. Add Gen8 mock tests in `tests/host/igd_test.c`.
4. Verify on MacBook Pro 2015 (`IGD=1`, with `IGD_RENDER=` off first — note `kernel/gpudesktop.c:103` leaves flips untouched when `gpu_registered()` is false!): `dmesg` confirms attach at `2560x1600`, `screenflip test 10` passes tear-free, hardware cursor works, and `poweroff`/`reboot` restores Apple EFI's buffer cleanly.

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
2. Update **both** `tools/venus/meoos.h` **and** `kernel/gpudesktop.c:42-51` (`package_start.env` `VK_DRIVER_FILES`) to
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

### Stage P2: Built-in Keyboard & Force Touch Trackpad (`drivers/input/apple_spi.c`, ISC reference)
- On `MacBookPro12,1` (Early 2015), the internal keyboard and trackpad connect over **Intel Wildcat Point-LP GSPI
  (`8086:9CE6`)** (with chip-select / IRQ described in ACPI `APP000D` / PCI `00:15.4`).
- Reference **OpenBSD `sys/dev/acpi/aplspi.c`, `aplkbd.c`, `aplms.c`** (**ISC licence**, ~1,100 lines total, PIO mode
  over the LPSS DesignWare SPI registers — requires **zero DMA** and **zero AML interpreter**, only fixed BAR0 MMIO
  reads/writes of the `8086:9CE6` PCI function plus GPIO interrupt or 4 ms poll!).
- Feed key reports directly into `hidinput_keyboard()` and multi-touch finger deltas + clickpad button + 2-finger
  scroll directly into `input_moved()` / `input_event()` (`drivers/vinput.h`).

### Stage P3: Built-in Speakers & Headphone Jack (`8086:9CA0` HDA + Cirrus `CS4208`)
- Add `DEVICE_PCI(0x8086, 0x9CA0)` (Wildcat Point-LP HD Audio, **not** `8086:160C` which is the Broadwell HDMI display
  audio controller) to `drivers/hda_policy.c` (increasing `hda_devices[]` array size).
- Boot with `AUDIO=1`: `drivers/hda.c` will automatically log every widget and pin configuration (`[hda] pin ...`) of
  the Cirrus Logic `CS4208` (`1013:4208`) codec. Connect the first analog speaker/headphone output path and enable EAPD
  pin power via standard HDA verbs (zero GPL code).

---

## 8. Acceptance checklist before merging each stage

- [ ] No personal names, MAC addresses, serial numbers, IP addresses or raw `ggtt.bin` dumps in files or commit messages
      ([AGENTS.md](../AGENTS.md) rule 2).
- [ ] `NOTICE.md` and `docs/third-party-notes.md` updated in the same commit for any OpenBSD ISC (`bwfm`, `aplspi`) or
      MIT (`i915`, Mesa `intel_hasvk`) references.
- [ ] Host unit tests (`make -C tests/host`) and full builds (`SOC=qemu-virt` and `SOC=qemu-pc`, with and without
      `MODULES=1`) pass with zero warnings.
- [ ] Matching live docs (`wifi.md`, `adding-an-intel-gpu.md`, `intel-gpu-design.md`, `intel-render-design.md`,
      `vulkan-package.md`, `driver-modules.md`, `usb.md`) updated in the same commit as each stage lands.
