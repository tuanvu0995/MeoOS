# Booting a real PC: boot chain, boot stick and logs

**Only part of this page has been verified on a PC, and on one machine** (Intel i5-11400). Observed there
(2026-12-26): a UEFI boot from a USB 3.0 stick to the desktop, all 12 processor threads started, USB hubs, a
keyboard and a mouse ([usb.md](../drivers/usb.md#on-a-real-pc-what-was-reviewed-and-what-to-expect)), the kernel log on the
stick, the onboard Ethernet and SSH over it with a key, and shut down (with kernel `910d706`). Restart from the menu
has not been tested there. With a development build whose sound driver is not in this tree, sound was heard on the
monitor over HDMI (2026-12-26). On 2026-12-27 a development build with installer changes that are not in this tree was
installed on that PC's internal NVMe disk, started from it and took one A/B update
([installer-design.md](../system/installer-design.md)). What this page does not name here has been tried in QEMU only, or not at all. What is
marked **Planned** is design only.

## Goal and limits

1. MeoOS starts from a USB stick on a UEFI PC (the first one: Intel Core i5-11400, B560 board, display on
   HDMI, no serial port, wired USB keyboard) and leaves a log that can be read afterwards on another computer.
2. The PC is then used over the network through SSH instead of installing another system on it.
3. A new system can be put on the stick over SSH and falls back by itself if it does not start.

Limits that every step keeps:

- **No firmware variables are written**: no `SetVariable`, no boot entries, no runtime services at all. The
  stick is started from the firmware's boot menu.
- **No driver for internal drives** (NVMe, AHCI) is in the image, so they cannot be written.
- Before the first start on real hardware, the image is reviewed for every MSR, I/O port, PCI configuration
  and MMIO write: nothing may set voltages or power limits, write firmware storage or reach an internal drive.
  The review is done on the exact commit the image is built from.
- Proven in QEMU first (`tools/pc-boot-test.py`): OVMF, an emulated xHCI stick, 4 cores, and dummy internal
  disks that must be byte-identical afterwards.

## The boot chain

```mermaid
flowchart TD
    FW["UEFI firmware"] -->|"loads \EFI\BOOT\BOOTX64.EFI"| EFI["EFI stage (arch/x86_64/efi.c)"]
    EFI -->|"firmware file services"| F1["\SENOS\LAST.LOG, RAM.LOG: what the previous boot left"]
    EFI -->|"firmware file services"| F2["\SENOS\BOOT.LOG: every step of this stage"]
    EFI -->|"struct boot_info, ExitBootServices"| K["kernel: paging, screen console, early log"]
    K --> U["USB stack finds the stick"]
    U -->|"raw sectors of a preallocated file"| F3["\SENOS\KERNEL.LOG"]
    K --> D["desktop, shell, services"]
    K -.->|"same text"| RAM["log area in RAM, survives a warm restart if the firmware lets it"]
    RAM -.->|"next boot"| EFI
```

The image is one file, `c3os.bin`, which is its own EFI application. The EFI stage collects the memory map,
the graphics output framebuffer and its PCI owner, the ACPI RSDP and the GUIDs of the disk and partition it
was started from, then leaves boot services. The kernel receives them in `struct boot_info`
(`arch/x86_64/bootinfo.h`).

All usable RAM of the firmware's memory map becomes kernel heap, the ranges above 4 GB included.

The display may belong to the integrated graphics or to a plug-in card, and either may place its framebuffer
above 4 GB. The stage takes the graphics output the firmware's console draws on, else the first one below a PCI
device, and hands the other outputs to the kernel as mirrors of the log. It keeps the mode the firmware chose.
An output without a linear framebuffer is named on the firmware console and skipped.

## What can be seen when something fails

| Where it fails | What is left |
|---|---|
| In the EFI stage | text on the firmware console and `BOOT.LOG` (rewritten after every step) |
| Between `ExitBootServices` and the screen console | a white square in the top left corner of the screen: the firmware was left, the kernel did not get to its page tables |
| In the kernel before USB works | the kernel text on screen (readable enough to photograph); after a warm restart, `RAM.LOG` if the firmware kept the RAM |
| In the kernel after USB works | the screen and `KERNEL.LOG` |
| A panic | the panic text on screen; the panic path does not use USB |

### Screen console

The kernel draws its log on the firmware framebuffer as soon as its page tables are up, the lines logged before
included (`soc/qemu-pc/bootcon.c`), but a normal boot shows none of it: the screen goes from the boot picture to
the desktop. The log is on the screen, and the desktop waits for a key, after a crash of the run before and when
Esc is pressed during the boot; a kernel fault brings the log back at any time, and the boot picture itself shows
it when no login screen appears. A `BOOTCON_HOLD=1` build waits on every boot.

### VT-d

The kernel reads the ACPI `DMAR` table and each remapping unit's global status register, without writing, and
logs whether DMA remapping is on (`soc/qemu-pc/dmar.c`). MeoOS programs no IOMMU: with translation on, device
DMA fails, the USB stick is not found, and VT-d has to be turned off in the firmware set-up.

### The machine without its relics

The tick comes from the local APIC (`lapic.c`). The TSC rate is measured against the PIT where it counts and
taken from CPUID where it does not. A missing serial port is noticed and left alone. Ports that only QEMU has
(`fw_cfg`, the power-off port) are used only under a hypervisor; a PC is switched off and restarted through its
ACPI tables ([below](#power-off-and-restart)).

## Files on the stick

The PC image is built with sound (`AUDIO=1` unless `AUDIO=` is given): the Intel HDA driver plays through the
board's analog jacks, not yet tried on the PC ([audio-design.md](../system/audio-design.md#intel-hda-drivershdac)). After a boot,
`dmesg | grep hda` and `cat /proc/audio` say what it found.

`make SOC=qemu-pc pc-image` writes two files into the build directory, for the layout of
[stick-layout.md](../system/stick-layout.md):

| File | Content |
|---|---|
| `senos-pc.img` | a sparse image of the whole stick (123 GB, of which a few MB are used): GPT, a 64 MiB FAT32 system partition with `\EFI\BOOT\BOOTX64.EFI` (the system) and the log files, a reserved partition up to 4 GiB, and one SenFS volume on the rest |
| `senos-pc.ext` | what has to be on the stick, taken from that image by `tools/pc-extents.py`: this is what the writing tool takes |

`PC_DISK_SECTORS` sets the size of the stick. `PC_IDS=<file>` keeps the disk and partition GUIDs of one stick in
a file outside the repository (made on first use): an update is accepted only by a stick with exactly the image's
partition table, so every image for that stick is built with the same file.

`tools/mkesp.py` creates every file **at its full size, in one contiguous run of clusters**. Nothing creates,
grows or deletes a file on the partition while the system runs, so the FAT structures are not touched: the
kernel writes sectors inside the log file's run after checking it read-only. The text of the log ends at the
first zero byte. `KERNEL.LOG` starts over at each boot: read the stick before starting the PC from it again.

The image holds four log files, all preallocated:

| File | Size | Written by | Content |
|---|---|---|---|
| `\SENOS\KERNEL.LOG` | 4 MB | USB driver | this boot, about once a second |
| `\SENOS\LAST.LOG` | 4 MB | EFI stage | a copy of `KERNEL.LOG` as the previous boot left it |
| `\SENOS\RAM.LOG` | 256 KB | EFI stage | the previous boot's log from RAM, or a line saying none was found |
| `\SENOS\BOOT.LOG` | 64 KB | EFI stage | the steps of this stage |

The EFI stage writes through the firmware's file protocol into existing files (`arch/x86_64/efi_log.c`).

**Where it stops, when it does.** The stage clears the screen and prints nothing while all goes well; the kernel
log has a line with its times (`[efi] loader: entered ... ms after reset`). `BOOT.LOG` gets a first line as soon as the boot partition is open, before the larger
files. Where the stage gives up it prints the reason and waits up to 30 seconds for a key before it returns to the
firmware, which would otherwise go on to its next boot entry without a word.
RAM is **not guaranteed** to survive a restart, so `RAM.LOG` is a help, not a promise.

## The screen mode

The firmware hands over whatever mode it set, which can be small: one board gave 1024x768 on a 1920x1080 monitor
after its settings were reset. The kernel cannot change it later (no driver sets modes), so the UEFI stage picks
one before it leaves the firmware, on the output the kernel draws on (`arch/x86_64/gopmode.c`):

1. The monitor's preferred size, read from its EDID as the firmware holds it (active, else discovered), at most
   3840x2160: the listed mode of that size, else the largest one inside it.
2. Without a usable EDID, the largest listed mode up to 1920x1080, and only if it is larger than the current one:
   firmware lists modes that a monitor cannot show.
3. Only modes with 32-bit pixels that the kernel can draw in. If setting one fails, the firmware's mode is set
   again and used. `BOOT.LOG` has the monitor's size, every listed mode and the choice (`[efi] screen: ...`).

The stage of an image started from a system slot does this too, so an installed disk gets it with an update.
A kernel started by `kexec` keeps the mode of the one before it.

## The first start on a PC

1. **Firmware set-up.** UEFI boot (no CSM), Secure Boot off, Fast Boot off, VT-d off if the set-up offers it,
   network stack off. Change nothing about voltages, clocks, memory profiles, fans or storage.
2. **Unplug every other USB drive and card reader.** A wired USB keyboard stays.
3. Write `senos-pc.ext` to the stick with the writing tool, which is kept outside the repository: it takes only
   the one expected stick, checks the file's SHA-256 and reads back what it wrote. The first write is a full one
   and erases the stick; later writes replace only the system partition ([stick-layout.md](../system/stick-layout.md)).
4. Start from the stick through the firmware's boot menu. The boot order need not change.
5. **What to see:** the boot picture, then the desktop asking for a first account. To read the boot log on the
   screen, press Esc a few times while the picture shows: it lists the version, memory, `[boot] UEFI: ...`,
   `[vtd] ...`, the PCI devices (`[pci]`), `[usb] ...` lines, `the system disk is the USB disk this system was
   started from` and `[usb] kernel log goes to SENOS/KERNEL.LOG`; another key goes on to the desktop.
6. Switch off through the desktop's power button. If the machine stays on, it says why and that it is safe to
   turn it off.
7. **Read the log** on another computer: mount the stick's EFI system partition and take `SENOS/KERNEL.LOG`.

If the screen stops early, photograph it and note the last lines.

## The log area in RAM

The same text, from the first line of the EFI stage to the last of the kernel, goes into one buffer outside
the kernel image. It is the whole boot, not the 256 KB ring of `dmesg`.

- **Where.** 256 KB at the first of a fixed list of physical addresses (`0x04000000`, `0x08000000`,
  `0x10000000`) that the firmware grants with `AllocatePages(AllocateAddress)`. Before allocating, the EFI
  stage reads all of them for a valid header from the previous boot. The kernel gets the address in
  `boot_info` and marks the range reserved, so no allocator hands it out.
- **Format** (`include/bootlog.h`, little endian): a header, then a ring of text.

  | Offset | Field | |
  |---|---|---|
  | 0 | `magic[8]` | `SENOSLOG` |
  | 8 | `version` (u32) | 1 |
  | 12 | `header_size` (u32) | 64: the ring starts there |
  | 16 | `capacity` (u32) | bytes of the ring |
  | 20 | `crc` (u32) | CRC-32 of bytes 0 to 19 |
  | 24 | `written` (u64) | bytes ever appended; the ring holds the last `capacity` of them |
  | 32 | `check` (u64) | `~written`: a half-written or decayed counter is not believed |
  | 40 | reserved, zero | |

  Lines start with the uptime, as in `KERNEL.LOG`. Appending writes the text, then `written` and `check`, then
  flushes the changed cache lines (`clflush`), because a warm restart need not write caches back.
- **API.**

  ```c
  void   bootlog_write(const char *text, size_t n);          /* any context, interrupts on or off */
  /* Copy text from byte position *pos (0: the oldest kept) and advance it; *lost counts bytes the ring
   * dropped before they were read. 0 when there is nothing new. */
  size_t bootlog_read(uint64_t *pos, char *out, size_t max, uint64_t *lost);
  ```

  `kprintf` appends to it on every platform. Where no loader provides an area, the log is a 16 KB buffer of
  the kernel's own (`kernel/bootlog.c`), so a reader works the same way everywhere. `bootlog_read` takes no
  lock and is safe while another core or an interrupt writes. There is no notification on error lines: the
  kernel log has no severity, so the USB writer looks once a second.

  Built in `include/bootlog.h`, `kernel/bootlog.c` and `arch/x86_64/efi_log.c`.

### Who owns what

| Part | Owner |
|---|---|
| EFI stage and its log files, screen console, log area, `boot_info`, `tools/mkesp.py` | amd64 port |
| xHCI and mass storage, finding `KERNEL.LOG` (read-only FAT and GPT lookup, contiguity and bounds checks) and writing it | USB branch |

The USB writer reads with `bootlog_read` in place of `klog_next_line`, and keeps polling even when it has an
interrupt, since a legacy interrupt may never arrive on a PC. It finds the file itself from the disk GUID;
no sector number is passed in `boot_info`. If any check fails it writes nothing.

## Using the PC over SSH

The SSH server is part of the kernel (`net/sshd.c`), so this needs no user processes. An image for it is built
with a public key:

    make SOC=qemu-pc SSH_KEY=<public key file> pc-image

The SenFS volume that `tools/pc-data.py` makes for the data partition then holds (without a key it is empty):

| File | Content |
|---|---|
| `/root/.ssh/authorized_keys` | the key, from a file outside the repository (ed25519 only) |
| `/etc/ssh/sshd_config` | `PasswordAuthentication no`, `PermitRootLogin prohibit-password` |
| `/etc/services.off` | `+sshd`: the server is on |

Everything else is created at the first start; the host key is generated then and stays on the stick. The
[firewall](../network/firewall.md) lets SSH in from the local network only, and the web server stays off.

The wired Intel I219-V is driven by the `e1000e` driver ([e1000e.md](../drivers/e1000e.md), which also says what to look
for in the log when there is no address); in QEMU only its sibling, the 82574L, can be tried. The address appears on screen and in the log as `[net] en0: address ...`. Connect
with `ssh -i <private key> root@<address>`.

`tools/pc-boot-test.py` checks all of this when `SSH_KEY` in its environment names the private key: login with
the key, no password offered, the same host key after a restart.

## Processor clock

The firmware leaves a PC's cores at their base clock (the i5-11400 tried: 2.6 GHz of up to 4.4). The shared front
for clock, idle and energy is in [cpu-power.md](cpu-power.md); this is what the PC offers it
(`soc/qemu-pc/cpuclock.c`, in order of preference):

| Kind | Backend | Chosen when (CPUID) | Code |
|---|---|---|---|
| clock | Intel HWP | leaf 6 EAX bit 7 (Skylake and later) | `cpuclock_hwp.c`, `hwp.c` |
| clock | Intel Enhanced SpeedStep | no HWP, leaf 1 ECX bit 7, Intel family 6 (Broadwell and older) | `cpuclock_eist.c`, `pstate.c` |
| deep idle | Intel MWAIT | MONITOR/MWAIT with leaf 5 sub-state counts, Intel | `cpuidle_mwait.c`, `cstate.c` |
| energy | Intel RAPL | Intel family 6 from Sandy Bridge (model `0x2A`) on, not under a hypervisor | `rapl.c`, `cstate.c` |

These are small files linked into the kernel, not modules: the module loader runs after the disk is mounted and
matches PCI, virtio and USB devices ([driver-modules.md](../drivers/driver-modules.md)), while the clock is set by every core
as it starts and is driven from the timer interrupt. Only the chosen backend of each kind is set up.

**HWP.** Each core turns it on (`IA32_PM_ENABLE`) and asks in `IA32_HWP_REQUEST` for the whole range
`IA32_HWP_CAPABILITIES` reports, with no desired level and, where supported, a balanced energy preference
(`tests/host/hwp_test.c`). The processor then sets clock and voltage itself and lowers them when idle or hot. Nothing
is written if `IA32_MISC_ENABLE` says the firmware switched turbo off. HWP stays on until the processor is reset, so
a kernel started by another kernel finds it on. The front does not govern it.

**Enhanced SpeedStep.** Levels are ratios (times the 100 MHz bus clock), set per core by the front's governor:

- `IA32_MISC_ENABLE` bit 16 is set if it is clear; if the firmware locked it clear (bit 20), the core is left
  alone and the log says so.
- The range is read from `MSR_PLATFORM_INFO` (lowest: bits 47:40, base: bits 15:8). The highest ratio is the
  one-core turbo ratio of `MSR_TURBO_RATIO_LIMIT` (bits 7:0, read only) where CPUID leaf 6 reports turbo and
  `IA32_MISC_ENABLE` bit 38 does not switch it off; else the base. Ratios that make no sense: nothing is written
  (`eist_range()`, `tests/host/pstate_test.c`).
- At start the core asks for the highest ratio, then the governor's level by load. A ratio goes to bits 15:8 of
  `IA32_PERF_CTL`; its other bits are kept.

**Deep idle.** An idle core runs `monitor`/`mwait` with the hint of the deepest C-state CPUID leaf 5 reports
sub-states for (EAX bits 7:4 the C-state less one, bits 3:0 its deepest sub-state; Intel SDM vol. 2, MWAIT), and
ECX bit 0 where leaf 5 offers it, so an interrupt always ends the wait (`mwait_hint()`, `tests/host/cstate_test.c`).
Below C1 the local APIC timer stops unless leaf 6 EAX bit 2 (ARAT) is set, and the TSC unless leaf 0x80000007 EDX
bit 8 (invariant TSC) is: the other cores' tick and sleep timer are the APIC timer and the kernel's clock is the
TSC, so without both the hint stays in C1 (its deepest sub-state, C1E where there is one). The package C-states
follow from the cores' and the firmware's package C-state limit, which is not changed. Under `cpu.idle auto` it is
used on processors without HWP (Broadwell and older) and not yet on those with HWP, until it has been measured on
the i5-11400; `settings set cpu.idle deep` turns it on there. QEMU's emulation reports no sub-states, so idle stays
`hlt` there.

**Energy.** `MSR_RAPL_POWER_UNIT` (`0x606`, energy unit bits 12:8) and the 32-bit `MSR_PKG_ENERGY_STATUS`
(`0x611`) are only read; `/proc/power` shows the total ([cpu-power.md](cpu-power.md#package-energy)). Intel has no
CPUID bit for RAPL and a missing MSR faults, hence the model check.

**Nothing else is written**: no voltage, turbo ratio limit, power limit, C-state limit or overclocking register.

The log says what was chosen: `[cpu] clock: Intel Enhanced SpeedStep; deep idle: Intel MWAIT MWAIT hint 0x60;
package energy: Intel RAPL`, per core `[cpu] core 0: Intel Enhanced SpeedStep, levels 5 to 27, highest 31, by load
every 20 ms` (for HWP what was offered and asked), `[cpu] idle: ... (cpu.idle auto)`, then what each core runs at
and its thermal status (`IA32_THERM_STATUS`, read only), and after boot the range of clocks with every core busy.
QEMU's emulation (also `QEMU_CPU=Broadwell`) reports none of them: `[cpu] clock: none, as the firmware left it;
deep idle: none, plain wait; package energy: not readable`.

## Power off and restart

Only an asked-for shutdown or restart (`poweroff`, `reboot`, the power menu) comes this way, after the disks and
`KERNEL.LOG` are written and flushed (`kernel/power.c`). Then every device is stopped (`pci_stop_all()`, the
xHCI controller included, so nothing can reach the stick any more).

The ACPI tables are read at start, and the log says what will work: `[acpi] power off: ...` and
`[acpi] reset register: ...`. `soc/qemu-pc/acpi_tables.c` takes the PM1 control registers and the reset register
from the FADT and the sleep types from the `\_S5` package of the DSDT or an SSDT. Signature, length, checksum,
address space (I/O or memory) and width are checked; no AML is run; what does not parse makes the operation
unavailable.

| Operation | Writes, in this order |
|---|---|
| power off | only if `SCI_EN` is clear: the FADT's `ACPI_ENABLE` value, once, to its `SMI_CMD` port, then a wait of up to 3 s for `SCI_EN`. Then PM1a_CNT and PM1b_CNT: `SLP_TYP` (other bits as read, `SLP_EN` clear), then the same with `SLP_EN` |
| restart | the FADT's reset register with its value; port `0xCF9` = `0x02`, then `0x06`; port `0x64` = `0xFE` |

Nothing else is written for this (the clock is read at boot through ports `0x70`/`0x71`, writing only the register
index; [time.md](../system/time.md#the-pcs-cmos-clock)): no GPE or CMOS registers, no UEFI `ResetSystem`. A PC's firmware may
leave ACPI mode off (`SCI_EN` clear; the one tried does); it is switched on at power-off only, never at start, so
that nothing changes during normal use. Where the tables give no way, or the bit stays clear, MeoOS does not try
to power off. A machine that
stays on shows an empty screen with the reason and "It is now safe to turn off the computer." A panic restarts
without reading any table (`0xCF9`, keyboard controller). QEMU's own loader (`-kernel`) passes no tables; the
kernel then searches the BIOS area (`0xE0000`-`0xFFFFF`) for the root pointer, so restart and the other cores
work there too. ACPI mode is off after that loader, so power-off uses QEMU's port, under a hypervisor only.

`tools/acpi-test.py` runs the parser on damaged tables on the development computer. The battery, the charger and
the lid write other ports ([below](#battery-charger-and-lid)).

## Battery, charger and lid

A laptop's battery, charger and lid hang on its embedded controller (EC, `PNP0C09`). No AML is run, so
`soc/qemu-pc/acpi_ec_scan.c` finds in the DSDT by their bytes what Linux learns from the ACPI namespace: the EC's
two I/O ports (its `_CRS`, else the ECDT), the SMBus host controller (`ACPI0001`) and its place in EC space (`_EC`),
a Smart Battery System (`ACPI0002`), the lid (`PNP0C0D`) and the AC adapter (`ACPI0003`), and the named fields of
the EC's `EmbeddedControl` regions. A `_LID` or `_PSR` that is only `Return (<EC field>)` is read as that field;
anything more is logged with its first bytes and not read. A control-method battery (`PNP0C0A`, `_BIF`/`_BST`) needs
AML and is only named in the log.

Apple's MacBooks use the Smart Battery System. As in Linux `drivers/acpi/sbs.c` (the Apple case, `acpi_sbs_add()`),
the battery is asked directly at SMBus address `0x0B`, not through a battery manager, and the charger at `0x09`
tells whether AC is present (`ChargerStatus`, bit 15). A MacBook's charger does not always say so: when the battery
is not discharging, the machine counts as on external power (`sbs_ac_decide()`), and the log names the charger's word; a transfer waits 5 µs first, as `sbshc.c` does on MacBooks.
`soc/qemu-pc/acpi_ec.c` does the EC and SMBus transfers, `soc/qemu-pc/acpi_battery.c` the rest.

A Mac's SMC ([below](#temperatures-and-fans)) holds the battery too, and a MacBookPro12,1 did not answer over SMBus
after a cold boot. So where the SMC says there is a battery, it gives battery, AC and lid every 5 s, and the SMBus
is not asked again. It has no design capacity, so the health of the battery is shown as not known:

| Key | What |
|---|---|
| `BNum`, `BSIn` | number of batteries; bit 0 charging, bit 1 on external power |
| `BRSC`, `B0RM`, `B0FC` | percentage; charge now and when full, mAh |
| `B0AV`, `B0AC` | mV; mA, negative out of the battery |
| `B0CT`, `B0TE`, `B0TF` | cycles; minutes to empty (not on every Mac) and to full |
| `MSLD` | 1: the lid is closed (used where the DSDT gives no lid field) |

Two-byte values have the high byte first. The SMBus path, for other laptops:

| What | How often | EC commands |
|---|---|---|
| events (`SCI_EVT`) | every 2 s, up to 16 taken with query `0x84`; their numbers are not used | query |
| lid | every 2 s: its EC field | read `0x80` |
| battery and AC | every 30 s, and at once after an event | SMBus: write `0x81` of the controller's command, address and protocol registers, then reads |

A transfer is over when the protocol register is free again and the status says done or names an error: the
status is waited for, up to 1 s, because a controller may write it after it has freed the register. A transfer that
fails is tried three times. A round in which the battery still does not answer is logged with the
reason and asked again 2 s later; the last values stay until five rounds in a row have failed.

Nothing else of the EC is written, no interrupt (SCI, GPE) is set up, and nothing is switched: a closed lid gives
`[lid] closed` and a desktop notification, the machine goes on running. The log shows what was found and every
change:

```
[ec] ports 0x62/0x66, SMBus at 0x20, SBS battery yes, lid field LSTE, AC field RPWR
[ac] online
[lid] open
[battery] SBS: 76%, discharging, 3:05 left, 12.345 V, -1.500 A, 40000/50000 mWh
[battery] SBS: <maker> <name>, design 55000 mWh, 321 cycles
```

Not yet tried on a real laptop. `/proc/power` and the `battery` command show the last values ([filesystem.md](../system/filesystem.md#virtual-directories)).
`tests/host/acpi_ec_test.c` checks the DSDT search and the transfers against a fake EC.

On screen, the top bar has a battery block while there is a battery (`gui/battery_gui.c`, which asks
`platform_power_info()` of `include/power.h`), with charge, state, health and cycles in its popup. System Settings ▸
Battery (`rust/c3apps/src/apps/prefs/battery.rs`) shows the same and the temperatures and fans below, from
`/proc/power` and `/proc/sensors`; the page is listed only where one of them has something.

## Temperatures and fans

A Mac reads its temperature sensors and fans through the System Management Controller (SMC, `APP0001` in the
DSDT). `soc/qemu-pc/sensors.c` looks for the SMC only where the DSDT names it, so no other machine's ports are
touched, and `drivers/apple/smc.c` reads it over those I/O ports. The port protocol and key names follow FreeBSD's
`asmc` driver (BSD-2-Clause, its notice is in `smc.c`).

```mermaid
flowchart LR
    DSDT -- "APP0001: port" --> sensors.c
    sensors.c -- "read command only" --> smc.c -- "I/O ports" --> SMC
    sensors.c --> P["/proc/sensors"] --> C["sensors command"]
```

Only the SMC's read command is ever sent: nothing is set, and the machine keeps controlling its fans. At start
every known temperature key is asked once (the keys differ between models) and the sensors that answer are read
every 5 s, as is each fan's speed. `/proc/sensors` and the `sensors` command show the last values:

```
temp_cpu=52
temp_battery=31
fan1_rpm=1296
fan1_min_rpm=1299
fan1_max_rpm=6156
```

The log lists each sensor with its key. `tests/host/smc_test.c` checks the reading, the battery's included, against
a fake SMC. On a MacBookPro12,1 the temperatures, the fan and the raw battery keys have been read.

## Updating over the network (kept open in the layout)

The images and the state move to preallocated files, written by the kernel the same way as `KERNEL.LOG`, so this
needs no firmware variable and no FAT writing. The 64 MiB system partition is too small for two images: where
they go (partition 3, which is reserved for it, or files there) is **open**:

| File | Role |
|---|---|
| `\EFI\BOOT\BOOTX64.EFI` | a small loader that stays |
| `\SENOS\A.EFI`, `\SENOS\B.EFI` | two signed system images |
| `\SENOS\BOOT.STA` | the two copies of `struct ab_state` ([updates.md](../system/updates.md)): active slot, slot on trial, tries left |

The USB writer then needs a table of the regions it may write (these three files and `KERNEL.LOG`), each
found and checked the same way; it has one region today.

The loader verifies and starts a slot as the existing stage loader does: a new system gets three tries and is
given up if it never reports itself healthy. A system that hangs still needs a hand on the power button,
because a PC has no watchdog driver yet. Until this is built, `BOOTX64.EFI` is the system image itself; the
reserved partition has room for the two slots, so the layout of the stick need not change.

## Order of work

1. amd64 links and boots in QEMU again.
2. UEFI boot and the higher-half kernel on the current tree.
3. The stick image with the screen console and the logs, proven with OVMF and an emulated xHCI stick.
4. SSH on the PC (RAM root, stick root, network driver, firewall).
5. User processes, then ACPI tables and MSI. MSI moves earlier only if a driver cannot work without it on the
   PC.
