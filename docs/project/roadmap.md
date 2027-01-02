# Roadmap

MeoOS aims to be a system you can use every day that stays small and fast. The work is grouped by objective, in the
order it is meant to happen. There are no dates.

A box is ticked only when the thing is in the tree and tested. "QEMU" means an emulated or virtual machine, not real
hardware. "The PC" is the one real machine tried so far, an Intel i5-11400 with 32 GB of RAM, started from a USB
stick ([pc-boot.md](../platforms/pc-boot.md)) and, since 2026-12-27, also from its internal disk with a development build.

## Always: stay light

A change that breaks a budget is a bug. These are not boxes to tick: they hold for every change.

| Budget | Measured on the PC | Build |
|---|---|---|
| Idle RAM under 64 MB | 33.5 MB with 12 windows open; 23.6 MB on a bare desktop with 2 apps | 425295b |
| Desktop ready within 3 s of the kernel starting | 2.5 s from USB (firmware and boot loader not counted) | an older development build (5bb8201 to 9a25f17) |
| Idle CPU under 1% of the whole CPU | 0.07% of the whole CPU (12 threads) with 12 windows open | 425295b |

## 1. Now: trustworthy on one real PC

Done when:

- [ ] **It installs to an internal disk.** A normal build finds NVMe and SATA disks and reads them only
      ([internal-disks.md](../drivers/internal-disks.md)). On 2026-12-27 the installer
      ([installer-design.md](../system/installer-design.md)) put a development build on the PC's NVMe disk, which started from
      it and took one A/B update. That build had changes that are not in this tree, so the box stays open.
- [ ] **It restarts.** The code is there ([pc-boot.md](../platforms/pc-boot.md#power-off-and-restart)); not tried on the PC.
- [x] **It shuts down.** Tried on the PC.
- [ ] **It sleeps.** There is no suspend.
- [ ] **It plays sound without gaps.** A driver for Intel HDA is in the tree, tested in QEMU and on a MacBook Pro's
      speakers; this code has not run on the PC ([audio-design.md](../system/audio-design.md#intel-hda-drivershdac)). A development build that did play
      on the PC left a few very short gaps in long playback.
- [ ] **It survives a week of daily use without a crash.** Not tried.

Also wanted here:

- [ ] **HDMI sound.** The display codec's side and the graphics side for Intel Rocket Lake are in the tree
      ([intel-gpu-design.md](../graphics/intel-gpu-design.md#11-hdmi-sound)). Sound was heard over HDMI on the PC (2026-12-26)
      with a development build; the merged tree has not been run on the PC.
- [ ] **Intel graphics with Vulkan.** Vulkan programs run in ARM64 QEMU through virtio-gpu
      ([gpu-device.md](../graphics/gpu-device.md)). Code for the Intel GPU is in the tree, rendering included,
      but it renders only in a build with `IGD_RENDER=1`, which is off by default.

## 2. Next: a day's work without another computer

Done when you can:

- [ ] **Browse common sites (Lara, on WebKit).** Not in this repository: Lara has a [repository of its own](https://github.com/tuanvu0995/Lara),
      and it is not part of the system image. Its packages have been installed on the PC.
- [x] **Manage files.** The Files app (tabs, drag and drop, undo) and the Archiver, tested in QEMU.
- [x] **Read documents.** The PDF viewer ([pdf.md](../apps/pdf.md)) and the Editor for text. Office formats come with the
      office suite.
- [ ] **Play media.** Music, Video and Photos are in the tree. `.m4a` files do not play. Most `.mp4` films need the
      optional [codec download](../packages/codecs.md): Video uses it on amd64 (tried in QEMU only), not on ARM64. Sound is built
      only with `AUDIO=1` except for the PC.
- [ ] **Type your language.** There is a place to plug in an input method ([text-input.md](../ui/text-input.md)), but no
      input method, and the only keyboard layout is US.
- [ ] **Install an app in one click.** `pkg` installs a signed package file ([packages.md](../packages/packages.md)); opening
      such a file by clicking it is missing.
- [ ] **Use an office suite.** It comes last. Not started.

## 3. Next: others can join

Done when:

- [ ] **A stranger builds MeoOS from the README.** A clean clone builds and boots by the README's commands on macOS
      (ARM64); nobody outside the project has done it yet, and the Linux instructions are untried.
- [ ] **A new developer makes and shares an app with the SDK.** The SDK builds, runs and packages an app
      ([sdk.md](../sdk/sdk.md)); a system installs only packages signed with a key it was built with, so sharing is not there.

Also wanted here:

- [ ] **A package repository.** The client is built and tested in ARM64 QEMU ([repositories.md](../packages/repositories.md)).
      The MeoOS repository itself does not exist.
- [ ] **A stable first public source release.** The tree and its licences are prepared. Open: the items of the
      [release checklist](public-release-checklist.md) and the tests that still fail.

## 4. Later: more machines

Done when:

- [ ] **It runs well on several different PCs.** Only one has been tried.
- [ ] **It runs well on a PC with 2 GB of RAM and 2 cores.** 2 GB is the smallest supported machine and what QEMU
      starts with; no real PC of that size has been tried.

Also wanted here:

- [ ] **Wi-Fi.** A core for open and WPA2-Personal networks, tested against a simulated access point; no driver for a
      real chip and not in the system image ([wifi.md](../drivers/wifi.md)).
- [ ] **Bluetooth.** A stack for Low Energy keyboards and mice, tested against a simulated adapter only
      ([bluetooth.md](../drivers/bluetooth.md)).
- [ ] **NVIDIA RTX graphics.** Studied only ([vulkan-plan.md](../graphics/vulkan-plan.md)).
- [ ] **3D games.** Not started.

After that: **mobile devices**.
