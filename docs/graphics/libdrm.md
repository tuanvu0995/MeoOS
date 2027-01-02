# libdrm

`libdrm.so.2` is the library between Mesa (Vulkan, EGL, GBM) or a browser and `/dev/gpu0`. MeoOS has upstream's:
release 2.4.125, unmodified, in `third_party/libdrm`. Only the way it finds the device is ours. One library serves
every GPU; it is in the package `meo-vulkan` ([vulkan-package.md](vulkan-package.md)).

```mermaid
flowchart LR
    mesa["Mesa: Venus, ANV, Zink,<br/>EGL, GBM"] --> drm
    web["WebKit"] --> drm
    subgraph drm["libdrm.so.2"]
        up["upstream's calls<br/>(third_party/libdrm)"]
        find["finding the device<br/>(sdk/tools/libdrm/libdrm.c)"]
    end
    up -- "ioctl" --> core["GPU core (proc/gpu.c)"]
    find -- "fstat, DRM_IOCTL_MEOOS_DEVICE" --> core
```

## What programs get

The device is a **render node**, like `/dev/dri/renderD128` on Linux.

| Part | State |
|---|---|
| Finding the device: `drmGetDevices2`, `drmGetDevice2`, `drmGetDeviceFromDevId`, `drmDevicesEqual`, names and node types, `drmOpenRender`, `drmOpenWithType` | there. One device, `/dev/gpu0`, number 226:128; on PCI with its address and ids for an Intel GPU, a platform device for virtio-gpu |
| Driver name and capabilities | there |
| Buffers as descriptors (PRIME), closing handles | there |
| Syncobjs, binary and timeline; sync files (`libsync.h`) | there where the driver offers them: Intel does, virtio-gpu does not and Venus does without |
| Names of formats and modifiers, hash and list helpers | there |
| Display modes (`drmMode*`), being the display's master, waiting for a vertical blank | the functions are there, the kernel answers `EACCES`: the screen belongs to the system's compositor, as on Linux to the one program that opened the primary node |
| `drmSyncobjEventfd` | the function is there, the kernel answers `ENOTTY` (**Planned** when something needs it; Linux's compositors do) |
| Calls of the old interface (AGP, drawables, contexts, `drmOpen` by bus id) | the functions are there and fail, as with any driver of today |
| The helper libraries `libdrm_intel`, `libdrm_amdgpu` and the like | not built: ANV and Venus do not use them |

A program that looks for files below `/dev/dri` or `/sys` itself, past libdrm, does not find them.

## How the device is found

Upstream walks `/dev/dri` and reads `/sys/dev/char/226:128/device`. `sdk/tools/libdrm/libdrm.c` takes upstream's source
in as it is, gives the functions that do so another name, and defines them anew; the linker leaves the renamed ones
out (`libdrm.map` exports `drm*` only). So an update is a copy of files, not a patch to carry.

- A descriptor is the GPU's if `fstat()` says it is a character device 226:128. The kernel keeps that number with the
  device file (`include/devfile.h`).
- Where the device is, the kernel says with `DRM_IOCTL_MEOOS_DEVICE` (`sdk/include/gpu_abi.h`), from what the driver named
  (`struct gpu_driver.pci`). The answer cannot change, so a process asks once.
- A process without the `gpu` permission gets an empty list of devices.

## Speed

The library adds one function call to a system call. It is built so that its calls to itself are direct
(`-Bsymbolic`, `-fno-semantic-interposition`) and bound at the start. The time is in the kernel; `gpubench` (test
builds, `user/tests/gpubench.c`) measures it. What was done there on 2027-01-01:

- **Waiting and asking:** a wait for what has signalled already returns without becoming a waiter, and a call that
  names up to 8 syncobjs allocates no memory (`struct set` in `proc/gpu_sync.c`).
- **Handles:** a search ends at the highest handle in use and begins at the lowest free one, not at the ends of the
  tables of 1024 and 4096.

ARM64 in QEMU on an M2 Mac (HVF), `gpubench 20000`, nanoseconds a call, the better of two runs. Differences under
about 5% are noise:

| Call | Before | After |
|---|---|---|
| wait for 1 signalled syncobj | 491 | 377 |
| wait for 4 signalled syncobjs | 796 | 411 |
| query of 1 syncobj | 388 | 289 |
| export a buffer and close the descriptor | 454 | 455 |
| import a buffer, 200 others open | 316 | 318 |
| import a buffer | 201 | 197 |
| syncobj create and destroy | 409 | 426 |
| sync file export and close | 464 | 457 |

Creating a syncobj with 200 others open gave 1376 before, and 407 and 1311 in the two runs after: not settled.

## Building and checking

| File | What |
|---|---|
| `sdk/tools/libdrm/build.sh` | builds the library with a given compiler; `tools/venus/package.py` does the same with clang |
| `sdk/tools/libdrm/check.sh` | builds it and compares what it exports with upstream's list |
| `sdk/tools/libdrm/drmtest.c` | the test on MeoOS, in the package `drmtest`: what Mesa's loader, EGL, GBM and WebKit ask, and the calls of a frame. Runs on Venus and on the fake GPU of `tests/kmod/fakegpu/share.c` |
