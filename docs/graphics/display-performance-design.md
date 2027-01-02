# Display server, WebKit GPU and game rendering performance (design, **in progress**)

**Status.** The table says what is built; the stage texts below are the plan as first written, and where the code
was found to differ, the table says so. Measurements are QEMU (HVF, 4 cores) unless noted; final figures come
from the PC.

| Stage | State | Notes |
|---|---|---|
| D1 | **Built** | Focus, raise and title changes damage only the frames concerned, the top bar and the dock (focus between two of 5 windows in QEMU: damage 156k → 116k px per frame). `span()` blends two pixels per 64-bit word (host 1.27 → 0.65 ns/px). User space: `sdk/user/lib/gfx_simd.c` runs the translucent runs, alpha images and coverage masks (text, icons) of `sdk/gui/gfx.c` on NEON, SSE2 or AVX2 (chosen at run time), 8 pixels a step, the rest per pixel; pixel-exact (`tools/gfx-test.sh` builds gfx.c both ways, `tests/host/test_gfx_simd.c`). Host redraw of a desktop of 6 translucent windows (`tests/host/bench_gfx_redraw.c`): Apple M-series 3.25 → 2.13 ms at 100 %, 4.52 → 2.85 ms at 150 %; x86-64 under Rosetta (SSE2) 4.15 → 3.27 ms, 5.60 → 4.20 ms. meokit draws through gfx.c, so every app gains; Rust code cannot use vector registers on the soft-float targets (rustc refuses the target features), hence C. No blur or image scaling exists in meokit to speed up; shadow edges (a square root per pixel) and opaque fills (already 16-byte stores) stay as they are. The AVX2 path is exercised by QEMU `-cpu max` only, not compared on a host. |
| D2 | **Built** | `win_frame_taken(id, serial, wait_us)` sleeps in the kernel (`C3_win_ctl` 24 with a wait, no new operation and no fallback: the ABI is reset before release). `gameload taken`, 2 × 10 s: timer interrupts 14,186 → 2,866; loop interval p99 17.5 ms both, sd 0.29 → 0.41 ms (the pacing is the display server's grid, not the layer's). |
| D3 | Part built | The timer half: the display server paces frames on a grid of the reported refresh (`gui/compositor.c`, docs/kernel/scheduler.md). Intel refresh: **Built**, `igd_refresh_mhz()` times `PIPE_FRMCNT` for 50 ms at start (sleeping, busy-waiting only for the two frame starts it times) and fills `mode.refresh_mhz` (24–360 Hz, else 0: 60 Hz is assumed as before), so a 120/144 Hz panel gets a 120/144 Hz grid; host-tested (`tests/host/igd_test.c`, 62.5 and 142.857 Hz exact), checked on the PC: not yet. Vblank phase lead and `WIN_FRAME_MEASURED`: Planned, they need real vblank times (`IGD_USE_IRQ`; today `shown_us` is when the polling task notices a flip). Flips and the cursor plane: built behind `IGD_USE_FLIP`/`IGD_USE_CURSOR`, off until checked on the PC. |
| D4 | **Built** | `composer.comp`: the 64 threads of an 8 × 8 group mark the layers that meet it (`shared uint meets[3]`); each pixel walks them from the top to the first one that hides everything below (opacity 255, outside its corner squares) and blends upward from there with the same sums, so layers under it are never read. `composer selftest` has a second scene, 1080p with eight stacked rounded windows: 0 pixels differ; MoltenVK on Apple M (`composer selftest any`), best of 5: 2.01–2.23 → 1.50–1.79 ms. Not run on Venus in QEMU (needs the patched QEMU) or on the PC: `composer selftest` and `composer check` there. |
| D5 | Part built | Composer half: where the GPU driver exports buffers (PRIME, i915) and Vulkan imports DMA-BUF (`VK_EXT_external_memory_dma_buf` + `VK_KHR_external_memory_fd`), `composer` imports its two output buffers and binds the one of each frame as the shader's output: the CPU copy (`copy_us`) goes and Vulkan's own screen buffer is freed (8 MB at 1080p). Elsewhere (Venus on a Mac) it copies as before and says so at start. Host selftest unchanged (0 differ). Not run on the PC: check that `composer` prints "the shader writes the output buffers" and `copy_us` is 0 in `/proc/compose`. The kernel's half of a flip to the composer's scattered pages is built (`flip_pages()`, [gpu-window-buffers.md](gpu-window-buffers.md#to-the-screen)). Its Intel driver half (`PLANE_SURF` on the composer's buffer, no kernel copy): **Planned** — the render driver's buffers are page lists, not one block, so it needs a GGTT range mapped to those pages and a pitch check; not written blind without the PC. |
| D6 | **Built** | `composer mode windows`: the display server no longer copies what an app presents into the window room. `composer_window_copy()` hands the kernel the rectangle; the kernel keeps the window's pixel pages referenced as window buffer 2–33 (`COMPOSE_WINDOW_OFFSET(buffer, generation)`, read-only, own page references per mapping), the frame carries up to 32 copies and every buffer's generation, and the composer copies after the uploads. Uploads are never joined into the room; buffer swaps already wait while a frame is out; the lock screen lets go of every window buffer. Venus in QEMU (HVF), 3 windows, typing 120 characters into Editor, 3 alternating runs: display server CPU 43/41/51 → 13/24/25 ms per 8 s, frame time unchanged (avg 87–102 µs both); composed pixels per frame 4.8k → 100k (the app's whole damaged rectangle is copied and composed, the CPU no longer diffs rows). `gpu-measure`: 0 pixels differ from the CPU path in both modes. Not done: a direct import of the window buffer as a `VkBuffer` (`VK_EXT_external_memory_host`), which would also drop the composer's copy; to check on the PC with ANV. |
| D7 | Part built | Damage rects: the layer offers `VK_KHR_incremental_present`; a present's rectangles are the only part read back, copied and presented, and a flip into the second buffer copies this present's parts and the last one's (docs/graphics/vulkan-package.md "Changed parts"). `wsitest` checks the pixels (also over the second buffer and cut at the edge); `wsitest region` on Venus in QEMU (HVF), 792x522 window, `IMMEDIATE`, 64x32 changed, 2 × 3 runs: 0.63–0.68 → 0.52–0.57 ms a frame (the whole frame 0.65–0.72 both). DMA-BUF buffers of a window (`C3_win_ctl` 26–28) with `sync_file` fences, the composer's import and `FIFO` swapchains on them: **Built**, not run on a GPU ([gpu-window-buffers.md](gpu-window-buffers.md)). `MAILBOX`: **Planned**. |
| D8 | Part built | `direct_window()` in `gui/compositor.c`: a full screen window with nothing of the system over it (no line, card, sign, menu, panel, prompt, lock, CPU pointer, waiting screenshot) is shown from its own buffer with `present_buffer()`, page references held until the display lets it go; the first frame of anything over it is composed again in full ([gui.md](gui.md), "Direct scanout"). `gameload full` measures it. QEMU virtio-gpu 800x600, whole window changed each frame at 60 Hz: display server 922 to 509 ms CPU with `-icount 1`, 241-327 to 79-161 ms on HVF; frame intervals unchanged; `tools/fullscreen-test.py` passes on virtio-gpu (its pointer check reads a screendump, which has no hardware pointer). Not built: the PC, since Intel has no `present_buffer` yet (D5); GPU (Vulkan) full screen windows, which need the D7 zero-copy buffers. Check on the PC once Intel `present_buffer` lands: a full screen game shows, Super and a prompt come back at once. |
| D9 | Part built | Mesa's shader cache: already set up before this document (`XDG_CACHE_HOME=<C3_APPDATA>/cache`, `proc/exec.c`); the composer service has none on purpose (docs/graphics/gpu-compositor.md). Pointer lock: **Built** (`win_set_pointer_lock`, `C3_win_ctl` 25; meokit `Ui::pointer_lock`/`raw_motion`, meovk `Window::pointer_lock`/`Event::RawMotion`): focused window only, ended by focus loss, Esc, Super, a prompt or the lock screen; raw moves summed in the event queue (`tools/test_evqueue.c`); `tests/cases/55_pointer_lock.py`. Measured: nothing to measure on the desktop path (an EV_SYN while locked skips the hit tests and hover redraw). |
| D10 | Part built | The GPU composer runs at the display server's priority (`proc/exec.c`). Composer first on the GPU: already built before this document (now `proc/gpu_sched.c`: the composer's batch goes next at every batch boundary, at most `GPU_SCHED_COMPOSER_RUN` 4 in a row, `tests/host/gpu_queue_test.c`); the wait is bounded by the batch that runs, and preempting inside a batch or a shorter watchdog for apps needs the PC. igdiso: the four registers the 2026-12-27 run found (`0x18400`, `0x18418`, `0x18434`, `0x18600`) are reloaded on a change of file (`drivers/intel/gt.c`, `docs/graphics/intel-render-design.md`); `igdiso` must pass on the PC before `igdaccess programs` is allowed. Sub-surfaces (`win_subsurface_set`): Planned, they show imported GPU buffers, which wait for the zero-copy half of D7 on the PC. |

Facts about today's code refer to `gui/compositor.c`, `sdk/gui/gfx.c`, `gui/winlayers.c`, `proc/composer.c`, `proc/gpu.c`,
`proc/sys_c3.c`, `drivers/vgpu_display.c`, `drivers/intel/`, `tools/venus/composer.c`, `tools/venus/composer.comp`
and `tools/venus/wsi.c`.

**Goal.** Eliminate redundant CPU pixel copies, synchronous GPU stalls, overdraw and timer-based pacing across the
entire display stack so that **2D desktop apps**, **Lara / WPE WebKit (GPU/Zink)** and **3D Vulkan/OpenGL games**
reach native refresh rates (60 to 144 Hz+) with low input-to-photon latency, while preserving MeoOS's security
invariants (trusted windows, lock screen, `no_capture` privacy, and instant CPU fallback).

---

## 1. Where time and bandwidth go today

Tracing a 1920x1080 frame (~8.3 MB of pixels) from a GPU program (a Vulkan game or WebKit's GPU renderer via
Zink) to the scanout today reveals **4 to 6 full-frame copies and 2 synchronous blocks**:

```mermaid
flowchart LR
    A["App / Game / WebKit<br/>VkImage (OPTIMAL)"] -- "1. vkCmdCopyImageToBuffer<br/>+ vkWaitForFences (CPU stall)" --> B["wsi.c staging<br/>VkBuffer (HOST_VISIBLE)"]
    B -- "2. CPU copy_frame()<br/>+ 1 ms sleep poll" --> C["Window pixels<br/>(page pool)"]
    C -- "3. CPU memcmp + copy<br/>(compositor.c)" --> D["/dev/compose export<br/>(buffer 1)"]
    D -- "4. CPU copy_rect()<br/>(composer.c)" --> E["Composer Sources<br/>VkBuffer"]
    E -- "5. Compute shader<br/>back-to-front SSBO + fence" --> F["Composer Screen<br/>VkBuffer"]
    F -- "6. CPU copy_rect() +<br/>kernel page copy on i915" --> G["Display scanout<br/>(vgpu / Intel PLANE_SURF)"]
```

| Bottleneck | Where in the tree | Impact on Desktop / WebKit / Games |
|---|---|---|
| **WSI v1 readback & CPU copy** | `tools/venus/wsi.c:199, 540` | GPU stalls on `vkWaitForFences` every frame; CPU copies 8.3 MB into `VkBuffer` and 8.3 MB into `win_surface` (~1 GB/s at 60 Hz) |
| **1 ms sleep polling for FIFO** | `tools/venus/wsi.c:186` (`SHOWN_STEP_NS`) | Adds up to 1 ms jitter and extra scheduler wakeups on every `vkQueuePresentKHR` |
| **No `MAILBOX` or partial present** | `tools/venus/wsi.c:309` | Games must choose between 60 Hz lock (`FIFO`) or tearing (`IMMEDIATE`); WebKit blinking a caret copies the whole 1080p browser window |
| **Composer double CPU copy** | `tools/venus/composer.c:411, 431`, `proc/composer.c` | Uploads are `memcpy`'d from `/dev/compose` `mmap` to `sources.ptr`; output is `memcpy`'d from `screen.ptr` to `out[which].px`, and copied *again* page-by-page by the kernel on Intel (`composer_show`) |
| **Back-to-front SSBO shader** | `tools/venus/composer.comp:69-88` | Loops `0 .. count` over every layer for every pixel (8 stacked opaque windows = 8x memory reads), using a 1D `uint[]` SSBO with software integer bilinear math instead of GPU 2D texture cache & hardware filtering |
| **No fullscreen direct scanout** | `gui/compositor.c`, `proc/composer.c` | Fullscreen games and fullscreen video still pass through window buffers and composition |
| **Fixed 15 ms timer pacing, no VBlank IRQ/flips by default** | `gui/compositor.c:8096` (`FRAME_GAP_US`), `drivers/intel/igd_c3os.c:28-36` | `IGD_USE_IRQ`, `IGD_USE_FLIP`, `IGD_USE_CURSOR` default to `0`; server paces at fixed ~60 Hz out of phase with real VBlank and cannot drive 120/144 Hz monitors |
| **Coarse `scene_dirty` & scalar 2D** | `gui/compositor.c`, `sdk/gui/gfx.c`, `sdk/rust/meokit` | `win_set_title` and focus changes without restacking dirty the whole screen; user-space `meokit` does not use ARM64 NEON / x86_64 SSE2; kernel `gfx.c` blends 1 pixel at a time |
| **No relative pointer lock** | `sdk/include/win.h`, `gui/compositor.c` | 3D first-person games and WebKit HTML5 Pointer Lock hit screen edges |
| **GPU context isolation gap** | `drivers/intel/` (`0x18590`, `0x185A0`) | Blocks enabling `igdaccess programs` by default for unprivileged GPU apps and WebKit GPU process |

---

## 2. Hard invariants that every stage must preserve

1. **Security shield & trusted UI:** While `session_shield()` (login/lock screen), a system prompt, or a trusted
   window (`win_set_trusted`) is on screen, **only the kernel's CPU path** draws the screen. Direct scanout and
   the GPU composer must disengage *before* the first secure frame is shown (`let_go()`, `composer_drop()`), and
   no secure pixels ever enter `/dev/compose` or a GPU buffer.
2. **Privacy (`no_capture`):** Any window marked with `win_set_no_capture(id, true)` (and its `win_set_over`
   relatives) must remain excluded from `win_thumbnail()` and screen capture, whether its pixels live in CPU
   page-pool memory or a foreign GPU buffer (`gpu_bo`).
3. **Instant CPU fallback:** If the GPU composer dies, hangs past `DONE_US` (500 ms), or is absent, the kernel CPU
   compositor must still be able to show every window (for foreign GPU buffers: either via a mappable linear fallback
   or clean placeholder/last-frame retention, never a kernel fault).
4. **No FPU/SIMD in the kernel:** All kernel files (`gui/*.c`, `proc/*.c`, `drivers/*.c`) compile with
   `-mgeneral-regs-only` / soft-float. Hardware SIMD (NEON, SSE2/AVX2) is permitted **only in user-space**
   (`sdk/rust/meokit`, `rust/c3video`, `tools/venus/*`). Kernel `sdk/gui/gfx.c` optimizations must use 64-bit integer SWAR
   only.
5. **Pixel-exact 1:1 desktop:** At scale 100% and opacity 255, the GPU composer's output for 2D windows must match
   `sdk/gui/gfx.c` pixel-for-pixel (`composer selftest` and `composer check` / `composer diff` must pass with 0
   differing pixels).

---

## 3. Staged implementation roadmap

```mermaid
flowchart TD
    P1["Phase 1: Low-latency pacing & CPU/Desktop fast paths<br/>D1 Narrow damage + SWAR gfx + user-space SIMD<br/>D2 Event-driven frame wakeup (no 1 ms WSI sleep)<br/>D3 Native VBlank pacing, dynamic Hz & Intel flips/cursor"]
    P2["Phase 2: GPU Composer efficiency<br/>D4 Front-to-back occlusion culling & tiled shader<br/>D5 Zero-copy composer output (Intel present_buffer & PRIME)<br/>D6 Zero-copy window page mapping into composer"]
    P3["Phase 3: Zero-copy Apps, Games & WebKit<br/>D7 WSI v2: PRIME DMA-BUF + sync_file + MAILBOX + damage rects<br/>D8 Fullscreen direct scanout bypass<br/>D9 Raw relative pointer lock & Mesa shader cache"]
    P4["Phase 4: Multi-process GPU & Browser layers<br/>D10 Intel context isolation fix + composer GPU priority + WebKit child surfaces"]
    P1 --> P2 --> P3 --> P4
```

---

## 4. Detailed specifications for AI implementation

### Stage D1: Narrow desktop damage, 64-bit SWAR in `sdk/gui/gfx.c`, and user-space SIMD in `meokit`

**Problem.**
1. `win_set_title` (`gui/compositor.c`) sets `scene_dirty = true` even when the title text is unchanged or only
   one title bar changed (`docs/graphics/compositor-perf.md` section 2). Focus switches between two non-overlapping or
   already-ordered windows also set `scene_dirty = true`, redrawing 2 million pixels at 1080p just to recolor two
   title bars and 1 px borders.
2. `mix()` in `sdk/gui/gfx.c:134` blends one 32-bit pixel per iteration, and `damage_changed` compares full rows with
   `memcmp`.
3. User-space `sdk/rust/meokit` renders text glyphs, solid fills, rounded rects and scrolling blits with scalar Rust
   loops, even though user processes at EL0 / Ring 3 have full access to ARM64 NEON (`aarch64` non-softfloat or
   target feature) and x86_64 SSE2.

**Files to change.**
- `gui/compositor.c`: `win_set_title()`, focus change paths (`focus_win` / `raise` when stacking order does not
  change).
- `sdk/gui/gfx.c`: `mix()`, `span()`, `gfx_image_real()`, `gfx_mask_real()`.
- `sdk/rust/meokit/src/gfx.rs` (or software drawing helpers in `meokit` / `c3pixel`).
- `docs/graphics/compositor-perf.md`: update section 2 (`win_set_title`).

**Exact changes.**
1. **`win_set_title(id, title)`:** if `strncmp(w->title, title, sizeof(w->title) - 1) == 0`, return immediately
   without waking the server. Otherwise update `w->title` and call `damage_in_win(w, 0, 0, w->w, TITLE_H)` (plus
   top bar damage `damage(0, 0, GUI_W, PANEL_H)` only if `w` is focused or dock/bar shows titles).
2. **Focus-only damage:** when focus moves from `old_w` to `new_w` without changing `order[]` (e.g. clicking the
   already-frontmost window or `WIN_F_BOTTOM`), damage only `old_w`'s frame/border, `new_w`'s frame/border, and
   the top bar (`0, 0, GUI_W, PANEL_H`) instead of `scene_dirty = true`.
3. **64-bit integer SWAR in `sdk/gui/gfx.c` (no FPU/SIMD registers):**
   - In `span()` (constant alpha `< 255` over `n` pixels): pack two pixels or precompute `c_rb = (c & 0xFF00FF) * a + 0x7F007F` and `c_g = ((c >> 8) & 0xFF) * a + 127` **once outside the loop**, eliminating 2 multiplications and 3 masks per pixel!
   - In `gfx_image_real()`: fast-path runs of `a == 0` (skip) and `a == 255` (`*d = *c & 0xFFFFFF`), which account
     for >90% of icon and UI blit pixels, only running `mix()` on edge anti-aliased pixels (`0 < a < 255`).
4. **User-space SIMD for `meokit`:** meokit draws through `sdk/gui/gfx.c` (linked into libc3 for user space), so the
   vector loops go there: `sdk/user/lib/gfx_simd.c`, the one file of libc3 built without `-mgeneral-regs-only`, holds
   NEON / SSE2 / AVX2 (CPUID + XGETBV once) versions of the translucent run, the alpha image and the coverage
   mask (text and icons), each doing whole groups of 8 pixels and returning how many. Every value crossing its
   functions is an integer or a pointer, so soft-float callers call it as any other function; the kernel saves
   the vector registers of every thread. Rust `#[target_feature]` for NEON/SSE is rejected by rustc on the
   soft-float targets, which is why this is C.

**Verification.**
- `tools/gfx-test.sh` (every primitive on every clip edge must match pixel-for-pixel, built as for the kernel and
  as for user space; then the vector loops against `mix()` and the desktop redraw time both ways).
- `tools/guiperf.py measure --runs 3 --icount 0` and `tools/guiperf.py shots`: verify 0 pixel regressions and lower
  `GUI CPU ms` + `Other tasks CPU %`.

---

### Stage D2: Event-driven WSI frame wakeup (replace 1 ms polling in `tools/venus/wsi.c`)

**Problem.**
In `tools/venus/wsi.c:186-194`, `wait_shown()` polls `syscall(C3_win_ctl, s->window, 24, s->asked)` in a loop,
sleeping `SHOWN_STEP_NS` (1 ms) between checks. That adds up to 1 ms of latency jitter per frame, burns syscalls,
and prevents tight 120/144 Hz frame pacing.

**Files to change.**
- `sdk/include/win.h`, `gui/compositor.c`, `proc/sys_c3.c`
- `tools/venus/wsi.c`
- `docs/graphics/frame-timing.md`, `docs/graphics/vulkan-package.md`

**Exact changes.**
1. Add a blocking variant of `win_frame_taken` — `C3_win_ctl` operation `25` (`win_frame_wait(id, serial, timeout_us)`),
   **without** consuming or disturbing the app's `WIN_EV_*` event queue:
   - Each `struct win` gets a dedicated lightweight waiter slot or reuses the window's waiter wakeup (`wake_waiters`
     already runs when `WIN_EV_FRAME` is answered!) so `win_frame_wait` checks `win_frame_taken(id, serial)`: if
     already answered, returns `1` immediately; otherwise sleeps on a dedicated `sem_t frame_sem` (or futex/poll
     channel on the window) until `frames_tick()` / `frames_sent()` marks `serial` answered or `timeout_us`
     elapses or the window closes (`-1`).
2. In `tools/venus/wsi.c` (`wait_shown`):
   - Replace the `while (...) sleep_until(+1ms)` loop with a single call `syscall(C3_win_ctl, s->window, 25, s->asked, 200000)`.
   - Fallback: if the kernel returns `-EINVAL` (older kernel without op 25), keep the 1 ms loop so package
     compatibility is preserved.

**Verification.**
- `tools/venus/wsitest.c` (`FIFO` mode) and `frametest` in QEMU. Measure `FIFO` frame-time variance (p95 - median
  should drop by ~0.5–1.0 ms and guest wakeups in `/proc/wakeups` should drop sharply).

---

### Stage D3: Real VBlank pacing, dynamic refresh rates (60–144 Hz+), and Intel flips/cursor

**Problem.**
1. `gui/compositor.c:8096` hardcodes `FRAME_GAP_US = FRAME_US - 1000` (~15 ms, assuming 60 Hz) and ignores
   `disp->mode.refresh_mhz` and `disp->wait_vsync`. On a 120 Hz or 144 Hz monitor, the desktop is capped at ~62 FPS;
   on a 60.00 Hz monitor, the 15 ms timer drifts across VBlank boundaries causing uneven frame delivery.
2. In `drivers/intel/igd_c3os.c:28-36`, `IGD_USE_FLIP`, `IGD_USE_CURSOR`, and `IGD_USE_IRQ` all default to `0`,
   and no driver fills `disp->mode.refresh_mhz` or reports `WIN_FRAME_MEASURED`.

**Files to change.**
- `drivers/intel/igd.c`, `drivers/intel/igd_c3os.c`, `drivers/intel/clock.c`
- `gui/compositor.c`, `gui/frameshown.c`
- `docs/graphics/display-interface.md`, `docs/graphics/frame-timing.md`, `docs/graphics/intel-gpu-design.md`

**Exact changes.**
1. **Compute `disp->mode.refresh_mhz` in `drivers/intel/`:**
   - Read the inherited pipe's `TRANS_HTOTAL`, `TRANS_VTOTAL`, and link/pixel clock registers (or measure 4
     consecutive hardware `PIPE_FRMCNT` transitions during `igd_attach` against `platform_time_us()` if pixel clock
     dividers vary across DDI ports — measuring 2–3 VBlanks takes 33–50 ms once at boot and works on **any** port,
     HDMI or DP, with zero PLL table risk!). Clamp to a sane range (`24000 .. 360000` mHz, else `60000`).
