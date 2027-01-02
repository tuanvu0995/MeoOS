# Windows: system calls, shared pixels, events and the screen

Read this to follow a window from an app to the display: what crosses into the kernel, who owns the pixels and
how they reach the screen. The first steps of a system call are in [system-call-path.md](system-call-path.md).

**Covers:** `sdk/include/win.h`, `sdk/user/lib/win.c`, the window calls in `proc/sys_c3.c`, `gui/compositor.c`,
`gui/evqueue.c`, `gui/clippopup.c`, `sdk/include/display.h`, `drivers/display_core.c`, `drivers/display.c`, `drivers/vgpu_display.c`.
Change this page together with those files.

## The parts

```mermaid
flowchart TB
    app["App process<br/>sdk/user/lib/win.c"]
    sys["proc/sys_c3.c<br/>own_win, map_win"]
    srv["Display server: gui/compositor.c<br/>window table, gui service task"]
    px[("window pixels<br/>pages from the page pool")]
    in["drivers/input.c<br/>vinput_poll"]
    disp["struct display: present()"]
    app -- "C3_win_*" --> sys --> srv
    app -- "draws" --> px
    srv -- "reads" --> px
    in --> srv
    srv --> disp
```

The display server is not a process. It is the kernel service `gui` (`SERVICE(gui, ...)`), and the `win_*`
functions are kernel functions. A process reaches them through system calls; kernel code, and apps on amd64,
call them directly. One recursive mutex, `lock`, protects the window table.

## Window system calls

`sdk/user/lib/win.c` provides the `win.h` names in a process; `sdk/rust/meokit/src/win.rs` builds on them.

| System call | For | Note |
|---|---|---|
| `C3_win_create`, `C3_win_create_ex` | open a window | maps its pixels into the process before it returns |
| `C3_win_surface` | map the pixels again | needed after `WIN_EV_RESIZE` |
| `C3_win_present` | the whole client area changed | |
| `C3_win_ctl` | numbered operations | 11 is `win_present_rect`; also resize, move, raise and more |
| `C3_win_wait` | get events | up to 32 in one call (`EV_BATCH` in the library) |
| `C3_win_wait_any`, `C3_win_fd` | wait on several windows | the descriptor works with `poll` |
| `C3_win_set_title`, `C3_win_set_menus` | title and menus | |
| `C3_win_close` | close | |

