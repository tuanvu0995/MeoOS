# Windows that show GPU buffers

A program that draws with the GPU hands its window the buffer it drew into. Nobody copies the pixels: the composer
([gpu-compositor.md](gpu-compositor.md)) reads them where they are, and on a screen that can flip to any pages the
composer's own picture is scanned out where it is, too. Without a composer, or when something is drawn by the CPU,
the kernel copies out of the same buffer.

**State.** Built: the window interface, both ways of drawing, the composer, the flip and the Vulkan window layer.
Checked in QEMU with a fake GPU driver, on a host, and with Venus on a Mac ([Tests](#tests)), where the host needs a
patched virglrenderer ([virtio-gpu.md](virtio-gpu.md#buffers-shared-by-programs)). **Not run yet:** on a real GPU;
no display driver in the tree has the flip (`flip_pages()`, [display-interface.md](display-interface.md)).

```mermaid
sequenceDiagram
    participant A as app (Vulkan layer)
    participant S as display server (gui/gpuwin.c)
    participant C as composer
    participant D as screen
    A->>S: win_gpu_attach(dma-buf) once per buffer
    A->>A: submit the drawing, get its sync file
    A->>S: win_gpu_present(slot, sync file, place, changed)
    Note over S: the frame before stays until the fence signals
    S->>C: a layer that names the buffer
    C->>C: first time: import it (COMPOSE_BUFFER)
    C->>D: one picture of all layers, flip or copy
    S->>A: WIN_EV_FRAME: every other buffer is free again
```

## Interface

`sdk/include/win.h` is the reference; the calls are `C3_win_ctl` 26 to 28. The process must be allowed to use the GPU.

| Call | Meaning |
|---|---|
| `win_gpu_attach(id, &buffer)` | gives the window a dma-buf: its slot. Up to `WIN_GPU_SLOTS` (4) |
| `win_gpu_present(id, &frame)` | shows a slot once `fence_fd` has signalled; never waits. Returns the serial of the answer, as `win_request_frame()` |
| `win_gpu_detach(id, slot)` | lets go of one slot, or of all with -1 |

- **Buffer:** linear, `XRGB8888`, a stride that is a multiple of 64 bytes, pages the CPU may read write-back (the
  CPU path reads them). Anything else is refused with `-EOPNOTSUPP`, and the program draws into `win_surface()`.
- **Place:** the picture lies on the window's own pixels, 1:1, at a place of the program's choice, all inside the
  window. Up to 4 `cover` rectangles name parts where the window's own pixels stay on top: a browser keeps its
  toolbar or a menu over the page this way.
- **Under the picture** the window's own pixels are undefined. Before the picture leaves a place, draw it again.
- **Whose buffer is it?** After the answer to a present, every slot but the presented one is the program's. After
  `WIN_FRAME_NOT_SHOWN` (hidden window, failed fence) either of the last two may be in use: draw into neither until
  the next answer. Three buffers let a program draw while one is shown and one waits.
- **A resize** lets go of every slot. So does the end of the window or of its process.
- A window has either these buffers or a second buffer (`win_buffer_add()`), not both.

## Waiting for the GPU

The fence is a sync file ([gpu-device.md](gpu-device.md#syncobjs-and-sync-files)). The display server never waits for
it: a signal wakes its task (`win_gpu_signalled()`), which looks at the frames that wait. Until then the frame before
stays on the screen, whole. A fence that fails answers the frame with `NOT_SHOWN` and the picture before stays. A
GPU that hangs is given up by its driver, which ends every fence, so a frame cannot wait for ever.

## Who reads the buffer

| Drawn by | How |
|---|---|
| the composer, `composer mode windows` | the window is two or more layers: its own pixels, the picture, then the covers. `struct compose_frame` lists every live buffer with an id that is never used again; `COMPOSE_BUFFER` gives the composer a read-only descriptor, which it imports once. The kernel keeps a reference while a frame that names the buffer is out |
| the kernel's CPU path | `gpuwin_pull()` copies the changed part into the window's own pixels, then draws as ever: no composer, `mode scene`, a composer that refuses the buffer (`COMPOSE_REFUSE`), screenshots, window transitions |
| nobody | lock screen and prompts of the system: the composer has no layers and no buffers then, as for every other window |

A composer may ask with `COMPOSE_WAIT` only, as before: it is never given such a layer and the kernel copies.

## To the screen

With `flip_pages()` in the display the composer's output buffer itself is scanned out: `composer_show()` flips to it,
and the buffer before belongs to the composer again once `flip_done()` says so. The display driver may keep up to
three of them mapped; `forget_pages()` ends that. A display that refuses once is not asked again until the next
composer, and the frame is copied as described in
[gpu-compositor.md](gpu-compositor.md#a-screen-that-cannot-read-the-buffer).

**Planned:** a full-screen program's buffer scanned out without the composer.

## Programs that use Vulkan

They do nothing: the window layer of `meo-vulkan` gives the images of a `FIFO` swapchain to the window this way
([vulkan-package.md](vulkan-package.md#presenting)).

## Tests

- `tests/host/gpuwin_test.c`: sizes and overflows, slots, fences that signal, wait and fail, covers, the copy.
- `tools/gpu-window-test.py <build>`: a fake driver with dma-buf and fences (`tests/kmod/fakegpu/share.c`), a program
  (`user/tests/gpuwintest.c`) and a composer on the CPU (`user/tests/composetest.c`). Looks at pixels of the screen for
  each step: kernel draws, composer draws, composer draws and the screen flips. Also that the lock screen hides the
  picture, that no buffer is left at the end, that a late fence keeps the frame before, and that the composer does
  not gather mappings while a window of the CPU swaps its two buffers.
- `tools/venus/wsi-host-test.sh`: the Vulkan window layer on a Linux host with lavapipe, the test playing the display
  server; with shared and with copied images.
- `wsitest shared` ([vulkan-package.md](vulkan-package.md#checked-and-measured)): the layer on MeoOS, with Venus.
