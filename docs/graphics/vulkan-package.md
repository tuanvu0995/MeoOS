# Vulkan as an optional package (design)

**State:** the [first step](#5-first-step) and [window output](#6-window-output) (version 1) are built: the package, the test programs and a Rust app as packages that
depend on it, with Vulkan bindings for Rust (`sdk/rust/meovk`). The composer in the package, the part of the SDK
(`meosdk`) are **Planned**. For amd64, ANV is packaged; it reaches the driver in QEMU and has drawn a triangle on an
Intel UHD 730 ([amd64: ANV](#amd64-anv), [intel-render-design.md](intel-render-design.md), "State"). Items marked **[U]** have not been verified.

## Decisions for the first version

| Question | Decision |
|---|---|
| Rust apps | they stay `no_std` and are linked against glibc through a small C layer; no new Rust target |
| glibc | shipped unmodified as shared libraries, with the licence text and the exact source version named. Publishing the source is a **release task** |
| Keys | the build's test keys only. The release key and where packages are hosted are open |
| Composer | the system starts it from the vendor-signed package; no new permission that a manifest can ask for; on by default once the package is there ([gpu-compositor.md](gpu-compositor.md#at-boot)) |
| Two copies of glibc (here and in `webkit`) | accepted for now |

## Summary

- One **shared library package**, `meo-vulkan` ([packages.md](../packages/packages.md#dependencies-shared-libraries)), signed
  by the OS vendor. An app uses it with `depends = meo-vulkan:1`. Nothing of it is in the system image.
- Vulkan programs are **glibc programs**. Our Rust apps stay `no_std` and are linked against glibc instead of the
  app C library when they need Vulkan ([below](#rust-apps)).
- The first step needs no kernel change and no new Mesa build.

## 1. What is in the package and what is in the system

| In the system (built already, except as noted) | In `meo-vulkan` |
|---|---|
| `/dev/gpu0` and its drivers, the `gpu` permission | the dynamic loader, `libc.so.6`, `libm.so.6` |
| the program loader with `PT_INTERP`, installed code under `/data/apps/` included | the Khronos loader `libvulkan.so.1` |
| windows | our window-system layer, `libVkLayer_meoos_wsi.so` ([section 6](#6-window-output)) |
| the package installer's library support, read access for dependents | Venus (`libvulkan_virtio.so`), its ICD file |
| `/dev/compose` and the CPU path | [libdrm](libdrm.md) (`libdrm.so.2`), `libz`, `libzstd` |
| **missing:** starting a composer from a package | the composer, `libexec/composer` (later step) |
| | the licence texts and a notice file |

```
/data/apps/meo-vulkan/
    lib/                        all shared libraries and the dynamic loader
    share/vulkan/icd.d/         virtio_icd.json, with an absolute library_path
    share/licenses/
    libexec/composer            later
```

### Size and memory

| What | Size |
|---|---|
| unpacked, ARM64 with Venus | 6.3 MB (the files of today's tree without the test programs) |
| largest files | Venus 1.8 MB, glibc 1.8 MB, `libzstd` 0.8 MB |
| package file | about the same: the format does not compress |
| amd64 with ANV **[U]** | about 32 MB (`libvulkan_intel.so` alone is 26.5 MB; it also needs `libstdc++` and `libgcc_s`) |
| RAM, one Vulkan program | 14.7 MB resident ([measured](#measured)) |
| RAM, nothing using Vulkan | none: files on the disk only |

Library pages are mapped from the page cache, so programs share them: a second program costs about 1 MB of the
guest's memory ([measured](#measured)).

### What the package format allows today

| Need | Today |
|---|---|
| shared libraries used by other apps | **exists**: `shared-library = yes`, `abi`, `depends`; vendor signature required; dependents may read and map the folder |
| vendor only | **exists**: a library is refused unless a vendor key signed it, and `meo-` ids need one too |
| the dynamic loader outside `/lib` | **exists**: a package's program may name a loader that is root's installed code, and `/data/apps/` is such a place (`vfs_code_path()`). `/lib` cannot be written by a package, so programs name `/data/apps/meo-vulkan/lib/ld-linux-aarch64.so.1` |
| `app.elf` as a glibc program | **exists with a condition**: the installer takes `ET_EXEC` only, and ARM64 loads it at 4 GB or above. The programs are linked that way (image base `0x100000000`) |
| an app that works with and without Vulkan | **missing**: `optional-depends` is Planned ([packages.md](../packages/packages.md#optional-dependencies-planned)). Not needed for the first step |
| a program of a library that the system starts | **missing**: a library has no program that is started and no identity |
| the `compose` permission | **missing**: `/dev/compose` takes root programs of the system image (a test build also from the disk) |

### The smallest addition for the composer

No new user-visible permission. Composing is a **role that the kernel hands out**, not a grant a manifest can ask
for. Built as described in [gpu-compositor.md](gpu-compositor.md#who-may-compose): the service `gpudesktop` starts
`/data/apps/meo-vulkan/libexec/composer` from the vendor's package 1.1.0 or later, under an account of its own, and
that process alone gets `/dev/compose`. It runs unless the setting `ui.gpu_desktop` (on by default) is turned off.
**Not run on real hardware from the package.**

## 2. How an app finds the driver

The paths are fixed when the program is linked:

| What | Setting |
|---|---|
| dynamic loader | `--dynamic-linker=/data/apps/meo-vulkan/lib/ld-linux-aarch64.so.1` |
| libraries | `DT_RPATH` `/data/apps/meo-vulkan/lib` (`--disable-new-dtags`, so that libraries loaded later inherit it) |
| driver | `VK_DRIVER_FILES=/data/apps/meo-vulkan/share/vulkan/icd.d/virtio_icd.json`, set by the program before `vkCreateInstance` (`sdk/tools/venus/meoos.h`; later the SDK). The Khronos loader in the package reads this variable |
| shader cache | `MESA_SHADER_CACHE_DIR` under `C3_APPDATA` (**Planned**: without it Mesa goes on without a cache) |

The manifest of the app has `permissions = gpu` and `depends = meo-vulkan:1`.

| Situation | What happens |
|---|---|
| package not installed, app being installed | installed with the app if `meo-vulkan.c3pkg` is beside it or in `/system/packages`; else refused: a library is not available. Nothing is written |
| removing the package while an app needs it | refused, with the names of the apps |
| no GPU, or one without Venus or ANV | `vkCreateInstance` or the device list fails; the binding returns an error with a text such as "no usable GPU" |
| permission switched off | `open` of `/dev/gpu0` fails; same path as above |
| files damaged or removed by hand | the program is not started; the console says that its dynamic linker is not there, or the loader names the missing library |

An app therefore never has to test for the package. A program run outside a package (a development build) fails in
the last way.

### Rust apps

Confirmed: our Rust apps are **not** glibc programs. They are `no_std`, built for `aarch64-unknown-none`, linked
statically with our app C library (`user/lib`), and have no dynamic loader.

| Option | How | Cost |
|---|---|---|
| **A. Same Rust code, linked against glibc** (chosen) | the app and `meokit` stay `no_std`, built for `aarch64-unknown-none`; a small C layer gives the functions `meokit` uses, on top of glibc and `syscall()`; `rust-lld` links it with `libvulkan.so.1` | no new toolchain. The layer grows with what an app uses. Two C interfaces to keep in step |
| B. A Rust `std` program for `aarch64-unknown-linux-gnu` | the usual way, with `ash` as it is | needs `rustup target add` on every build machine; `meokit`'s panic handler and allocator clash with `std` |
| C. Native app plus a glibc helper | the app sends requests to a `libexec` helper that uses Vulkan | a private protocol, not Vulkan; every frame crosses processes |
| D. Static Venus without glibc | build Mesa and its C++ parts against musl or our C library | needs a new Mesa build; large and uncertain; would remove glibc and its duties |
| E. Load glibc libraries into a native program | our own `dlopen` | two C libraries in one process |

The target is the one with the hardware float ABI, which glibc and Vulkan use; our other apps are built for
`aarch64-unknown-none-softfloat`. The Rust library (`crate-type = ["staticlib"]`) is not position independent,
which fits a program at a fixed address.

## 3. Rust

An app needs no C of its own. It depends on `sdk/rust/meokit` and on **`sdk/rust/meovk`** (`no_std`):

| In `meovk` | What |
|---|---|
| `meovk::ash`, `meovk::vk` | [`ash`](https://crates.io/crates/ash) 0.38.0 (Vulkan 1.3.281), MIT OR Apache-2.0, fetched by cargo, unmodified, **with its default features off**: no `std`, no `libloading`, nothing else comes with it |
| `entry()` | tells the loader where the driver is and gives `ash` the `vkGetInstanceProcAddr` of the package's `libvulkan.so.1`, linked |
| `Window`, `Event` | one window the user can maximize: its Vulkan surface, resize and close events, whether it is minimized |
| `INSTANCE_EXTENSIONS` | what an instance enables for that surface |
| `now_ms`, `sleep_ms` | time |
| `glibc.c` | the C layer: what `meokit` and `meovk` take from the app C library, on glibc and MeoOS's system calls |

`rust/pkg-samples/vk-triangle` is such an app, all Rust: the drawing (`render.rs`, the SPIR-V of `tri.vert` and
`tri.frag` in `shaders.rs`), the window and the loop. It draws the same triangle as `tri.c` into a swapchain, makes a new
swapchain when the window's size changes, keeps the triangle's shape, draws nothing while minimized, and stays until it is closed.

It is built by `tools/venus/package.py`, not by cargo alone: cargo makes a static library for
`aarch64-unknown-none`, which is then linked with the C layer and `libvulkan`. The package carries `ash`'s MIT
licence text.

Frames reach the window through `VK_KHR_surface` and `VK_KHR_swapchain` ([section 6](#6-window-output)).

**Planned:** `meovk` behind a feature of `meosdk` (the SDK's owner decides), a helper that opens the device, the
build of such an app in `meoapp`.

## 4. The Intel driver (ANV)

The **same package id, one build per processor**: the package header already names the architecture. ARM64 holds
Venus; amd64 holds ANV, and Venus too once it is built for amd64. Each driver has its ICD file, and
`VK_DRIVER_FILES` names them all; a driver without its device lists no GPU.

- Both drivers use the same [libdrm](libdrm.md), so they can share a folder (**Planned**: each package holds one
  driver today).
- A second package (`meo-vulkan-intel`) is not possible today without a chain of libraries, which the format
  refuses. It would only save disk space in virtual machines.
- The kernel part of the Intel GPU stays in the system, behind the same `/dev/gpu0`.
- The size (about 26 MB of driver) is the price on real hardware; nothing loads it unless a program uses Vulkan.

### amd64: ANV

The amd64 package is shown as **Intel graphics**, version 1.1.1 (the id stays `meo-vulkan`): Software's Drivers tab
offers it on a machine with an Intel GPU ([missing-drivers.md](../drivers/missing-drivers.md#the-graphics-package)).

```sh
tools/anv/build.sh <mesa install dir> <work dir>            # on Debian trixie with the amd64 cross toolchain
tools/venus/package.py --arch x86_64 --tree <work dir>/tree --keys <build>/keys --out <dir>
```
**Install `meo-vulkan` first**: `tri`, `vktest`, `wsitest`, `vkcompute` and `vk-triangle` depend on it and need it installed
before them (`pkg install meo-vulkan.c3pkg`, then the programs). Programs find it at the place it installs to,
`/data/apps/meo-vulkan`: they are linked to its libraries there, and `sdk/tools/venus/meoos.h` names its driver and layer
files.

**What a PC image needs for the driver to be of use out of the box**: a kernel with `IGD_RENDER=1` (off by default);
the package `meo-vulkan` installed; and programs without root let in, which is off at every boot until the
[tests of the machine](intel-render-design.md#before-a-program-without-root-may-submit) have passed and root says
`igdaccess programs`.


Mesa is built apart: 26.3.2, unpatched, `-Dvulkan-drivers=intel -Dgallium-drivers= -Dopengl=false -Dplatforms=
-Dllvm=disabled -Dmesa-clc=system -Dvideo-codecs= -Dintel-rt=disabled -Dexpat=disabled -Dxmlconfig=disabled`
(with `mesa_clc` built for the build machine first). `build.sh` compiles [libdrm](libdrm.md), the window layer and
the C programs and collects Debian's libraries: glibc 2.41, `libstdc++`, `libgcc_s`, zlib, Zstandard and the Vulkan
loader 1.4.309, with their versions and copyright files. `meo-vulkan` is 34 MB. Window output and
What was seen in QEMU:
[intel-render-design.md](intel-render-design.md#device-discovery).

The ARM64 and amd64 libraries differ in where they come from (a Venus tree against a Debian system), so the
licence notice is one for each.

#### The compute test

`vkcompute` (`tools/venus/compute.c`, `compute.comp`) is a compute test with the composer's use of Vulkan: 1.1
without extensions, one compute shader, three storage buffers, push constants, several dispatches with memory
barriers, and a result in host-coherent, cached memory. It compares every pixel with the same arithmetic on the
CPU, for 64x64, 333x211, 1280x720 and 1920x1080, 8 frames each with new inputs, and prints the time from each
size's full-screen submits to their fences. It ends with `vkcompute: PASS` or `vkcompute: FAIL ...` and the first
differing pixels. It is packaged for amd64 only. It has passed on a CPU implementation (`vkcompute any`, Mesa's
llvmpipe on ARM64, with the validation layer); it has **not** run on an Intel GPU.

### Adding a program to the amd64 ANV build

The build runs in the Linux container that built Mesa: Apple's `container` tool, container `senos-mesa-build`,
made by `setup.sh` in the Mesa build folder (`<mesa build>`, outside this repository, mounted at `/work`; its
`README.md`). Mesa's result is `<mesa build>/out`: use it as it is, without rebuilding Mesa, and use this
container's packages, without a second sysroot. The container does not see this repository, so the sources go in
and the tree comes out through `tar`:

```sh
container start senos-mesa-build
container exec senos-mesa-build mkdir -p /tmp/meo/src /tmp/meo/out
COPYFILE_DISABLE=1 tar cf - tools/anv tools/venus include |
    container exec -i senos-mesa-build tar xf - -C /tmp/meo/src
container exec senos-mesa-build sh /tmp/meo/src/tools/anv/build.sh /work/out /tmp/meo/out
container exec senos-mesa-build tar cf - -C /tmp/meo/out tree | tar xf - -C <dir>
container exec senos-mesa-build rm -rf /tmp/meo
container stop senos-mesa-build
tools/venus/package.py --arch x86_64 --tree <dir>/tree --keys <build>/keys --out <dir>/pkg
```

The GPU composer (`tools/venus/composer.c`) is built by the same script but is **not** in a package: an app's code
under `/data/apps` may not compose. It comes out as `<dir>/tree/data/composer/composer`, is linked to the libraries of
the installed `meo-vulkan`, and is copied by hand to `/data/composer/` of a test image built with `COMPOSER_ROOT=1`
([gpu-compositor.md](gpu-compositor.md#test-images-composer_root1)). It has **not** run on an Intel GPU.

A new C program:

1. its shader in `tools/venus/shaders.sh` (run it on the development computer; `shaders.h` is committed);
2. in `tools/anv/build.sh`, its folder under `data/apps` and its name in the loop that compiles (which also maps
   the name to the source file);
3. in `tools/venus/package.py`, function `amd64`, its name and title, and its permissions if they are not `gpu`.

## 5. First step

Built on the Mac from an existing Venus tree and its sysroot, both only read. Mesa is not built.

```sh
tools/venus/package.py --tree <tree> --sysroot <sysroot> --keys <build>/keys --out <dir>
```

| File | What |
|---|---|
| `tools/venus/package.py` | the library package from the tree (with `libdrm.so.2` built from source, the ICD file, the licences and a notice with the SHA-256 of every library), and `vktest`, `tri`, `wsitest`, `drmtest` and `vk-triangle` built from source as app packages that depend on it; for tests also the library signed by a third party, as version 1.1.0 and with another ABI. The same inputs and tools give the same files. clang compiles the C, `rust-lld` links |
| `tools/venus/licenses/` | the licence texts that go into the package (the LGPL text is `senfs/LICENSE`) |
| `tools/venus/pkg-test.py` | install, update, refusals, the error without a GPU and without the permission, removal, the programs on Venus, window output (`wsitest`), `vk-triangle` as a user handles it, and the measurements (`--fps` for frames a second) |

The programs ask for `gpu` in their manifest note (bit 20). `tools/venus/build.sh` still makes a test disk
without packages; the programs built that way find the driver in the loader's usual place.

To install by hand, copy the files to the data disk (`senfs put`), the library beside the app, and
`pkg install /data/inbox/tri.c3pkg`.

### Measured

2026-12-26, on an Apple M2 Pro with HVF and the Venus QEMU of [virtio-gpu.md](virtio-gpu.md#running-it), 4 processors,
512 MB. The host was running other virtual machines and builds at times.

| What | Result |
|---|---|
| package files | `meo-vulkan` 6.26 MB (installed 6.26 MB), `vktest` 13 KB, `tri` 19 KB, `vk-triangle` 68 KB, `wsitest` 23 KB |
| install | `meo-vulkan` about 100 ms, each program about 20 ms |
| `vktest`, the whole run (device, 100 rounds, exit) | 134 to 197 ms the first time after the boot, 108 to 141 ms again |
| start to the first frame in a window, from `main()` | mostly 50 to 300 ms; up to 570 ms on a busy host |
| memory: resident, each program | 14.7 MB (one of three once read 22.7 MB; not looked into) |
| CPU of `vk-triangle`, one processor = 100 % | 1.5 % at 320x320 and 3.5 % maximized (8 ms pause), nothing measurable minimized |
| memory: less free memory in the guest | 4.9 MB for the first program, 1.1 and 1.0 MB for the second and third (the libraries are shared) |

#### Frames a second

**macOS App Nap made these numbers jump.** A QEMU window that is hidden or behind other windows is napped after about
a minute: its timers are delayed, and the guest's 8 ms sleep between two frames took 25 to 30 ms (203 ms at worst), so
the same program drew 100 frames a second at first and 13 to 38 later. A program that never sleeps was not affected.
`caffeinate` does not help, and QEMU refuses `-NSAppSleepDisabled` as an argument. It is the Mac, not MeoOS: nothing
here was changed for it.

**To measure**, load [`tools/venus/noappnap.m`](../../tools/venus/noappnap.m) into the QEMU that is measured (the two
commands are in the file); then run `tools/venus/pkg-test.py <build> --fps` or the programs by hand, with the screen
unlocked, and take each figure at least three times, noting what else runs on the Mac. Times measured in a guest
while its window was not in front, without this, are suspect for the same reason.

With it, on a 1280x800 screen, each value a run of 20 seconds, window behind others, other virtual machines and
compilers running at times:

| Window | Pause between frames | `tri` (C) | `vk-triangle` (Rust) |
|---|---|---|---|
| 320x320 | 8 ms | 99, 100, 100 | 94, 98, 99 |
| 800x600 | 8 ms | 95, 98, 100 | 94, 95, 97 |
| 320x320 | none | 674, 1504, 1772 | 1155, 1258, 1604 |
| 800x600 | none | 1319, 1503, 1548 | 1206, 1438, 1459 |

With the pause the rate is set by the sleep (8.8 ms) and the GPU's fence (under 1 ms, half of the frames), and Rust
and C are alike. Without it the rate follows the load of the Mac (674 was taken at a load of 18). These are frames
drawn and handed to the window; the display server puts about 60 a second on the screen.

Ruled out: the guest's timers (four processes sleeping 8 ms at once each get 8.8 ms), the program's copy and the
present call (under 0.1 ms), and the GPU slowing down (the fence stays under 1 ms in the median). The display
server's frames and QEMU's redraw showed single stalls of some milliseconds, not a change of rate.

### What a user sees

Checked on the Venus QEMU with clicks, on the default 800x600 screen:

| Action | Result |
|---|---|
| "Vulkan Triangle" in the Start menu | its 320x320 window opens and stays |
| the maximize button, and again | 800x550, drawing goes on, the triangle keeps its shape; back to 320x320 |
| the minimize button, then its cell on the top bar | it keeps running and uses no measurable CPU; comes back |
| the close button | the program ends |
| End task in Task Manager | the program ends and its window goes |
| `meo-vulkan` updated to 1.1.0 while it runs | the installer stops the program; started again it runs with the new library |
| the library updated while dependents are installed | allowed for the same ABI; an older version or another ABI is refused |

`vktest` and `tri` are command-line programs (`command-line = yes`,
[packages.md](../packages/packages.md#packageconf-keys)): they have no Start menu entry. The refusal of a library another app
needs names that app.

Seen and not ours to change here: Mesa prints that it cannot make its shader cache, and the sandbox logs the
loader's look for a settings file.

**Not tested:** the composer in the package, amd64 beyond [its own section](#amd64-anv), resizing by dragging the window's edge, a second user, and a
power cut during the library's update with programs installed.

## 6. Window output

`VK_KHR_surface` and `VK_KHR_swapchain` come from a **Vulkan layer of our own** in the package,
`lib/libVkLayer_meoos_wsi.so` (`tools/venus/wsi.c`, MIT), between the loader and the driver. Mesa is not touched
and not built, and the same file serves ANV later. A platform inside Mesa's window-system code would be a patch
to keep up with every Mesa version and, today, a build we cannot make. Arm's
[vulkan-wsi-layer](https://gitlab.freedesktop.org/mesa/vulkan-wsi-layer) was taken as a reference for behaviour
only; no code of it is used.

The layer is implicit: `share/vulkan/implicit_layer.d/`, found through `VK_ADD_IMPLICIT_LAYER_PATH`, which
`meoos_vulkan_env()` sets to the manifest beside the driver's path. It also sets
`VK_LOADER_DISABLE_INST_EXT_FILTER=1`: the loader refuses instance extensions that it does not know, which
`VK_MEOOS_surface` is. `MEOOS_DISABLE_WSI=1` turns the layer off.

### Surfaces

The extension is `VK_MEOOS_surface` (`tools/venus/vk_meoos.h`). The Vulkan loader passes on only instance
functions it knows, so a window is given as a structure of ours, `VkMeoosSurfaceCreateInfoMEOOS { window }`,
chained to `vkCreateHeadlessSurfaceEXT`; `vkCreateMeoosSurfaceMEOOS()` in the header does that. An app enables
`VK_KHR_surface`, `VK_EXT_headless_surface` and `VK_MEOOS_surface`. A headless surface without the structure has
no window: its frames go nowhere.

| Query or event | Answer |
|---|---|
| support | every queue family with graphics, compute or transfer |
| extent | the window's client size; there is no scaling, so it is also the smallest and largest |
| formats | `B8G8R8A8_UNORM` (first) and `B8G8R8A8_SRGB`, both `SRGB_NONLINEAR`. A window holds 0xXXRRGGBB words that the screen shows as sRGB, and the layer copies the bytes as they are: with the sRGB format the GPU encodes while it draws, with UNORM the app writes encoded values itself |
| composite alpha, transform | opaque (the fourth byte is ignored), identity |
| images | 2 or 3; always 3 when they are shown without a copy |
| present modes | `FIFO` and `IMMEDIATE` |
| window resized | `VK_ERROR_OUT_OF_DATE_KHR` from acquire and present |
| window minimized | nothing changes for the app; presents are slowed to 10 a second |
| window closed | `VK_ERROR_SURFACE_LOST_KHR` |

### Presenting

**`FIFO`: without a copy.** Each of the three images is a linear image in memory of its own that is exported as a
dma-buf and attached to the window ([gpu-window-buffers.md](gpu-window-buffers.md)). A present submits no
commands, only the wait for the app's semaphores, takes the sync file of that submission and calls
`win_gpu_present()`: the window shows the image itself once the GPU is done with it. The present first waits for the
answer to the one before, which is the pacing of `FIFO`, and the image that was replaced is free then. Changed parts
are passed on as the damage. Width is rounded up so that a row is a multiple of 64 bytes.

This needs `VK_EXT_external_memory_dma_buf` and host-visible, cached memory from the driver, a linear
image that the format and usage allow, and a window that takes the buffer. Mesa's Venus refuses to say whether an
image without a DRM format modifier can be shared, whatever the handle type; for that driver alone the layer asks for
a buffer and for the plain linear image instead, and then tries; if an image cannot be
made or given to the window, it copies. Without sync files the layer waits for the GPU before it hands the image on. It asks for the extensions itself,
when the app's instance is version 1.1 or newer. If any of it is missing, for `IMMEDIATE`, and with `MEOOS_WSI_COPY=1`,
the image is copied, as follows. If the window stops taking buffers, the swapchain is out of date and the next one copies.

After such a present the window's own pixels (`win_surface()`) do not hold the picture.

**Copied images.** `vkQueuePresentKHR` submits one copy of the image into a host buffer that waits for the app's semaphores, sleeps
on its fence, copies the pixels into the window's shared memory and calls the window's present. No thread is
added and nothing spins. An image is free again when present returns, so acquire only has to wait (and time
out) when the app holds all of them. The layer signals the acquire semaphore and fence with an empty submission;
a lock around the queue submission functions keeps that apart from the app's own use of the queue.

`FIFO` is paced by the frame answers of the system ([frame-timing.md](frame-timing.md)): a present asks to be
told when the frame is on the screen, and the next present waits for that answer, at most 200 ms. The layer asks
for the answer with `win_frame_taken()` (`C3_win_ctl` 24), so the window's events stay the app's; the call
sleeps in the kernel until the answer comes, at most 200 ms, so the layer wakes once per frame and not every
millisecond. Where the
window can have a second buffer, the frame is copied into the one the screen does not read and swapped in, so
**a `FIFO` frame is not shown half drawn**; without one (no memory) it is copied into the window as before. The
screen itself can still tear (same document, section 1). Where the system takes no frame request, and for a
surface without a window, `FIFO` is paced by the clock, one image per 16.7 ms. `IMMEDIATE` does not wait and
writes the one buffer, so it can tear. `MAILBOX` is not offered: a window has a front and a back buffer only,
and while a swap waits for the screen the back is taken, so a frame could not replace the one waiting.

**Changed parts** (`VK_KHR_incremental_present`, offered by the layer, not passed to the driver): with
`VkPresentRegionsKHR` on a present, only those rectangles (cut to the image) are read back from the GPU, copied
into the window and presented (`win_present_rect`, `C3_win_ctl` 11 or the rectangle of the swap). When the frame
goes into the window's second buffer, that buffer still holds the frame before the last one, so the layer copies
the parts of this present and of the one before; after a resize, a dropped buffer or a present without regions
it copies everything. A present without regions changes the whole image, as before.

An app must not also draw into the same window through `win_surface()`.

**Not implemented:** `VK_KHR_get_surface_capabilities2`, the swapchain maintenance, present id and present wait
extensions, images created by the app for a swapchain (device groups). Venus and ANV advertise window-system extensions of
their own: the layer intercepts every surface and swapchain function for its surfaces and hides the driver's
device extensions that it does not implement; the driver's instance extensions and feature bits are to be
looked at when ANV is packaged.

### Checked and measured

`tools/venus/wsitest.c` runs on Venus and compares the window's own pixels, so with copied images: the surface queries, both formats,
acquire with a semaphore, a fence, no timeout and a timeout, changed parts (also over the second buffer and cut
at the edge), `FIFO` against `IMMEDIATE`, a resize with
`oldSwapchain`, two windows in one present, a window closed between two presents and from another thread, and a
headless surface. `pkg-test.py` adds 1000 swapchains one after the other, `kill` while presenting, and what a user
does with `vk-triangle` (maximize, minimize, close, End task).

`wsitest shared` checks the images that are shown without a copy: it makes the window let go of them, which leaves the
last picture in its own pixels. A composer has to run ([gpu-compositor.md](gpu-compositor.md)): without one the kernel
copies the picture there and the test says so. It passes with Venus, on the patched host of
[virtio-gpu.md](virtio-gpu.md#buffers-shared-by-programs). `wsi-host-test.sh` builds the layer on a Linux host and runs
both ways on lavapipe, with the validation layers if they are installed; the test plays the display server.

2026-12-26, copied images, the same Mac and QEMU as [above](#measured), 800x600 screen, App Nap held off; other virtual machines
and compilers ran during every sample, so the rates are rough. Frames a second, three runs of 10 s each:

| Window | Pause between frames | `tri`, the old copy by the app | `vk-triangle`, swapchain |
|---|---|---|---|
| 320x320 | 8 ms | 97, 102, 98 | `IMMEDIATE`: 99, 95, 90 |
| 640x480 | 8 ms | 91, 93, 99 | `IMMEDIATE`: 97, 97, 93 |
| 320x320 | none | 1432, 1218, 859 | `IMMEDIATE`: 1285, 1021, 1599 |
| 640x480 | none | 1427, 1330, 1347 | `IMMEDIATE`: 1520, 831, 1563 |
| 320x320 and 640x480 | | | `FIFO`: 58 or 59 |

| What | Result |
|---|---|
| resident memory of `vk-triangle` | 14.8 MB, as `tri` (14.7 MB); either sometimes reads 8 MB more |
| memory taken in the guest, 1st, 2nd, 3rd program | 5.1, 1.2, 1.1 MB (`tri`: 5.0, 1.1, 1.2) |
| CPU of `vk-triangle` with `FIFO`, one processor = 100 % | 1.2 % at 320x320, 1.5 % maximized, nothing measurable minimized |
| 1000 swapchains | resident 22.5 MB after 510 and after 1010; free memory of the guest unchanged |

**Not tested:** amd64 and ANV; a Vulkan conformance run; an app with more than one queue
or that submits from several threads; resizing by dragging the window's edge; the pixels on the screen (the checks
read the window's memory).

## Licences of what the package ships

| Part | Licence | What shipping it requires |
|---|---|---|
| glibc (`ld-linux`, `libc`, `libm`) | LGPL-2.1-or-later (some files under other free licences) | the licence text and a notice; the **source of exactly this build** (Debian `glibc` 2.44-6, with its patches) offered from the same place as the package, or a written offer valid three years; the user must be able to use a modified version: it is dynamically linked, and root can replace the files in the package folder; no terms that forbid reverse engineering for that |
| Mesa (Venus, later ANV) | MIT, with some files under other permissive licences | keep the copyright and licence texts |
| venus-protocol | MIT | the same |
| Khronos Vulkan loader | Apache-2.0 | licence text, its NOTICE if present, say what was changed (nothing) |
| zlib | zlib | keep the notice in source; a credit is welcome |
| zstd | BSD-3-Clause or GPL-2.0, we take BSD | licence text |
| `libstdc++`, `libgcc_s` (amd64) | GPL-3.0 with the GCC Runtime Library Exception | notice; the exception lets programs link them |
| libdrm (`libdrm.so.2`), with our device discovery | MIT | keep the copyright and licence texts |

The binaries come from Debian packages, so the sources to offer are Debian's source packages of the same
versions. The package's notice names them and the SHA-256 of every library; the script checks the glibc version
against the library. The Debian revisions of the Vulkan loader, zlib and zstd were not recorded when the sysroot was
made: finding them and publishing all sources is a **release task**. This is a reading of the licences, not legal
advice.

## Open

- The release vendor key, where packages and the sources of glibc are published.
- One level of library dependencies, if two copies of glibc become a problem: a library cannot depend on a
  library today.
