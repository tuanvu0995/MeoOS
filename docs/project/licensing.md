# Licensing

Which licence covers which file. This is a plain description; the licence texts are what count.

## In short

- **The system is under the GNU Affero General Public License, version 3 or, at your option, any later version**
  (`AGPL-3.0-or-later`; the text of version 3 is in [LICENSE](../../LICENSE)). This page is where that choice is made:
  other files repeat it.
- **Everything the project wrote in this repository is under that licence**, the app library, the toolkit and the
  headers apps include among them.
- **The one place where those are offered under the MIT licence is the App SDK repository**,
  <https://github.com/tuanvu0995/meoos-sdk>. Build apps of your own from it: an app built from the copies in this
  repository is bound by the AGPL.
- **SenFS, the file system library in `senfs/`, is under the GNU Lesser General Public License, version 2.1 or
  later** (`LGPL-2.1-or-later`) as a whole (text in `senfs/LICENSE`). It has its own repository,
  <https://github.com/tuanvu0995/senfs>, and is a git submodule here. It is a standalone library, not something
  linked into apps; the kernel driver that connects it to the system is under the AGPL.
- **With the SDK, app authors choose the licence of their own apps**, open or closed, free or sold.
- **Third-party code keeps its own licence** ([NOTICE.md](../../NOTICE.md),
  [third-party-notes.md](third-party-notes.md)).

Copyright (C) 2026 Pixalab Team.

Before the project is made public or a release is published, work through
[public-release-checklist.md](public-release-checklist.md).

Source files carry no licence headers yet; this
page is the authority until one-line SPDX identifiers are added in one announced commit (**Planned**).

