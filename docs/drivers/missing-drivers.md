# Devices without a driver: notice and download

**State: written, amd64 only. The MeoOS repository does not exist yet, so a normal build has no address for it and
Software says "Cannot check". Repositories a user added may offer drivers too. `tools/missing-driver-test.py` runs the whole way in QEMU with a test repository.**

Goal, for 0.1.5: when a device has no driver, MeoOS says so once. Software offers a driver only if one fits this
machine, installs it and asks for a restart. If there is none, it says "Not supported yet". No driver for AMD or NVIDIA
graphics is promised here; those devices get that last answer.

This builds on [driver-modules.md](driver-modules.md) (signed modules) and [gpu-driver-module.md](gpu-driver-module.md)
(device lists, `/proc/hardware`, modules the system image does not have). It needs that branch's code first.

## What is where

```mermaid
classDiagram
    class Hardware["/proc/hardware"] {
        bus, address, ids, class
        driver, state
    }
    class Notice["kernel/driver_notice.c"] {
        picks devices worth a notice
        remembers what was said
    }
    class Software["Software, Drivers tab"] {
        shows one state per row
        asks for the restart
    }
    class Pkgcore["pkgcore, in Software"] {
        downloads list and module
        reads the list without rights
        matches devices and drivers
    }
    class Modules["/proc/modules"] {
        kernel interface
        installed drivers, state
    }
    class List["drivers.list + .sig"] {
        name, version, interface
        size, sha256, devices
    }
    class Install["C3_driver_install"] {
        administrator's consent
        signature, interface, version
    }
    class Loader["kernel/module.c"] {
        loads at the next start
    }
    Notice --> Hardware : same table in the kernel
    Notice --> Software : opens
    class Gpudesktop["/proc/gpudesktop"] {
        where the GPU desktop stands
    }
    class Packages["repo.list + .sig"] {
        the package meo-vulkan
    }
    Software --> Pkgcore : starts
    Pkgcore --> Hardware : reads
    Pkgcore --> Modules : reads
    Pkgcore --> List : checks and parses
    Pkgcore --> Install : module file
    Pkgcore --> Gpudesktop : reads
    Pkgcore --> Packages : checks and parses
    Install --> Loader : /data/system/drivers
```

## The notice

A PC has many devices that need no driver of ours (bridges, SMBus, sensors), so "no driver" alone is no reason to speak.
A notice is for a device in state `none` whose class is network, display, sound or storage (PCI class 01 to 04, and the
virtio and USB devices of the same kinds). A storage controller counts like any other device; what the system starts
from is built into the kernel and always has its driver. A device in state `failed` or `skipped` has a driver; it gets no notice.

- One notice for all such devices, after sign-in and not before the drivers had their 30 s to settle:
  title "No driver found", body "Network card" or "Network card and 1 more", button "Open Software".
- It is said once for each vendor:device. What was said is kept in `/data/system/drivers/noticed`, ids only, at most 64.
  A new device gives a new notice. Without a writable disk it is said once per start.
- It is an ordinary notice: Do Not Disturb holds it back, and it can be muted.
- The button and a press on the card open `software --drivers`.

The kernel does not know whether a driver is offered, and does not go online to find out. The notice therefore promises
nothing.

## Software

The tab Drivers (`software --drivers` opens it) has one row for each device that would get a notice, and for each
installed driver that waits for a restart or did not start. Little text: the kind of device, its ids, one state, at most
one button. The filter is the notice's own (`sdk/kernel/driver_missing.c`, also in the C library).

| State | Shown when | Button |
|---|---|---|
| Driver available | an entry fits the device, the processor and this kernel | Install |
| Not supported yet | every list was read and is valid, and nothing fits | |
| Cannot check | nothing fits so far, and a list could not be had: no network, not valid, or the clock is not set | Try again |
| Restart to finish | installed or removed since the start | Restart |
| Did not start | the module is installed, and the kernel passed it over or its start failed | Remove |

A driver from an added repository is offered with the line "A driver is from <name>. Not checked by MeoOS." If MeoOS's own
repository has a driver for the device, that one is offered, however well another fits.

"Not supported yet" is only said after valid lists were read. A failed download must never look like that answer.

Matching is done on the machine: `pkgcore` (`rust/pkgcore/src/drivers.rs`) reads `/proc/hardware` and compares it with the downloaded list, by the
kernel's rules (exact ids before class). **No hardware data is sent.** The server sees which driver file is
downloaded, and so can guess the device; the page about privacy will say so.

Restart goes the way Settings restarts after an update: open apps are asked to close first.

## The graphics package

