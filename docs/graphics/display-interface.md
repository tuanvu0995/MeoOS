# Display interface (struct display)

One interface between the display server and whatever puts pixels on the screen: a plain framebuffer
(QEMU ramfb, a framebuffer the firmware set up), virtio-gpu, or a native GPU driver. The display server
never touches display hardware and a display driver never draws: the server hands over finished pixels and
says which rectangles changed. The boot, shutdown and panic screens (`gui/splash.c`) use the same display
([boot-screen.md](../ui/boot-screen.md)).

Header: [`sdk/include/display.h`](../../sdk/include/display.h). Implementation of the shared parts:
`drivers/display_core.c`. Backends: `drivers/display.c` (ramfb), `drivers/vgpu_display.c` (virtio-gpu),
`drivers/video/bootfb.c` (boot loader's framebuffer), `drivers/intel/` (Intel integrated graphics, never run
on hardware: [intel-gpu-design.md](intel-gpu-design.md)). Host tests: `tests/host/display_test.c`,
`igd_test.c`, `glue_test.c`.

## Model

- The display server owns a persistent back buffer. As the last step of a frame it calls
  `present(src, src_pitch, rects, n)` with the rectangles that changed. The backend copies them to the
  screen, or to its own second buffer and flips. The server never sees the backend's buffers; there is no
  buffer acquire or buffer age in the interface.
- There is one screen. Pixels are 32-bit `0xXXRRGGBB` (`DISPLAY_XRGB8888`, the format of `sdk/include/gfx.h`).
  The mode is fixed while the display is open.
- Calls come from the display server task and from `gui/splash.c`, which draws before multitasking, from its
  own task when boot stalls, and at shutdown. A lock (`splash_screen_lock`) keeps the two from using the screen
  at once. None may be called from an interrupt handler; the panic screen calls nothing here and draws on
  `mode.front`.

## Contract

`display_open(want_w, want_h)` returns the display or NULL if there is none. `want_w x want_h` matters only
to a backend that sets the mode itself (virtio-gpu, ramfb); elsewhere the mode is what the hardware has and the caller
reads it from `->mode`.

`display_open_early(want_w, want_h)` is the same before multitasking, for the boot screen
([boot-screen.md](../ui/boot-screen.md)): it tries only ramfb and the boot loader's framebuffer, which need no tasks,
and returns NULL if a virtio-gpu is present. The display server gets the display from `splash_display()`, which
calls `display_open_native(early)` once for a display opened early: a native driver takes over the screen in the
same mode, else the early one stays.

