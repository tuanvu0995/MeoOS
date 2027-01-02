# Display server: what is redrawn, what it costs, how to measure it

The display server (`gui/compositor.c`, described in [gui.md](gui.md)) redraws only what changed. This
document says how, gives the contract apps can rely on when they present, shows how to measure the display
server with `guiperf`, records the numbers before and after the change, and ends with the rules for code
inside the display server (section 6).

## 1. How a frame is made

- **Damage.** Code that changes what is on the screen calls `damage(x, y, w, h)`. Up to 16 rectangles are
  kept; two are joined when that adds no pixels, and a full list becomes one rectangle around everything.
  `scene_dirty = true` still means "the whole screen" and stays correct for code that does not know better
  (focus changes, popups, minimize, maximize, settings).
- **Who damages what.** The clock damages the bar once a second. Hovering damages the bar or one title bar.
  A dragged window damages its old and new place (its frame; there are no shadows). A present damages the presented part
  of the window, only where no window in front covers it with its opaque part.
- **Presents that change little.** Where nothing is drawn over a window (no other window in front, no
  popup) the scene holds an exact copy of its client pixels. A present from such a window is
  compared with the scene row by row and only the rows that differ are damaged, in up to 4 bands (rows
  closer than 16 are one band). The columns under the frame's border and the rows with rounded corners
  cannot be compared: the last rows (and in a frameless window the first ones) are always redrawn. Comparing a row
  costs about as much as copying it twice, composing it costs more, so a present that changes nothing costs the
  display server about half of what it did and reaches neither the scene nor the screen.
- **Composing.** Each damaged rectangle is redrawn into `scene`, clipped to it (`gfx_clip_base`). A
  rectangle inside the opaque part of a window is drawn from that window up: no desktop color, nothing behind
  it. Other rectangles are split around the frontmost window that covers a quarter or more of them. A window
  that a window in front hides completely inside the rectangle is skipped. The body colour under the client
  pixels is not drawn (`gfx_fill_hole`).
  If any rectangle touches the bar, the whole bar is redrawn, because the bar is laid out from live figures.
- **Showing.** The server's pixels reach the display only through `present()` of the
  [display interface](display-interface.md) (`gui/splash.c` uses it too, for the boot and shutdown screens;
  the server holds `splash_screen_lock` around its call, so it never draws over the shutdown screen). Two layers
  lie above the scene: the notification overlay and, on top, the pointer. `show()` takes all changed rectangles of
  a frame, clips them to the screen, saves the scene pixels under what they cover of each layer, paints the layers
  into the scene, calls `present()` once with the whole list and puts the saved pixels back. The scene therefore
  never holds a layer outside that call, which is what screenshots and the comparison of presents rely on. A change
  of the overlay goes into the same call as the frame composed with it. A pointer move presents its old and new
  place (one rectangle when they overlap). Where the display has a hardware cursor the pointer is not a layer: a
  move is one `cursor_move()`. The buffer for the saved pixels holds at most the bell, the history panel and the
  pointer (about 600 KB). It is sized when the overlay is laid out, never while a frame is shown: 128 KB from the
  start (`UNDER_KEEP`), more while the history panel is open.
- **Login and lock screen.** While `session_shield()` is true (docs/ui/login-lock.md) `compose()` draws only
  `session_draw()`, always the whole screen, and `show()` leaves the notification overlay out (also while the
  administrator dialog is up, when the whole screen is redrawn each frame under a dim). The loop
  drops the damage of apps that present behind the shield and redraws the shield only when
  `gui/session.c` asks (`gui_redraw()` after a key or a state change, `session_tick()` once a second: true
  when the minute or a retry countdown changed). When the shield goes, the whole desktop is composed once.