An Intel GPU has its driver in the system image, but the GPU desktop also needs the package `meo-vulkan`, which is not
in it ([gpu-compositor.md](../graphics/gpu-compositor.md#at-boot), [vulkan-package.md](../graphics/vulkan-package.md)). The tab has one row for
that: a single button installs it, and the desktop moves to the GPU by itself, without a restart. The row is called
"Intel graphics" ("Graphics card" for another maker's), and its ID is the card's.

What the row shows follows `/proc/gpudesktop`
([gpu-compositor.md](../graphics/gpu-compositor.md#where-it-stands-procgpudesktop)):

| Where the GPU desktop stands | State | Button | Status bar |
|---|---|---|---|
| no package or an older one, and the repository offers it | Driver available | Install | |
| download or install under way | Driver available | Install, disabled | Installing Intel graphics... |
| installed and being tried (5 to 75 s; the CPU desktop stays usable) | Starting | | |
| on | no row | | Every device has a driver |
| did not start | Did not start | Remove | Graphics did not start. The desktop works without it. |
| the GPU was lost | Restart to finish | Restart | |
| no package, and the list cannot be had | Cannot check | Try again | the reason |
| the list is good and has no package, or the build has no repository | no row | | |
| `ui.gpu_desktop` is off, or no GPU driver has the screen | no row | | |

- One question only: "Install Intel graphics?" with an administrator's password (action `pkg-install`). Esc installs
  nothing.
- The row never says "Not supported yet". A second graphics card without a driver keeps its own row.
- While a row says Starting, the tab looks again every 2 s, without asking a server.
- Only MeoOS's own repository can offer the package, never an added one.
- Remove removes the package. The service then removes its crash mark, so that installing it again is a new try.

The package is offered by an ordinary package list ([repositories.md](../packages/repositories.md)), `repo.list`, beside
`drivers.list` at the `DRIVER_REPO` address, signed with the key of `DRIVER_REPO_PUBKEY`. The package itself is signed
with the vendor's key of the image, and its file is named `<id>.c3pkg`. For a repository in a folder:

    /data/drivers/          root, 0755; the files 0644
        repo.list, repo.list.sig
        drivers.list, drivers.list.sig
        meo-vulkan.c3pkg

```sh
tools/c3repo.py build <folder> --key <key> --name MeoOS --owner MeoOS --serial 1
tools/c3repo.py drivers <folder> --key <key> --serial 1
```

The system accepts a list of either kind only if it is not older than the newest one it has seen; the serial of the
package list is kept in the setting `drivers.packages`.

From a terminal, `pkg driver` has the lines `graphics` and `starting`, and `pkg driver install meo-vulkan` and
`pkg driver remove meo-vulkan` do the same as the buttons.

## The list of drivers

The parser of `repo.list` refuses the whole list at the first line it does not know. A driver line there would cut
systems up to 0.1.4 off from every app. Drivers therefore get a file of their own beside it:

    senos-drivers 1
    serial 3
    expires 2027-03-01
    driver <name> <version> <arch> <interface> <size> <sha256> <file name>.kmod
    title <name>
    device pci 8086:0d4f
    device pci class 02.00.00
    device usb 0a5c class e0.01.01
    device virtio 25

`sdk/include/driver_list.h` has the exact form. `pci` and `usb` take ids or a class, only `usb` a vendor with a class, and
hex digits are lower case. The title is up to 47 bytes and comes once, before the devices.

- Signed with the repository's key as `drivers.list.sig`, over a message with its own prefix, so that one list can
  never be passed off as the other. Serial, expiry and the need for a set clock are as for `repo.list`. The serial is
  remembered separately.
- `<interface>` is the kernel interface the module was built for (64 hex digits). An entry for another one is not
  offered. The same driver may be listed once for each interface.
- `tools/c3repo.py` writes the lines from the module files: the devices come from the list inside the signed module,
  never typed by hand. Only the title is given to the tool, since a module has none. At most 64 entries and 64 devices
  each.
- A repository without this file has no drivers; that is no error.

A `.kmod` is downloaded as it is. A new kind of `.c3pkg` was considered: it would touch the package format, its rules
in about ten places of `kernel/pkg.c`, and old systems, and would add a second signature that decides nothing.

## Where the list comes from

The build sets the address and the key that signs the list: `DRIVER_REPO` (https, or a folder of the machine for tests)
and `DRIVER_REPO_PUBKEY` (by default the vendor's), see [build.md](../development/build.md).

The repositories a user added ([repositories.md](../packages/repositories.md)) are asked as well. Their `drivers.list` is signed with
the key of their `repo.list`, and their modules with one of the signers that list names. Such a repository can never pass
for MeoOS's: its name and its signers cannot be the vendor's.

## Installing

1. Software, in a thread, or `pkg driver install <name> [<repository id>]` in a terminal. The list is fetched again and
   parsed in a process without rights (`software --read-drivers`), as `repo.list` is.
2. The file is downloaded with the size limit of the list and compared with the SHA-256.
3. The administrator's password is asked for with the action `driver-install`: "Install driver %s?". The consent is
   bound to name, version and SHA-256 and is good once. For an added repository it is also bound to its address, and the
   question shows the address, "Not checked by MeoOS" and "It gets full control of the computer". Root needs none, as for `module install`.
4. `C3_driver_install` gets the path. The kernel copies the file into its memory first and then does everything on that
   copy: the checks of `module install` (signature, processor, interface, form, version not below the highest one
   accepted), then its SHA-256 against the consent. The signature is the vendor's or, for an added repository, that of one
   of its signers. Such a module may not have the name of a driver of the system, and an installed one from another
   source has to be removed first. Each repository has its own count of versions.
5. It is used at the next start. `C3_driver_remove` is the way back, with the action `driver-remove`.

## Security

- What decides is the signature in the module, checked by the kernel at the install and at every start: the vendor's, or
  a signer of the added repository it came from. The list only decides what is offered: a forged or wrong list can hide
  a driver or offer a useless one, but not get other code into the kernel.
- **A driver from an added repository has all rights of the kernel**, and MeoOS did not check it. No sandbox holds it.
  Whoever has a signer's key of that repository can take over a machine whose administrator says yes to the install.
- When the repository is removed, its drivers are not used from the next start on.
- MeoOS's own modules are kernel code and get the same review and audit as the kernel.
- `C3_driver_install` and `C3_driver_remove` refuse confined and self-restricted processes, whatever consent they hold.
- `/proc/hardware` stays closed to installed apps. Neither the notice nor the page gives them the ids.
- Every text from the list is printable ASCII with a fixed length limit.
- No new key of the vendor. A release key is handled by its owner only.

## Installing from a file

For a machine that cannot download, for example one whose network card has no driver. The file is `<name>.kmod`,
signed by MeoOS and built for this system's module interface, copied from another computer to a FAT32 USB stick (it
appears as `/volumes/<label>` after a click in Files, [filesystem.md](../system/filesystem.md#fat32-volumes)) or downloaded.

In Software, Drivers, press **Add file** at the top and double-click the file. The administrator's password is asked
for ("Install driver %s?", bound to the SHA-256, the version and the name), then the device says Restart to finish.
Only a `.kmod` is taken there; another file is treated as [firmware](firmware.md). The kernel's checks are the same as
for a download: `C3_driver_install` with no repository, so only the vendor's signature passes.

## Installing from a terminal

As root (`su`): `module install "/volumes/<label>/<name>.kmod"`, then restart.

The kernel checks the file as it checks a downloaded one: a file that is not signed with the key of the system, or
was built for another kernel, is refused.

## Limits

- **No network, no download.** For a missing network driver the page says "Cannot check" and to add a file from a USB
  stick: [installing from a file](#installing-from-a-file). Only a driver signed by MeoOS can be added that way.
- **A system update can change the interface.** An installed driver built for the old one is then not loaded. The
  image's own module is used if there is one; otherwise the device counts as one without a driver, and Software offers
  the version for the new interface. If that is the network card, it cannot be downloaded: see the point above.
- A driver is loaded at a start only, never while the system runs, and never unloaded.
- amd64 only, as the modules are.
- Until the MeoOS repository is online, only a test repository and added ones can serve `drivers.list`. Without
  MeoOS's list a device that nothing fits stays at "Cannot check".

## Files

| File | What |
|---|---|
| `sdk/kernel/driver_missing.c`, `kernel/driver_notice.c` | which devices count; the notice |
| `kernel/module.c`, `proc/sys_driver.c`, `fs/proc.c` | install and remove with a consent; `/proc/modules` |
| `gui/admin.c` | the questions `driver-install` and `driver-remove` |
| `sdk/lib/driver_list.c`, `user/lib/drivers.c` | the list's parser; the calls, the address and the key for programs |
| `rust/pkgcore/src/drivers.rs`, `reader.rs` | list, matching, download; the graphics package |
| `rust/software/src/drivers.rs` | the tab |
| `rust/software/src/cli.rs` | `pkg driver [list \| install \| remove]`: one row per line, fields by tabs |
| `tools/c3repo.py`, `tools/c3pkg/c3pkg.mk` | writes and signs `drivers.list`; the build settings |

## Tests

- Host: `tools/c3pkg/driver_list_test.py` (the list, with sanitizers), `tests/host/driver_missing_test.c` (which devices
  get a notice), `tests/host/driver_match_test.c` (the kernel's choice).
- QEMU: `tools/missing-driver-test.py`: the notice, the tab without and with a list, the password, the restart, the
  loaded driver; refused are a list with another key, an older list and a changed file. Then an added repository: its
  driver is offered, installed and loaded, and not used once the repository is removed; a module with another signer is
  refused.
- QEMU: `tools/usb-fat-test.py`: a FAT32 stick is mounted from Files, read and refused every change; a driver with
  another signer on it is refused, the signed one is installed and has its device after the restart.
- QEMU: `tools/graphics-package-test.py`: the graphics package, with a stand-in GPU driver and a package whose composer
  fails: offered, refused lists and files, the password, Starting, Did not start, Remove, the crash mark, the setting off.
- Not tested: the graphics package on a real GPU ([pc-gpu-test.md](../graphics/pc-gpu-test.md#installing-the-graphics-package)); a consent for another file or used twice, a download over https, a real card on a real PC.
