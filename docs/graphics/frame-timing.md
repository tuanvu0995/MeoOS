# Frame timing: "shown" events and tear-free windows (design)

**Status: written, not yet built or run.** Nothing here has been measured.

An app cannot learn when what it presented reached the screen. Animations, Video and the Vulkan layer pace
themselves by the clock instead, and an app that draws while the display server composes can be shown half
drawn. This design has two changes: **A**, a "frame shown" event, and **B**, an optional second window buffer.

## 1. What exists

- `win_present()` / `win_present_rect()` only note a rectangle. The server loop looks every 8 ms (`POLL_MS`) and
  draws at most one frame per refresh period ([compositor-perf.md](compositor-perf.md), "App present contract").
- A window has **one** pixel buffer, shared by the app and the server.
- **A window can tear today.** The app writes without a lock, on another core or between two instructions of
  the server. The server reads the buffer when it composes it into its scene (`draw_window`), when it compares it
  with the scene (`damage_changed`), when it copies it into the composer's window room (`picture_sync`), and for
  thumbnails and resizes. A frame that reads during a write holds part old and part new content, until the next
  present repairs it. meokit's `publish()` narrows the window to one copy of the changed rows; it does not close it.
  Screenshots read the scene, not window buffers.
- **The screen can tear too**, after composing: a plain framebuffer is written while it is scanned out, and
  neither change below touches that. virtio-gpu did the same, `present()` copying a new frame into memory QEMU
  could be transferring from; the two now exclude each other (`g.pixels` in
  `vgpu_display.c`). The server never waits for that: `try_present()` does nothing while a transfer reads, the
  server keeps the damage and presents when the driver wakes it. After 500 ms of one transfer the device is taken
  to have stopped, and the frame is copied anyway, as before.
  `present_buffer()` (the GPU composer) flushes before it returns and was never affected. Its transfer reads the
  composer's buffer, so it takes no `g.pixels`: it must not wait while the composer holds its lock, which the
  display server takes for every frame.

## 2. A: the "frame shown" event

### Interface

A new `win_ctl` operation presents a rectangle **and** asks to be told. It returns a serial number that grows
per window. At most **one request is outstanding per window**; a second one fails with "busy". The answer is one
event, `WIN_EV_FRAME`, read with `win_wait()` / `win_poll()` like any other, in the existing `struct win_event`:

| Field | Content |
|---|---|
| `key` | serial of the present |
| `ch`, `y` | time shown, `CLOCK_MONOTONIC` in microseconds (low, high 32 bits) |
| `x` | refresh period in microseconds (16667 where the display does not know it) |
| `down` | exactly one of `MEASURED`, `ESTIMATED`, `NOT_SHOWN` (section 4) |
| `button`, `mods` | change B only: the free buffer and the age of its content |

The answer is **not stored in the event queue**. The window keeps it in a field of its own, so it never takes
room from keys and buttons. `win_wait()` hands it out when the queue is empty, and also before the next queued
event once 8 events have gone past it or 16 ms have passed, so steady pointer movement or key repeat cannot hold
it back. No queued event is ever dropped for it. `win_wait_any`, `win_pending` (the descriptor of `win_fd`) and
the waiter wake-up count it; the key auto-repeat check does not.

A process restricted to the player level ([sandbox-design.md](../security/sandbox-design.md)) may already call
`win_present`, `win_wait` and `win_ctl`; the new operation is added to `player_win_op()` in `proc/restrict.c`.
No new system call and no new descriptor.

### When the answer comes

There is never silence: every accepted request is answered unless the window is destroyed.

| Case | Answer |
|---|---|
| Part of the window is on the screen | when the frame that holds it has left the display path |
| Presented, but no pixel differs | with the server's next frame turn, `ESTIMATED` |
| Minimised, fully covered, lock screen or system prompt up | `NOT_SHOWN`, 100 ms after the request |
| Resize hold (`STAND_MS`) | with the first frame after the hold |
| Window resized while a request waits | `NOT_SHOWN` at once |
| Frame dropped or refused (composer late, device error) | with the next frame that gets through |