2. **Dynamic `frame_us` in `gui/compositor.c`:**
   - Replace constant `FRAME_US` / `FRAME_GAP_US` in pacing calculations with
     `frame_us = disp->mode.refresh_mhz >= 24000 ? (uint32_t)(1000000000ull / disp->mode.refresh_mhz) : 16667u`,
     and `frame_gap_us = frame_us - (frame_us / 16)`.
3. **VBlank phase locking + Late Input Latching (`gui/compositor.c`):**
   - When the backend reports real VBlank timestamps (`shown_us` from `disp->presented(mark, &when_us, server_wake)`),
     anchor `next_frame_due` to `when_us + frame_us - compose_lead_us` (where `compose_lead_us` is an adaptive
     estimate: `max(2000 us, 2 * avg_compose_us)`, capped at `frame_us / 2`).
   - Result: input and `win_present` calls are collected as late as possible (~2–3 ms before VBlank) instead of
     14 ms before VBlank, cutting input-to-photon latency by **~8–10 ms** on 60 Hz!
4. **Enable Intel Hardware Cursor & Page Flips safely (`drivers/intel/igd_c3os.c`):**
   - Turn on hardware cursor (`IGD_USE_CURSOR`) once verified on the target PC (`8086:4C8B`), falling back cleanly
     to software cursor if `igd_ggtt_map` refuses the GTT range.
   - Report `WIN_FRAME_MEASURED` in `WIN_EV_FRAME` when `igd_flip_done` confirms a hardware flip, passing the real
     `frame_us` in `ev.x`.