| Member | Contract |
|---|---|
| `mode.width`, `mode.height` | visible pixels |
| `mode.pitch` | bytes per row of `front`: at least `width * 4` and a multiple of 4 |
| `mode.format` | the format `present()` takes: always `DISPLAY_XRGB8888` |
| `mode.refresh_mhz` | refresh rate in 1/1000 Hz, 0 if unknown |
| `mode.front` | the visible buffer if the CPU may draw into it directly, else NULL. A shortcut for simple callers; new code uses `present()` |
| `present(src, src_pitch, rects, n)` | shows the pixels of `src`, a full-screen image, inside the rectangles. A rectangle is `struct display_rect { x0, y0, x1, y1 }`, half-open (`x0 <= x < x1`, `y0 <= y < y1`). Rectangles may overlap, come in any order and are clipped to the screen. `n == 0` or `rects == NULL` means the whole screen. `src` may be changed as soon as the call returns |
| `mark()`, `presented(mark, &when, wake)` | optional: for a present that returns before the frame is out. `mark()` numbers the last present; `presented()` says whether it is on the screen and since when, else calls `wake()` once when it is |
| `try_present(src, src_pitch, rects, n, wake)` | optional: `present()` without ever waiting. If the device is busy nothing is done, false, and `wake()` is called once when it can be |
| `buffer_age()` | optional, for a display that flips: how old the picture in the buffer of the next `try_present()` is. 0: pass the whole screen; 1: this frame's rectangles; k: also those of the k - 1 presents before it. The driver keeps no damage |
| `draw_begin(&age, wake)`, `draw_end()` | optional: `try_present()` for a caller that copies by itself. Every non-NULL `draw_begin()` must be followed by `draw_end()`; only the display server's task calls them |
| `wait_vsync(timeout_ms)` | sleeps until the next vertical blank or until the timeout has passed; returns true for a vertical blank. NULL when the backend has none: the caller then paces frames with its own timer |
| `cursor_set(argb, w, h, hot_x, hot_y)` | sets the hardware cursor image: at most 64 x 64 pixels of `0xAARRGGBB`, not premultiplied (the backend converts); `(hot_x, hot_y)` is the pixel that points |
| `cursor_move(x, y)` | takes the screen position of the hot spot and shows the cursor. It may be called at input rate, any number of times per frame and with no `present()` in between: each call takes effect by itself at the next vertical blank |
| `cursor_hide()` | hides the hardware cursor |
| `present_buffer(buffer, rects, n)` | optional (virtio-gpu): shows the rectangles of a full-screen image in physically contiguous memory the device can read, without a CPU copy, and returns when they are on the screen. The device reads `buffer` until the next such call, `release_buffer()` or `present()`; after `present()` the whole screen must be presented. For a frame composed on the GPU ([gpu-compositor.md](gpu-compositor.md)) |
| `release_buffer()` | stops reading any such buffer, or one of `flip_pages()`; false: the device did not answer and may still read it |
| `flip_pages(image, changed, n, wake)`, `flip_done(wake)`, `forget_pages(obj)` | optional, all or none, no driver in the tree yet: shows a full-screen image in scattered pages by a page flip, without a copy and without waiting. 1: taken; 0: a flip is still pending, `wake()` once it is not; -1: refused, copy instead. `flip_done()`: the last one is on the screen and the buffer before is free; else `wake()` once it is. The driver may keep at least three buffers mapped by `obj` until `forget_pages()`; false there: the memory must never be freed ([gpu-window-buffers.md](gpu-window-buffers.md#to-the-screen)) |
| `buffer_age()` | optional, for a display that flips between buffers of its own: the age of the buffer the next `try_present()` writes into. 0 unknown, the whole screen is passed; 1 it holds everything; k the rectangles of the k - 1 presents before go along. Without it: 1. The server and the composer's copy remember 4 presents (`gui/screencopy.c`); an older age is the whole screen. The server asks in every mode (`dh_with_missed()`), also with a layer per window: a present that left the age out would leave a picture two frames old, such as a window's content beside the lock screen |
| `draw_begin(&age, wake)`, `draw_end()` | optional, both or neither: the buffer to draw into (`mode.pitch` bytes a row, XRGB, **write only**) for a caller that copies by itself, the composer's frames from scattered pages. NULL: a flip is pending, `wake()` once it is not. Every buffer given is followed by `draw_end()`, which puts it on the screen and counts as one present. Display server task only |

The three `cursor_*` members are NULL unless `DISPLAY_CAP_HW_CURSOR` is set.

| Capability (`caps`) | Meaning |
|---|---|
| `DISPLAY_CAP_VSYNC` | `wait_vsync()` follows the real vertical blank |
| `DISPLAY_CAP_ASYNC` | `present()` returns before the frame is visible (it shows at the next vertical blank). Without it the pixels are on the screen when `present()` returns |
| `DISPLAY_CAP_HW_CURSOR` | the `cursor_*` calls work: the display server must not draw a software cursor |

## Backends

`display_open()` tries the backends in a fixed order and returns the first that starts. A native driver registers
itself (`display_native_register()`), since it may be a module; it is asked when the display server starts, after the
modules are loaded. When it faults, its calls do nothing from then on. The interface refers to the others
weakly: a platform links the ones it has (`SOC_SRCS` in its `soc.mk`, or a file in `drivers/`), and those
that are not in the image are skipped.

| Order | Function | Backend | In the tree |
|---|---|---|---|
| 1 | the registered one: `intel_igd_open()` | native Intel integrated graphics, `drivers/intel/`; declines unless the firmware lit the screen on that GPU | yes, on amd64 with `IGD=1` |
| 2 | `vgpu_display_open(w, h)` | virtio-gpu, `drivers/vgpu_display.c` ([virtio-gpu.md](virtio-gpu.md)) | yes |
| 3 | `ramfb_display_open(w, h)` | QEMU ramfb, `drivers/display.c` | yes |
| 4 | `bootfb_display_open()` | the framebuffer the boot loader handed over, `drivers/video/bootfb.c` | yes, linked by no platform yet |

What the backends in the tree offer:

| Backend | `front` | vsync | async | hardware cursor |
|---|---|---|---|---|
| virtio-gpu | NULL | no | yes | yes, if the device's cursor queue starts |
| ramfb | the buffer | no | no | no |
| plain framebuffer, XRGB | the buffer | no | no | no |
| plain framebuffer, XBGR | NULL | no | no | no |
| intel-igd, one buffer | the buffer | yes | no | with `IGD_USE_CURSOR` |
| intel-igd, page flips (on request) | the firmware's buffer, shown again for a fault | yes | through `try_present()` | with `IGD_USE_CURSOR` |

## For backend authors

- A backend for a linear framebuffer somebody else set up fills a `struct display_fb_info` and returns
  `display_fb_open(&info, name)`. `present()` then copies the rectangles into the framebuffer; with
  `DISPLAY_XBGR8888` red and blue change places while copying and `front` is NULL. There is one instance.
  `display_fb_open()` returns NULL for a description it cannot use (no base, a size of 0, a pitch below
  `width * 4` or not a multiple of 4, another format).
- A backend with its own buffers fills its own `struct display` and may use `display_copy_rects()` for the
  copy; it clips the rectangles and treats `n == 0` as the whole screen.
- A new backend gets a line in the order above, a weak declaration in `drivers/display_core.c` and a
  prototype in `sdk/include/display.h`.
- `drivers/display_core.c` touches no hardware, so it also builds on the build machine for the host test.

## The display server today

`gui/compositor.c` gets the display at start from `splash_display()`, takes the screen size from `mode` and
reaches the screen only through `present()` and, where there is one, the hardware cursor. `present()` is called
once per frame with the list of changed rectangles, and between frames when only the pointer or the
notification overlay changed. The server never draws on `mode.front` and does not call `wait_vsync()`: frames
are paced by its own timer. `gui/splash.c` draws on `mode.front` where there is one, else into a buffer of its
own that it `present()`s; at shutdown it also calls `cursor_hide()`.

## Test

```
make -C tests/host OUT=$PWD/build-hosttests
```

`display_test` checks the rectangle copy (overlap, clipping, empty and outside rectangles, a larger
destination pitch), what `display_fb_open()` rejects, both framebuffer formats and `display_open()` with no
backend linked. `igd_test` runs the Intel driver's core against a register mock, `glue_test` its kernel files and
the boot framebuffer backend; `make -C tests/host check-kernel` compiles them with the cross compilers. On macOS the host compiler may need `SDKROOT` set:
`SDKROOT=$(xcrun --sdk macosx --show-sdk-path) make -C tests/host OUT=$PWD/build-hosttests`.