`NOT_SHOWN` is delayed so that an app which draws again on every answer runs at 10 frames a second when hidden
and not in a loop. A present after a restore is a new request and is answered like any other.

### Who reports completion

The server numbers the frames it hands to the display. A window's request is bound to the frame that collected
its present; when that frame completes, the window is answered.

| Path | The frame has completed when |
|---|---|
| `present()` without `DISPLAY_CAP_ASYNC` | the call returns |
| virtio-gpu `present()` (asynchronous) | the scanout task has the answer to `RESOURCE_FLUSH` |
| GPU composer | `present_buffer()` returns inside `COMPOSE_DONE` |
| Intel with page flips | the flip has happened (`igd_flip_done`) |

A display whose `present()` returns early has two calls: `mark()` numbers the last `present()`, and
`presented(mark, &when, wake)` says whether it is out. If it is not, the driver may call `wake()` once when it
is. The server loop sleeps on a semaphore with the same 8 ms timeout as before, and `wake()` posts it; a driver
that cannot call it (the Intel flip, which is polled) is asked again on the next turn. With no request pending
neither call is made.

```mermaid
sequenceDiagram
    participant A as app
    participant S as display server loop
    participant D as display driver
    A->>S: present and ask (serial 7)
    Note over S: next turn, at most 8 ms
    S->>S: collect, compose, bind serial 7 to frame 42
    S->>D: present() frame 42
    D-->>D: copy, transfer, flush or flip
    D-->>S: wake()
    S->>D: presented(mark of 42)
    D-->>S: out, time
    S->>A: WIN_EV_FRAME (7, time, period, ESTIMATED)
    A->>A: draw the next frame
```

## 3. B: a second window buffer (opt in)

A window asks for a second buffer of its own size. The server reads only the **front** buffer; the app draws
into the **back** one and asks for a swap. The swap happens in `collect_presents`, under the server's lock,
before anything else is done with the window: also while it is minimised or covered, during a resize hold and
when the hold expires. After the swap the old front is the new back.

| Call | Meaning |
|---|---|
| `win_buffer_add(id, &back)` | allocate and map the second buffer; returns its **generation** (> 0) |
| `win_flip(id, gen, x, y, w, h)` | swap, and ask for a frame answer (A) |
| `win_back(id, &back)` | the buffer the app may draw into now; fails while a swap is waiting |
| `win_buffer_drop(id)` | give the back buffer up |
| `win_present*()` on such a window | means the back buffer: swaps too, without an answer, if `win_back()` handed it out since the last swap; else presents the front |

- **Generation.** Every resize and every added buffer gets a new one. A flip that names another generation
  publishes nothing and is answered `NOT_SHOWN`: a late frame cannot show a buffer that was never drawn at the
  new size.
- **Resize and full screen** end the second buffer: the server drops its own reference and the app adds one
  again after it has fetched the new surface. The pages stay mapped in the app, which may still be drawing into
  them: a drop unmaps the old back buffer alone, and the old front goes when the app takes the new surface.
- **Freeing.** Only the app can unmap. `win_buffer_drop()` frees the back buffer alone, and is refused during a
  pending request, a waiting swap or a resize hold. On close, exit or kill both buffers go.
- **No memory.** The pages must be contiguous (8 MB at 1920 x 1080). The buffer is allocated only from free
  pages (`page_try_alloc`), so the file cache is not thrown out for it. A refused window goes on with one buffer;
  the toolkit asks again only after the next resize or when the app calls `double_buffer()` again.
- **Threads.** The back buffer belongs to whoever draws the next frame, from `win_back()` to the flip. Another
  thread may wait for events meanwhile. Two threads that draw have to lock between themselves; the kernel stays
  safe either way, and only the app's own window can show a mix.
- **No fence is needed.** The GPU composer never reads an app's buffer: the server copies window pixels into the
  scene or the window room before `composer_take()` returns.