**Verification.**
- Host mock tests: `make -C tests/host` (`igd_test`, `display_test`, `frameshown_test`).
- QEMU regressions: `tools/guiperf.py measure` (verify 0 regressions when `refresh_mhz == 0`).
- Target PC (`IGD=1`): check `dmesg` refresh rate, `screenflip test`, `frametest`, tear-free window drag.

---

### Stage D4: Front-to-back occlusion culling and tile-early-out in `tools/venus/composer.comp`

**Problem.**
`tools/venus/composer.comp` iterates `for (uint i = 0u; i < push.count; i++)` **back-to-front** (`0` is desktop,
`count - 1` is topmost layer). If 10 opaque windows overlap in the center of the screen, every pixel thread fetches
and blends all 10 layers even though layer 9 completely overwrites layers `0..8`! Furthermore, each `8x8` workgroup
checks all `push.count` layers per pixel even when only 2 layers intersect that `8x8` tile.

**Files to change.**
- `tools/venus/composer.comp`
- `tools/venus/shaders.sh`, `tools/venus/shaders.h` (regenerate SPIR-V)
- `tools/venus/composer.c` (`selftest` verifies exact bit-equivalence against `cpu_pixel`)

**Exact changes.**
1. **Workgroup tile culling + opaque front-to-back scan in `composer.comp`:**
   - For each `8x8` workgroup (`tile_x0..tile_x1`, `tile_y0..tile_y1`), use `shared uint active_idx[96]; shared uint active_n;` populated collaboratively by the 64 threads in the `8x8` workgroup (`gl_LocalInvocationIndex`), keeping only layers whose `place ∩ clip` intersects the `8x8` tile! One `barrier()` synchronizes the shared list.
   - For each pixel `at`:
     1. Walk `active_idx` **front-to-back** (`k = active_n - 1` down to `0`) to find the **first layer `opaque_k`
        that covers `at` with effective alpha `255`** (`look.y == 255` and either `(look.z & 255u) == 0u` or `at` lies
        outside the `r x r` corner squares `i >= r || j >= r`, and `(look.z & 256u) == 0u` or handled identically!).
     2. Initialize `under` directly from `opaque_k` (no blending needed for `opaque_k`, and **layers `0 .. opaque_k - 1` are never fetched from memory at all**!).
     3. Walk forward `k = opaque_k + 1 .. active_n - 1` blending only translucent/corner layers above `opaque_k`
        with the exact same `(v + 127) / 255` integer formula!
   - **Mathematical guarantee:** Because opaque assignment `under = c & 0xffffffu` discards all previous `under`
     values, starting from the highest opaque layer produces **100% bit-identical output** to back-to-front
     evaluation for every possible combination of scaled, faded, rounded, and `COMPOSE_SCREEN` layers!