A process can name only its own windows (`own_win`, else `-ENOENT`). There is no fixed number: its table
(`struct proc_wins`) grows in pieces of 8, and the display server decides by memory
([gui.md, "How many windows"](../graphics/gui.md#how-many-windows)). `win_screen_size` and `win_available` need no call: they read the shared system page (`c3_sys`).
What each function does is described in `sdk/include/win.h` and [gui.md, "Windows"](../graphics/gui.md#windows).

## The shared pixels

`win_create_ex` allocates the buffer as whole pages (`win_px_alloc`). `map_win` asks `win_surface_ref` for a
reference on each page while the server's lock is held, and maps the pages read-write into the process. So the
app and the server use the same memory: drawing needs no system call and nothing is copied to the server.

The pages are counted. They stay valid as long as the process maps them, also after the window is destroyed.

```mermaid
stateDiagram-v2
    [*] --> Shown: win_create_ex
    Shown --> Standing: resize_client, app gets WIN_EV_RESIZE
    Standing --> Shown: app maps the new buffer and presents, or STAND_MS passes
    Shown --> [*]: destroy
    Standing --> [*]: destroy
```

While a window is **standing**, the screen shows `stand`, a copy of the old content at the new size. The app has
not yet drawn into the new buffer. The old buffer (`old_px`) is freed when the app calls `win_surface`.

There is no lock between the app's drawing and the server's reading. What an app should do about that:
[compositor-perf.md, "App present contract"](../graphics/compositor-perf.md#2-app-present-contract).

## Present

`win_present_rect` only joins the rectangle into the window's `px0..py1` and sets `pdirty`, with interrupts off
and without `lock`. So an app never waits for a frame. The server picks the rectangles up in `collect_presents`.

## Events

```mermaid
sequenceDiagram
    participant V as vinput_poll
    participant G as gui task
    participant Q as window queue (gui/evqueue.c)
    participant W as win_wait
    participant A as app

    A->>W: C3_win_wait
    W->>Q: evq_pop, empty
    Note over W: sleeps on the window semaphore,<br/>without the lock
    G->>V: every 8 ms
    V-->>G: input event
    G->>G: handle(), hotkey_match(), find the window
    G->>Q: push_event, evq_push
    G->>W: wake_waiters
    W-->>A: a batch of events
```

- A queue holds 256 events (`EVQ_SIZE`). Pointer moves merge. The server never waits for an app.
- A window has 4 places for sleeping tasks (`WIN_MAX_WAITERS`).
- When a window goes away its queue is wiped (`evq_wipe`), and the waiters see that it is gone.
- Drag and drop (`gui/dnd.c`) takes the pointer in `pointer_button()` and `pointer_move()` while a drag is on,
  draws its plate as a layer under the pointer, and posts `WIN_EV_DRAG` to the window under it; a waiting one is
  replaced ([gui.md, "Drag and drop"](../graphics/gui.md#drag-and-drop)).
- Input from `win_inject` takes the same path (`inject_drain`) with extra rules:
  [gui.md, "Injected input and trusted windows"](../graphics/gui.md#injected-input-and-trusted-windows). No system call
  for injection exists (**Planned**).

The event types are in `sdk/include/win.h`.

## How a frame is drawn

One loop in the `gui` service, every 8 ms (`POLL_MS`):

1. Handle input (`handle`, `inject_drain`) and remove windows of ended tasks (`reap_dead`).
2. Collect damage, the rectangles of the screen that are out of date (`damage`, `collect_presents`,
   `scene_dirty` for everything).
3. If there is damage and 12 ms have passed since the last frame (`FRAME_US` minus half of `POLL_MS`), call
   `compose`. Else, show only a moved pointer or a changed notification.

```mermaid
flowchart TB
    c["compose()"] --> r["compose_rect(), for each damaged rectangle"]
    r --> d["draw_from(): desktop color,<br/>draw_window() back to front, draw_bar(), draw_popup(), clippop_draw()"]
    d --> s[("scene: off-screen image of the screen")]
    s --> show["show(): notifications and pointer painted on top,<br/>present(), then removed from scene"]
```

`draw_window` draws the frame, title bar and menu strip and copies the app's pixels under them. Apart from `stand` it
keeps no copy of a window. Which parts are skipped, the row comparison for small changes, the measured
cost and the rules for new drawing code: [compositor-perf.md](../graphics/compositor-perf.md).

The clipboard history is a popup of the server with its own file (`gui/clippopup.c`,
[text-input.md, "Clipboard history"](../ui/text-input.md#clipboard-history)). With a layer per window its rectangle is
one of the areas the CPU composes over the layers, like an open menu.

## Stacking order

The server keeps the windows in one list, back to front (`order`). Two kinds hold a fixed place in it:

```mermaid
flowchart LR
    b["the desktop's window<br/>WIN_F_BOTTOM, at most one"] --> o["ordinary windows,<br/>their questions above them"] --> t["trusted prompts<br/>and questions over them"]
```

The bottom window is never raised: a click only gives it the focus (`raise`), and a window that closes or is
minimized does not hand the focus to it (`focus_topmost`), except a question asked over it. When it goes away
the session is told (`session_desktop_gone`). Flags and limits: [gui.md, "Windows"](../graphics/gui.md#windows).

## Reaching the display

The server gets `disp` from `splash_display` and from then on calls `disp->present(scene, pitch, rects, n)`,
plus `cursor_set` and `cursor_move` where there is a hardware cursor. The contract and the order in which
backends are tried are in [display-interface.md](../graphics/display-interface.md).

| Backend | What `present` does |
|---|---|
| ramfb (`drivers/display.c`, `fb_present` in `display_core.c`) | copies the rectangles into the framebuffer |
| virtio-gpu (`drivers/vgpu_display.c`) | copies them into the backing buffer, adds them to `pend`, wakes `scanout` |

```mermaid
sequenceDiagram
    participant G as gui task
    participant B as present (vgpu_display.c)
    participant T as scanout task
    participant D as virtio-gpu device

    G->>B: rectangles of one frame
    B->>B: display_copy_rects, pend_add
    B-->>G: returns, no wait for the device
    B->>T: sem_post(work)
    T->>D: TRANSFER_TO_HOST_2D for each rectangle
    T->>D: RESOURCE_FLUSH for each rectangle
```

The boot and shutdown screens (`gui/splash.c`) use the same display; `splash_screen_lock` keeps the server from
drawing over the shutdown screen.

## Not built

- **Planned:** vertical sync pacing. The server paces by its own timer and does not call `wait_vsync`.
- **Planned:** sleeping until input arrives; today the loop wakes every 8 ms.
- **Planned:** GPU composition. All drawing is done by the CPU with `sdk/gui/gfx.c`. `proc/composer.c` can already hand
  the finished picture to a composer process that feeds the screen from a GPU buffer
  ([gpu-compositor.md](../graphics/gpu-compositor.md)).
- **Planned:** a system call for screenshots (`win_screenshot` is a kernel function today,
  [gui.md, "Screenshots"](../graphics/gui.md#screenshots)).