- **Age.** A free buffer (`button` in the answer) holds the frame before the last one (`mods`), and a buffer just
  added a copy of the front: a partial redraw copies the rectangle of its last swap from the front.
- **Restricted players** may use these calls and the frame request (`C3_win_ctl` operations 19 to 23) on a window
  they have. `player_buffer_op()` in `proc/restrict.c` is the one place that grants operations 20 to 23; without
  it the toolkit draws such a window with one buffer.

What holds for a player, and where:

| Condition | Where |
|---|---|
| The second buffer is mapped read/write, never executable | `map_pixels()` in `proc/sys_c3.c` maps with `MM_R \| MM_W`; a level may not make memory executable (`NO_EXEC` in `proc/restrict.c`) |
| It is charged to the process | `map_pixels()` checks `mem_max` and the pages count as the process's while mapped. A process cannot unmap it itself (`munmap` refuses a range with a window buffer) |
| No mapping of pages that are used again | each mapping holds a reference per page (`win_surface_ref()`, `win_back_ref()`); a resize, a close or the server only drop the server's reference (`px_release()`) |
| A mapping is known by its pages, not its address | `page_ours()`: only pages still the window's are unmapped; a program cannot unmap or map over them |
| Old mappings do not use up the limit | `map_pixels()` drops them when the new surface is fetched; only the back buffer last handed out waits, and goes when the limit needs the room |
| A secret does not come back | while a window has the no-capture mark, the shown frame is copied into its back buffer after each swap (`back_scrub()`), one more copy of the window a frame (about 8 MB at 1920 x 1080, under the server's lock); the copies end with the first one made after the mark has |
| A thumbnail of the frame before a swap is not kept | `win_picture()` |
| Nothing in the buffers is trusted | sizes come from the server's window, never from pixels; the only rectangle from the app is copied once and clipped; `picture_sync()` bounds its row search, as the app may write meanwhile |
| Captures and the no-capture mark cover both | only the front buffer is ever read; a mark taken back holds while a swap waits (`kept_private()`) and when one is dropped (`back_drop()`) |
| Every other operation is refused | `player_win_op()`; tests in `tests/host/restrict_test.c` and `user/tests/restricttest.c` |
| Own window only | `sys_win_ctl()` checks `own_win()` before any operation, and `map_back()` again under the lock |

### Toolkit and memory

`ui.double_buffer()` makes meokit use the second window buffer **in place of** its private back buffer. Before
drawing it copies the rectangle of its last frame from the front buffer, so the back holds what is on the screen;
then `publish()` swaps instead of copying rows, and the caret blinks through a swap too. meokit gives the buffer
back after a pause (`release_if_idle`), as it does its private one, so an idle window holds one buffer, as
today. Apps that do not ask are unchanged, and the kernel-built apps have no second buffer.

| Client size | One buffer | Today: idle / drawing | B: idle / drawing | B without release |
|---|---|---|---|---|
| 800 x 600 | 1.83 MiB | 1.83 / 3.66 MiB | 1.83 / 3.66 MiB | 3.66 / 3.66 MiB |
| 1920 x 1080 | 7.91 MiB | 7.91 / 15.82 MiB | 7.91 / 15.82 MiB | 15.82 / 15.82 MiB |

These are computed sizes (4 bytes a pixel), not measurements. The second buffer moves from the app's own
mapping to window pixel memory, mapped into the process: it must count against the process's memory limit as
the first one does. A resize holds more for a moment, as today.

## 4. What the time means, by display

| Display | Flag | What is true |
|---|---|---|
| QEMU virtio-gpu | `ESTIMATED` | QEMU has processed the flush. It is **not fenced** (only `SUBMIT_3D` is) and says nothing about the host's screen; there is no vertical blank |
| QEMU ramfb | `ESTIMATED` | the pixels are copied; the host shows them when it likes |
| PC firmware framebuffer | `ESTIMATED` | copied to a buffer that is being scanned out; assumed 60 Hz; tearing across the screen stays |
| Intel (`IGD=1`) | `ESTIMATED` as built; `MEASURED` with page flips | page flips (`IGD_USE_FLIP`) and the vertical blank interrupt (`IGD_USE_IRQ`) exist in the code and are both **off** by default; the glue does not report `IGD_EV_FLIP_DONE`, the server never calls `wait_vsync()`; the driver times `refresh_mhz` by the frame counter when it starts (`igd_refresh_mhz()`, 50 ms, 24 to 360 Hz, else 0), so frames are paced on the monitor's real period; and on hardware only page flips by `screenflip` and the composer have been seen |

`MEASURED` waits for the Intel flip: enable it, record the time in the interrupt (or poll `igd_flip_done`), and
derive the period from the pipe timings.

## 5. Users

- **meokit apps:** unchanged unless they opt in. `ui.confirm_frames()` asks for A, `ui.double_buffer()` for B.
- **Video:** uses B. Pictures are chosen and dropped by the clock, and the second buffer keeps a half drawn one
  off the screen. It does not wait for answers: one picture can be on its way to the screen and one queued, and
  only a buffer the server has not yet taken holds the next one back. A frame published while an answer is
  outstanding swaps without asking.

  Measured in QEMU (virtio-gpu, 1920 x 1080, 30 s of a 720p film at 60 frames a second, 1800 pictures). While the
  toolkit waited for the answer before drawing, the answer came about 19 ms after the picture on a busy host, more
  than the 16.7 ms between two, and up to 159 pictures were lost. Without the wait, the same film against the
  build before this design: 0, 0, 0 dropped against 10, 0, 0 (host load 4 to 12) and 4 against 4, 4, 35 (load 5 to
  26). At a host load of 32 to 42 both readings are of the host, not of the player. None of this says anything about
  a real screen.
- **Vulkan layer** (`tools/venus/wsi.c`): `FIFO` asks with every present and waits for the previous answer in
  place of its 16.7 ms clock, at most 200 ms; with B it copies into the free window buffer. It may not read the
  window's events, which are the app's, so it asks with `win_frame_taken(id, serial, wait_us)` (`C3_win_ctl` 24,
  not granted to restricted players), which sleeps until the request is answered, at most `wait_us`, and takes it
  back without an event. `MAILBOX`: **Planned**.
- **GPU composer:** no change in what it reads; it only reports completion through the kernel.

## 6. Cost, tests, order

| | A | A + B |
|---|---|---|
| CPU, no request | none | none |
| CPU per frame | one event | one event; the toolkit's row copy goes, a copy of the last damage comes |
| RAM | a few words per window | the table above |
| Latency | answer up to 8 ms after completion | unchanged pixels path |

**Tests** (written, not run). On the build machine: `tests/host/frameshown_test.c` (one request outstanding, the
100 ms and 1 s limits, the delivery rule) and the player table in `tests/host/restrict_test.c`. In QEMU, a
`TESTS=1` build with a signed-in session: `frametest` (`gui/frame_gtest.c`: shown, covered, minimised, restored,
resize and full screen storms, keys typed while a request waits, a lost and a late frame, a busy screen; for the
second buffer a late flip after a resize, a plain present, the hold, no memory, the no-capture mark, tearing,
close and kill during a flip; idle wake-ups and memory; with a composer whose buffer the screen reads, the busy
screen is replaced by a check that a composed frame does not wait for the screen's memory) and `frametest lock`; `user/tests/restricttest.c` for what
a player may do. Run them with 1 and 4 cores, and once with the GPU composer. The lost and late frame are made
where the server asks, not inside the composer.

**Where the code is:** `gui/frameshown.c` (the request's states, host tested), the sections "frame answers" and
"second buffer" of `gui/compositor.c`, `proc/sys_c3.c`, `proc/composer.c`, `drivers/vgpu_display.c`,
`sdk/rust/meokit/src/ui/frame.rs`.

**Left out:** `MEASURED` (nothing reports it yet).

## 7. Open questions

- Is 100 ms right for `NOT_SHOWN`, and should a fully covered window be slowed at all?
- Should B be refused above a size?
