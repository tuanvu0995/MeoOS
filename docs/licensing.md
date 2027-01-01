# Licensing

Which licence covers which file. This is a plain description; the licence texts are what count.

## In short

- **The system is under the Apache License, Version 2.0** (`Apache-2.0`; the text is in [LICENSE](../LICENSE)). This
  page is where that choice is made: other files repeat it. Versions published before the change of 2027-01-01 were
  under the GNU AGPL, version 3 or later, and stay available under it.
- **Everything the project wrote in this repository is under that licence**, the app library, the toolkit and the
  headers apps include among them.
- **The one place where those are offered under the MIT licence is the App SDK repository**,
  <https://github.com/tuanvu0995/meoos-sdk>. Build apps of your own from it: an app built from the copies in this
  repository is under the Apache License, not the MIT licence.
- **SenFS, the file system library in `senfs/`, is under the GNU Lesser General Public License, version 2.1 or
  later** (`LGPL-2.1-or-later`) as a whole (text in `senfs/LICENSE`). It has its own repository,
  <https://github.com/tuanvu0995/senfs>, and is a git submodule here. It is a standalone library, not something
  linked into apps; the kernel driver that connects it to the system is under the Apache License.
  What that asks of whoever passes on a built system is under [SenFS in a built system](#senfs-in-a-built-system).
- **With the SDK, app authors choose the licence of their own apps**, open or closed, free or sold.
- **Third-party code keeps its own licence** ([NOTICE.md](../NOTICE.md),
  [third-party-notes.md](third-party-notes.md)).

Copyright (C) 2026 Pixalab Team.

Before the project is made public or a release is published, work through
[public-release-checklist.md](public-release-checklist.md).

Source files carry no licence headers yet; this
page is the authority until one-line SPDX identifiers are added in one announced commit (**Planned**).

Only the source is published. What a released image would need in addition (manifest, source commit, licence texts,
checksums) is listed in
[public-release-checklist.md](public-release-checklist.md#what-each-released-image-needs).

## Path table

Every tracked file falls under one of three licences: SenFS (LGPL), third-party (its own), and everything else
(Apache-2.0).

### GNU LGPL version 2.1 or later: SenFS

| Path | What it is |
|---|---|
| `senfs/` | SenFS: library, tool, tests, format documents (`senfs/LICENSE`) |

### SenFS in a built system

The library is built into the kernel, so a system image is a program that contains an LGPL library. The source in
this repository stays Apache-2.0. Whoever passes on an image has to meet section 6 of the LGPL 2.1 for SenFS:

- say that the image uses SenFS and that SenFS is under the LGPL, and include the text of the LGPL;
- give the source of exactly the SenFS that was built in, and what is needed to change it and build the image again:
  the complete source of the system, or its object files (section 6a), offered from the same place as the image
  (section 6d) or by a written offer (section 6b);
- put no term on the image that forbids changing it for the recipient's own use, or reverse engineering it to debug
  such changes.

With the public source of MeoOS and an unchanged SenFS this means offering both next to the image. It matters most
for a closed product built from MeoOS: it may keep its own changes to MeoOS closed, but it must still let its users
rebuild it with a changed SenFS. Whoever distributes the `senfs` tool or another program built from the library has
the same duties. (An engineering reading, not legal advice.)

### Apache License 2.0: the system

Everything that is neither in `senfs/` nor third-party.

### Third-party: their own licence

Everything under `third_party/`; `gui/gfx_fontdata.c` and `gui/gfx_fontdata_scaled.inc` (glyph bitmaps generated from
JetBrains Mono, SIL OFL 1.1); and `data/ca/cacert.pem` and `data/ca/roots.c3ca` (Mozilla's root CA set, MPL-2.0). The two width tables
in `lib/utf8.c` are derived from the Unicode Character Database (Unicode License V3,
[text](../third_party/licenses/Unicode-3.0.txt)). The list with versions and licences is in [NOTICE.md](../NOTICE.md).

Linked in from the toolchain, not in the repository: the GCC runtime library (GPL-3.0-or-later with the GCC
Runtime Library Exception) and Rust's `core`, `alloc` and `compiler_builtins` (MIT OR Apache-2.0).

## Files the App SDK also publishes

The App SDK repository, <https://github.com/tuanvu0995/meoos-sdk>, carries what an app outside the system links or
copies, under the MIT licence. In this repository the same files are under the Apache License like everything
else. The copyright holder publishes them twice; which licence you have depends on where you took the file from.

MeoOS does not build from the SDK as a submodule yet (**Planned**), so the copies here and there are maintained
side by side and can differ. Until the switch:

- **An app of your own** takes every file from the SDK repository, never from this one.
- **A change to a file in the table below** is also licensed under the MIT licence, so that it can move to the
  SDK ([CONTRIBUTING.md](../CONTRIBUTING.md#licence)).
- **These files depend only on each other** and on third-party code that allows it. A header that apps include is
  added to the table in the same commit.
- **Not in the SDK yet:** `lib/ssh/`, `user/ssh/`, `user/libssh.mk` and the Vulkan test programs in `tools/venus/`
  (`vktest.c`, `tri.*`, `composer.*`, `shaders.h`). They are under the Apache License only until the SDK has them.

| Path | What it is |
|---|---|
| `user/` except `user/tests/` | the C library for apps (`user/lib`), start-up code (`user/arch/*/crt0.S`), the linker script `user/app.ld`, app headers (`user/include`), the SSH port for programs (`user/ssh`), make fragments |
| `rust/meokit/` | the Rust toolkit and system bindings for apps |
| `rust/meovk/` | Vulkan for those apps: bindings, window and the C layer on glibc |
| `sdk/meosdk/`, `sdk/templates/` | the SDK crate and the app templates |
| `lib/string.c`, `lib/printf.c`, `lib/sha256.c`, `lib/utf8.c`, `lib/avatars.c`, `lib/appicon.c`, `lib/repo_list.c` | helper code built for the kernel and for apps |
| `lib/ssh/` | the SSH library, built for the kernel and as `libssh.a` for programs |
| `gui/avatars/`, `gui/appicons/` | the art sources of the account pictures and app icons, which end up inside apps |
| `tools/design/genicons.py` | the icon shapes; they end up inside apps through `gui/icons12.c` (whose logo tables are [the logo](#the-meoos-name-and-logo)) |
| `gui/gfx.c`, `gui/icons12.c`, `gui/appicons.c` | drawing library and icon data, built for the kernel and for apps |
| `kernel/sandbox_core.c` | manifest and permission-set code, built for the kernel and for apps |
| `include/alarm.h`, `app_origin.h`, `appid.h`, `appicon.h`, `audio.h`, `avatar.h`, `camera.h`, `c3os_syscall.h`, `compose_abi.h`, `display.h`, `filepick.h`, `fw_names.h`, `gfx.h`, `gpu_abi.h`, `handoff.h`, `helper_name.h`, `icons.h`, `keyapp.h`, `netapi.h`, `netinfo.h`, `notify.h`, `pkg.h`, `pty_syscall.h`, `repo_list.h`, `sandbox.h`, `session_syscall.h`, `settings.h`, `sha256.h`, `ssh.h`, `svc_syscall.h`, `uitheme.h`, `utf8.h`, `win.h`, `win_scale.h` | the headers that the app library and app-side sources include, directly or through another header |
| `tools/anv/libdrm.c` | the libdrm that programs using the Intel Vulkan driver load |
| `tools/venus/libdrm.c`, `vktest.c`, `tri.c`, `tri.vert`, `tri.frag`, `composer.c`, `composer.comp`, `shaders.h`, `meoos.h` | the libdrm that Vulkan programs load, and the Vulkan test programs |
| `audio/dsp_core.h` | the sound device requests, included by programs |
| `arch/arm64/abi.h`, `arch/x86_64/abi.h` | the Linux ABI of each architecture, included by the app library |

The Rust declarations in `rust/meokit` mirror kernel headers (`vfs.h`, `kernel.h`, `notify.h`, `icons.h`,
`appicon.h`, `c3os.h`, `clock.h`, `users.h`). Headers among them that are not in the table move into it once the
parts apps use are split off (**Planned**, [code-audit.md](code-audit.md)).

## The MeoOS name and logo

The logo artwork is copyright Pixalab Team and is **not** licensed under the Apache License or any other licence
of the project. It may be
shipped unchanged in an unmodified MeoOS and used to refer to MeoOS; a changed version uses its own name and
logo. The terms, the list of files that contain the logo and how a fork replaces it are in
[NOTICE.md](../NOTICE.md#the-meoos-name-and-logo).

## What is inside an app

An app is linked statically against the app library (`libc3.a`, and `libssh.a` when it uses SSH), built from
the files above plus Monocypher (`third_party/monocypher`, BSD-2-Clause or CC0). A Rust app also contains
`meokit`, the SDK crate if it uses it, and Rust's runtime. The font atlas is not copied into apps: the kernel maps
one read-only copy into every process.

An app talks to the system through system calls, the read-only system page, shared window memory and the
package format. Using these interfaces does not make an app a part of the system.

## Things to know

- The header list in the table follows the `#include` lines of the app build, and was checked against the link
  maps and dependency files of C programs, apps outside the system and a system app.
- Some files in the table are built into the kernel as well (`lib/string.c`, `lib/ssh/`, `gui/gfx.c`) and include
  kernel headers in that build only (`kernel.h` is `user/include/kernel.h` in the app build). `senfs/` and
  `kernel/sandbox_core.c` include `<string.h>`, which the kernel build takes from `include/libc/`.
- Code that a tool in `tools/` generates takes the licence of the place it is written to.
- The crates in `rust/` other than `meokit` and `meovk` are libraries of the system's own apps and are not part
  of the SDK. An app outside the system that wants one of them needs it published there first; ask.
- **Art and the C generated from it** (`gui/avatars/` to `lib/avatars.c`, `gui/appicons/` to `gui/appicons.c`,
  the icon shapes in `tools/design/genicons.py` to `gui/icons12.c`): source and generated file are published
  together. The logo is not covered by this.
- Contributions: see [CONTRIBUTING.md](../CONTRIBUTING.md#licence).

## Decisions

Approved by the project owner on 2026-12-25 (the art rule on 2026-12-26, the Apache License on 2027-01-01). They hold for every
build: the public build is identical to the owner's own build. The open work is in
[public-release-checklist.md](public-release-checklist.md).

- **AAC and H.264.** No build includes an AAC decoder, and its source is not in the tree. `.m4a` files do not play
  and most MP4 video would have no sound, so no build includes an H.264 decoder either: the video decoders are VP8
  and VP9 (libvpx, with Google's royalty-free patent grant in [PATENTS](../third_party/libvpx/PATENTS), which ends
  for whoever sues over them) and AV1 (dav1d). MeoOS ships no H.264, H.265 or AAC decoder: with the optional
  [codec download](codecs.md), the user's computer downloads Debian's FFmpeg. Patent laws give no open-source
  exemption, and no lawyer has reviewed this.
- **The system is under Apache-2.0** (2027-01-01; before that AGPL version 3 or later).
- **One licence in this repository** (2026-12-26): no file the project wrote is under the MIT licence here. Only the
  SDK repository offers what apps link or copy under it.
- **Name and logo** are kept out of the licences (chosen by the project on 2026-12-26; open to change).
- **SenFS** is under `LGPL-2.1-or-later`.
- **libmpv** is dropped. It is not used and not planned.
- **Look.** Window buttons keep their position and get MeoOS's own colours. The new Music icon is redrawn.
- **Editor.** The app TextEdit is renamed Editor.
- **External drives.** FAT32 comes first. exFAT follows only after the Microsoft patent has expired (shown as about
  March 2027; check again then).
- **LAN file sharing.** A protocol other than SMB is looked for before any code is written.
- **Legal review** is wanted before release for the names Lara and MeoOS and for AV1.