**Verification.**
- Run `./composer selftest any` on the host and `composer selftest` + `composer check` in QEMU: **0 of W*H pixels
  differ** must hold.
- Benchmark `tools/gpu-measure.py` at 1920x1080 with 8 overlapping windows (`fence_us` in `compose_done`).

---

### Stage D5: Zero-copy composer output (`present_buffer` on Intel & exported Vulkan output)

**Problem.**
1. In `tools/venus/composer.c:431`, after the compute shader finishes writing `screen.ptr`, the CPU copies every
   damaged rectangle (`copy_rect(out[which].px, screen.ptr, ...)`) into a second `/dev/gpu0` buffer (`out[which]`),
   because `screen` is allocated inside Mesa while `out[which]` is allocated via raw DRM ioctls.
2. On Intel (`IGD=1`), `struct display` does not implement `present_buffer()`, so `proc/composer.c` falls back to
   `composer_show()`, where the **kernel CPU copies the frame again**, 4 KB page by 4 KB page (`gpu_bo_page()`),
   into the flip buffer!

**Files to change.**
- `tools/venus/composer.c`
- `drivers/intel/igd.c`, `drivers/intel/igd_c3os.c`, `drivers/intel/render.c`
- `proc/composer.c`, `sdk/include/display.h`
- `docs/graphics/gpu-compositor.md`, `docs/graphics/intel-gpu-design.md`

