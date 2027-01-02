# Capture: screenshots and screen recording

The design of the Capture app, the display server interface it needs, and what is built so far.

**Status.** Built: screenshots and screen recording without sound. The app (`capture`: control bar, Options,
Screen, Window and Area, countdown, PNG and WebM saving, thumbnail, shortcuts), the capture calls of the display
server and their permission rule ([gui.md](../graphics/gui.md#capture)), the pixel crate `c3pixel`, the logic crate
`capture-core`, the encoder crate `videoenc` and the WebM writer of `c3container`. Video is built on ARM64 only.
**Planned:** sound, the pointer in the picture, saving to the clipboard. Section 11 lists where the app differs
from the screens it was designed from.

## 1. What the app does

Capture is a Rust system app. It takes a picture of one of three targets:

| Target | What is captured |
|---|---|
| Screen | the whole composed screen |
| Window | one window, frame and title bar included |
| Area | a rectangle the user draws |

and produces one of two kinds:

| Kind | Format | State |
|---|---|---|
| Picture | PNG, 8-bit RGB | built |
| Video | VP8 in WebM (libvpx), a frame only when the picture changed, no sound | built, ARM64 ([Recording](#4-recording)) |

Principles: the app is small and flat, shows almost no explanatory text, and costs nothing while it is not
open (no background task, no cached frame).

## 2. Interface

### Control bar

A floating bar 28 px high, without a title bar, centred 24 px above the bottom of the work area
(`win::work_area`): at the bottom of the screen, or above or beside a dock that does not stay hidden. The
Options menu and the thumbnail are placed in the same area. From left to right:

```
[x]  [ Screen | Window | Area ]  [ Options v ]  [ Capture ]
```

- `x` closes the app.
- `Screen | Window | Area` is a segmented control.
- `Options` opens a menu 1 px above the bar: **Save to** (Screenshots, Desktop), **Timer** (None, 3 s, 10 s).
- The primary button says `Capture`, or `Record` for a video, and is as wide as its word; Enter does the same.

- `Picture | Video` is a segmented control; it is left out where the system cannot record.

**Planned** and left out until they work: **Save to: Clipboard** and **Show pointer**.

Colours and metrics come from `ui::theme`; the icons are those of `sdk/include/icons.h`. The bar keeps the line
colour around it also with the focus (`WIN_F_FLOATING`). The chosen target, kind and options are kept in the settings store
so the bar opens the way it was left.

### Area selection

The app takes one frame of the screen, shows it in a full-screen window and dims everything outside the
selection itself (`c3pixel::xrgb::shade`: 42 % of a warm dark colour in the light theme, 50 % black in the
dark one), so no alpha blending is needed from the display server. The selection is as large as the drag: 200
to 520 is 320; a drag that reaches the last column or row takes it in. The picture and the selection
are in real pixels at every interface size, so the label shows the size of the saved picture.

| Input | Effect |
|---|---|
| Drag on the dimmed part | draw a new selection |
| Drag inside the selection | move it |
| Drag one of the 8 handles (corners, middle of each side) | resize; dragging past the opposite edge flips |
| Arrow keys | move by 1 px; with Shift by 10 px |
| Enter | capture the selection |
| Esc | cancel |

A label beside the selection shows its size as `640 x 360`. The selection never leaves the screen and is never
smaller than 1 x 1. The last area is remembered (as `x,y,w,h` text in the settings store) and offered again,
fitted to the screen if its size changed. All of this is `capture_core::select`; the window only draws it.

### Window pick

A 2 px outline in the accent colour follows the window under the pointer (`select::pick_window`: the topmost
window whose frame contains the pointer). A click captures it; Esc cancels.

### Countdown

With a timer, one large digit is shown in the centre of the screen and counts down. Its window is closed
before the frame is taken, so it is never in the picture.

### Thumbnail

After a capture a thumbnail 160 px wide (`c3pixel::scale::thumbnail`) is shown at the bottom right of the work area
for 5 s.
A click shows the file in Files (a recording is played instead). A trash button on it deletes the file.

### Shortcuts

| Keys | Effect |
|---|---|
| PrtSc, or Super+Shift+5 | open the control bar; while recording, stop |
| Super+Shift+3 | capture the whole screen at once |
| Super+Shift+4 | start an area selection |

## 3. Saving

Built in `capture_core::name` (the app supplies the clock and the file system through the `Files` trait).

- Path: `<home>/Pictures/Screenshots/Screenshot_YYYY-MM-DD_HH-MM-SS.png`, or `<home>/Desktop/...` when
  **Save to** is Desktop. The time is local time. Names sort in the order the pictures were taken.
- Missing folders below the home folder are created one by one (`Pictures`, then `Screenshots`). The home
  folder itself is never created: without it, saving fails with `NoFolder`.
- A name that is taken gets a number before the extension: `..._2.png`, `..._3.png`, up to `_99`
  (`MAX_SAME_SECOND`); after that saving fails with `NoFreeName`.
- The name is chosen first and the file written next. Two programs saving a screenshot in the same second
  could pick the same name; only Capture writes to these names, so this is accepted.
- A recording: `<home>/Videos/Recordings/Recording_YYYY-MM-DD_HH-MM-SS.webm`, or on the Desktop, by the same
  rules.
- **Save to: Clipboard** has no file. **Planned**, and it needs an image type on the clipboard, which holds
  UTF-8 text only today (`include/clipboard.h`).

## 4. Recording

```mermaid
sequenceDiagram
    participant A as capture (record.rs)
    participant D as display server
    participant E as videoenc (libvpx)
    participant F as WebM file
    A->>D: win_capture (first frame: fixes the size)
    A->>D: win_set_recording(hidden window)
    Note over D: the "Stop recording" cell, with the time
    loop every 33 ms
        A->>D: win_capture
        A->>E: encode, only when the picture changed
        E->>F: c3container::webm, one cluster at a time
    end
    D->>A: WIN_EV_CLOSE (click on the cell)
    A->>F: finish: duration and length into the header
```

- **Start.** As a picture: the target from the bar, the countdown if a timer is set. Then nothing of the app is
  on screen. The top bar has a red cell with a stop square and the time (`win_set_recording`, programs of the
  system image only).
- **Stop.** A click on the cell, PrtSc or Super+Shift+5, the screen locking, or the recorded window closing.
  The file is then finished and the same card as for a picture shown, with the first frame and the file name;
  a click plays the recording in the Video app, the trash button deletes it.
- **Frames.** About 30 a second are taken and compared with the one before; an unchanged one is not encoded and
  its time goes to the frame before it, so a still screen costs a comparison and no bytes. The copy and the
  comparison are made for every frame.
- **Size.** Fixed by the first picture. A window that grows later is scaled down to fit, one that shrinks is
  centred on black; nothing is scaled up. A minimized window holds the last picture.
- **Encoder.** VP8, one thread, real-time settings, screen content mode, 3 bits per pixel per second
  (1.4 Mbit/s at 800 x 600, 6 Mbit/s at 1080p). Key frames at most 150 frames apart.
- **File.** WebM with one video track, times in milliseconds, a cluster per key frame. No index (Cues). A file
  that was never finished (power cut) reads up to the last whole cluster.
- **No sound.**

Cost, measured in QEMU under HVF (800 x 600, a window dragged for 5.6 s): 0.53 s of CPU time, about 10 % of
one core; the file of about 9 s was 379 KiB. On the development computer alone, encoding one 1080p frame takes
5 to 6 ms on one thread (libvpx's own tool); that was not measured inside MeoOS.

## 5. Code layout

```
rust/c3pixel/               pixel buffers and image formats, shared with the future Camera app
  src/frame.rs              Rect, Frame (borrowed, with stride), Image (owned), crop
  src/scale.rs              box-filter downscale, thumbnail
  src/xrgb.rs               XRGB8888 helpers: pack, unpack, to RGB bytes, dim
  src/png.rs                PNG encoder
  src/deflate.rs            the compressor behind png.rs
  examples/xrgb2png.rs      host tool: raw pixels to PNG, prints size and time
rust/capture-core/          Capture-only logic without windows or kernel calls
  src/name.rs               DateTime, file name, folders, free name
  src/select.rs             handles, hit test, drag, resize, move, fit, size label, window pick
rust/c3apps/src/bin/capture/       the app (section 8)
```

Both crates are `no_std` with `alloc`, have no external dependencies, use no `unsafe` (`#![forbid]`), no
floating point and no kernel calls. `capture-core` depends on `c3pixel` for `Rect` only.

Rules for `c3pixel`, so that other apps can build on it:

- One module per pixel format or file format. A new format (JPEG, YUV) is a new module; it does not change
  the existing ones. Shared buffer types stay in `frame.rs`.
- The format between modules is XRGB8888: one `u32` per pixel, `0x00RRGGBB`, top byte ignored on input and
  zero on output. It is what the display server composes and what a window surface holds.
- Pure functions only: no files, no windows, no clock. That is what keeps it testable on the host.

`c3apps` uses both as path dependencies; they are in-tree code, not third-party.

## 6. PNG

`png::encode(&Frame) -> Result<Vec<u8>, Error>` writes signature, `IHDR`, one `IDAT`, `IEND`: 8 bits per
channel, colour type 2 (RGB), no alpha, not interlaced. Each row uses the filter (None, Sub, Up or Paeth)
whose output has the smallest sum of absolute values. There is no decoder.

**Compression is our own, not a crate.** `deflate.rs` is a streaming zlib compressor of about 250 lines:
one block with the fixed Huffman codes, greedy matching through hash chains (16 candidates per position)
over the 32 KiB window. The alternative was the `miniz_oxide` crate. Reasons for writing it here:

- no dependency to pin, note and review (coding-style.md, section 4);
- size: the whole of `c3pixel` (PNG, compressor, crop, scale, helpers) is 12.8 KiB of code and tables for
  `aarch64-unknown-none-softfloat` at `opt-level = "s"`; a general deflate crate alone is several times
  that (not measured here, since the crate was not downloaded);
- screen content gains little from more: see the measurements.

The cost: with fixed codes a completely flat picture cannot go below about 13 bits per 258 bytes (a
1280 x 800 single-colour screen is 21 KiB where zlib reaches a few KiB), and photographs compress clearly
worse than with zlib. If the Camera app saves PNG, dynamic Huffman codes are the first thing to add; the
`Deflater` interface does not change.

Measured on the host (Apple silicon, release build) by re-encoding screenshots from `docs/screenshots/`
and comparing pixel for pixel with an independent decoder (Python `zlib`):

| Picture | Size | Raw RGB | Original PNG | Ours | Time |
|---|---|---|---|---|---|
| `ab-loader-gui-check.png` | 1200 x 300 | 1 080 000 | 100 194 | 108 175 | 15 ms |
| `bar-start-menu.png` | 800 x 600 | 1 440 000 | 82 919 | 86 238 | 17 ms |
| `bar-flat-taskmgr.png` | 800 x 600 | 1 440 000 | 77 262 | 80 998 | 17 ms |

So 4 to 8 % larger than the PNGs in the tree. Time inside MeoOS under QEMU is not measured yet.

Memory while encoding, beside the source pixels: the compressor's two tables (256 KiB), its sliding buffer
(at most about 130 KiB), four rows of scratch, and the output. Rows are streamed into the compressor, so
no second copy of the picture is made. Limits: sides up to 2^31 - 1, and less than 4 GiB of pixel data.

## 7. Display server interface

Agreed between the Capture, display server, SDK and sandbox work. Built: `win_capture`, `win_capture_targets`,
and the private-window mark `win_set_no_capture` that window thumbnails already had. **Planned:** the flags.

```c
int win_screenshot(uint32_t *dst, int dst_pitch, int dst_w, int dst_h, uint32_t flags);
int win_capture(const struct win_capture_req *req, void *dst, int dst_pitch, int dst_w, int dst_h,
                struct win_capture_info *out);
int win_capture_targets(struct win_capture_target *out, int max);   /* id, frame rectangle, z order */
int win_set_no_capture(int id, bool on);                            /* a process: its own windows only */
```

- The caller of `win_capture` states the size of its buffer (`dst_w`, `dst_h`, `dst_pitch` in bytes). A buffer
  whose size is not that of the source is `WIN_CAP_SIZE`; nothing is scaled or clipped. `win_screenshot`, the
  older call for remote development, behaves differently: it takes a buffer of any size and copies the top left
  part of the screen that fits.
- Source: `WIN_CAP_SCREEN`, `WIN_CAP_WINDOW` (a window id) or `WIN_CAP_RECT`.
- Flags: `WIN_CAP_POINTER` (draw the pointer into the picture), `WIN_CAP_REMOTE` (the picture leaves the
  machine or goes to an agent).
- Pixels are XRGB8888. Pending damage is composed first, so the picture is never older than the layout.
- One shield function for every caller: while the session is not active a local caller gets
  `WIN_CAP_LOCKED` and a remote caller gets a shield frame; trusted windows and private windows are
  filled flat.
- `win_screenshot` uses the same copy and shield.
- With GPU compositing (off by default) the composed frame is not whole while every window is a layer of its
  own: the call first has one whole frame composed, and answers `WIN_CAP_BUSY` if that does not happen in about
  half a second.
- Recording asks with `win_capture` again and again and compares. A pull stream that returns only the changed
  rectangles (`win_capture_open` / `next` / `close`) stays possible if the copy ever costs too much.

### Capturing one window

`WIN_CAP_WINDOW` reads the window's own buffer and draws its title bar and frame around it. It is not a crop
of the composed frame, so the window comes out whole when it is covered by another window, moved during a
recording, or partly off screen. There is no extra call and nothing changes in the interface of the app.

| Case | Result |
|---|---|
| Covered, moved, partly off screen | the whole window, as if nothing were in front of it |
| Dialogs and menus drawn inside the window | included (**to be verified in the display server code**) |
| Start menu, notifications, other windows | not included |
| Trusted window (permission or password prompt) or private window | cannot be picked as a target |
| A window becomes trusted or private during a recording | screen and area: flat fill from that frame on; the recorded window itself: the recording stops |
| Window minimised (video) | the last frame is held |
| Window closed, or the screen locked (video) | the recording stops and is saved |
| Remote capture (`WIN_CAP_REMOTE`) | composed frame only; a single window cannot be requested |

Video frame size is fixed when the recording starts. If the window grows later it is scaled down to fit; if
it shrinks it is centred on black. Nothing is ever scaled up.

Rules for the display server side (from its review): the window has one surface, so it is copied only after
a present; the display server lock is held while reading; the surface pointer is never kept between calls,
and width and height are read again and clipped on every capture; session lock, trusted window, private mark
and the sandbox hook are checked again on every capture.

**Private windows** are those of window thumbnails ([gui.md](../graphics/gui.md#window-thumbnails)): marked with
`win_set_no_capture` (the toolkit does it for password fields), KeyApp's, and a question tied to one.

### Permission

As on macOS: system apps capture without asking, and any other app (class `SBX_SCREEN`, manifest key `screen`,
[sandbox-design.md](../security/sandbox-design.md)) asks the user at its first call, third-party apps included. The answer
can be taken back in System Settings and holds from the next call. With processes the calls are registered as
`SYSCALL(nr, PERM_SCREEN, handler)`. While the screen is locked, or the system asks for a password, every
caller is refused, system apps included.

While an app that is not part of the system captures, the red screen sign is in the top bar
([privacy-indicator.md](../ui/privacy-indicator.md)). Capture, a system app, lights none.

In the app the call sits behind `meokit::capture`, so that the rest of the app does not depend on how it is made.

## 8. Code

```
rust/c3apps/src/bin/capture/    the app folder (app-layout.md): package.conf, icon.png, system, and
                                main.rs (steps, saving), bar.rs, overlay.rs, count.rs, thumb.rs,
                                record.rs, controls.rs (drawing and hit testing of the bar and the menu), menus.rs
sdk/rust/meokit/src/capture.rs      safe wrappers of the capture calls
rust/videoenc/                  XRGB8888 to I420 and VP8 packets (third_party/libvpx's encoder)
rust/c3container/src/webm.rs    the WebM writer
gui/compositor.c                win_capture and the shield; WIN_F_COVER
gui/hotkeys.c                   the shortcuts
tools/capture-qemu-test.py      permission and privacy test (probe: user/tests/captest.c)
```

## 9. Known limits

- The pointer and the notification cards are drawn over the scene only on the way to the display, so they are
  missing from every capture; the bell of the top bar is painted into the picture by the capture itself.
  **Show pointer** depends on the pointer being painted there too.
- Window capture reads the window's own buffer (section 7). Whether dialogs and menus that a window opens
  are part of that buffer is still to be verified in the display server code.
- The area selection works on a frozen frame: what changes on screen during the selection is not in the
  picture.
- The app declares menus (**Capture**, **Options**), but its windows have no title bar, where the display
  server draws menus, so they are not visible today.
- The thumbnail is made from the pixels just captured, not read from the file.
- Video: no sound; ARM64 only (amd64 has no encoder build); no index in the file, so seeking in a long recording
  reads through it.

## 10. Tests

Host tests, no QEMU needed. `c3pixel`: 27 tests; `capture-core`: 25 tests.

```
PATH="$HOME/.cargo/bin:$PATH" CARGO_TARGET_DIR=$PWD/build-capture/rust-host cargo test --manifest-path rust/c3pixel/Cargo.toml
PATH="$HOME/.cargo/bin:$PATH" CARGO_TARGET_DIR=$PWD/build-capture/rust-host cargo test --manifest-path rust/capture-core/Cargo.toml
```

- The compressor is checked by a decoder in the test module that accepts exactly what RFC 1951 allows for
  stored and fixed-code blocks and verifies the Adler-32: every match length, every distance class, inputs
  larger than the window, and that streaming in pieces gives the same bytes as one write.
- The PNG tests parse the file (chunk order, lengths, CRCs), inflate, undo the filters and compare every
  pixel, with and without row padding.
- The selection tests include a sweep of every kind of drag over pointer positions far outside the screen:
  the result is always inside it and never empty.
- To check the `no_std` build: `cargo build --release --target aarch64-unknown-none-softfloat` in each crate.

In QEMU:

- `tools/capture-qemu-test.py <build folder>` builds a `TEST=1 TESTS=1` image and runs the permission rule
  (ordinary, third-party and vendor apps, system apps, the locked screen, the sign in the top bar) and what a
  capture must never show (private and trusted windows; a covered window comes out whole). With `--venus` it
  does the same while a composer draws the screen with a layer per window.
- `tests/run.sh capture` drives the app: the shortcuts, the bar, a picture of the screen, of an area and of a
  window, and recordings stopped from the cell and from the keyboard, one of them played in the Video app; with
  screen dumps for the design check ([screenshots/](../screenshots/), `capture-*.png`).
- `cargo test` in `rust/videoenc` encodes pictures and decodes them with `rust/videodec`; in `rust/c3container`
  the writer's files are read back by the reader.

Not measured: how long a capture takes under QEMU and how much memory the app uses.

## 11. Differences from the designed screens

- **Clipboard** and **Show pointer** are not there yet.
- The bar has a chip on the top bar while it is the app's only window (the display server's rule).
- The countdown digit is the large face (26 px) in a 48 px square; there is no face of the 56 px drawn.
- The thumbnail names the file by its time only (`14-03-22.png`).
