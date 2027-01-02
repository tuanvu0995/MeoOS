# virtio-gpu (the screen, and Vulkan through Venus)

The kernel drives a virtio-gpu for two things: it shows the desktop on it (ARM64 `virt` and amd64 `q35`), and
on ARM64 it can run Vulkan commands on the host's GPU through [Venus](https://docs.mesa3d.org/drivers/venus.html). On an Apple
Silicon Mac the path is MeoOS → virtio-gpu → virglrenderer → MoltenVK → Metal.

The CPU still draws everything; the screen part of the driver only moves finished pixels. There is no
user-space interface and no Vulkan driver in MeoOS yet. The device is optional: without it the desktop is on
ramfb as before.

## The screen

Start QEMU with the GPU instead of ramfb, on any QEMU. On ARM64:

```sh
make SOC=qemu-virt qemu QEMU_SCREEN="-device virtio-gpu-pci"
```

`drivers/vgpu_display.c` is a backend of the [display interface](display-interface.md):

- one 2D resource of screen size (`GUI_W` x `GUI_H`) on scanout 0, backed by a buffer in guest memory
  (`screen_alloc()`: contiguous pages, [kernel.md](../kernel/overview.md#memory));
- `present()` copies the rectangles into that buffer, notes them and returns (`DISPLAY_CAP_ASYNC`). The
  kernel task `scanout` then sends `TRANSFER_TO_HOST_2D` for each rectangle and one `RESOURCE_FLUSH` for the
  box around them all, and waits for the device. One, because a host may redraw its whole window for every
  flush: QEMU's Cocoa display with GL reads the full frame back each time, several milliseconds at 1920x1080. The display server therefore never waits while it holds its lock. What it
  presents while `scanout` is busy is merged into a list of at most 16 rectangles (more become their
  bounding box), so nothing queues up without bound. Nothing runs while nothing changes;
- the pointer is the device's hardware cursor, through the cursor queue: a pointer move composes and copies
  nothing. `cursor_move()` only notes the position; `scanout` sends it. A screendump of the QEMU monitor
  does not contain the cursor.

It comes before ramfb in the order of backends, so with both devices the desktop is on the GPU.

When something goes wrong:

- **A slow device** (a busy or stopped host) is waited for. After 5 s the log says so once (not for a fence, which may take as long as the
  GPU's work), and the screen
  goes on when the answer arrives. A command's pages are not touched until it is answered; a task that is
  ended meanwhile leaves the command with the device and the slot comes back with the answer.
- **A device that is silent before the first frame** is given up after 15 s. If that happens while the screen
  or the pointer is set up, ramfb is used where it is there.
- **A refused frame** (transfer or flush) is followed by the whole screen again, up to 3 times in a row; after
  that with each change, until the whole screen got through. Refusals are logged at most once a second.
- **A device that is stuck for good** freezes the screen. `gpu test` can still be ended (Ctrl-C): it stops
  waiting after 5 s, and the pages of its command stay untouched until the device answers.
- **A cursor command that does not fit** in the cursor queue within 100 ms is repeated, so the pointer image is
  not lost.

## Parts

| File | Content |
|---|---|
| `drivers/vgpu.c`, `drivers/vgpu.h` | the driver: feature negotiation, capability sets, contexts, host-visible blobs, fenced submission; the `gpu` command |
| `drivers/vgpu_queue.c` | the control queue: several commands in flight, with and without waiting |
| `drivers/vgpu_display.c`, `drivers/vgpu_core.h` | the screen: 2D resource, scanout, hardware cursor; and the part of the driver it shares with `vgpu.c` |
| `drivers/vgpu_test.c` | the self test |
| `drivers/bus/virtio_pci.c` | the transport; also finds the shared memory region |
| `soc/qemu-virt/pci_host.c` | the PCIe host, from the device tree |

## Design

- **Two transports in one kernel.** Disk, network, input and entropy stay virtio-mmio devices. The GPU must
  be a PCI device, because its host-visible memory is a PCI shared memory region. Each transport is a table
  of functions (`struct virtio_transport` in `drivers/virtio.h`); `virtio_find()` looks on the machine's
  primary transport and `virtio_find_pci()` on PCI.
- **Features.** The screen needs none. 3D needs `VIRGL`, `RESOURCE_BLOB` and `CONTEXT_INIT`; `BLOB_ALIGNMENT` is taken when
  offered. Blob sizes are rounded up to at least 16 KB, the page size of Apple Silicon hosts.
- **Commands.** Up to 16 in flight on the control queue, each in a slot with its own request and response page
  (128 KB in all, only with a GPU) and two of the 32 descriptors. A waiting caller sleeps until the interrupt
  (PCI INTx). A task cannot be ended while it builds or waits for a command (`task_nokill_enter()`): a kill
  that arrives is carried out after the answer. See "The control queue" below.
- **Blobs** are `HOST3D` blobs with blob id 0: host shared memory with no Vulkan allocation behind it. Each
  the host-visible window is given out in units of the blob alignment
  (16 KB), one bit each. A blob that is not mappable takes no room in it.
- **Cacheability.** The host's memory is cached, so the guest must map it as normal cacheable memory, not as
  device memory. `arch_map_io(..., IO_CACHED)` does that on arm64: the first gigabyte is mapped in 2 MB
  blocks (`l2_io_table` in `arch/arm64/start.S`), a table all address spaces share.
- **Fences** use the context's timeline 0, which the renderer signals as soon as it has consumed the commands.
  Waiting for GPU work to finish needs a queue timeline (**Planned**, with queues).

## The control queue

The device reads the queue in order but answers a fenced command only when its fence has signalled, and goes on
with the commands behind it. 3D work is the only fenced command, so the screen and everything short are
answered while GPU work is still running.

```mermaid
flowchart LR
    s["scanout task, 3D set-up"] -- "vgpu_cmd_exchange" --> q["slots (16)<br/>fenced: at most 12"]
    a["vgpu_submit, vgpu_submit_async"] -- "SUBMIT_3D with a fence" --> q
    q --> d["device"]
    d -- "answers, in any order" --> p["vgpu_poll (interrupt)"]
    p -- "sem_post" --> w["the waiting task"]
    p -- "done(arg, ok)" --> c["submitted without waiting"]
```

```mermaid
stateDiagram-v2
    [*] --> FREE
    FREE --> BUILDING: vgpu_cmd_begin
    BUILDING --> SENT: vgpu_cmd_exchange
    BUILDING --> ASYNC: vgpu_cmd_send
    BUILDING --> FREE: vgpu_cmd_end
    SENT --> ANSWERED: answer
    ANSWERED --> BUILDING: the waiter wakes
    SENT --> ORPHAN: the waiter is ended, the device slow
    ASYNC --> FREE: answer, done()
    ORPHAN --> FREE: answer
```

- **Reserved slots.** Fenced commands take at most `VGPU_FENCES_MAX` (12) of the slots; a further submission
  waits for one of them to finish. Four stay free for commands without a fence.
- **Without waiting.** `vgpu_submit_async()` returns once the commands are queued and calls `done(arg, ok)`
  once, with interrupts masked. It takes a timeline (`ring_idx`) of the context. Submissions on one timeline
  finish in order; fence ids rise in the order of the queue. Wait for a context's submissions before the
  context is destroyed. No user of it exists yet besides the self test.

## Running it

**Measuring anything in such a QEMU on a Mac:** hold off App Nap first, or a window that is not in front gets its
timers delayed ([vulkan-package.md](vulkan-package.md#frames-a-second)).

Stock QEMU on macOS has no Venus. You need, built outside this repository:

- QEMU with virtio-gpu `venus=true` support for macOS (HVF and the Cocoa display with OpenGL ES),
- virglrenderer with the Venus renderer,
- MoltenVK and the Vulkan loader.

It was tested with QEMU 11.2.50 and virglrenderer 1.3.0 from the macOS forks of their maintainer
(`gitlab.com/milesbuckton/qemu` at `e9c0824d`, `gitlab.freedesktop.org/miles.buckton/virglrenderer` at
`e7377ce`) and MoltenVK 1.4.2. These forks are not upstream and may be rebased.

```sh
make SOC=qemu-virt BUILD=build-vulkan qemu-venus \
    VENUS_QEMU=<path>/bin/qemu-system-aarch64 \
    VENUS_LIBS=<directory of libvulkan.dylib> \
    VENUS_ICD=<path>/MoltenVK_icd.json
```

`VENUS_DISPLAY` defaults to `cocoa,gl=es`. The GPU is added as
`-device virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true` and there is no ramfb: one window, showing the
desktop. `hostmem` is at most 256M: the guest reaches PCI memory below 1 GB only. QEMU prints
`Failed to create sync opengl context` once; Vulkan works. (With ramfb added **before** the GPU, QEMU stops
with an assertion: virglrenderer needs the first console.)

### Buffers shared by programs

For windows that show a program's buffer without a copy ([gpu-window-buffers.md](gpu-window-buffers.md)) the program's
Vulkan context has to give memory to the composer's. virglrenderer on macOS does not offer that as it is: apply
`tools/venus/virglrenderer-dma-buf.patch` to the version above, install it in a directory of its own and start QEMU with
that library. Without it everything works, with copies.

The patch also offers DRM format modifiers, of which there is one, `LINEAR`: Mesa's GBM and Zink share images only with
them (`gbm_bo_create(LINEAR)`, `eglCreateImage()` of a dma-buf). The host's driver has to draw into linear images for
that. MoltenVK does, but Zink does not start on it (no `nullDescriptor`). KosmicKrisp runs Zink and refuses such images,
so a test host for OpenGL without copies needs a KosmicKrisp built with `tools/venus/kosmickrisp-linear-render.patch`
(Mesa 26.3.2). **Not tried:** input attachments on a linear image, the reason for its refusal. The patches are for test
hosts on macOS only.

The make targets start every ARM64 machine with `-M virt,highmem-ecam=off`, so that the kernel can reach PCI
configuration space. On a hand-written QEMU command line without it, the boot log has one extra line
(`[pci] configuration space ... is out of reach`); nothing else changes, and no GPU is found.

## Self test

`gpu test` (root) runs it; nothing runs by itself at boot, so it does not compete with the desktop for the
device. `gpu` alone shows the state. A kill (Ctrl-C) waits for the test to end, so that it leaves nothing
behind on the device, unless the device is stuck.

The first two lines are from the boot log, the rest from the test:

```
[gpu] virtio-gpu: features 0x39, interrupt
[gpu] 3D: 3 capsets, blob alignment 16384, 256 MB host-visible at 0x20000000
[gpu] test ok  : Venus capset: wire format 1, Vulkan XML 1.4.357
[gpu] test ok  : Venus context 1
[gpu] test ok  : blob 3: 16384 bytes at window offset 0x0
[gpu] test ok  : blob reads back what was written
[gpu] test ok  : commands submitted, fence signalled
[gpu] test ok  : host wrote the reply into the blob: Vulkan 1.4.370
[gpu] test ok  : 36 submissions without waiting, all fences signalled
[gpu] self test passed
```

The reply step is the one that matters: a Venus command (`vkEnumerateInstanceVersion`) makes the host write its
answer into the blob, and the guest reads it. The last step sends more submissions than there are slots for
them, with other commands in between. The test then unmaps and destroys what it made.

## Tested and not tested

Tested on an Apple M2 Pro with HVF (GICv3), two processors:

- 3D: `gpu test` alone and 200 times ended by Ctrl-C while it ran in a pipeline; the device stayed usable.
- The screen: boot with ramfb alone, with virtio-gpu alone and with both; the desktop, the notification panel,
  the lock screen and unlocking (screendumps); a window dragged while QEMU was stopped for 6 s again and again.
- Faults made with a temporarily changed build: a command answered after 8 s (waited for, the screen goes on),
  a dropped cursor upload (repeated) and a refused frame (the whole screen sent again).
- The control queue, 4 processors: `gpu test` again and again and interrupted by Ctrl-C at random moments;
  with a temporarily changed build that held every fence back for 8 s, the screen's flushes were still answered
  while all 12 fenced slots were taken.
- amd64 (`q35`, TCG): boot with virtio-gpu as the only display, sign-in and the desktop.

Not tested: 3D under TCG or on a Linux host, polled completion, blobs that are alive at the same time, a
device that never answers, a fence on a queue timeline (`ring_idx` above 0), the hardware pointer by eye (a screendump does not contain it), long runs,
performance.

## Limits and what is next

4064 bytes of commands per submission, 16 commands in flight (12 fenced), 256 MB window. 3D is used on ARM64
`virt` only: the amd64 port has not run it.

**Planned**, for the screen: vsync and page flipping (today a flush may show a frame that is half
transferred); resetting a device that never answers again
(today the screen keeps its last picture and everything that uses the GPU waits).

Programs reach 3D through `/dev/gpu0` ([gpu-device.md](gpu-device.md)). **Planned:** guest-memory blobs, fences on
queue timelines and showing a program's frames through the display interface.
