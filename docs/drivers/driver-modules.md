# Driver modules

With `MODULES=1`, the default on amd64, a driver is a signed file of its own instead of a part of the kernel. A corrected driver can then be
installed without a new kernel or system image. Code: `include/driver.h`, `include/kmod.h`, `kernel/driver.c`,
`kernel/kmod_check.c`, `kernel/driver_match.c`, `kernel/module.c`, `kernel/module_exports.c`, `kernel/hardware.c`,
`tools/kmod.py`, `tools/kmod.mk`.

**State:** amd64 only, and on by default there; ARM64 links its drivers into the kernel. Modules are the network drivers `vnet` and `e1000e`, the input driver `vinput`,
the USB class driver `usb_bt`, and with `AUDIO=1` the sound drivers `vsnd` and `hda`
([the list, and what stays in the kernel](#what-is-a-module-and-what-is-not)). Tested in QEMU, **not run on a real
PC**; `usb_bt` was only loaded and started there, since QEMU has no USB Bluetooth adapter.

## Using it

    make SOC=qemu-pc AUDIO=1            # the image holds build/modules/*.kmod
    make SOC=qemu-pc AUDIO=1 modules    # only the modules
    make SOC=qemu-pc                    # without the sound drivers
    make SOC=qemu-pc AUDIO=1 MODULES=   # no modules: every driver is linked into the kernel

| Command (root) | Effect |
|---|---|
| `module` | the drivers, where each came from, why one is not loaded, and why an installed one is not used |
| `cat /proc/hardware` | the devices of this machine and the driver of each |
| `cat /proc/modules` | for programs: the interface of this kernel, and each installed module |
| `module install <file.kmod>` | check the file and keep it in `/data/system/drivers`; the next start uses it |
| `module remove <name>` | delete it; the next start uses the one of the system image, if there is one |

## How a module starts

```mermaid
flowchart TB
    a["modules_init, after the disk is mounted"] --> b{"installed module,<br/>fewer than 2 starts that did not last?"}
    b -- yes --> d{"signature, interface and form<br/>are right, and it is newer<br/>than the image's?"}
    d -- yes --> m{"is there a device for it,<br/>and no better driver?"}
    b -- no --> e["take the module of the system image"]
    d -- no --> e
    e --> m
    m -- no --> n["not loaded; the log says why"]
    m -- yes --> c["an installed one: count this start on the disk"]
    c --> f["loaded: code read-only and executable"]
    f --> g["the driver's layer asks for its drivers:<br/>the start function, in a task of its own"]
    g -- "returns true" --> h["driver in use"]
    g -- "returns false, installed" --> i["the image's module is started instead"]
    g -- "faults, or takes over 15 s" --> j["no device in this run;<br/>the next start uses the image's module"]
    h --> k["30 s after the services started: the count is deleted"]
    h -- "faults later, or could use<br/>none of its USB devices" --> l["given up: the next start<br/>uses the image's module"]
```

A driver that brings the whole system down leaves its count on the disk. After two such starts the third uses the
image's module. If the machine does not restart by itself, someone has to restart it.

After a fault the image's module is not started in the same run, because the device may still write to memory of the
faulty driver.

A USB class driver gets its devices only after its start function has returned. An installed one is therefore also
given up when its code faults at any later time in a task, or when, 30 s after the services started or later, it has
refused every device it was given. Interfaces of the vendor-specific class (ff) do not count as refused: a driver
has to look at them to know whether they are its own.

Sound drivers are tried in order until one finds its device; the others are listed as "not needed". Of the other
kinds every loaded driver is started, and one that refuses its device is listed as "did not start".

## Which modules are loaded

A driver names the devices it is for, and that list is in the signed part of its module. At the start the kernel
compares the lists with the PCI and virtio devices of the machine and loads only what fits. The list is a filter: the
start function still looks at its device and may refuse it.

- An entry gives a bus and any of vendor, device, class, subclass and protocol; what it gives must be equal. It needs a
  device or a class, so that no driver can claim everything of a vendor.
- Drivers for USB devices are always loaded, because such a device may be plugged in later.
- Two drivers for one device: an exact entry (vendor and device) goes before a class, then the lower `order`, then the
  image's before an additional one, then the name. A driver linked into the kernel goes before every module. The other
  one is not loaded at all, also when it has a second device that nobody else wants. This is decided before anything
  is started: if the chosen driver then refuses or faults, the device has no driver in this run.

### Additional drivers

`module install` also takes a driver with a name that the system image does not have, up to 8 of them. The checks are
the same, but there is no version of the image to compare with and no module to fall back to: when it is faulty, its
device has no driver until it is removed or replaced.

### What programs can read

`/proc/modules` starts with `interface <64 hex digits>`: a module must have been built for exactly this one. Then
comes a line for each module on the data partition: name, version (0: not known), state, and the reason if there is one.

| State | Meaning |
|---|---|
| `started`, `loaded`, `failed` | it is in the kernel: its driver runs, was not needed yet, or did not start or faulted |
| `skipped` | it is good, but no device needs it or another driver has the device |
| `unused` | it was passed over at the start: the reason follows |
| `installed`, `removed` | changed since the start: a restart makes it count |

Confined and restricted processes cannot open it, as with `/proc/hardware`.

### Devices without a driver

`/proc/hardware` has one line for each device: bus, place, vendor and device, class, driver, state.

    pci 00:03.0 1234:11e8 ff.00.00 - none

`- none` means that no driver is there for it; the names of the states are those of `module`. `kernel` is a driver
without a name of its own, such as the disk's. The file has no serial numbers. Confined and restricted processes
cannot open it ([sandbox-design.md](../security/sandbox-design.md)). For such a device there is a notice, and Software offers a driver
if there is one ([missing-drivers.md](missing-drivers.md)).

## What protects the kernel

- **Signature.** Ed25519 by a vendor key of this system (`kernel/pkg_keys.c`), with a purpose string of its own, so a
  signed package or update is not accepted as a module. A module from a repository that an administrator added may
  instead be signed by a signer of that repository ([missing-drivers.md](missing-drivers.md)); it cannot have the name of
  a driver of the system, and is not used once the repository is removed. Every other key is refused. The file is read into kernel
  memory once, and that copy is both checked and loaded.
- **Interface.** The build hashes `kernel/module_exports.c` with every header it includes. A module carries the hash it
  was built for, and another kernel refuses it. The version lines are left out of the hash. The build fails if a driver
  includes a header that is neither covered nor its own.
- **Version.** A module carries the system version it was built as (`VERSION`), under the signature. An installed one is
  accepted and used only if it is newer than the image's. The interface hash does not change when only driver code is
  corrected, so without this an old signed module would hide the corrected one of a newer system image. The highest
  version ever installed under a name is kept in `/data/system/drivers/<name>.version`, also after a removal, and an
  older one is refused. Each added repository has its own count, in `<name>.<repository id>`. Limit: root can delete that file, and one that is lost or damaged counts as no record.
- **Format.** The list of devices came with format 2. A module of format 1 (MeoOS 0.1.4) left on the disk is passed over
  as "made for an older module format", and the image's is used.
- **Firmware.** A module gets a file its chip needs with `firmware_load` ([firmware.md](firmware.md)).
- **Exports.** A module reaches only the names listed in `kernel/module_exports.c`; any other name fails the build.
- **Memory.** Modules live in a 1 MB area of the kernel image. A page is never writable and executable at once.

A running module has all rights of the kernel. The signature says who made it, not that it is correct.

## Make a driver a module

1. End the source with `DRIVER(name, kind, order, start, devices);` (`include/driver.h`). `devices` is a constant array
   of `struct driver_device`, at most 64, written with `DEVICE_PCI()`, `DEVICE_USB_CLASS()`, `DEVICE_VIRTIO()`. The
   start function should look for its device with the same list, and returns false when the device is missing. Its files are `drivers/<name>.c` and `drivers/<name>_*.c`; for another folder set
   `KMOD_PATH_<name>` in the `Makefile`.
2. Add the name to `MODULE_DRIVERS` in the `Makefile`.
3. Add kernel functions it needs to `EXPORTS` in `kernel/module_exports.c` (`SOUND_EXPORTS` for what only a build with
   sound has), and the headers that declare them to its
   includes. This changes the interface, so every module has to be built again.
4. The layer above must not call the driver by name. It starts its drivers with `drivers_start()` (the first that
   finds its device, as sound does) or `drivers_start_all()` (every one), at a time when the modules are loaded.

## What is a module and what is not

| Driver | Kind | With `MODULES=1` | Started by |
|---|---|---|---|
| `vnet` (virtio-net) | `DRIVER_NET` | module | `platform_net_start()`, which the init task calls after `modules_init()` |
| `e1000e` (Intel Ethernet) | `DRIVER_NET` | module | the same |
| `vinput` (virtio keyboard, tablet, mouse) | `DRIVER_INPUT` | module | `vinput_init()` of the input layer `drivers/input.c`, called in a task of its own right after `modules_init()`, so that Esc works during the boot |
| `usb_bt` (USB Bluetooth adapter) | `DRIVER_USB` | module | `usb_init()`; it adds itself with `usb_class_add()` ([usb.md](usb.md)) |
| `usb_mt7601u` (USB Wi-Fi adapter) | `DRIVER_USB` | module | the same; it matches `DEVICE_USB_PRODUCT(0x148f, 0x7601)` and hands the adapter to the Wi-Fi service ([wifi.md](wifi.md)) |
| `usb_cdc_ecm` (USB Ethernet adapter) | `DRIVER_USB` | module | the same; it matches `DEVICE_USB_CLASS(0x02, 0x06, 0x00)` and registers an `en` interface ([usb.md](usb.md#usb-ethernet-cdc-ecm)) |
| `bwfm` (Broadcom BCM43602 PCIe Wi-Fi, `drivers/wifi/`) | `DRIVER_NET` | module | started by `platform_net_start()`; it matches `DEVICE_PCI(0x14e4, 0x43ba)`, so only a machine with that chip loads it, and hands the adapter to the Wi-Fi service ([wifi.md](wifi.md)) |
| `vsnd`, `hda` (sound, `AUDIO=1`) | `DRIVER_SOUND` | module | `audio_init()` |
| `intel_gpu` (all of `drivers/intel/` with `IGD=1`, `IGD_RENDER=1` or `IGD_AUDIO=1`, except the guard) | `DRIVER_GPU` | module; linked in with `IGD_DUMP=1` | the init task, before `audio_init()`; without a GPU driver virtio-gpu starts ([gpu-driver-module.md](gpu-driver-module.md)) |

These stay in the kernel, because the system cannot read a module before they work, or because they are no device
driver:

| Code | Reason |
|---|---|
| interrupt controller, timer, console (`soc/`, `arch/`) | needed before anything else runs |
| `pci.c`, `dma.c`, `iommu.c`, `virtio.c`, `bus/` | every driver, also the disk's, is built on them |
| `vblk.c`, `storage/nvme.c`, `storage/ahci.c` | disks: the modules are read from one |
| `usb/xhci*.c`, `usb/usb.c`, `usb_hub.c`, `usb_msc.c`, `usb_root.c`, `usb_log.c` | the system may start from a USB disk, behind hubs |
| `usb/usb_hid.c` (USB keyboard and mouse) | Esc shows the kernel log during the boot, also when the disk with the modules cannot be read. As a module it came up just before the desktop, too late for a key |
| `vrng.c` | seeds the kernel's random numbers before the disk is mounted; keys made before a module could load would lack it |
| `drivers/input.c`, `inputring.c`, `hidinput.c`, `keymap.c` | the input layer, not a device: modules deliver into it |
| `display*.c`, `vgpu*.c`, `video/` | the screen: needed for the boot picture and the disk password before a module can load |
| `intel/igd_guard*.c` | the deadline around GPU work must work when the driver does not; the trap handler, the disk writes and kexec call it |
| `pl031.c` | ARM64 only, where there are no modules |

A network driver that is a module starts a moment later than one in the kernel: after `modules_init()` instead of when
the TCP/IP stack starts. Until then the stack runs without an interface, as it does for good on a machine with no
network device. A USB device that was found before the modules were loaded (the system started from a USB disk) is
brought up a second time when its driver arrives, which the log shows as "brought up again for the usb_bt driver".

`MODULES_ALSO=usb_hid` makes the USB keyboard driver a module too. That is for the tests: QEMU has a USB keyboard, but
no USB Bluetooth adapter.

A build with `PKG_PUBKEY` needs `KMOD_KEY=<private vendor key>`; other builds sign with their test key. Build a corrected
module with a higher `VERSION` than the system it is for. `module-tests` makes modules that crash on purpose, so it
works only with the test key of the build.

## Limits

- No unloading, and no loading while the system runs: a change needs a restart.
- The memory of a driver that did not start stays taken until the restart.
- A changed kernel header that the interface covers makes installed modules unusable; the image's own are used then.
- Only the start function runs in a task of its own. A later fault in an interrupt handler stops the kernel, and one in
  the `usb` task ends that task: no USB device works until the restart.
- A driver that takes its device but delivers nothing, or hangs in the `usb` task, is not noticed. `module remove`
  is the way back.
- A USB device with a disk and a second interface for a class module: the second interface gets its driver only
  when the device is plugged in again, since bringing it up again would take the disk away.

## Tests

- `tests/host/kmod_test.c`: the file check, the list of devices and the relocations.
- `tests/host/driver_match_test.c`: which drivers are chosen.
- `tools/module-qemu-test.py <build dir>`, after `make ... MODULES_ALSO=usb_hid all module-tests`: uses every module's device (a file
  fetched through `vnet` and through `e1000e`, key and pointer events through `vinput` and through `usb_hid`, a tone
  through `vsnd`), then installs changed, faulty and refused modules on one unchanged kernel and uses the devices
  again. It also checks that a module of an equal or older version is refused, and that a `usb_hid` which faults
  or refuses its devices is replaced at the next start. The changed drivers are in `tests/kmod/<driver>/`. With QEMU's
  `edu` device it checks a device without a driver, additional drivers and `/proc/hardware`.
- `tools/usb-test.py --amd64 <build dir>`: the USB tests, in a build with `MODULES_ALSO=usb_hid` with that driver as a module, also when the system starts from
  a USB disk and the keyboard was found before the module.
- `tools/audio-qemu-test.py <build dir>` with `MODULES=1 TESTS=1`: the sound test with `hda` as a module.