Only the source is published. What a released image would need in addition (manifest, source commit, licence texts,
checksums, the AGPL section 13 offer) is listed in
[public-release-checklist.md](public-release-checklist.md#what-each-released-image-needs).

## Path table

Every tracked file falls under one of three licences: SenFS (LGPL), third-party (its own), and everything else
(AGPL).

### GNU LGPL version 2.1 or later: SenFS

| Path | What it is |
|---|---|
| `senfs/` | SenFS: library, tool, tests, format documents (`senfs/LICENSE`) |

The library is built into the kernel. Section 3 of the LGPL 2.1 allows that: its code may be used under the GNU
GPL, version 2 or any later version, and GPL version 3 can be combined with AGPL version 3. Whoever distributes
the `senfs` tool or another program built from the library has to meet the LGPL's terms, among them offering the
library's source.

### GNU AGPL version 3 or later: the system

Everything that is neither in `senfs/` nor third-party.

### Third-party: their own licence

Everything under `third_party/`; `sdk/gui/gfx_fontdata.c` and `gui/gfx_fontdata_scaled.inc` (glyph bitmaps generated from
JetBrains Mono, SIL OFL 1.1); and `data/ca/cacert.pem` and `data/ca/roots.c3ca` (Mozilla's root CA set, MPL-2.0). The two width tables
in `sdk/lib/utf8.c` are derived from the Unicode Character Database (Unicode License V3,
[text](../../third_party/licenses/Unicode-3.0.txt)). The list with versions and licences is in [NOTICE.md](../../NOTICE.md).

Linked in from the toolchain, not in the repository: the GCC runtime library (GPL-3.0-or-later with the GCC
Runtime Library Exception) and Rust's `core`, `alloc` and `compiler_builtins` (MIT OR Apache-2.0).

## The App SDK: `sdk/`

`sdk/` is the App SDK, a git submodule with its own repository, <https://github.com/tuanvu0995/meoos-sdk>. It holds
what an app outside the system links or copies: the Rust toolkit (`sdk/rust/meokit`, `sdk/rust/meovk`), the C
library, the headers, shared helper code, the `meoapp` command and the app templates. Everything there that is not
third-party is under the **MIT licence** ([sdk/LICENSE](../../sdk/LICENSE); third-party parts: `sdk/NOTICE.md` and
`sdk/third_party/`). The system builds from these files, so there is one copy of them. MeoOS as a whole stays under
the AGPL, which MIT code may be part of.

- **An app of your own** needs the SDK repository only.
- **A change to a file under `sdk/`** is sent to the SDK repository, under the MIT licence; this repository then
  moves the submodule to it ([CONTRIBUTING.md](../../CONTRIBUTING.md#licence)).
- **Files in `sdk/` depend only on each other** and on third-party code that allows it, never on a file of this
  repository.

Some of what apps link is **not in the SDK yet** and is under the AGPL here, for the copyright holder to publish
there later under the MIT licence too:

| Path | What it is |
|---|---|
| `lib/ssh/` | the SSH library, built for the kernel and as `libssh.a` for programs |
| `user/ssh/`, `user/libssh.mk` | the SSH port for programs |
| `gui/appicons/` | the art sources of the app icons, which end up inside apps |
| `tools/venus/vktest.c`, `tri.c`, `tri.vert`, `tri.frag`, `composer.c`, `composer.comp`, `shaders.h` | the Vulkan test programs |

The Rust declarations in `sdk/rust/meokit` mirror kernel headers (`vfs.h`, `kernel.h`, `notify.h`, `icons.h`,
`appicon.h`, `c3os.h`, `clock.h`, `users.h`). Headers among them that are not in the table move into it once the
parts apps use are split off (**Planned**, [code-audit.md](code-audit.md)).

## The MeoOS name and logo

The logo artwork is copyright Pixalab Team and is **not** licensed under the AGPL or any other licence of the
project. It may be
shipped unchanged in an unmodified MeoOS and used to refer to MeoOS; a changed version uses its own name and
logo. An additional permission under AGPL section 7 allows MeoOS to be conveyed combined with the unchanged
logo. The terms, the list of files that contain the logo and how a fork replaces it are in
[NOTICE.md](../../NOTICE.md#the-meoos-name-and-logo).

## What is inside an app

An app is linked statically against the app library (`libc3.a`, and `libssh.a` when it uses SSH), built from
the files above plus Monocypher (`sdk/third_party/monocypher`, BSD-2-Clause or CC0). A Rust app also contains
`meokit`, the SDK crate if it uses it, and Rust's runtime. The font atlas is not copied into apps: the kernel maps
one read-only copy into every process.

An app talks to the system through system calls, the read-only system page, shared window memory and the
package format. Using these interfaces does not make an app a part of the system.

## Things to know

- The header list in the table follows the `#include` lines of the app build, and was checked against the link
  maps and dependency files of C programs, apps outside the system and a system app.
- Some files in the table are built into the kernel as well (`sdk/lib/string.c`, `lib/ssh/`, `sdk/gui/gfx.c`) and include
  kernel headers in that build only (`kernel.h` is `sdk/user/include/kernel.h` in the app build). `senfs/` and
  `sdk/kernel/sandbox_core.c` include `<string.h>`, which the kernel build takes from `include/libc/`.
- Code that a tool in `tools/` generates takes the licence of the place it is written to.
- The crates in `rust/` other than `meokit` and `meovk` are libraries of the system's own apps and are not part
  of the SDK. An app outside the system that wants one of them needs it published there first; ask.
- **Art and the C generated from it** (`sdk/gui/avatars/` to `sdk/lib/avatars.c`, `gui/appicons/` to `gui/appicons.c`,
  the icon shapes in `sdk/tools/design/genicons.py` to `sdk/gui/icons12.c`): source and generated file are published
  together. The logo is not covered by this.
- Contributions: see [CONTRIBUTING.md](../../CONTRIBUTING.md#licence).

## Decisions

Approved by the project owner on 2026-12-25 (the licence version and the art rule on 2026-12-26). They hold for every
build: the public build is identical to the owner's own build. The open work is in
[public-release-checklist.md](public-release-checklist.md).

- **AAC and H.264.** No build includes an AAC decoder, and its source is not in the tree. `.m4a` files do not play
  and most MP4 video would have no sound, so no build includes an H.264 decoder either: the video decoders are VP8
  and VP9 (libvpx, with Google's royalty-free patent grant in [PATENTS](../../third_party/libvpx/PATENTS), which ends
  for whoever sues over them) and AV1 (dav1d). MeoOS ships no H.264, H.265 or AAC decoder: with the optional
  [codec download](../packages/codecs.md), the user's computer downloads Debian's FFmpeg. Patent laws give no open-source
  exemption, and no lawyer has reviewed this.
- **AGPL version** is 3 or later.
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