**Exact changes.**
1. **Eliminate `copy_rect(out[which].px, screen.ptr, ...)` on drivers with `PRIME` (Intel ANV, or Venus with DMA-BUF):**
   - In `tools/venus/composer.c`, query `DRM_IOCTL_GET_CAP` for `DRM_CAP_PRIME`.
   - When `PRIME` import is supported (`i915` ANV): allocate `out[0]` and `out[1]` via `I915_GEM_CREATE`, export
     each via `DRM_IOCTL_PRIME_HANDLE_TO_FD`, and **import that fd directly into Vulkan** as `VkDeviceMemory`
     (`VK_KHR_external_memory_fd` / `VK_EXT_external_memory_dma_buf`) bound to two `VkBuffer`s `screen_buf[0]` and
     `screen_buf[1]`!
   - The compute shader then writes **directly into `out[which]`**! `d.copy_us` drops to **0 us** and 16 MB of
     duplicate RAM at 1080p disappears. (Keep the `copy_rect` fallback for macOS Venus where `DRM_CAP_PRIME == 0`.)
2. **Implement zero-copy `present_buffer` on Intel (`drivers/intel/`):**
   - Allow the two composer output `gpu_bo`s (or up to 3 registered scanout `gpu_bo`s) to be pinned into a dedicated
     2-buffer scanout slot in the Global GTT (`drivers/intel/ggtt_range.c`, below `0x20000` where the display engine
     can scan out linear XRGB8888, with CPU dcache flushed if `WB`, or allocated `WC`).
   - Implement `disp.present_buffer(bo_or_phys, rects, n)` / `disp.release_buffer()` on Intel by flipping
     `PLANE_SURF` directly to that GTT offset on VBlank — **zero kernel page-by-page copy**!

