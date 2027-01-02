# Status

What MeoOS can do today, what it cannot, and what has been measured. The goals behind it are in the
[roadmap](roadmap.md).

## What works

| Area | Today |
|---|---|
| Machines | ARM64 in QEMU (the `virt` machine, the main target); amd64 in QEMU (the `q35` PC) and on one real PC (Intel i5-11400, from a USB stick, and in a development build from its internal disk): [amd64-qemu.md](../platforms/amd64-qemu.md), [pc-boot.md](../platforms/pc-boot.md) |
| Kernel | preemptive scheduler on up to 8 cores (ARM64) or 32 (amd64), apps as isolated user processes, a permission sandbox for installed apps |
| Desktop | display server with windows, a dock, top bar, menus, notifications and full screen; [quick search](../ui/search.md), clipboard history; login and lock screen |
| Apps | Files, Editor, Terminal, Task Manager, System Settings, Software, Disks, Clock, Calendar, Calculator, Notes, Photos, Music, Video, Archiver, [Contacts](../apps/contacts.md), a [PDF viewer](../apps/pdf.md), [Capture](../apps/capture-design.md) (screenshots; screen recording without sound, ARM64 only), [Camera](../apps/camera-design.md) (no USB camera driver yet, so it shows no camera), KeyApp (passwords) and more |
| Printing | a Print dialog that saves PDF files ([print.md](../apps/print.md)); no printer support |
| Installing | an [installer](../system/installer-design.md) that writes MeoOS onto a whole disk and **erases it**: tried in QEMU, and once on the real PC's internal NVMe disk (see below) |
| Storage | SenFS, our copy-on-write file system, on a virtio disk or a USB stick; littlefs as an option |
| Network | virtio-net, IPv4, DHCP, DNS, TCP, UDP, `wget` with HTTPS, SSH server and client, `scp`, `httpd`, NTP, firewall, [folder sharing](../network/sharing.md) over HTTP and WebDAV (not encrypted; for networks you trust) |
| Shell | pipes, variables, `if`/`while`/`for`, scripts, many built-in commands and `vi` |
| Updates | two signed system slots, checked at boot, automatic rollback; the system image is read-only |

## What does not work, or is not finished

- **Real hardware has had little testing.** Most testing is in QEMU. A real PC has been tried once: one machine
  (Intel i5-11400), with an amd64 build booted from a USB 3.0 stick. The desktop runs there; USB
  hubs, a keyboard and a mouse, the onboard Intel Ethernet, SSH and file copies over it work, and shut down works
  (restart is untested there) ([usb.md](../drivers/usb.md#on-a-real-pc-what-was-reviewed-and-what-to-expect),
  [e1000e.md](../drivers/e1000e.md)). Music was played there, and on 2026-12-26 sound was heard on the monitor over HDMI,
  both with development builds. A build of the Intel graphics drivers, started with `kexec`, has drawn the desktop
  there ([intel-render-design.md](../graphics/intel-render-design.md), "State"); not all that is in this tree has been run.
  Other machines are untried; the drivers and the boot image are unfinished and may lose data.
- **Running from an internal disk is new.** On 2026-12-27 a development build was installed on the internal NVMe
  disk of that PC, started from it, and took one signed A/B update there. It carried installer and boot loader changes
  that are not in this tree. This tree itself has not been run on a real machine, and rollback after a bad update is
  tried in QEMU only.
- **The newest features are tried in QEMU at most**, and some automated tests still fail
  ([tests/BUGS.md](../../tests/BUGS.md) lists known bugs).
- **The amd64 build is less tested** than the ARM64 one. On amd64, only a disk written by the installer gets A/B
  updates ([updates.md](../system/updates.md#the-pc-an-installed-disk)).
- **No AAC, H.264 or H.265 of its own.** `.m4a` files do not play in Music. In Video a film with AAC sound plays
  without sound, and a film with H.264 video (most `.mp4` files) or H.265 does not show; films in AV1, VP9 and VP8
  play. On amd64 an optional [codec download](../packages/codecs.md) (Debian's own FFmpeg, fetched by your computer from
  Debian) lets the Video app play H.264 and H.265 pictures and AAC sound; this is tried in QEMU with test films, not
  on a real PC. On ARM64 Software offers the download too, but Video does not use it there.
- **No sound by default.** Sound is built only with `AUDIO=1` (on for the PC image) and uses virtio-sound or
  Intel HDA, both tried in QEMU ([audio-design.md](../system/audio-design.md)).
- No working wireless: the [Bluetooth](../drivers/bluetooth.md) and [Wi-Fi](../drivers/wifi.md) code is tested against
  simulated hardware only, and there is no Wi-Fi driver. No IPv6, US keyboard layout.
- No web browser in the system and no office apps. A browser, Lara (on WebKit), is being built in a [repository of its
  own](https://github.com/tuanvu0995/Lara); it is not part of the system image.
- Building on Linux has not been tried ([build.md](../development/build.md#prerequisites)).
- Security has had an internal review only ([security.md](../security/security.md)). Do not expose MeoOS to an
  untrusted network.
- Design documents describe some things that are **Planned** and not built.

## Performance

MeoOS is very light: **33.5 MB of RAM for the whole machine and 0.07% of the whole CPU (12 threads), with 12 windows open**.

**All figures were measured running from a USB 3.0 stick. Nothing has been measured running from an internal disk.**

| Measured on a real PC | Result | Build |
|---|---|---|
| RAM with 12 windows open | **33.5 MB** for the whole machine | 425295b |
| CPU with 12 windows open | **0.07% of the whole CPU** (12 threads) | 425295b |
| RAM on a bare desktop with 2 apps | **23.6 MB** for the whole machine | 425295b |
| Network address obtained | **7.7 s** after the kernel starts | 425295b |
| CPU at rest, desktop and the former Apps window open | under **0.3%** of one core | older |
| CPU while playing music | about 3.4% of one core | older |
| Desktop ready from USB | **2.5 s** after the kernel starts (firmware and boot loader not counted) | older |
| Kernel file, apps included | **11.4 MB** | older |
| File copy over SSH | 18.5 MB/s to the PC, 38 MB/s from it | older |

The 12 windows were Photos, Calendar, Files, Terminal, Editor, Task Manager, Key app, Music, Clock, Disks, PDF and the
desktop.

**Needs work:**

- Long music playback has a few very short gaps (11 to 12 in roughly 10 to 20 minutes).
- Copying to the PC is about half as fast as copying from it.
- USB read speed has not been measured yet.

All figures are from 2026-12-26, on an Intel i5-11400 with 32 GB of RAM. The rows marked 425295b were measured on the
released image of that commit, booted from USB. The rows marked older were not measured again: they come from development
builds (commits 5bb8201 to 9a25f17). The source has grown a lot since then, and none of these figures has been measured
again on the current tree.
