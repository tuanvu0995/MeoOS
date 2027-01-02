# Third-party components: notes for publishing

Notes collected while preparing the repository for publication. This is an engineering inventory, **not legal
advice**. The system is under the GNU AGPL version 3 or later; SenFS is under LGPL-2.1-or-later ([licensing.md](licensing.md)). See also `NOTICE.md`.

## Inventory

| Component | Where | License | Source of the information |
|---|---|---|---|
| littlefs | `third_party/littlefs` (unmodified) | BSD-3-Clause | `LICENSE.md`, `README.c3os` |
| lwIP 2.2.1 (IPv4 core, API, ethernet; subset, unmodified) | `third_party/lwip` | BSD-3-Clause | `COPYING`, `README.c3os`, SPDX lines in headers |
| Linux i915 v6.12: interrupt and power well register numbers and the interrupt reset order, restated in our own code (no code copied) | `drivers/intel/igd_regs.h`, `igd.c` | MIT | the SPDX lines of the files in `display/` and `gt/`; the MIT text at the top of `i915_reg.h` and `i915_irq.c` |
| Linux i915 v4.4, v5.4 and v6.12: Broadwell (Gen8) register numbers (display, interrupts, watermarks, forcewake, engines, fuses) and device ids, cross-checked with Intel's Broadwell PRM and restated in our own code (no code copied). Files: v4.4 `i915_reg.h`, `i915_drv.h`, `i915_gem_gtt.h`, `intel_lrc.h`, `include/drm/i915_drm.h`; v5.4 `i915_reg.h`, `gt/intel_lrc.h`, `include/drm/i915_pciids.h`; v6.12 `display/intel_display_power_map.c`. The Broadwell GT3 topology and timestamp clock in `docs/platforms/mbp2015-plan.md` were checked against Mesa 24.0 `src/intel/dev/intel_device_info.c` (MIT) | `drivers/intel/igd_gen8_regs.h`, `igd_gen8.c`, `igd_dump.c` | MIT | the MIT text at the top of `i915_reg.h`, `i915_drv.h`, `i915_gem_gtt.h`, `intel_lrc.h`, `i915_drm.h` and `i915_pciids.h`; the SPDX line of `intel_display_power_map.c` |
| libdrm 2.4.125, core library (subset, unmodified); part of the package `meo-vulkan`, not of the system image | `third_party/libdrm`, built by `sdk/tools/libdrm` | MIT | the notice in each file, collected in `LICENSE`; `README.c3os` |
| Monocypher (unmodified) | `sdk/third_party/monocypher` | BSD-2-Clause **or** CC0-1.0, user's choice | `LICENCE.md`, `README.c3os` |
| Symphonia 0.6.1, ten crates (**modified**: made `no_std`, faults fixed) | `third_party/symphonia`, rebuilt by its `port.py`; used by `rust/audiodec` | MPL-2.0 | crate manifests, `LICENSE`, `README.c3os` |
| Opus 1.6.1, fixed-point decoder (subset, unmodified) | `third_party/opus`, copied by its `vendor.py`; used by `rust/audiodec` | BSD-3-Clause | `COPYING`, `README.c3os` |
| FFmpeg 9.1 headers (unmodified, only those the decoder includes; no FFmpeg code) | `third_party/ffmpeg-headers`; used by `rust/video-decoder` | LGPL-2.1-or-later | header notices, `COPYING.LGPLv2.1`, `README.c3os` |
| hashbrown, libm, log, num-traits, bytemuck, smallvec and the like: small crates that Symphonia needs | `rust/audiodec/Cargo.lock`, `rust/musiccore/Cargo.lock`, downloaded by cargo | MIT OR Apache-2.0, except `libm` (MIT) and `foldhash` (Zlib) | crate manifests |
| JetBrains Mono typeface: rendered glyph bitmaps only (the one font of the whole interface) | `sdk/gui/gfx_fontdata.c`, generator `sdk/tools/genfont.py`; license text `third_party/fonts/JetBrainsMono-OFL.txt` | SIL OFL 1.1 | license text from the JetBrains Mono repository |
| JetBrains Mono typeface: a TrueType font cut down from JetBrains Mono Regular (no hinting or layout tables, zlib compressed), embedded in the programs that print text and, cut down further, in the PDF files they write | `third_party/fonts/JetBrainsMono-Regular-print.ttf.z`, generator `tools/genprintfont.py`; license text `third_party/fonts/JetBrainsMono-OFL.txt` | SIL OFL 1.1 (no reserved font name) | license text from the JetBrains Mono repository |
| IANA Time Zone Database 2026f: `tzdata.zi`, unmodified; the time zone table is generated from it by `tools/mktz.py` | `third_party/tzdata` | Public domain | statement in the file, `README.c3os` |
| dav1d 1.5.4 (AV1 decoder in C with ARM64 assembly; subset, unmodified; `config/` is our own) | `third_party/dav1d` | BSD-2-Clause | `COPYING`, `README.c3os` |
| MT7601U Wi-Fi firmware `mt7601u.bin` (binary, unmodified, from linux-firmware), carried by the driver module (`drivers/usb/usb_mt7601u_fw.c`) | `third_party/firmware` | Ralink (a MediaTek company) firmware licence: redistribution in binary form, no reverse engineering | `LICENCE.ralink_a_mediatek_company_firmware`, `README.c3os` (source and SHA-256) |
| Linux mt7601u driver: register numbers, the order of the start-up steps and the tables of register values the chip needs, restated in our own code (no code copied) | `drivers/usb/usb_mt7601u.h`, `usb_mt7601u_phy.c` | the Linux files are GPL-2.0-only; register numbers and values are facts of the hardware, restated in our own code, so no GPL notice is needed (decided 30/12) | the SPDX lines of `drivers/net/wireless/mediatek/mt7601u/` |
| Linux Broadcom Bluetooth driver: the order of the set-up commands, the chip names by LMP subversion and the patch file names, restated in our own code | `lib/bt/bcm.c`, `include/bt_bcm.h` | the Linux file is GPL-2.0-or-later, which AGPL-3.0-or-later can be combined with | the SPDX line and header of `drivers/bluetooth/btbcm.c` |
| Linux HDA Cirrus Logic driver: the CS4208's processing coefficients, the MacBook's speaker amplifier on GPIO 0 and the 0 dB step of its microphone pins, restated in our own code (no code copied) | `drivers/hda_verbs.h`, `drivers/hda_out.c` | the Linux file is GPL-2.0-or-later (Copyright (c) 2009 Takashi Iwai), which AGPL-3.0-or-later can be combined with; register values are facts of the hardware | the SPDX line and header of `sound/pci/hda/patch_cirrus.c` (v6.12) |
| Linux Apple keyboard and trackpad drivers: the product ids, the Fn key's mapping, the trackpad's mode switch, report layout and coordinate range, restated in our own code | `drivers/usb/usb_hid_apple.c`, `usb_hid_apple.h` | the Linux files are GPL-2.0-or-later, which AGPL-3.0-or-later can be combined with | the SPDX lines of `drivers/hid/hid-apple.c` and `drivers/input/mouse/bcm5974.c` |
| OpenBSD bwfm(4): the BCM43602's registers, the start-up order, the msgbuf message layouts, firmware variables, scan results and events, restated in our own code (no code copied); Linux brcmfmac (GPL) not used | `drivers/wifi/bwfm.h`, `bwfm.c`, `bwfm_chip.c`, `bwfm_msg.c` | ISC (Copyright 2010-2016 Broadcom Corporation; 2016, 2017 Patrick Wildt) | `third_party/licenses/bwfm-ISC.txt`; the headers of `sys/dev/ic/bwfm.c` 1.118 and `sys/dev/pci/if_bwfm_pci.c` 1.79 |
| BCM43602 firmware `brcmfmac43602-pcie.bin` (linux-firmware): **not** in the repository or the image; the user puts it in `/data/firmware/brcm/` | — | Broadcom's firmware licence | linux-firmware `LICENCE.broadcom_bcm43xx` |
| libvpx 1.15.2 (VP8 and VP9 decoders, VP8 encoder; subset, unmodified; `config/` is written by its configure script) | `third_party/libvpx` | BSD-3-Clause, with a patent licence from Google (`PATENTS`) | `LICENSE`, `PATENTS`, `README.c3os` |
| GCC runtime library (`-lgcc`, linked into the kernel image) | toolchain, not in the repository | GPL-3.0-or-later with the GCC Runtime Library Exception | toolchain documentation |
| Rust `core`, `alloc`, `compiler_builtins` (linked into each Rust app, which the system image contains) | toolchain, not in the repository | MIT OR Apache-2.0 | Rust toolchain |
| External Rust crates linked into the system image: TLS (rustls and the crates under it, part of `wget`), media (helpers of Symphonia), compression (`miniz_oxide`) | fetched by cargo; versions in the `Cargo.lock` of `rust/c3apps`, `rust/music`, `rust/video` and `rust/wget` | mostly MIT or Apache-2.0; also BSD-3-Clause, ISC and Zlib, listed crate by crate with the texts in [rust-crates.txt](../../third_party/licenses/rust-crates.txt) | crate sources on crates.io |
| Unicode Character Database 13.0.0: tables of zero-width and wide characters derived from it | `sdk/lib/utf8.c` | Unicode License V3 ([text](../../third_party/licenses/Unicode-3.0.txt)) | unicode.org/license.txt |
| Mozilla's root CA set, as published by the curl project (the certificates; and their subject names, keys and name constraints) | `data/ca/cacert.pem`, and `data/ca/roots.c3ca` built from it by `tools/mkcabundle.py` | MPL-2.0 | `NOTICE.md` |
| libm 0.2.16 (mathematical functions), unmodified, fetched by cargo; linked into `/system/apps/awk` | `rust/awk/Cargo.lock` | MIT | crate manifest |
| zune-jpeg 0.5.19 with zune-core 0.5.6 (JPEG decoder; from crates.io, not vendored). **Test reference only**: a dev-dependency of `c3pixel`, compiled for `cargo test` and the host benchmark, never linked into the library, an app or the system image | `rust/c3pixel/Cargo.toml` (`[dev-dependencies]`), `rust/c3pixel/Cargo.lock` | MIT OR Apache-2.0 OR Zlib, user's choice | `Cargo.toml` and the `LICENSE-*` files of both crates |
| miniz_oxide 0.9.1 with adler2 2.0.1 (zlib decompressor). In `c3pixel` a **dev-dependency** only: the PNG tests use it where programs use the `archive` crate, which is built on the same engine. In `thumbs` also a **dev-dependency** only, for the same purpose | `rust/c3pixel/Cargo.toml` (`[dev-dependencies]`), `rust/c3pixel/Cargo.lock`, `rust/thumbs/Cargo.toml` (`[dev-dependencies]`), `rust/thumbs/Cargo.lock` | miniz_oxide: MIT OR Zlib OR Apache-2.0; adler2: 0BSD OR MIT OR Apache-2.0 | `Cargo.toml` of both packages |
| miniz_oxide 0.9.1 with adler2 2.0.1, unmodified, fetched by cargo: compression of text pages and fonts in the PDF files the Print dialog writes | `rust/printkit/Cargo.toml`, `rust/c3apps/Cargo.lock` | miniz_oxide: MIT OR Zlib OR Apache-2.0; adler2: 0BSD OR MIT OR Apache-2.0 | `Cargo.toml` of each crate on crates.io |
| miniz_oxide 0.9.1 (DEFLATE for zip and gzip) and adler2 2.0.1 (pulled in by it, not called), unmodified, fetched by cargo | `rust/archive/Cargo.lock`, `rust/c3apps/Cargo.lock`; linked into `/system/apps/archive-tool`, `/system/apps/archiver` and the Photos program (zlib decompression for PNG), so the system image contains it | miniz_oxide: MIT OR Zlib OR Apache-2.0; adler2: 0BSD OR MIT OR Apache-2.0 | `Cargo.toml` of each crate on crates.io. The licence texts are in [rust-crates.txt](../../third_party/licenses/rust-crates.txt): a binary release of the system image has to ship them |
| xz4rust 0.2.3 (xz decompression of the codec add-on's Debian packages), unmodified, fetched by cargo; with `miniz_oxide` through `rust/archive` | `rust/pkgcore/Cargo.toml`, `rust/software/Cargo.lock`; linked into `/system/apps/software` | MIT (its crc32.rs is by the authors of crc32fast, under MIT too) | `Cargo.toml` and `COPYING` of the crate on crates.io; the text is in [rust-crates.txt](../../third_party/licenses/rust-crates.txt) |
| Debian packages of the codec add-on: **not shipped and not in the tree**; a computer downloads them from Debian when its user asks, and keeps their licences on Debian's terms | `codecs/*.list` name them ([codecs.md](../packages/codecs.md)) | each package's own (FFmpeg as Debian builds it is GPL; glibc LGPL) | the `copyright` file of each package |
| Debian packages of the developer tools (gcc, binutils, glibc, make, dash, coreutils, Python 3 and what they load): **not shipped and not in the tree**; a computer downloads them from Debian when its administrator asks | `devtools/toolchain-amd64.list` names them ([developer-tools.md](../packages/developer-tools.md)) | each package's own (mostly GPL and LGPL) | the `copyright` file of each package |
| The Rust toolchain of the developer tools (rustc, cargo, standard libraries): **not shipped and not in the tree**; a computer downloads it from static.rust-lang.org when its administrator asks | `devtools/rust-amd64.list` names the release ([developer-tools.md](../packages/developer-tools.md)) | MIT or Apache-2.0; LLVM's Apache-2.0 with exceptions | the `LICENSE` files of each archive |
| rustls 0.23.49, rustls-webpki 0.103.17, rustls-pki-types: TLS and certificate verification, unmodified, fetched by cargo | `rust/c3https`, locked by `rust/wget/Cargo.lock`, linked into `/system/apps/wget` | rustls: Apache-2.0 OR ISC OR MIT; webpki: ISC; pki-types: MIT OR Apache-2.0 | `Cargo.toml` of each crate |
| ring 0.17.14 (cryptography under rustls). Vendored; `build.rs` patched to build the ARM64 assembly for bare-metal targets, tests and other processors' assembly left out | `third_party/ring` (`vendor.py`, `README.senos`), linked into `/system/apps/wget` | Apache-2.0 AND ISC. The licence texts have to ship with a binary release | `LICENSE*` in the directory |
| Lara (the web browser) with the WPE WebKit, GLib and libsoup it links; a submodule of its own, not part of the system image | `lara/` | Lara: LGPL-2.1-or-later; WebKit: LGPL-2.1 and BSD-2-Clause; GLib, libsoup: LGPL-2.1-or-later | `lara/COPYING`, `lara/docs/browser.md` |
| Mozilla CA certificate data (113 root certificates), from <https://curl.se/docs/caextract.html> | `data/ca/cacert.pem` (in the kernel image) and `data/ca/roots.c3ca` (in programs that use `c3https`), written by `tools/mkcabundle.py` | MPL-2.0 | header of the source file |
| aes 0.9.4 and sha2 0.11.3 (with cipher, digest, block-buffer, crypto-common, hybrid-array, inout, typenum, cpubits, cpufeatures), unmodified, fetched by cargo: password protection of the PDF files the Print dialog writes; linked into the apps that print | `rust/printkit/Cargo.toml`, `rust/c3apps/Cargo.lock` | MIT OR Apache-2.0 | crate manifests |
| hayro 0.10.0 (PDF renderer) and the crates it needs, among them vello_cpu, kurbo, skrifa, png, flate2, brotli and zune-jpeg; unmodified, fetched by cargo, linked into `/system/apps/pdfrender` | `rust/pdfrender/Cargo.lock` | hayro, vello, linebender and most others: Apache-2.0 OR MIT (or with Zlib); brotli: BSD-3-Clause and MIT; alloc-no-stdlib, alloc-stdlib: BSD-3-Clause; yoke and zerofrom: Unicode-3.0; simd-adler32, phf, synstructure: MIT; foldhash, zlib-rs: Zlib | `cargo metadata`; the licence texts are in the crate sources: a binary release of the system image has to ship them |
| Foxit fonts (the standard PDF fonts, from PDFium), embedded by hayro-font into `pdfrender` | crate `hayro-font`, `assets/` | BSD-3-Clause, to be reproduced with a binary release | `assets/LICENSE_FOXIT` of the crate |
| Adobe CMap resources (CJK character maps), embedded by hayro-cmap into `pdfrender`; two colour profiles (CC0-1.0) embedded by hayro-interpret | crates `hayro-cmap`, `hayro-interpret` | BSD-3-Clause (CMaps); CC0-1.0 (profiles) | `assets/` of the crates |
| Rust `std` and the musl C library, linked into `pdfrender` | toolchain, not in the repository | Rust: MIT OR Apache-2.0; musl: MIT | Rust toolchain |
| All other code (kernel, shell, apps, net services, display server, GUI toolkit, tools) | repository | written for this project; no "adapted from" or "based on" notices were found. Exceptions: the data listed in the rows above | grep of sources |

KeyApp (`rust/keyvault`, `rust/c3apps/src/apps/keyapp.rs`, [keyapp-design.md](../security/keyapp-design.md)) adds no library: its
Argon2id, XChaCha20-Poly1305 and `crypto_wipe` are the Monocypher already in the tree, called through a small FFI layer
(`rust/keyvault/src/mono.rs`), and the vault format around them was written for this project. `user/user.mk` builds
Monocypher into the C library for apps; only KeyApp links it. For the host tests
`rust/keyvault/build.rs` compiles `sdk/third_party/monocypher/monocypher.c` with the host compiler. The test vectors in
`rust/keyvault/src/tests.rs` are the published ones from RFC 9106 (Argon2id) and the XChaCha20-Poly1305 IETF draft;
`rust/keyvault/testdata/golden-v1.kv` is a vault generated by the tests from made-up data.

## Art: where it comes from

Facts as known when this was written. "No reference recorded" means that none was written down; it is not a
finding that none existed.

| Art | Where | Origin |
|---|---|---|
| Account pictures (avatars) | `sdk/gui/avatars/`, generated into `sdk/lib/avatars.c` | SVG shapes written in code by Claude (an AI model). No image generator, no reference recorded. The source script is not in the repository yet, and the committed PNG files have not been checked against it |
| App icons of the system's apps (the first set) | `gui/appicons/`, generated into `gui/appicons.c` | drawn in code by Claude, no reference recorded |
| 12 px line icons | `sdk/tools/design/genicons.py`, generated into `sdk/gui/icons12.c` | the icons that are in the design were drawn by Claude, with no icon library imported. The file has not been compared with the design's list: the origin of any icon not in that list is unknown |
| Cat logo | `sdk/tools/design/logo.py`, generated into `sdk/gui/icons12.c`, `gui/splash_logo.c` and the Hills wallpaper (`rust/c3apps/src/desktop/pictures.rs`) | The logo was drawn for MeoOS from the project owner's own sketch, with the help of Claude. |
| Pointer shapes | `tools/pointers/*.svg`, generated into `gui/cursor_art.c` | SVG shapes written by Claude for MeoOS; nothing traced or taken from another cursor set. The generator draws them with `rsvg-convert` (librsvg), a tool that is not distributed |
| Window buttons (close, minimize, maximize) | `sdk/include/uitheme.h` (`UI_DS_TB_*`), drawn by `gui/compositor.c` | MeoOS's own colours; plain circles drawn by the code |

## Documentation tools

Used only to build the documentation site ([docs-site.md](../development/docs-site.md)). The OS and app builds need none of
them; `tools/docs.py` and `tools/apidoc.py` pin the versions and `make docs-tools` installs them (into the
user's cache and rustup).

| Tool | Version | License | Why |
|---|---|---|---|
| mdBook | 0.5.4 | MPL-2.0 | turns the Markdown files into a site with a menu and offline search |
| Rust nightly | `nightly-2026-12-20` | MIT OR Apache-2.0 | rustdoc's JSON output, from which `tools/apidoc.py` writes the SDK reference; stable Rust cannot write it |
| mdbook-mermaid | 0.17.1 | MPL-2.0 (the Mermaid library it writes into the site is MIT) | draws the Mermaid diagrams without a network |

Nothing of them is in the repository. A **built** site does contain their scripts and fonts (Mermaid about
2.5 MB, mdBook's theme), so publishing a built site means shipping their licence notices with it.

Not in the repository and not distributed: QEMU, GNU binutils/GCC, rustup, Homebrew packages, Python (build scripts only).
A public-domain 8x8 bitmap font that was tried early on is not in the repository.

## JPEG decoding in `rust/c3pixel`: why there is no dependency

`c3pixel` decodes JPEG with its own baseline decoder (`jpeg_dec`). The `zune-jpeg` crate was tried first
(version 0.5.19, default features off: `no_std` + `alloc`, no floating point, no `unsafe`, licence MIT OR
Apache-2.0 OR Zlib) and it worked, but a program that only decodes was **187 KB** when linked for
`aarch64-unknown-none-softfloat` (`opt-level = "s"`, LTO), against about 20 KB for the rest of the crate; its
NEON code cannot run on the soft-float target anyway. A webcam only sends baseline JPEG, and the decoder for
that, written in the crate, links to **10 KB**; on the host it decodes within about 20% of the time
`zune-jpeg` takes without SIMD.

`zune-jpeg` stays as a **dev-dependency**: the tests compare `jpeg_dec` against it, and
`examples/jpegbench.rs` times both. Dev-dependencies are built only for tests and examples on the host, so
nothing of it is distributed with the system. The fixtures in `rust/c3pixel/tests/fixtures/` are small
pictures drawn by `make.py` there and encoded with Pillow (libjpeg); they contain no third-party content.

## Obligations and open points

The project licence is chosen ([licensing.md](licensing.md)). What still has to be watched or done:

* **Permissive libraries** (littlefs, lwIP, Monocypher, dav1d, libvpx, JetBrains Mono, Rust runtime): all allow
  redistribution with their notices kept. They are compatible with AGPL-3.0-or-later for combined distribution; their own
  license texts must stay with the files (`NOTICE.md` lists them).
* **Notices in a binary release:** the system image does not contain any of these license texts yet. A release of
  an image has to ship them beside it, or the image has to carry them (**Planned**).
* **Rust standard libraries** (`core`, `alloc`, `compiler_builtins`): their license texts come with the toolchain
  and are not collected in this repository yet.
* **JetBrains Mono (OFL)**: the glyph bitmaps in `gfx_fontdata.c` are derived from JetBrains Mono,
  so that file stays under the OFL (do not sell it by itself, keep the license text with it). Bundling them with
  software under another license is permitted.
* **Symphonia (MPL-2.0)**: copyleft per file. It may be combined with code under another license, AGPL-3.0-or-later included, but
  its files and our changes to them stay MPL-2.0 and their source must be available to whoever gets a binary.
* **Audio patents**: MP3's patents have expired; FLAC, Vorbis and Opus are free to use. There is no AAC decoder in
  the tree. See [audio-decoding.md](../apps/audio-decoding.md#patents).
* **libgcc**: the runtime exception allows distributing the kernel image under any license.