**Verification.**
- `composer selftest`, `composer check`, `tools/venus/composer-test.py`, and PC test (`docs/graphics/pc-gpu-test.md`).

---

### Stage D6: Zero-copy window pixel mapping into the GPU composer (eliminate kernel `export` copy)

**Problem.**
Even in `composer mode windows`, `gui/compositor.c` copies every window's changed client pixels from the window's
page-pool buffer into `/dev/compose`'s `export` buffer (`buffer 1`), and `tools/venus/composer.c:411` copies them
*again* from `source` (`mmap` of `/dev/compose`) into `sources.ptr`.

**Files to change.**
- `sdk/include/compose_abi.h`, `proc/composer.c`, `gui/compositor.c`
- `tools/venus/composer.c`

**Exact changes.**
1. `COMPOSE_OFFSET(buffer)` (`sdk/include/compose_abi.h:54`) was **already designed** for multiple buffer IDs
   (`(uint64_t)buffer << 32`), while `buffer == 1` holds decorations, CPU areas, and transitions!
2. Assign each visible window layer its own buffer slot `buffer = 2 .. 2 + WINLAYERS_MAX - 1` backed directly by
   a read-only `vma_ops` reference to the window's **front** pixel pages (`win_surface_ref`, never a trusted
   window's!).
   - Require apps using heavy updates (Video, Vulkan WSI v1, toolkit opt-in) to use the window's second buffer
     (`win_buffer_add` / `win_flip` from `docs/graphics/frame-timing.md`) so the front buffer is immutable while mapped by
     the composer.
   - On Intel ANV (`VK_EXT_external_memory_host` if enabled, or a single direct upload from the read-only window
     mapping into a per-window `VkImage`/`VkBuffer` only for dirty rects), the kernel's `picture_sync` copy into
     the 33 MB `window room` of `buffer 1` is completely eliminated, saving both **16–33 MB of kernel RAM at 1080p**
     and one full CPU copy per presented frame!

**Verification.**
- Verify security rule: locking the screen or marking a window trusted immediately unmaps/revokes all window
  layer buffers before drawing (`tests/cases/53_gpu_mappings.py` + `composetest`).

---

### Stage D7: `WSI v2` — Zero-copy GPU windows (`PRIME` DMA-BUF + `sync_file` + `MAILBOX` + damage rects)

**Problem.**
This is the primary bottleneck for **3D games** and **WebKit/Lara GPU rendering** (WebRender / GLES via Zink /
WebGL). In `wsi.c` v1, every frame rendered on the GPU is copied back to a CPU buffer, waited on synchronously by
the CPU, and `memcpy`'d into `win_surface`.

**Files to change.**
- `sdk/include/win.h`, `proc/sys_c3.c`, `gui/compositor.c`, `proc/composer.c`, `sdk/include/compose_abi.h`
- `tools/venus/wsi.c`, `tools/venus/wsitest.c`
- `docs/graphics/vulkan-package.md`, `docs/graphics/gpu-compositor.md`

**Exact changes.**
1. **New kernel window GPU-buffer attachment (`C3_win_ctl` ops 26–28):**
   - **Op 26 (`win_gpu_import`):** `(win_id, 26, dmabuf_fd, width, height, stride_bytes, format)` -> returns a
     per-window `slot` (`0 .. 3`, up to 4 swapchain images per window). The kernel looks up the `struct gpu_bo *`
     from `dmabuf_fd` (`proc/gpu.c`), verifies `size >= (uint64_t)stride_bytes * height`, `stride_bytes % 64 == 0`,
     and holds a `gpu_bo` reference in `w->gpu_slot[slot]`.
   - **Op 27 (`win_gpu_present`):** `(win_id, 27, &req)` where `struct win_gpu_present_req` carries:
     `slot`, `in_fence_fd` (`-1` or a `sync_file` fd from `EXECBUFFER`), `flags` (`WIN_GPU_FIFO` vs
     `WIN_GPU_MAILBOX`), and up to 4 `damage` rects (`VK_KHR_incremental_present`!). Returns `serial` (and writes
     out `release_fence_fd` or signals release via `win_frame_wait` when another slot replaces it on screen!).
   - **Op 28 (`win_gpu_clear`):** releases all imported `gpu_bo` slots of `win_id` (also called automatically on
     window close or process exit).
   - **CPU fallback & Screenshots:** Because `gpu_bo` on Intel (`I915_GEM_CREATE`) and mappable virtio blobs are
     backed by pages reachable via `gpu_bo_page()`, if the GPU composer is off, or a screenshot / thumbnail is
     taken (and `!no_capture`), the kernel waits for `in_fence` (bounded timeout) and reads the pixels via
     `gpu_bo_page()`. Thus screenshots, window switcher thumbnails, and CPU fallback continue to work seamlessly!