- **Pacing.** The loop sleeps until it is woken or a deadline of its own is due ([gui.md](gui.md#when-the-loop-wakes)).
  A frame is composed when there is damage and its time has come: frames keep a regular grid of the display's
  refresh period (16.7 ms at 60 Hz), so a frame that is late does not move the next ones, and the first frame
  after a quiet time comes at once and starts a new grid. The loop waits for the frame to the microsecond. The measurements on this page were taken with the
  loop of an earlier version, which polled every 8 ms.
- **No animations.** A change is shown in one frame; the approved design has no animations and no timers
  besides the clock. (Short fades for open, close, minimize, restore and maximize were built and measured
  during this work and are kept on the branch `compositor-transitions`; they are not part of the display
  server. The hooks for the current design ([animations.md](../ui/animations.md)) are built but switched off until
  the display path can composite on the GPU.)
- **Screen size.** `screen_w`, `screen_h` are read from the display once at start. In
  `gui/compositor.c` the names `GUI_W` and `GUI_H` stand for these two variables (see the comment at the
  top of the file); given on the make command line they are the size asked for from QEMU ramfb.
- **gfx fast paths** (same pixels as before, checked with the screenshots of section 4): opaque runs are
  filled and copied 16 to 32 bytes per step; rounded rectangles and borders do coverage math only in their
  corners; shadows draw spans between the corner columns, take the straight edges from a small table and
  compute distances only in the four corners (the server draws no shadows today); blending handles red and blue in
  one multiplication. `memcpy` copies 32 bytes per step on 64-bit targets.

## 2. App present contract

What an app can rely on when it shows its drawing (`sdk/include/win.h`):

| Question | Answer |
|---|---|
| Rectangle | `win_present_rect(id, x, y, w, h)`: pixels, relative to the top left corner of the client area (the part below the title bar and the menu strip), `x`, `y` plus width and height. It is clipped to the client area; a rectangle that lies outside is ignored. `win_present(id)` is the whole client area |
| Several calls | Allowed. Until the display server takes them (when its next frame is due) all rectangles of a window are joined into **one** rectangle around them. Two small rectangles far apart therefore count as the large rectangle between them. If nothing is drawn over the window, the display server finds the rows that really changed by comparing (section 1), so the cost is the comparison of that large rectangle, not its redraw; if the window is partly covered or a popup is open, all of its visible part is redrawn |
| When it shows | With the next frame: at once after a quiet time, else at most one frame per refresh period. The call never waits and takes no lock (it stores the rectangle with interrupts off) |
| Buffer | One buffer per window, shared: the display server reads it while composing and the app writes into it. The app may draw again at once, but a frame composed in between shows whatever is in the buffer at that moment, also for other reasons than a present (a window moved over it). Draw off screen and copy the finished part into the window buffer, as c3ui does, or keep each change short |
| Resize, maximize | The window gets a new buffer holding the old content (the rest in the background colour) and the app gets `WIN_EV_RESIZE`. The screen keeps showing that until the app presents its first frame of the new size, or for 500 ms (`STAND_MS`); a drag takes its next size only then. The app calls `win_surface()` again, redraws everything and presents the whole window. The old buffer stays valid until that `win_surface()` call and is freed there |
| Frame answer | `win_request_frame()` presents and asks: one `WIN_EV_FRAME` says when it reached the screen, or that it was not shown ([frame-timing.md](frame-timing.md)) |
| Second buffer | Optional: `win_buffer_add()`, `win_flip()`. The server reads the front buffer only and swaps under its lock ([frame-timing.md](frame-timing.md)) |
| Minimize, restore | Presents of a minimized window are dropped. On restore the display server redraws the window from its buffer; the app does not have to present again |
| Covered windows | Only the part that no window in front covers is redrawn; a fully covered window costs the display server nothing. The app still pays for its own drawing |
| Title, menus | `win_set_menus` with an unchanged description returns at once. `win_set_title` redraws the whole screen even for the same title: do not call it every frame (**Planned:** damage only the title bar) |

Measured cost for the display server (800x600, `--icount 0`, section 4): a present of a whole 700x520
window in which one text line and the status line changed takes a frame of about 0.6 ms and 28 000 redrawn
pixels (typing in Editor); before the comparison it was 1.6 ms and 315 000 pixels, and before damage
tracking 179 ms. `gfx_shadow` was then the largest part of a window's drawing; windows have no shadows now,
and the figures have not been taken again.

**Do:** present the rectangle that changed, when it changed. **Do not:** redraw and present the whole
window on a timer. The Rust toolkit does this since `ui/frame.rs` (docs/ui/ui-guide.md, "What is drawn"): it draws
only a frame that differs, presents the changed rectangle and blinks the caret alone. The figures of section 4 were
taken before that.

## 3. How to measure

The display server reports every frame to `gui/guiperf.c` (two clock reads and a few additions per frame,
always on). On the console:

```
guiperf reset     start a measurement
guiperf           frames, frame times (min/avg/p95/max), damaged and drawn pixels per frame, time per part
                  of a frame (desktop color (printed as `wallpaper`), windows, bar, copy to the screen),
                  key-to-screen times, CPU time per task, memory
guiperf frames    the last 1024 frames one by one (start time, duration, damaged pixels)
guiperf wins      the windows back to front with the positions of their buttons (for the test tool)
```

`tools/guiperf.py` boots a private QEMU for each run (no window, no TCP ports, its own copy of a disk
image), sends pointer and key events through QMP and reads those counters:

```
make SOC=qemu-virt BUILD=build-arm64
tools/guiperf.py measure --runs 3 --icount 0     # the table of section 4
tools/guiperf.py idle --runs 3 --icount 0        # Terminal, Editor, Files, Settings open and untouched, 30 s
tools/guiperf.py keys --runs 3 --icount 0        # key to first and last frame, frames and CPU per key
tools/guiperf.py soak --cycles 150               # open, drag, minimize, restore, maximize, close; leaks, faults, picture
tools/guiperf.py shots --label after             # screenshots of eight fixed scenes, to compare two builds
tools/guiperf.py profile --what drag             # sampled profile of the gui task (--task '' for all tasks)
```

`tools/guiperf.py input` moves the pointer over System Settings, Files and Editor and scrolls the last two
with the wheel; "other tasks" is what the apps spend. For another screen size build with
`make ... BUILD=<dir> GUI_W=1920 GUI_H=1080` and pass that `--elf`.

`--screen virtio-gpu-pci` measures on virtio-gpu instead of ramfb (a screenshot there does not contain the
hardware pointer). `--elf` selects another build, `--out` the directory for logs, pictures and JSON results (default
`build-arm64/guiperf`). `--icount 0` makes guest time a function of executed instructions (1 instruction =
1 ns, a 1000 MIPS machine): CPU times are then instruction counts and do not depend on how busy the host
is. They compare two builds exactly; they do not predict a real machine. Without it the guest clock follows
the host.

Definitions. *GUI CPU*: run time of the `gui` task. *Other tasks*: every task except `gui` and the idle
loop (apps, shell, services); in the static scenarios `measure` warns when they exceed 2 %, which means an
idle app keeps working. *Key to screen*: two times per key, from the moment the display server reads the key press.
*First frame*: to the end of the first frame that shows pixels an app presented, which is when the character is on
the screen. *Last frame*: to the end of the last such frame within 250 ms, which is when everything the app drew
for the key is on the screen; a c3ui app draws two passes per key, so this is one frame interval (16 ms) later
whenever the second pass changed a pixel, and it also catches an unrelated frame (the blinking text cursor) that
falls into the window. *Frames per key* tells the two cases apart. Keys are sent 350 ms apart;
`tools/guiperf.py keys` runs only this scenario. *Loop passes*: iterations of the display server's loop.

A baseline is the same tip with only the counters: take `gui/guiperf.c`, `gui/guiperf.h`, the `COUNT`
lines of `sdk/gui/gfx.c`, and the calls `guiperf_wakeup`, `guiperf_frame`, `guiperf_key`, `guiperf_shown`,
`guiperf_part`, `gui_mem_stats` and `gui_win_info` in `gui/compositor.c`, on top of the commit before this work.

## 4. Results

Base: `main` at 8646dbf. "Before" is that tip with the counters only, "after" is this work on the
same tip. 800x600, `--icount 0`, 3 runs each; median, with the range where the runs differ.
After the rebase onto `main` at 5e2483e (text input, the virtio layer, amd64) one run of each check
gave the same picture: four apps idle 87.89 % before and 0.63 % after, typing 2.51 %, key to screen 18.7 ms,
40 soak cycles passed. The amd64 build (`SOC=qemu-pc`) compiles and boots to the desktop with partial
redraw; it was not measured.

| Scenario | GUI CPU %, before | after | GUI CPU ms, before | after | Frame avg / max (us), before | after | Redrawn px per frame, before | after | Machine idle %, before | after |
|---|---|---|---|---|---|---|---|---|---|---|
| idle desktop | 0.56 | 0.07 | 56 | 7 | 5511 / 5515 | 602 / 604 | 480000 | 20800 | 99.3 | 99.8 |
| 3 windows, static | 64.55 (62.68-65.46) | 0.32 | 6493 (6327-6588) | 32 | 109152 / 128995 | 395 / 672 | 480000 | 19533 | 26.3 (25.9-28.6) | 98.2 |
| 5 windows, static | 79.35 (78.80-82.28) | 1.07 (1.07-1.08) | 8060 (7914-8316) | 108 | 162720 / 195692 | 1487 / 5819 | 480000 | 87726 | 9.7 (6.4-10.2) | 96.4 |
| drag a window (5 open) | 77.75 (76.68-82.67) | 9.30 (8.10-9.67) | 4723 (4679-4998) | 559 (486-581) | 164021 / 209413 | 2515 / 8264 | 480000 | 105075 | 12.6 (6.7-12.6) | 88.2 (87.8-89.4) |
| open/close a window x8 (5 open) | 84.61 (84.54-85.51) | 2.04 (1.97-2.12) | 4199 (3739-4222) | 268 (261-280) | 180403 / 210343 | 2683 / 10277 | 480000 | 151075 | 2.4 (2.2-2.5) | 95.0 |
| maximize/restore x4 (5 open) | 86.67 (85.08-87.05) | 1.49 (1.39-1.50) | 2165 (1873-2393) | 88 (84-88) | 169805 / 209177 | 1503 / 9151 | 480000 | 130273 | 2.3 (1.4-3.0) | 95.6 (95.6-95.8) |
| minimize/restore x4 (5 open) | 83.41 (82.55-83.78) | 2.18 (2.12-2.31) | 1981 (1667-2212) | 132 (121-134) | 171276 / 199082 | 2143 / 8566 | 480000 | 142063 | 0.8 (0.3-1.3) | 94.6 (94.4-94.7) |
| typing in Editor (5 open) | 83.99 (83.06-84.46) | 2.53 (2.52-2.57) | 6766 (6674-6849) | 203 (203-206) | 178725 / 205092 | 598 / 5160 | 480000 | 27564 | 0.0 | 88.6 (88.6-88.7) |
| single keys in Editor (5 open) | 84.03 (83.34-84.73) | 0.77 (0.76-0.78) | 2607 (2153-3409) | 96 (95-98) | 178441 / 219973 | 738 / 3313 | 480000 | 20190 | 0.0 | 95.7 |

| Scenario | Frames/s, before | after | Other tasks CPU %, before | after | Loop passes/s, before | after | Heap MB, before | after |
|---|---|---|---|---|---|---|---|---|
| idle desktop | 1.0 | 1.0 | 0.18 (0.14-0.18) | 0.11 (0.08-0.16) | 96 (96-97) | 121 | 5.65 | 5.65 |
| 3 windows, static | 6.2 (5.9-6.3) | 3.0 | 8.73 (8.61-9.09) | 1.50 | 33 (31-34) | 121 (120-121) | 12.36 | 12.36 |
| 5 windows, static | 5.3 (5.3-5.5) | 6.9 (6.7-7.0) | 11.00 (10.89-11.33) | 2.51 (2.51-2.52) | 14 (10-14) | 120 (119-120) | 15.50 | 15.50 |
| drag a window (5 open) | 5.2 (5.0-5.5) | 37.6 (33.0-38.8) | 10.64 (9.68-10.73) | 2.52 (2.47-2.52) | 15 (9-16) | 111 (110-112) | 15.50 | 15.50 |
| open/close a window x8 (5 open) | 5.2 (5.2-5.3) | 7.8 (7.1-8.2) | 11.50 (10.54-11.77) | 2.62 (2.62-2.63) | 5 | 119 (118-119) | 16.15 (15.50-16.16) | 15.50 |
| maximize/restore x4 (5 open) | 5.4 (5.1-5.6) | 7.8 (7.5-8.3) | 11.88 (10.67-11.92) | 2.90 (2.83-2.92) | 6 (5-7) | 119 (118-120) | 17.20 | 15.50 |
| minimize/restore x4 (5 open) | 5.5 (5.4-5.7) | 9.6 (9.5-9.9) | 16.11 (15.36-16.24) | 3.18 (3.16-3.30) | 6 (5-6) | 119 | 18.65 (17.21-18.67) | 15.50 (15.50-15.51) |
| typing in Editor (5 open) | 5.4 (5.3-5.6) | 17.9 (17.2-18.2) | 16.00 (15.53-16.93) | 8.80 (8.74-8.83) | 5 | 119 (117-119) | 18.69 (17.26-18.69) | 15.50 |
| single keys in Editor (5 open) | 5.2 (5.1-5.4) | 6.2 | 15.97 (15.27-16.66) | 3.53 (3.50-3.53) | 5 | 120 | 18.64 (17.21-18.64) | 15.50 |

How to read it:

- Percentages of the scenarios with an action (drag to single keys) depend on how long the measurement ran;
  compare their "GUI CPU ms" columns.
- "Other tasks" fell because the apps no longer wait for a display server that used the CPU for 160 ms at
  a time; what is left is the apps' own periodic redraw (section 2).
- Before, the loop came round only 5 to 33 times a second with windows open (one pass per composed frame)
  and reads at most 64 input events per pass, while the virtio input queue holds 32. A pointer moving at
  60 Hz produces about 180 events a second, so input was read late and could overflow that queue.

**Four apps open and untouched** (Terminal, Editor, Files, System Settings; 30 s; 3 runs):

| | GUI CPU % | Other tasks CPU % | Machine idle % | Frames/s | Frame avg (us) | Redrawn px per frame |
|---|---|---|---|---|---|---|
| before | 87.25 (85.74-87.76) | 7.83 (7.81-7.88) | 4.93 (4.35-6.42) | 5.6 (5.5-5.6) | 168266 | 480000 |
| after | 0.63 (0.62-0.63) | 1.67 (1.67-1.69) | 97.70 (97.68-97.70) | 5.0 (4.9-5.0) | 840 | 17378 |

**Key to screen** (single keys into Editor, 5 windows open; median of each of the 3 runs, ms; these are
"last frame" times, taken before the first frame was recorded separately): before
162.1, 164.9, 177.5; after 10.6, 13.5, 18.9. The largest value of a run is 202 to 220 before and 229 to 248
after: that is a frame for the blinking text cursor or the status line that falls inside the 250 ms window
of a key, not a late character. Before, only 13 to 20 of the 40 keys produced a frame of their own within
their window.

With both times recorded (3 runs of `tools/guiperf.py keys --icount 0` on `main` at 96fae94, the
fixed-width font and the flat bar included): first frame 13.5 to 13.6 ms median, 14.6 to 16.1 ms at the
95th percentile, 18.0 ms at most; last frame 13.8 to 14.1 ms median with the 220 to 245 ms tail described
above; 1.23 to 1.25 frames per key; 4.2 ms of CPU in Editor and 2.2 ms in the display server per key.

**Memory.** The display server's own buffers are three of screen size: the framebuffer, the scene and the
wallpaper, 1.92 MB each at 800x600, 5.76 MB of the 5.92 MB the whole system's heap holds with an empty
desktop. Every window adds its pixel buffer (5.03 MB for the five windows of the scenarios); a c3ui app
keeps a second buffer of the same size on its side. New: the old buffer of a resized window is freed as soon as its
owner has fetched the new one; before, a window that had been maximized once kept it until it was closed or resized
again (1.7 MB for Editor: the 17.2 to 18.7 MB in the "before" column against 15.5 MB after).

The full-screen buffers were looked at. The scene is kept: it is what makes partial redraw, the
comparison of presents, the pointer and the overlay cheap, and it is the source of the driver's `present()`
call. The wallpaper buffer is gone since the desktop became one flat color (docs/ui/design-system.md,
"Desktop"): `draw_from()` fills the color into the rectangle it redraws, so the server's own buffers are two
of screen size, and the figures above that count three are from before that change. Both have since left the
kernel heap for pages of the pool (`screen_alloc()`, [kernel.md](../kernel/overview.md#memory)).

At 1920x1080 (ARM64, 128 MB, both ramfb and virtio-gpu, three apps), a window of 500x454 takes about 1 MB of the
pool and a maximized one about 8 MB, which is its pixel buffer (1920x1030x4); with TextEdit, Files and Task Manager
all maximized 54 of the pool's 93 MB were free. While a window is resized it briefly has up to three buffers of
about its size (the new one, the picture that stays on screen until the app has drawn, the old one), so about
24 MB for a maximized one; a resize that finds no memory does not happen.

**Soak test** (`tools/guiperf.py soak --cycles 120`): each cycle starts the Hello app, drags its window,
minimizes and restores it, maximizes and restores Editor, raises the Hello window from the bar and closes
it; every step is checked for its effect. Result: all 120 cycles ran, no step without effect, no fault line
on the console. The heap held 12 956 800 bytes in 143 blocks after the first cycle and 12 956 752 bytes in
141 blocks after the last (it moved between 12 956 720 and 12 956 768 on the way). The picture below the
bar after the last cycle is identical to the one after the first.

**Screenshots.** The scenes then were seven; an eighth, System Settings on Users & Groups, was added later
because it has a text field that reaches past the window's edge, which none of the seven had (a rounded
rectangle written past the right edge of its clip went unnoticed; `tools/gfx-test.sh` now checks every
primitive on every edge). Seven fixed scenes (three windows, one raised, dragged, Start menu, dark mode, maximized,
minimized) are the same before and after except for the CPU and memory figures in the bar (and the bell
next to them, which moves with their width), the blinking text cursor, and in two scenes the pointer, which
the slow "before" build had not moved yet when the picture was taken. The same scenes work at 1024x768
(`SOC_CFLAGS="-DGUI_W=1024 -DGUI_H=768"`).

## 5. Known issues and what is not verified

- **Input is polled.** The loop wakes about 120 times a second also when nothing happens: 0.07 % of the CPU on
  the measured machine. **Planned:** sleep until a frame is due or the input driver reports an event
  (`drivers/vinput.h` offers `vinput_set_notify`; the server does not use it yet).
- The numbers are instruction counts on one emulated CPU model. No run on real hardware and no host-clock
  run on a quiet host was made.
- 1024x768 was checked with the seven screenshot scenes only, not measured.
- Dark mode, the Start menu and window menus were checked by screenshot, not measured.
## 6. Rules for code in the display server

Everything on the screen is drawn into `scene` by `draw_from()` (desktop color, windows back to front, bar,
popup), clipped to the rectangle being redrawn. Code that changes what should be on the screen does not
draw: it changes its state and says which part of the screen is now out of date. All of these are called
with the display server's lock held.

| Call | Use it for |
|---|---|
| `damage(x, y, w, h)` | a rectangle in screen pixels (clipped to the screen) |
| `damage_win(w)` | a whole window: its frame (`win_bounds()`, which would reach `SHADOW_PAD` pixels beyond it; that is 0, there are no shadows). Call it before and after moving a window |
| `damage_in_win(w, x, y, ww, hh)` | a part of one window, in pixels from the top left corner of its frame (the title bar is `0, 0, w->w, TITLE_H`). Only the part that no window in front covers is redrawn; nothing happens for a minimized window |
| `scene_dirty = true` | the whole screen. Right for things that are rare and change a lot or an unknown part: focus and stacking order, a popup opening or closing, minimize, maximize, a setting or the theme. Wrong for anything that happens per pointer move, per key or on a timer |

Keep true when changing the drawing code:

- `win_bounds()` must cover everything `draw_window()` paints for a window, and `win_core()` must be a
  rectangle the window fills with opaque pixels. If the corner radius changes, change `win_core()` with it; if
  a window ever paints beyond its frame (a shadow), set `SHADOW_PAD` to how far.
- What follows the pointer without a click (hover states) is damaged in `hover_damage()`. A new hover
  effect needs its rectangle there.
- The bar is redrawn as a whole whenever a damaged rectangle touches it; code that draws it does not need
  to care.
- Never draw on the display's own buffer: it gets pixels through `present()` only. A new layer above the
  scene belongs in `show()`, with its rectangle saved and restored like the others.
- Do not set `scene_dirty` or damage the whole screen from the loop "to be safe": the result is the state
  before this work, 100 to 180 ms per frame with windows open.
- While a rectangle is redrawn, `gfx_clip_reset(&scene)` returns to that rectangle, not to the whole
  screen (`gfx_clip_base`), so drawing code can set and reset clips as before.

To check that a change did not bring back full redraws: on the console run `guiperf reset`, do the action,
run `guiperf`. `damage_px` is the average area redrawn per frame (480000 is the whole 800x600 screen),
`frames` how many frames were composed, `ft_avg_us` what one cost. `tools/guiperf.py measure --runs 1
--icount 0` gives the same per scenario for comparison with section 4; an untouched desktop must stay at
one frame a second, of the bar only (`UI_BAR_H` rows of the screen; the bar was taller when section 4 was
measured).
