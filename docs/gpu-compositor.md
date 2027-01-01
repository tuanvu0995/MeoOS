# Composing the windows on the GPU (design)

**State: not finished.** By default the CPU still composes the windows at rest and the GPU only copies that
picture; a [layer per window](#a-layer-per-window) is behind a switch, to be measured
([What is built](#what-is-built)). The rule below, that the GPU composes whenever there is one, is the goal and
is not met. What is marked **Planned** is not written.
The measurements under [Measured](#measured) were made before the
composer existed, with temporary code.

## Rules

- With a usable GPU the GPU composes, always: no setting switches between the two. Without one the CPU does.
- Apps draw their window contents on the CPU, as now. Only what changed is uploaded.
- The same colour arithmetic as the CPU path, checked pixel for pixel against it.
- Nothing is done when nothing moves. A frame is made when the previous one is done.
- The kernel keeps windows, input and permissions. A separate process composes, with Vulkan.
- The login and lock screens, prompts of the system and trusted windows are drawn by the kernel's CPU path only.
  While one is up the composer is given no layers and no window buffers. Screenshots are the CPU's too. A
  composer that dies, hangs or answers wrongly leaves the CPU path in charge.
- Each layer has a position, a scale, an opacity and a clip (for [window transitions](animations.md)).

## Measured

Apple M2 Pro, HVF, the Venus QEMU of [virtio-gpu.md](virtio-gpu.md#running-it). Times are wall clock.

**Getting a composed frame to the screen without a CPU copy works.** A host-visible blob can be the backing of
the screen's 2D resource (`RESOURCE_ATTACH_BACKING` with the blob's address in the shared memory window):

| 800x600 | backing in guest RAM | backing is a blob |
|---|---|---|
| `TRANSFER_TO_HOST_2D`, whole screen | 580 us | 570 us |
| `TRANSFER_TO_HOST_2D`, 100x20 | 19 us | 18 us |
| pixels read back that differ | 0 of 480000 | 0 of 480000 |

So the GPU writes the frame into a buffer and the kernel transfers it as it does today. The usual way,
`SET_SCANOUT_BLOB`, cannot work here: the host needs a DMA-BUF for it, which macOS does not have. Writing or
reading 1.9 MB of a mapped blob with the CPU takes 35 to 40 us.

**A frame through Venus** (upload, eight layers, copy of the result out, fence; 300 frames each; layers were
blits, not the compositing shader):

| Case | 800x600 median / p95 | 1920x1080 median / p95 |
|---|---|---|
| submit and fence only | 150 / 300 us | 150 / 250 us |
| one text line | 590 / 740 us | 600 / 790 us |
| a window moved, three quarters of the screen | 830 / 950 us | 1360 / 1480 us |
| a 400x300 part redrawn | 820 / 960 us | 840 / 1020 us |
| everything uploaded and redrawn | 1040 / 1180 us | 2550 / 2920 us |

**The CPU path today** (`tools/guiperf.py measure`, `--screen virtio-gpu-pci`, one run): frame time of the
display server, average / p95.

| Scenario | 800x600 | 1280x800 |
|---|---|---|
| 5 windows, static | 130 / 230 us | 200 / 930 us |
| drag a window | 230 / 570 us | 220 / 460 us |
| open and close a window | 400 / 1100 us | 620 / 2560 us |
| minimize and restore | 400 / 2400 us | 470 / 2880 us |
| typing | 75 / 280 us | 70 / 250 us |

The display server used at most 1 % of the CPU in any scenario. **At 1920x1080 the desktop does not start
today**: the kernel heap (24 MB) is too small for the screen's buffers on virtio-gpu (`[gui] out of memory`).

**What this means.** It can be done, and nothing found rules it out. For today's desktop, opaque windows that
move and change, **the GPU path will not be faster**: it adds about 0.5 to 1 ms to a frame at 800x600, well
inside the 16 ms of a 60 Hz frame, and the CPU was nearly idle already. What it buys is scaling, opacity and
blending of whole windows at a cost that does not grow with the number of pixels on the CPU.

## Parts

```mermaid
flowchart TB
    apps["apps: draw into their window pixels (as today)"]
    subgraph kernel
        gui["display server: windows, input, permissions,<br/>layer list, decorations drawn on the CPU"]
        cdev["composer device<br/>(frames out, finished buffers in)"]
        scan["vgpu_display: transfer and flush"]
        cpu["CPU path: scene (fallback, screenshots)"]
    end
    subgraph composer["composer process (glibc, Vulkan)"]
        up["upload changed parts"] --> cs["compute shader:<br/>layers into the output buffer"]
    end
    apps --> gui
    gui --> cdev --> up
    cs -- "buffer handle, fence passed" --> cdev --> scan
    gui --> cpu --> scan
```

### Layers

The display server describes a frame; the composer only draws it.

A frame (`struct compose_frame`, `include/compose_abi.h`) is a list of up to 96 layers, the rectangles of
buffer 1 to upload and the rectangles of the screen to compose. A layer is a plain colour, a rectangle of
buffer 1 or a cut-out of the scene, with a place on the screen, a size (to scale), a clip, an opacity and a
corner radius. The pointer stays the device's hardware cursor where there is one. **Planned:** client pixels as
the window's own pages, mapped read only by the composer, so that the kernel copies nothing.

### Colour arithmetic

The shader is a compute shader on integers, with the formulas of `gui/gfx.c`: `mix()` rounds as
`(v + 127) / 255`, the rounded client corners (`blit_corner_row`) as `v / 255`. At scale 1 and opacity 255 the
result equals the CPU path's pixel for pixel; the test compares them on the fixed scenes of `guiperf shots`.
Scaled layers have no CPU counterpart and are not compared.

### Frames to the screen

The composer owns two output buffers of screen size (host-visible, linear). After the fence of a frame it gives
the kernel the buffer's handle; the kernel makes it the backing of the screen's resource, transfers the damaged
rectangles and flushes, and the composer may then use the other buffer. A damaged rectangle of a frame is also
damage for the frame after it, since that one is drawn into the other buffer.

**The kernel holds a reference on the buffer it reads** (`gpu_bo_get`), and detaches it from the resource before
it lets it go: the host must not read memory that was unmapped.

**One CPU copy remains.** The composer cannot hand a Vulkan allocation to the kernel: Venus exports memory only
where the host offers DMA-BUF (`vn_physical_device_init_external_memory` in Mesa), which macOS does not. So the
shader writes into host-visible memory and the composer copies the composed rectangles into a buffer of its own
file of `/dev/gpu0` (about 40 us for a whole 800x600 screen, measured). On a host with DMA-BUF, `PRIME` would
remove the copy.

### Pacing

The kernel asks for a frame only when something is damaged and the previous frame has been flushed, and when a
frame is due on the display server's grid of the refresh period (docs/compositor-perf.md, "Pacing"): the same
frame times as the CPU path. virtio-gpu gives no vertical sync, so "flushed" is the frame-done signal. With no
damage there is no request, and the composer sleeps in `poll`. The composer process runs at the display server's
priority (the highest), so programs that compute do not delay a frame.

```mermaid
sequenceDiagram
    participant K as display server
    participant C as composer
    participant G as GPU
    participant S as scanout
    K->>C: frame (layers, damage)
    C->>C: copy changed rectangles to staging
    C->>G: upload, compose, copy out (one submission)
    G-->>C: fence
    C->>K: buffer handle
    K->>S: transfer damaged rectangles, flush
    S-->>K: done: the next frame may be asked for
```

### A screen that cannot read the buffer

`present_buffer()` needs physically contiguous memory and a device that reads it (virtio-gpu). Every other display
gets the frame **copied by the kernel**: `COMPOSE_DONE` only notes the buffer and wakes the display server, whose
task copies the frame's damaged rectangles page by page (`gpu_bo_page()`; the pages need not be contiguous) and
puts them on the screen (`composer_show()`). The buffer is checked page by page first, and a reference keeps it
until the copy is done. The composer is asked for no other frame meanwhile. All calls into the display are made
by that one task, as for the CPU path, and a secure screen drops the frame before it draws.

| Display | The copy goes |
|---|---|
| `draw_begin()` / `draw_end()` | straight into the buffer the display flips to; NULL (flip pending) is waited for |
| only `present()` (firmware framebuffer) | into a screen-sized linear buffer of the kernel, then `present()` or `try_present()` |

With `buffer_age()` the rectangles of the presents that buffer missed are copied too (the composer's buffer holds
the whole current picture). The linear buffer costs one screen (8 MB at 1920 x 1080) while a composer is attached,
and nothing without one. A test build takes this way on virtio-gpu after `composer copy on`. **Not tested** on an
Intel GPU; `draw_begin()` has no driver yet, and its copy and the age are tested on the host
(`tests/host/screencopy_test.c`).

## Who may compose

The composer sees every pixel on the screen and decides what is shown, so it is as trusted as the display
server itself.

**The role is a flag of one process (`proc->composer`), not a name, a path or a permission.** Only the kernel
service [`gpudesktop`](#at-boot) can set it (`proc_start.composer`; no system call fills it in), and only after
these checks (`gd_package_refusal()`, `include/gpu_desktop.h`):

- the package `meo-vulkan` is installed and signed by a vendor key compiled into the system;
- its version is 1.1.0 or later and below 2.0.0;
- `/data/apps/meo-vulkan/libexec/composer` is a file of root's that nobody else may write, and so is every folder
  above it.

It runs under the account `90` (`COMPOSER_UID`, `include/compose_gate.h`). No line of `/etc/passwd` names it, so
nothing is created on an installed system, nobody can sign in as it, and nothing else is started under it.

| With the role | |
|---|---|
| Devices | `/dev/compose` and `/dev/gpu0` (with the permission for the GPU and no other) |
| Files | its own package, read only and only while root alone can write it; no other library, configuration, Vulkan layer or `/etc/ld.so.preload` |
| Environment | set by the service: the package's Vulkan driver file, no layers, no shader cache, no home folder |
| Programs | none: `C3_spawn`, `vfork()`, `fork()` and `execve()` are refused (`compose_may_start()`) |
| Memory | at most 256 MB for its process (it uses about 90 MB); buffers of the GPU have their own limits |
| GPU | submits without root and goes first; `igdaccess` stays at `root`, so no other program without root can submit |

**Nothing passes the role on.** `vfork()`, `fork()` and a new program do not copy the flag; exit ends it; the GPU driver asks
`gpu_file_composer()`, which is true only for the process with the flag that opened the GPU file, and `proc/gpu.c`
refuses `ioctl()` and `mmap()` of that file to every other process, also to one that inherited the descriptor or got
it over a socket. A root shell has no role.

**The right to submit starts with the process, not with `/dev/compose`** (`compose_may_submit()`,
`include/compose_gate.h`). Vulkan submits a batch while it makes its device, which is before the composer opens
`/dev/compose` (from then on a frame is due within 500 ms), and `composer selftest` never opens it. A composer that is
given up loses the right for as long as it keeps `/dev/compose` open. In 0.1.3 the right came only with the open
device, so the composer of the package failed its check on the PC: `vkCreateDevice` returned `-4`.

**Apps give the composer pixels and nothing else.** They draw windows through the window calls; the display server
copies the pictures and the kernel writes the description of each frame (rectangles, opacity, corner radius).
No command, shader or register value of an app reaches the composer.

**Limit (accepted for 0.1.3).** The installed files are not hashed against the package's signature again. What
root alone can write is trusted: a program that is already root can replace the composer or its libraries.

**The right rests on the package key built into the image.** Whoever holds the private half of the vendor key that
a system was built with (`PKG_PUBKEY`) can sign a `meo-vulkan` whose composer gets the role. The images made for the
test PC carry a test key; a public release needs a key of its own.

**Open before apps get the GPU:** `0x18590` and `0x185A0` are not reloaded between programs
([intel-render-design.md](intel-render-design.md#not-reloaded-0x18590-and-0x185a0)).

**What counts as a failure** of a composer (after three, `/dev/compose` refuses until `composer reset`): a frame
that is late, an answer that is wrong, and an end by a fault, a memory limit, an exit status other than 0 or with a
frame taken and not answered. A composer that closes, exits with status 0 with nothing in hand, or is ended with
`kill` counts nothing.

### At boot

The service `gpudesktop` (`kernel/gpudesktop.c`, rules in `include/gpu_desktop.h`, tested by
`tests/host/gpu_desktop_test.c`) starts the GPU desktop after the display server, when the setting `ui.gpu_desktop`
is on (the default). **On real hardware this start has had only short trials on one PC**: with 0.1.3 the compute check failed (see "The
right to submit" above).

1. It does nothing without the Intel driver on the screen. With a GPU driver it first waits until the display server
   is ready: that opens the driver's screen, which takes seconds, and init does not wait for it
   (`tools/gpudesktop-order-test.py`).
2. Without a composer to start (the package is not installed, too old, or not the vendor's) it says why once in
   the log, leaves the CPU desktop, and looks again every 5 s: an installed package is picked up without a restart.
3. It writes `/data/system/gpu-desktop.mark` to the disk before it touches the GPU, with a second line
   `meo-vulkan <version code>` for the package it is about to start. A mark found at boot means the last start did
   not get through (a hang, a power cut while starting): nothing is tried until the mark is removed. Two rules remove
   or pass over it:
   - **Another version.** A mark that names another version than the installed one does not count: an update of the
     package is tried. A mark without the line (0.1.5 and earlier, or a composer from the disk) always counts.
   - **No package.** Without the package there is nothing to hold back, and the service removes the mark.
     Removing the package and installing it again is a new try. A system update alone does not clear the mark.
4. Page flips are turned on, with a look at the vertical blanks and the lost flips while the desktop redraws itself;
   then `composer selftest`. Without working flips there is no GPU desktop: the picture would tear. No picture of a
   test is shown.
5. The composer runs; its first good frame replaces the CPU picture. After 60 s of good frames the mark is removed.
6. A composer that ends or does not draw for 10 s is tried once more after 30 s. After a second failure nothing is
   tried until a package is installed or removed, and then only as far as the mark allows (step 3). A lost GPU is
   never retried. Every failure leaves the CPU desktop and, unless the 60 s were reached, the mark.
7. When a package is installed or removed, the installer ends the programs of `meo-vulkan` first
   (`kernel/pkg.c`); the service then makes the same checks again and starts the new composer. Turning the setting
   off ends the composer and the flips.

The composer's messages are in `/var/log/composer.log`.

#### Where it stands: `/proc/gpudesktop`

The service says where it is, so that Software's Drivers tab ([missing-drivers.md](missing-drivers.md)) can offer
the package and say what became of it. No program that is an app's code or a helper, or restricted, can open it.

```
phase package
needs meo-vulkan 1049600 2097152
why the package meo-vulkan is not installed
```

`needs` is always there: the package, the lowest version code accepted and the first one not accepted
(`include/compose_gate.h`). `why` is there when there is a reason, the same text as in the log. Readers ignore lines
they do not know.

| `phase` | When |
|---|---|
| `none` | until the screen is known, and for good when no GPU driver has it |
| `off` | `ui.gpu_desktop` is 0 |
| `package` | the package is not installed, or older than 1.1.0 |
| `starting` | from the first access to the GPU until the composer draws, and during the one retry |
| `on` | the composer draws |
| `blocked` | the start failed, the mark of an earlier start counts, or the installed package cannot be used |
| `lost` | the GPU is lost until a restart |

```mermaid
stateDiagram-v2
    [*] --> none
    none --> off: setting off
    none --> package: no usable package
    none --> blocked: mark counts, or package unusable
    none --> starting: package there
    package --> starting: installed
    blocked --> package: package removed (mark removed)
    blocked --> starting: new version installed
    starting --> on: composer draws
    starting --> blocked: a check or the composer fails
    on --> starting: one retry, or a package changed
    on --> off: setting off
    starting --> lost: GPU lost
    on --> lost: GPU lost
```

**Between the check and the start** packages are held: nothing is installed or removed until the new process is
there, so that an installer finds it and ends it before it changes a file.

**Without the package** the desktop is drawn by the CPU as before. The setting `ui.gpu_desktop` is on by default,
so the GPU desktop starts by itself once the package is installed and an Intel GPU was taken; otherwise the log has
one line that says what is missing. There is no switch in System Settings yet: `settings set ui.gpu_desktop 0` and a
restart turn it off. The package is installed as root
with `pkg install meo-vulkan.c3pkg` (34 MB, signed with the vendor's key); it is not part of the system update.

### Test images: `COMPOSER_ROOT=1`

The Vulkan composer lives on the disk, so a kernel without test hooks could not run it at all. `COMPOSER_ROOT=1`
(off by default) lets `/dev/compose` also accept a program that is **all** of: run by root; not an app's code or a
helper (nothing under `/data/apps`); started with no right taken away and restricted by nothing; and loaded from a
file that root owns and nobody else may write, in folders of the same kind, with no link on the way
(`include/compose_gate.h`, `tests/host/compose_gate_test.c`). Install it so, for example `mkdir -m 755
/data/composer` and `chmod 755 /data/composer/composer`. The kernel checks the program's own file, not the
libraries the dynamic loader reads: keep them in the same folders, writable by root only.

The service takes `/data/composer/composer` before the package's composer in such an image, and runs it as root.

It is for one-off test images of a real machine. `system.upd` is never built with the option (`make` and
`tools/c3update.py` refuse it). The stick image targets refuse the option unless
`COMPOSER_ROOT_TEST_IMAGE=1` is given as well, `tools/release-check.py` refuses such a kernel, and the kernel says
at boot that it has the option.

## Lock screen, prompts, trusted windows, screenshots

They hold passwords and answers to permission questions, and a compromised or hung composer must neither see nor
fake them. So while the login or lock screen, a prompt of the system or a trusted window is up:

- the kernel's CPU path draws the whole screen and the screen lets the composer's buffer go;
- the composer is told of no frame, and the kernel lets go of every window buffer it had passed
  ([window pixels](#window-pixels)): the composer unmaps them at its next frame. Until then it can still read
  the buffers of the apps' windows it had, never the lock screen, a prompt or a trusted window, whose buffers are
  not passed;
- when it goes away, the composer resumes only from a picture that was drawn whole.

The switch is the fallback below, used on purpose. **Screenshots are composed by the CPU path in the kernel**,
with today's blanking; at rest they equal the screen.

## A layer per window

The switch is `composer mode scene|windows` (root), read when a composer attaches; `scene` is the default until
the two have been measured against each other. In `scene` mode the display server composes everything at rest
and hands over one picture. In `windows` mode:

| Layer, back to front | Source |
|---|---|
| the desktop | a plain colour, no upload |
| each window that can be seen: frame and client in one square picture | the window room of buffer 1 |
| a window in a transition, at its place in the stack | the [transition room](#window-transitions) |
| **CPU areas**: the four corners of each rounded window, the bar, an open popup, notifications, a software pointer | the same place of the scene, cut out |

- **CPU areas** are composed by the CPU path's own code, with all windows, and lie over every window layer. So
  everything that blends with what is under it has the CPU path's pixels, and the shader rounds no corner at
  rest. Moving a window makes the CPU draw its four corners and nothing else.
- **Over and under a moving window.** A CPU area also holds the moving windows, each at its place in the stack
  and at its pose, drawn by `winlayers_blend()` with the shader's own arithmetic. So a corner of a window that
  lies over or under a transition has the same pixels as the layers around it. A moving window hides nothing.
- **One frame at a time.** While the composer has a frame, the display server draws nothing: it reads input,
  moves the hardware pointer and collects damage. So no picture, scene or place is ever written while a frame
  that reads it is in flight, and no frame mixes two states. A secure screen drops the frame and does not wait.
- **Pictures** are drawn by `draw_window()` straight into buffer 1, so the kernel holds no second copy. A picture
  is drawn whole when anything about the frame changes (size, title, focus, menus, theme, hover). What an app
  presents, often the whole window, is compared with the picture: only the rows and columns that differ are
  copied, uploaded and composed again, so a typed character costs about its own cell.
- **Places** in the window room are handed out by `gui/winlayers.c` and stay while the window keeps its size, so
  a move uploads nothing. A minimised window, and one that a single window in front covers completely, holds no
  place: it is neither uploaded nor drawn, and is drawn whole when it shows again.
- **Upload** and **damage** are two lists in a frame: rectangles of buffer 1 that changed, and rectangles of the
  screen to compose again.
- **Limits.** The pictures assume opaque frame colours, as `uitheme.h` has.
- **Growing and shrinking.** The window room is allocated by what can be seen, in chunks of half a screen, up to
  two screens (`COMPOSE_WINDOW_SCREENS`). It grows as soon as the pictures do not fit and shrinks after 5 s in
  which fewer chunks were enough. Another size is another buffer 1: the composer maps it again (`generation` in
  the frame), every picture is drawn and uploaded anew, and the old buffer is freed when both sides have let it
  go, so for a moment there are two.
- **Cap.** When the pictures do not fit the largest room, or there is no memory for a larger one, the frame is
  composed as in `scene` mode, until they fit again. `composer status` counts those frames, the resizes, and the
  pixels uploaded and composed per frame.
- **Screenshots** need the whole scene, which this mode does not keep. The display server composes the next
  frame in `scene` mode and the screenshot is taken from that.
- **The lock screen, prompts and trusted windows** switch to the CPU path as in `scene` mode. No trusted window
  is ever drawn into buffer 1.

| Buffer 1 in the kernel (calculated) | 800x600 | 1920x1080 |
|---|---|---|
| `scene` mode, or `windows` mode with nothing to show: scene and transition room | 3.8 MB | 16.6 MB |
| each chunk of window room (half a screen) | +1.0 MB | +4.1 MB |
| one 640x400 window (1.0 MB picture: one chunk; two at 800x600) | 5.8 MB | 20.7 MB |
| one maximized window | 5.8 MB | 24.9 MB |
| the cap, four chunks | 7.7 MB | 33.2 MB |

The composer holds the same size once more on the host. A place is as wide as the window and chunks are whole, so
the room can be larger than the sum of the pictures.

### Window pixels

In `windows` mode the display server copies nothing of what an app presents. For each changed rectangle of a
window shown 1:1 it hands the kernel a copy (`composer_window_copy()`): from the window's own buffer, which the
kernel keeps referenced as **window buffer** 2 to 33, into the window's place in the room. The frame carries up
to `COMPOSE_COPY_MAX` copies and the generation of every window buffer; the composer maps a buffer read-only at
`COMPOSE_WINDOW_OFFSET(buffer, generation)` (another generation is refused) and does the copies after the
uploads, into its own copy of buffer 1. The room's pixels under a client are therefore stale in the kernel:

- An upload is never joined into the room's rows; when the list is full otherwise, the composer starts again from
  a whole screen.
- A frame never holds copies from a buffer the app may draw into: the display server swaps an app's two
  buffers only while the composer has no frame, and the buffers it may pass are named at every frame
  (`composer_windows_live()`). A copy from a window's buffer that has become its back is taken from the new
  front, which an app with two buffers has drawn whole; any other buffer is let go, with its references.
- With no copy free, or no composer, the CPU copies the rows that differ, as before.
- A mapping holds its own page references, so a window closed or resized meanwhile never frees pages the
  composer reads.

## Window transitions

What [animations.md](animations.md) asks of the layers. At rest there is one layer, the display server's scene.
While a transition runs (`transition_layers()` in `gui/compositor.c`):

| Layer, back to front | Source |
|---|---|
| the scene, **without** the moving windows | the display server's picture |
| each moving window, at its place in the stack | a picture of its frame and client, in one piece |
| every window above the lowest moving one, the top bar, an open popup, notifications, a software pointer (not the dock: it has no background, so a moving window passes over it) | the same place of the scene, cut out (`COMPOSE_SCREEN`), with rounded corners where it is a window |

- **A window fades and scales as one**, because decoration and client are drawn into one picture by the CPU
  before the GPU sees it. Nothing shows through where they would overlap and there is no seam.
- **Corners** are rounded by the shader from the layer's radius, with the arithmetic of `blit_corner_row()`, so a
  picture needs no alpha channel. A cut-out's corner pixels of the scene are already blended with what lay under
  it in the scene, which differs from the moving window for the length of a transition.
- **Pictures** belong to the display server (`gui/winanim.c`), taken when the transition starts. For open,
  minimize and restore it is redrawn while the window lives; for close, maximize and put back it stays as the
  frame was. A closing window keeps its place in the stack.
- **Room for pictures.** Buffer 1 has twice the screen's rows: the scene, then room of the screen's size in which
  the pictures of all running transitions lie side by side and below one another. A picture that finds no place
  starts no transition: the change is shown at once. Nothing more is allocated for it.
- **Filter.** A scaled layer is sampled bilinearly, in 1/256 of a source pixel. At scale 1 it is copied.
- **End.** Transitions end at once when an app resizes the window and when the composer goes away.
- **The lock screen, a prompt, a trusted window, the shutdown panel.** The order is fixed: the transitions end
  and the composer's frame in flight is dropped with its layers (`composer_drop()`), so it cannot reach the
  screen any more; the CPU draws all of the screen; only then is it shown. The hooks do it at once
  (`gui_shield_changed()`, `gui_modal_opened()`, `win_set_trusted()`), and `winanim_gate()` checks again before
  every frame, whatever way the screen became secure (`tests/host/test_anim.c`).
- **A screenshot taken during a transition** shows the windows where they end up: the display server draws the
  scene with them for the copy, then as before. A closing or minimizing window is therefore not in it. With a
  popup open the transitions end first.

Not covered: the composer reads the buffer while the display server may be writing the next frame into it, so one
frame can mix the two, as it could with the single layer before.

## Planned: no copy for apps that draw on the GPU

Design only; nothing of this is written.

**An app's own buffer as a layer.** An app that renders with the GPU would give the display server a buffer of
`/dev/gpu0` (a PRIME descriptor) and a sync file with each frame, instead of window pixels. The display server
checks size and stride against the window, holds a reference on the buffer and names it in the window's layer;
the composer imports it, waits for the fence and samples it, and the frame of the window stays a picture drawn
by the CPU. The app gets the buffer back when the next one has been shown. The CPU path must still be able to
draw the window (lock, screenshot, composer gone), so the buffer has to be mappable or the app has to keep
drawing pixels on demand.

**A full-screen app shown directly.** When one opaque window covers the whole screen and no CPU area lies over
it (no popup, notification or software pointer), the kernel could make the app's buffer the screen's backing
and ask the composer for nothing. Anything appearing over it, or a secure screen, goes back to composing before
it is shown.

**What works where.**

| | Apple Silicon host (Venus) | host with DMA-BUF |
|---|---|---|
| export a Vulkan allocation from a guest process | no | yes |
| app buffer to the composer without a copy | only for a buffer made through `/dev/gpu0` itself (a blob the app maps and copies into) | yes, PRIME |
| direct full screen | only for a linear, mappable blob, as the backing of the 2D resource (as the composer's output today) | also `SET_SCANOUT_BLOB` |

So on the Mac neither path removes a copy from a Vulkan app's own images; they become worth writing with a
driver that can export, such as the Intel one.

## When it fails

The CPU path stays complete. The kernel goes back to it (compose everything, put the screen's own backing back,
flush) when the composer process ends, a frame is not answered within 500 ms, an answer is wrong or its buffer
refused. After three failures the composer is refused until `composer reset` or the next start.

A frame that is only **late** does not end the composer: the CPU takes over after the same 500 ms, and the next
time the composer asks for a frame, 1 s later at the earliest (2 s the second time), it joins again from a screen
drawn whole. One that hangs never asks and stays out. The third failure is final, as above. The log says when the
composer took the late frame and, when its answer comes, how long upload, submit, fence and copy took
(`struct compose_done`). Without a
composer, or without a usable GPU, nothing changes from today. **Planned:** the kernel starts a new composer
after a pause.

## Memory

| What | Size |
|---|---|
| composer process (glibc, Vulkan loader, Venus) | 23 MB resident, about 1 MB private (measured for the `tri` program in its window) |
| two output buffers, in the 256 MB window | 3.8 MB at 800x600, 16 MB at 1080p |
| buffer 1 in the kernel: scene and transition room (the window room: see [above](#a-layer-per-window)) | 3.8 MB at 800x600, 16 MB at 1080p (calculated) |
| the composer's copy of buffer 1, on the host | the same |
| pictures of running transitions, in the display server | the size of each window, for 160 ms |
| the CPU path's scene, kept for fallback and screenshots | as today |
| files on the disk | 6 MB (Venus 1.8 MB, glibc, the loader) |

## What is built

| | |
|---|---|
| Device | `/dev/compose` (`proc/composer.c`, `include/compose_abi.h`): `COMPOSE_WAIT`, `COMPOSE_DONE`, `mmap` of buffer 1, read only |
| Who | the composer of the signed package `meo-vulkan`, started by the kernel ([above](#who-may-compose)), one at a time; a test build (`TESTS=1`) also takes any root program, and a test image built with `COMPOSER_ROOT=1` takes the set of "Test images" below |
| Layers | the scene and the [window transitions](#window-transitions); behind `composer mode windows`, [a layer per window](#a-layer-per-window) |
| Output | a mappable buffer of `/dev/gpu0` that the composer hands back; the screen reads it without a copy (`present_buffer`) |
| Composers | `tools/venus/composer.c` with the compute shader `composer.comp` (`composer selftest` compares it with the same arithmetic on the CPU); `composetest` (`user/tests`) draws with the CPU, and ends, hangs or answers wrongly on demand |
| State | `composer` (shell): composing or not, frames, failures. In test builds `composer check` compares the screen with what the display server handed for it, at rest; `composer save` and, later, `composer diff` count the pixels that changed on the screen, however it was composed |

**The role belongs to one process.** It ends when that process exits, closes its last descriptor or runs another
program, even if `/dev/compose` stays open there; a descriptor of an earlier `open` never ends a later composer.
The GPU core tells its driver which GPU file is the composer's (`gpu_file_composer()`, `include/gpu.h`): true
while the process that opened that file has the role and was not given up. `composetest exec <path>` with
`composetest sleep` shows the rule after `execve`.

The scene and the screen's own buffer stay: the CPU path, the lock screen and screenshots must never depend on an
allocation that can fail at that moment.

The composer makes its output buffers by the name of the driver behind `/dev/gpu0` (`struct backend` in
`composer.c`): a host-visible blob on virtio-gpu, `I915_GEM_CREATE` with a write-back `MMAP_OFFSET` on an Intel
GPU. **Planned:** the amd64 build of the composer with ANV, and with it the output buffer exported as a dma-buf
from Vulkan so that the shader writes it directly and the CPU copy goes (Venus on macOS cannot export). The i915
way has not been built for amd64 or run.

## Measuring the two modes

`tools/gpu-measure.py` boots a test build on a QEMU with Venus once per mode (no composer, `scene`, `windows`) and run, runs the scenarios of
`tools/guiperf.py` (idle, 5 windows, drag, typing, single keys, open/close, maximize, minimize) and prints one
table: frame time of the display server, time to the screen, CPU of both, pixels uploaded and composed, the
size of buffer 1, resizes, frames with no room, memory of the guest, its kernel heap, the composer and QEMU, and
for each composer mode how many pixels of a screen with two quiet windows differ from the CPU path (`composer save`, the composer
ends, `composer diff`; QEMU gives no screenshot of a screen with GL). Before it: `tools/venus/shaders.sh`,
`tools/anim-test.sh` and, in the guest,
the composer's `selftest`. By hand: the login and lock screens, the administrator prompt and a confirmation,
each while composing and during a transition.

## Order of work

1. The composer device, the layer list, the way back to the CPU. (Built.)
2. The Vulkan composer: compute shader, uploads, the pixel test. (Built.)
3. Layers for windows in a transition. (Built.)
4. One layer per window, behind `composer mode windows`. (Built.)
5. Measure both modes, time and memory, and choose the default.

## Open

- **Shipping.** "Always composes with a usable GPU" needs the composer and Mesa on a normal disk (6 MB). A
  static build of Venus with musl, inside the system image, would avoid glibc; it has not been tried.
- At 1920x1080 both modes show the CPU path's pixels on virtio-gpu; times and memory are still to be measured.
- The limits of `/dev/gpu0` (8 open files, 192 MB of mapped buffers per file) were chosen before a composer
  existed and have to be checked against what it needs.