2. **Composer imports window `gpu_bo` directly:**
   - Extend `struct compose_layer` (or a sideband fd/handle table on `/dev/compose` `COMPOSE_WAIT`) so the composer
     receives the `gpu_bo` handle/PRIME fd and `in_fence` for GPU-backed window layers, imports them into Vulkan
     once per swapchain generation, waits on `in_fence` on the **GPU queue** (no CPU stall!), and composites them!
3. **Upgrade `tools/venus/wsi.c` to v2 + add `VK_PRESENT_MODE_MAILBOX_KHR` & `VK_KHR_incremental_present`:**
   - When the driver supports `VK_EXT_external_memory_dma_buf` + `VK_KHR_external_fence_fd` (`SYNC_FD`):
     - Allocate 3–4 linear (or DRM-modifier matching) swapchain images, export PRIME fds once at
       `vkCreateSwapchainKHR`, register them via `C3_win_ctl` op 26.
     - In `vkQueuePresentKHR`: export the render completion `SYNC_FD` fence and call op 27 — **0 `vkCmdCopyImageToBuffer`,
       0 `vkWaitForFences` on CPU, 0 `memcpy`!**
   - Even on macOS Venus (where `PRIME` export is unavailable and v1 staging stays):
     - Add **`VK_PRESENT_MODE_MAILBOX_KHR`** (triple-buffered non-blocking latest-frame replacement) and
       **`VK_KHR_incremental_present`** (`VkPresentRegionsKHR`: only copy and `win_present_rect` the damaged
       sub-rectangles of the swapchain image!). For **Lara / WebKit**, `VK_KHR_incremental_present` /
       `EGL_KHR_swap_buffers_with_damage` via Zink immediately cuts typing, hover, and small animation bandwidth by
       **90–98%** even on macOS QEMU!

**Verification.**
- Extend `tools/venus/wsitest.c` to test `MAILBOX`, `VK_KHR_incremental_present`, resize storms, and zero-copy
  PRIME swapchains.
- Measure `vk-triangle` FPS and CPU % at 1920x1080 (`CPU %` of the app during 60 FPS `FIFO` should drop to near 0%).

---

### Stage D8: Fullscreen direct scanout bypass (zero-compositor path for games and fullscreen video/WebKit)

**Problem.**
When a game or video player/browser runs in full screen (`win_is_fullscreen(id) == true`), compositing its window
into another full-screen buffer wastes 16–33 MB/s of memory bandwidth per frame (1–2 GB/s at 60–120 Hz) and adds
an extra frame of compositor latency.

**Files to change.**
- `gui/compositor.c`, `proc/composer.c`, `sdk/include/display.h`
- `drivers/vgpu_display.c`, `drivers/intel/igd_c3os.c`

**Exact changes.**
1. **Eligibility condition (`can_direct_scanout()` in `gui/compositor.c`, checked every frame under `lock`):**
   - `full_id >= 0` (a window `w` is currently fullscreen) **and**
   - `w` has a pending or active GPU buffer (`w->gpu_front_bo` with signalled `in_fence`, matching `screen_w x screen_h`
     and `mode.pitch`, opaque XRGB/BGRX format) **and**
   - **nothing lies above `w`**: `!session_shield()`, `!gui_trusted_prompt_showing()`, `!trusted_shown()`,
     `!winswitch_panel()`, `!hint_on` (the 3-second "Press [paw] to leave full screen" toast has expired), no
     ringing alarm card (`nov == 0`), no active privacy recording sign (`full_signs() == 0`), and
     `hw_cursor || pointer_hidden` (no software cursor needed).
2. **Fast path:**
   - Call `disp->present_buffer(w->gpu_front_bo, &full_rect, 1)` directly! Neither the CPU `scene` nor `/dev/compose`
     runs a shader or touches a single pixel.
   - Hold a `gpu_bo_get()` reference on the scanned-out buffer until the next flip confirms completion, then signal
     the previous slot's release fence back to `wsi.c`.
3. **Instant un-bypass (1-frame safety transition):**
   - The moment *any* condition in (1) becomes false (user presses `Super`, moves mouse without `hw_cursor`, an
     alarm rings, privacy indicator lights up, or screen locks), `gui/compositor.c` marks `scene_dirty = true` and
     runs the normal composer / CPU `show()` path, which atomically replaces the display's scanout buffer before
     drawing the overlay or lock screen.

**Verification.**
- Fullscreen test (`tools/fullscreen-test.py` extended with a GPU client): verify entry, 3-second hint -> direct
  scanout switch, alarm popup un-bypass, `Super` exit, and `Super+L` lock screen transition with 0 visual glitches
  or leaked `gpu_bo` references.

---

### Stage D9: Raw relative pointer lock & persistent Mesa shader cache (Games & WebKit 3D)

**Problem.**
1. First-person 3D games and WebKit's Pointer Lock API (`Element.requestPointerLock()`) stop turning when the cursor
   hits `x = 0` or `x = screen_w - 1`.
2. Every launch of a Vulkan app, Zink/OpenGL app, or WebKit GPU process logs that Mesa cannot create its shader
   cache (`docs/graphics/vulkan-package.md` section 2) and recompiles every SPIR-V / GLSL shader from scratch on the CPU,
   causing heavy startup and mid-game frame hitches.

**Files to change.**
- `sdk/include/win.h`, `gui/compositor.c`, `gui/pointer.c`, `gui/evqueue.c`, `proc/sys_c3.c`, `proc/restrict.c`
- `sdk/tools/venus/meoos.h`, `sdk/rust/meovk`, `docs/security/sandbox-design.md`, `docs/ui/pointer.md`

**Exact changes.**
1. **Relative Pointer Lock (`win_set_pointer_lock(win, on)`, `C3_win_ctl` op 29):**
   - **Same anti-abuse security gate as `win_set_fullscreen` (`gui/fullscreen.c`):** requires the window to be
     focused, untrusted, active session, and a real user click or key press in that window within the last 1 second
     (injected input does not count!). Automatically broken by `Super`, focus loss, lock screen, system prompt, or
     window close (and optionally `Esc` when not fullscreen, or a 3-second top hint).
   - While locked: hide the cursor, keep `(rmx, rmy)` pinned at the window's center, and deliver `WIN_EV_MOUSE_MOVE`
     events with **raw unaccelerated device `(dx, dy)`** in `ev.x, ev.y` (with a flag bit in `ev.button` or
     dedicated `WIN_EV_RAW_MOTION` so existing event loops never confuse relative deltas with client coordinates;
     in `evqueue.c`, consecutive queued relative motion events **sum** `ev.x += dx; ev.y += dy` instead of
     overwriting!).
