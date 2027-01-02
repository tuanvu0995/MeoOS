# 3D graphics plan: Vulkan first

**This is a plan. No code exists for any of it.** It follows the 2D display driver described in
[intel-gpu-design.md](intel-gpu-design.md) and targets the same machine (Intel Core i5-11400, UHD Graphics
730, Gen12).

Decision (project owner): **Vulkan is the main 3D API. OpenGL is layered on top of it (Zink). The whole
3D stack is an optional package, and comes after the 2D driver.**

Legend: `[V]` verified from a primary source, `[P]` partly verified, `[U]` unverified or an estimate.
Numbers were measured on the Mesa 26.3.3 release (<https://archive.mesa3d.org/mesa-26.3.3.tar.xz>).

## 1. Summary

- User-space driver: Mesa **ANV** (Intel Vulkan), unmodified where possible, statically linked.
- Kernel side: a small render driver in `drivers/intel/` that speaks the subset of an existing Linux
  kernel interface that ANV already uses, so ANV needs no new back end.
- OpenGL: **Zink** (Mesa's OpenGL on Vulkan), built from the same Mesa tree, only when an app needs it.
- No firmware blob is needed on Rocket Lake: GuC and HuC are not used (i915 sets `enable_guc=0` for Tiger
  Lake and Rocket Lake and uses execlists `[V]`; Mesa's documentation asks for GuC only from Alder Lake-P
  and Arc `[V]`).

Why one driver: ANV serves Vulkan apps and games directly and OpenGL through Zink. Mesa's native Intel
OpenGL driver (iris) would add a second driver of about 40k lines for OpenGL alone.

The cost, stated plainly: this needs processes, threads, `mmap`, file-descriptor-like handles, a C++
run time, and a package of roughly **26 MB** (`libvulkan_intel.so` on x86-64 `[V]`), built from 600-700k
lines of Mesa `[U]`. That is more code than the rest of MeoOS together. It must never be part of the base
image, and nothing in the base system may depend on it.

## 2. Steps, in order

Sizes are lines of new MeoOS code unless stated; all are estimates `[U]` except where a reference is given.

| # | Step | Size | Depends on | Tested in |
|---|---|---|---|---|
| 0 | Operating-system prerequisites (section 3) | large; owned by other work (processes, libc, amd64, packages) | - | QEMU |
| 1 | 2D driver stage 2 working on the PC, compositor on run-time size and `present()` | see intel-gpu-design.md | amd64 + UEFI loader | PC |
| 2 | Build ANV for MeoOS: cross-build recipe, OS detection in `src/util`, libdrm shim, static link, entry through `vk_icdGetInstanceProcAddr` | 1-2k of patches and shim; build recipe | 0 | build machine |
| 3 | Bring ANV up in QEMU without a GPU: stub render device in the kernel + `INTEL_NO_HW=1`; run `vkCreateInstance` ... pipeline compile ... submit (dropped) | stub device 0.5-1k | 2 | QEMU (x86-64 guest) |
| 4 | Kernel render driver on the PC: buffer objects, per-process page tables (PPGTT), contexts, execlists submission, interrupts, forcewake, workarounds, reset, sync objects | 9-12k (reference: Fuchsia msd-intel-gen, 8,975 lines `[V]`) | 1, 3 | PC only |
| 5 | First pixels: headless surface (`VK_EXT_headless_surface`), render a triangle off screen, read it back, compare | test program only | 4 | PC |
| 6 | Window-system integration (WSI) for the MeoOS compositor: a new platform in `src/vulkan/wsi`, and the compositor accepting app buffers | WSI 0.7-1.5k + compositor work | 5, shareable buffers | PC |
| 7 | App bindings: C header + static `libvulkan`; Rust through `ash` | small | 6 | PC |
| 8 | OpenGL package: Zink (plus Mesa's GL front end, about 500k more lines of Mesa `[V]`) | build recipe + small glue | 7 | PC |
| 9 | Optional: Lavapipe or Venus for visible pixels in QEMU (section 7) | - | 2 | QEMU |

Steps 2-3 need no hardware and can start as soon as step 0 allows; step 1 can proceed in parallel on the
PC. Step 4 is the large, risky one and is PC-only.

## 3. Mesa prerequisites checklist

Marked against this tree (branch `intel-gpu`, based on `main` 64f2440). "Other branch" means work
that exists elsewhere in the repository (for example `processes-threads`, `amd64`, `packages`) but is not
in this tree and was not verified here.

### Build machine

| Need `[V]` | State |
|---|---|
| Meson >= 1.5.0, Ninja | to install; MeoOS itself builds with make |
| Python 3.10+ with Mako >= 0.8.0, PyYAML, packaging | Python is already used by `tools/`; modules to install |
| flex >= 2.5.35, bison >= 2.4.1 | to install |
| C11 and C++17 cross compiler (GCC >= 8 or Clang >= 5) with a C++ standard library for the target | **missing**: the `x86_64-elf` / `aarch64-elf` toolchains are C only, freestanding |
| glslangValidator >= 12.2 (ANV) | to install |
| Host-built `mesa_clc` and `vtn_bindgen2`, used with `-Dmesa-clc=system -Dprecomp-compiler=system` so that the target needs no LLVM | to build once on the host (this needs LLVM, SPIRV-LLVM-Translator and SPIRV-Tools **on the host only**). That this cross-builds cleanly for a new OS is `[U]` |

ANV needs **no LLVM at run time**: its shader compiler (`src/intel/compiler/brw`, 82k lines, C++) is
self-contained `[V]`.

### Target: what MeoOS must provide

| Need | Why | State in this tree |
|---|---|---|
| x86-64 port running on the PC | the GPU | in the tree: QEMU, and one real PC booted from a USB stick by the UEFI stage ([pc-boot.md](../platforms/pc-boot.md)) |
| Processes with their own address space | per-app GPU address space, isolation of a 26 MB driver from the kernel | **missing** here (single address space, apps linked into the kernel image); other branch |
| `mmap`: anonymous memory, shared anonymous memory (`os_create_anonymous_file`), mapping of GPU buffers | ANV's allocators (`anv_allocator.c`) `[V]` | **missing** |
| POSIX threads (mandatory) | Mesa util, shader compile queue | **missing** (kernel tasks only) |
| Thread-local storage (`thread_local`, ELF TLS) | Mesa util; easy when statically linked | **missing** |
| Mutex / condition primitives | Mesa has a non-futex path for other OSes (`src/util/futex.h`) `[V]` | kernel has `ksync.h`; user-space wrappers missing |
| Handles that behave like file descriptors for buffers and fences: dma-buf, sync file, sync object | ANV refuses to start without sync objects and dma-buf sync-file import/export `[V]` | **missing** |
| C library far beyond the current shim (`include/libc`: 7 headers) plus `libm` | all of Mesa | **missing**; choose and port a real libc (decision needed, outside this plan) |
| C++17 run time and standard library | brw compiler: 71 `.cpp` files `[V]` | **missing**; no C++ anywhere in MeoOS today |
| zlib >= 1.2.3 or zstd | shader cache (can be disabled at first) | missing |
| expat | only for driver configuration files (`xmlconfig`): disable | not needed |
| libdrm >= 2.4.109 | ANV's use is thin: `drmIoctl`, `drmGetVersion`, `drmGetDevices2`, `drmSyncobj*` `[V]` | write a small shim instead of porting libdrm (since 2027-01-01 it is upstream's library: [libdrm.md](libdrm.md)) |
| `dlopen` | only `vk_instance.c` and `u_dl.c` on the ANV path `[V]` | avoid: link statically |
| `dl_iterate_phdr` | was a blocker in a Haiku ANV attempt `[P]` | provide a trivial version for the static image |
| Packages for the PC architecture, tens of MB in size | delivery as an optional package | packaging is RISC-V-era and not built for ARM64/amd64 in this tree; other branch (`packages`) |
| File system able to hold a 26 MB package and a shader cache | | littlefs on a 64 MB test disk today; revisit |

Porting precedents inside Mesa: it already has OS detection for Fuchsia, Haiku, Managarm and Hurd `[V]`.

**Linking.** The driver exports `vk_icdGetInstanceProcAddr`, so an app or a tiny static `libvulkan` shim
can call it without the Khronos loader `[P]`. With one GPU and one driver there is nothing to load
dynamically; static linking also removes the need for a dynamic linker.

## 4. The kernel interface ANV needs

ANV picks its back end by the kernel driver's name, `"i915"` or `"xe"` (`src/intel/dev/intel_kmd.c`) `[V]`.
MeoOS implements the subset of one of these that ANV really calls on Gen12, behind one "GPU device call"
that the libdrm shim maps `drmIoctl` onto. Imitating an existing interface is far less work than writing
and maintaining a custom back end inside ANV.

| | i915 shape | Xe shape |
|---|---|---|
| Calls ANV uses `[V]` | about 30 ioctls plus about 20 `GETPARAM` values and several queries | 12 ioctls |
| Hard requirements at start | GEM_WAIT, EXECBUFFER2, write-combining mmap, softpin, sync objects, exec-async, exec-capture, dma-buf sync file | device query, VM bind, exec queues, sync objects |
| ANV back-end size | 2.2k lines | 1.6k lines |
| Tested on Gen12 by Linux users | yes: what every Rocket Lake Linux system runs | weak: real Xe lists Tiger Lake / Rocket Lake as experimental and is GuC-based |

Detail of the i915 calls: objects (GEM_CREATE(_EXT), GEM_MMAP_OFFSET, GEM_MMAP, GEM_USERPTR, SET/GET_TILING,
SET_CACHING, SET_DOMAIN, MADVISE, BUSY, WAIT, GET_APERTURE, GEM_CLOSE); contexts and address spaces
(CONTEXT_CREATE(_EXT), DESTROY, GETPARAM, SETPARAM, VM_CREATE, VM_DESTROY, GET_RESET_STATS); submission
(EXECBUFFER2 with PINNED, 48B, ASYNC, CAPTURE, NO_RELOC, HANDLE_LUT, FENCE_ARRAY, timeline fences);
queries (GETPARAM, QUERY for engines, memory regions, topology; REG_READ). Xe calls: DEVICE_QUERY,
GEM_CREATE, GEM_MMAP_OFFSET, VM_CREATE, VM_DESTROY, VM_GET_PROPERTY, VM_BIND, EXEC_QUEUE_CREATE, DESTROY,
GET_PROPERTY, EXEC, OBSERVATION. Both also use the generic parts: 11 sync-object calls, buffer handle <->
fd, sync-file merge and info, dma-buf sync-file export/import.

**Recommendation `[U]`: start with the i915 shape.** The Xe shape is smaller and cleaner, and ANV could not
tell that execlists run underneath. But step 4 debugs an unproven kernel driver on real hardware; pairing
it with the user-space path that is least exercised on Gen12 would leave two unknowns at once. Step 3
(ANV in QEMU against a stub) is the cheap place to measure how many i915 calls are really reached; revisit
the choice there before any hardware code is written.

**Minimum kernel side** (step 4):

- per-process 4-level page tables for the GPU (PPGTT), with softpin (user space chooses addresses)
- buffer objects backed by normal RAM, mappable into the process (`mmap`), shareable by handle
- logical ring contexts: context image, ring buffer, hardware status page
- execlists submission and the context-switch interrupt / status buffer
- forcewake, the documented workarounds, the render initialisation batch
- a simple scheduler across processes, hang detection and engine reset
- sync objects, sync files and dma-buf-like handles
- render power saving (RC6) can stay off

Reference: Fuchsia's `msd-intel-gen` is 8,975 lines of C++ plus 5,968 of tests, BSD-style licence, supports
Gen9.5 and Gen12 Tiger Lake with execlists and no GuC, and was paired with a fork of ANV `[V]`
(<https://fuchsia.googlesource.com/fuchsia/+/main/src/graphics/drivers/msd-intel-gen/>). Its files map
one-to-one onto the list above (`ppgtt.cc`, `forcewake.cc`, `engine_command_streamer.cc`,
`render_init_batch.cc`, `scheduler.cc`, `workarounds.cc`, `hardware_status_page.cc`). Genode has its own
multiplexer for Gen8-12 (AGPLv3). As with the 2D driver, the rule is: write from Intel's manuals, use these
as cross-checks, copy nothing without a licence review.

## 5. What the 2D driver must not block

| Requirement | State in `drivers/intel/` |
|---|---|
| One owner of global GTT address space, leaving room for per-process PPGTT | done in principle: `igd_ggtt_map()` is the only allocator. It is a bump allocator without free; the render driver must replace it with a real one in the same place, not add a second |
| Interrupt handler structured so that render (GT) branches fit under the same master register | done: `igd_irq()` has one branch per bit of the master register, with the pending check and master re-enable shared. Until a GT branch exists a pending GT bit is unexpected: it switches the interrupts off, and `igd_irq_quiesce()` disables the GT sources; the render driver enables its own afterwards |
| Forcewake and power wells handled in one place | not touched yet (display registers need no forcewake `[U]`). The render driver adds this; the 2D code must go through it once it exists |
| Scan-out buffers not assumed private to the driver | **not yet**: flip buffers are allocated inside `igd_attach()`. For WSI they must become shareable buffer objects that the compositor or an app can render into (or `present()` stays a copy, see section 6) |
| Display interface stable for apps that render themselves | `sdk/include/display.h` has no app-buffer path today; adding one is a compositor design step in step 6, not a driver change |
| No dependence on the firmware's GTT contents beyond the framebuffer | holds: only the entries of the firmware framebuffer are kept |

## 6. How apps and games use it

- **Only software built for MeoOS runs.** No Linux or Windows binaries; every app is ported and rebuilt.
- **C / C++**: the Vulkan headers and a static `libvulkan` that forwards to ANV.
- **Rust** (MeoOS apps are Rust): `ash` supports static linking (`linked` feature,
  `Entry::from_static_fn`) `[V]`. `wgpu-hal` calls `ash::Entry::load()` (dynamic loading), so wgpu and
  engines on it (Bevy) need a small patch or a `dlopen` shim `[V]`.
- **Window surface**: a MeoOS platform in Mesa's WSI (`src/vulkan/wsi`, 22k lines today: X11, Wayland,
  KMS, headless, Win32, Metal). A new platform implements the 7-callback `struct wsi_interface`, swapchain
  acquire/present, and a Meson patch (the platform list is fixed); estimate 0.7-1.5k lines `[U]`. First
  version: the app renders into its own buffer and the compositor copies it into the window (simple, one
  extra copy). Later: the compositor samples or scans out app buffers directly.
- **Headless first**: `VK_EXT_headless_surface` (648 lines in Mesa, no platform code) proves rendering
  before any compositor work.
- **OpenGL apps**: Zink gives desktop OpenGL on ANV. It needs Vulkan 1.0 plus a long extension list
  (maintenance5, dynamic rendering, timeline semaphores, ...) that ANV has `[V]`, and brings in Mesa's
  Gallium helpers, GL front end and GLSL compiler (about 500k more lines, same build system). ANGLE would
  give OpenGL ES only and has a Chromium-style build; not chosen `[U]`.
- **Browser**: Servo's renderer (WebRender) is OpenGL-only; a wgpu port is only a proposal `[P]`. Servo
  would therefore run through Zink.
- **Game engines**: Godot 4 renders through Vulkan but needs its own platform port (C++17, SCons) `[P]`.
- **The desktop itself stays 2D and CPU-drawn.** The compositor does not need Vulkan and must work without
  the package.

## 7. Testing in QEMU

QEMU emulates no Intel Gen12 GPU `[U]`, so real rendering on ANV is PC-only. The development host is an
Apple-silicon Mac: x86-64 guests run under emulation (slow, but enough for bring-up).

| Option | What it tests | Needs | Verdict |
|---|---|---|---|
| ANV with `INTEL_NO_HW=1` + a stub render device | the whole user-space port: libc, threads, TLS, SPIR-V -> NIR -> brw, memory mapping, the device calls. No pixels. No LLVM in the guest | stub device answering the queries; the variable "prevents batches from being submitted to the hardware" `[V]`; end to end `[U]` | **first** |
| Lavapipe (Mesa's CPU Vulkan) | visible pixels, WSI, apps; not ANV's compiler or the kernel driver | LLVM in the guest (>= 15), C++; `libvulkan_lvp.so` 14.4 MB + LLVM (154.6 MB with all targets, perhaps 30-50 MB x86-only `[U]`) | only if pixels in QEMU become necessary |
| virtio-gpu Venus | real GPU-accelerated Vulkan in the guest through a 27k-line guest driver without a compiler | a virtio-gpu kernel driver with blob resources; host support is documented for Linux 6.13+ hosts; on macOS hosts it was not upstream as far as confirmed (patches in review in early 2026) `[P]` | later, optional |
| SwiftShader | pixels | CMake/C++17 port; tests none of the Mesa port | detour, not planned |

**Recommendation:** (1) build ANV for MeoOS and bring it up in QEMU with `INTEL_NO_HW` and the stub device;
(2) write the kernel render side on the real PC; (3) WSI to the compositor; (4) Zink. Lavapipe only if
visible pixels in QEMU are required for app work; Venus later; SwiftShader not at all.

## 8. Sizes

Mesa 26.3.3, raw lines of C/C++ `[V]`:

| Part | Lines |
|---|---|
| All of Mesa | 4.14M |
| `src/intel` | 471k |
| ANV | 115k (i915 back end 2.2k, Xe back end 1.6k) |
| Intel compiler | 223k (brw 82k needed; elk 92k, for older GPUs, not needed) |
| isl (surface layout) | 21k |
| `src/vulkan` (run time + WSI) | 90k (run time 58k, WSI 21.5k) |
| `src/compiler` | 285k (NIR 159k, SPIR-V 30k) |
| `src/util` | 100k |
| Zink | 54k (plus about 500k of GL front end and helpers) |
| Lavapipe + llvmpipe | 22k + 45k |
| Venus guest driver | 27k |

What compiles into ANV for Gen12: 600-700k lines `[U]`. Binary: `libvulkan_intel.so` 26.5 MB on Arch
x86-64 `[V]` (a build with only Gen12 and no extra layers may be smaller `[U]`). New MeoOS code: kernel
render driver 9-12k, stub device and shims 1-3k, WSI platform 0.7-1.5k.

## 9. Why the RTX 3070 Ti is much harder

The PC also has an NVIDIA RTX 3070 Ti (GA104, "Ampere"). It keeps working as a plain firmware framebuffer
(stage 1 of the display plan). 3D on it is outside the steps of this plan; section 10 gives the long-term
route:

- **Firmware runs the card.** Open drivers (nouveau, and NVIDIA's own open kernel modules) drive Turing and
  later through GSP-RM, a signed firmware operating system that runs on the GPU; the kernel talks to it
  over a versioned RPC protocol taken from one NVIDIA driver branch (535) `[V]`. The blobs are about 30-40
  MB each `[P]`. Without GSP an Ampere card cannot change its clocks usefully `[P]`.
- **No public register documentation** comparable to Intel's manuals.
- **Size.** Mesa's NVK is conformant Vulkan 1.4, 211k lines of C/C++, 274k with its Rust shader compiler,
  and requires the nouveau kernel driver of Linux 6.6 or later `[V]`. NVIDIA's open kernel modules are
  2.45M lines `[V]` (section 10).
- **Intel, by contrast:** public manuals, no firmware at all on Rocket Lake, a kernel side of about 9k lines
  with a permissively licensed reference, and a Mesa driver without Rust or LLVM at run time.

## 10. Discrete GPUs: the RTX 3070 Ti and the long-term goal

Goal (project owner): run a discrete GPU at full speed, with no performance lost to the operating system.
Agreed order: display on the Intel GPU, then Vulkan on Intel (steps 0-8), then the RTX 3070 Ti; all of it
after the amd64 work resumes. This section is a direction, not a schedule. Facts were checked in December
2026; line counts are raw lines of source measured in fresh clones.

### Route for the RTX 3070 Ti

Port the operating-system-independent core of NVIDIA's open kernel modules and run Mesa **NVK** on it, with
Zink for OpenGL as on Intel.

- **Kernel side.** `open-gpu-kernel-modules` (release 620.85.02) supports "any Turing or later GPU" and lists
  the RTX 3070 Ti `[V]`. Files are MIT; only the linked Linux module is "dual licensed as MIT/GPLv2" `[V]`.
  It is 2.45M lines: `src/nvidia` (the resource manager, RM) 1,590k, `src/common` 498k, `src/nvidia-modeset`
  110k, and the Linux-specific `kernel-open/` 249k, of which the memory manager `nvidia-uvm` is 156k `[V]`.
  NVIDIA describes `src/` as "independent of operating system"; it reaches the OS through about 166 `os_*`
  functions declared in `os-interface.h` `[V]`. A port rewrites that layer and the glue in `kernel-open/`,
  not the RM.
- **Firmware.** The RM only works with the signed GSP firmware (`gsp_ga10x.bin` for GA104) `[V]`. The copy
  in linux-firmware is 63.6 MB for driver branch 570 `[V]`; the size for 620 is `[U]`. The firmware version
  must match the RM version exactly. Its licence allows redistribution "solely for use on operating systems
  distributed under the terms of an OSI-approved open source license", unmodified and with the licence
  text, and forbids reverse engineering `[V]`. It is an optional package, never part of the base image.
- **User space.** Upstream NVK speaks only the nouveau kernel interface (`DRM_NOUVEAU_VM_BIND`, `EXEC`, ...);
  Mesa has no back end for NVIDIA's RM and none for the new Nova driver, whose interface is still marked
  unstable and has no bind or submit call `[V]`. So either MeoOS ports nouveau (deeply tied to Linux DRM
  internals) or it carries an NVK back end for the RM. The second is the proven one.
- **Precedent: Haiku.** One developer (X512) ported NVIDIA's RM to the Haiku kernel and runs a fork of NVK
  on it, with Zink for OpenGL: first post March 2025, pre-release v0.0.2 in January 2026 with firmware
  570.86.16, "more than a year" of work. 3D games run "at a reasonable FPS" on an RTX 2070 Super; no
  benchmark was published. `nvidia-modeset` was not ported in March 2025 and its later state is `[U]`; no
  Ampere result was found `[P]`. The NVK changes live in the porter's Mesa fork, not upstream `[P]`.
- **Performance of NVK.** On Linux with nouveau, Mesa 26.2 came "extremely close" to the proprietary driver
  in one older game, but "for most games there still is a significant difference"; a later test measured
  Cyberpunk 2077 18% slower on Mesa 26.3-devel `[P]` (search excerpts; the articles could not be read).
- **Licence fit.** The system is under the GNU AGPL version 3 or later ([licensing.md](../project/licensing.md)). MIT code (the
  RM, Mesa) can be included in it. One UVM file is GPLv2-or-later, also compatible with AGPLv3. AGPLv3 is
  OSI-approved, so the firmware clause holds `[P]` (compatibility stated from the FSF licence list, not
  re-read).

### Why the operating system need not cost performance

The Vulkan driver in the app's process compiles shaders and builds command buffers; that is where the work
is. The kernel only manages memory, address spaces, scheduling and submission. A frame then costs a few
system calls, and the kernel never touches vertex, texture or pixel data. To keep it that way, the GPU
interface (section 4 for Intel; the same list for any later card) must offer:

- a GPU address space per process, with addresses chosen by user space;
- buffer objects mapped into the app, written without a system call;
- cheap submission: a ring and doorbell visible to user space where the hardware allows it (NVIDIA
  channels `[P]`), otherwise one system call per batch (Intel execlists);
- sync objects with timeline fences, and explicit synchronisation end to end: no implicit per-buffer waits;
- zero-copy sharing of buffers with the compositor, and for a fullscreen game a direct flip of the app's
  buffer to the screen;
- no per-frame copy anywhere on the path.

Two rows of section 5 are the open points today: scan-out buffers are private to the driver, and
`sdk/include/display.h` has only `present()`, which copies from the compositor's back buffer. That copy is right
for the 2D desktop and wrong for a game. The planned extension, part of step 6, is a second path that hands
the driver a shareable buffer object plus a fence and flips it; `present()` stays as it is. Nothing in the
2D driver may assume that every visible frame passed through `present()`.

### Alternative: an AMD card

| | NVIDIA RTX 3070 Ti | AMD Radeon (RX 6000 and later) |
|---|---|---|
| Kernel driver | open RM, 2.45M lines, with a designed OS layer | amdgpu, MIT-style headers on 3,024 of 3,035 files `[V]`; 6.84M lines, of which 5.31M are generated register headers, 729k the display code (DC), 805k the rest `[V]` |
| How others ported it | Haiku: one developer, about a year | FreeBSD, OpenBSD, DragonFly: the Linux source kept as is behind a Linux compatibility layer, tracking Linux releases `[V]`; Haiku has an experimental user-space driver with RADV `[P]` |
| Firmware | one signed blob, 64 MB, runs the whole card | 10-15 small blobs, 3-6 MB per card `[P]`; redistribution in binary form allowed, no OS restriction `[V]` |
| Vulkan driver | NVK: open, behind the proprietary driver | RADV: open, and since September 2025 the Vulkan driver AMD itself supports on Linux `[V]`; "largely competitive" with the Windows driver `[P]` |
| Ceiling | NVK's level | the vendor-supported level |

Plain reading: on AMD the open driver *is* the full-speed driver, so parity is reachable in principle; the
price is a kernel driver written against Linux internals (DRM, TTM, DC), which every other system has only
ported by imitating Linux. On NVIDIA the kernel side is the easier port and has a precedent on a small
system, but the result is NVK's speed, not NVIDIA's. For the card already in the PC, the Haiku route is the
realistic one. If "no slower than the vendor's driver" is a hard requirement, only the AMD route (or Intel,
which this plan already covers) can meet it.

### What cannot be promised

- **Parity with NVIDIA's proprietary driver.** Its Vulkan and OpenGL user space is closed and exists for
  Linux, FreeBSD and Windows only; it cannot be ported. CUDA, NVENC and DLSS belong to it as well.
- **Any date.** Everything here waits for processes, a real libc, C++ and Rust run times in user space, and
  the Intel steps; NVK also needs its Rust shader compiler built for MeoOS.
- **Power management, multi-monitor and suspend at Linux quality.** These are where the ports above are
  weakest.

Sources: <https://github.com/NVIDIA/open-gpu-kernel-modules>,
<https://gitlab.com/kernel-firmware/linux-firmware/-/blob/main/LICENSES/LICENCE.nvidia>,
<https://gitlab.com/kernel-firmware/linux-firmware/-/blob/main/LICENSES/LICENSE.amdgpu>,
<https://docs.mesa3d.org/drivers/nvk.html>, <https://docs.kernel.org/gpu/nova/index.html>,
<https://hackaday.com/2026/07/12/porting-the-nvidia-gpu-driver-to-haiku-for-3d-acceleration/>,
<https://discuss.haiku-os.org/t/haiku-nvidia-porting-nvidia-driver-for-turing-gpus/16520>,
<https://github.com/X547/nvidia-haiku>, <https://phoronix.com/news/NVK-Mesa-26.2-Performance>,
<https://github.com/GPUOpen-Drivers/AMDVLK/discussions/416>, <https://github.com/freebsd/drm-kmod>.

## 11. Open decisions

1. Kernel interface shape: i915 (recommended above) or Xe. Decide after step 3.
2. Which C library and C++ run time MeoOS adopts for ported software. Outside this plan, but it gates step 2.
3. Whether the compositor ever uses app buffers directly or always copies (section 6).
4. Package size budget and where the shader cache lives.
5. Discrete GPU route (section 10): NVIDIA RM + NVK on the existing card, or amdgpu + RADV. Not needed before
   step 8.