2. **Persistent Mesa Shader Cache (`MESA_SHADER_CACHE_DIR`):**
   - In `sdk/tools/venus/meoos.h` (and `meovk::entry()`), if `C3_APPDATA` is set in the environment and
     `MESA_SHADER_CACHE_DIR` is not, create `<C3_APPDATA>/mesa-cache` (`mkdir`, mode `0700`) and set
     `MESA_SHADER_CACHE_DIR` to it (`MESA_SHADER_CACHE_MAX_SIZE=64M`). Apps already have read/write sandbox access
     to their own `C3_APPDATA` folder!

**Verification.**
- Host unit test for relative motion summing in `evqueue` and pointer-lock escape conditions.
- Run a Vulkan/Zink test twice: verify the second start hits `<C3_APPDATA>/mesa-cache` and skips shader compilation.

---

### Stage D10: Intel GPU isolation fix, composer scheduler priority, and WebKit child GPU surfaces

**Problem.**
1. Four registers (`0x18590`, `0x185A0`, noted in `docs/graphics/gpu-compositor.md` and `docs/graphics/intel-render-design.md`) failed
   `igdiso` between contexts, keeping `igdaccess` locked to `root` at boot so normal sandboxed games and WebKit's
   GPU helper cannot open `/dev/gpu0` out of the box.
2. When a game or WebGL tab submits heavy 20 ms draw batches, the desktop composer must never starve behind them.
3. Lara / WPE WebKit renders web pages with multiple composited layers (scrollable page tiles + `<video>` +
   `<canvas>` WebGL). Flattening everything into one surface re-uploads unchanged DOM UI when only a `<video>`
   or `<canvas>` updates.

**Files to change.**
- `drivers/intel/lrc.c`, `drivers/intel/gt.c`, `drivers/intel/isotest.c`, `drivers/intel/turns.c`,
  `drivers/intel/execlists.c`
- `sdk/include/win.h`, `gui/compositor.c`, `proc/composer.c`

**Exact changes.**
1. **Close the `igdiso` register leak (`drivers/intel/lrc.c`, `gt.c`):**
   - Explicitly clear/reload the non-context-saved registers (`0x18590`, `0x185A0` and the other two reported by
     `igdiso`) in the kernel prologue/epilogue ring commands emitted around each `execlists` batch between
     different `render_file` owners, re-run `igdiso` on the target PC until 0 registers leak, and allow
     `igdaccess programs` under the `gpu` sandbox permission.
2. **Strict Composer Priority & Time-Slice Accounting (`proc/gpu_sched.c`, `execlists.c`):**
   - `gpu_sched.c` already tracks `composer` (true for `gpu_file_composer()`) and fair `o->time` across app owners! Verify
     under load (a compute/render stress loop submitting 15 ms batches back-to-back) that `GPU_SCHED_COMPOSER_RUN` always
     lets the composer preempt at the next batch boundary within `< 8 ms`, and cap non-composer single-batch
     watchdog timeout so a runaway WebGL shader gets reset without tripping the composer's 500 ms `DONE_US`.
3. **Optional Child Sub-surface per Window (for Lara / WebKit Video & WebGL):**
   - Allow a window to attach up to **2 clipped sub-surfaces** (`win_subsurface_set(parent_win, slot, x, y, w, h, z_under_or_over)`
     backed by a `win_gpu_import` buffer from D7).
   - Lara's UI chrome and static DOM stay in the main window surface (0 redraws), while a 60 FPS `<video>` decoder
     or `<canvas>` WebGL process flips its own `gpu_bo` directly into the sub-surface layer of the GPU composer!

---

## 5. Benchmarking and acceptance criteria

| Workload | Tool / Test | Target metric |
|---|---|---|
| 2D Desktop (idle, typing, drag, focus, resize at 1080p) | `tools/guiperf.py measure` & `keys` | `GUI CPU` < 2 % typing, 0 full-screen redraws on title/focus change, key-to-screen median < 10 ms with VBlank late latching (D1, D3) |
| GPU Composer (8 overlapping windows, 1080p) | `tools/gpu-measure.py` + `composer selftest` | **0 pixel differences** vs CPU; `copy_us == 0` on Intel; shader `fence_us` cut by >2x on stacked windows; kernel `export` RAM cut by 16–33 MB (D4, D5, D6) |
| Browser / WebKit partial updates (caret, typing, scroll) | `wsitest` incremental present + Lara | 90%+ reduction in uploaded/copied bytes per frame via damage rects (D7) |
| Windowed 3D Game (`FIFO` and `MAILBOX` at 1080p) | `vk-triangle` / `pkg-test.py --fps` | 0 CPU pixel copies on PRIME backends; 0 `1 ms` sleep polls; tear-free uncapped rendering in `MAILBOX` (D2, D7) |
| Fullscreen 3D Game / Video | `fullscreen-test.py` + GPU client | Direct scanout active (0 composer dispatches per frame); instant 1-frame fallback on `Super`, lock screen or system prompt (D8) |
| Desktop responsiveness under 100% GPU game load | `vkcompute` loop + window drag | Hardware cursor locked to monitor Hz; composer maintains 60+ FPS without hitting `overdue()` (D3, D10) |

Before merging any stage:
1. Host tests (`make -C tests/host`) and shader self-tests (`composer selftest any`) pass.
2. Both `SOC=qemu-virt` and `SOC=qemu-pc` build cleanly with zero new warnings.
3. `tools/guiperf.py shots` / `composer check` confirm pixel-exact rendering at 100% scale, and security tests
   confirm trusted prompts and lock screens never leak to or stay behind GPU buffers.
4. Update the matching live docs (`gui.md`, `compositor-perf.md`, `frame-timing.md`, `gpu-compositor.md`,
   `display-interface.md`, `vulkan-package.md`, `intel-gpu-design.md`, `intel-render-design.md`) in the same commit
   as each stage lands.
