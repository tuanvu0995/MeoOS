# Display server, window API and drawing library

How the desktop is produced: the code in `gui/`, the interfaces in `sdk/include/win.h` and `sdk/include/gfx.h`, and
the rules for changing them. Writing an app is covered by [ui-guide.md](../ui/ui-guide.md); notifications by
[notifications.md](../ui/notifications.md).

## Pieces

| File | Role |
|---|---|
| `gui/dock.c`, `gui/dockview.c` | the dock's geometry and list of kept apps; its drawing ([dock.md](../ui/dock.md)) |
| `gui/barmenu.c`, `gui/appmenu.c` | which menus the top bar shows; an app's menus parsed |
| `gui/compositor.c` | the display server: windows, top bar, menus, dock, pointer, keyboard, clipboard, composition |
| `gui/cursor.c`, `gui/cursor_anim.c`, `gui/cursor_art.c` | the pointer's picture, its motion and its art ([pointer.md](../ui/pointer.md#shapes-and-motion)) |
| `gui/anim.c`, `include/anim.h`, `gui/winanim.c`, `gui/winanim.h` | window transitions, switched off ([animations.md](../ui/animations.md)) |
| `sdk/gui/gfx.c`, `sdk/include/gfx.h` | drawing library: integer-only, anti-aliased shapes, alpha blending, UTF-8 text |
| `gui/winscale.c`, `include/winscale.h` | the interface size: which one is in effect, logical and real rectangles ([ui-scale.md](ui-scale.md)) |
| `sdk/gui/gfx_fontdata.c`, `gui/gfx_fontdata_scaled.inc`, `gui/gfx_icondata_scaled.inc` | generated glyph atlases of JetBrains Mono (`sdk/tools/genfont.py`), and those and the icon masks of the other interface sizes ([ui-scale.md](ui-scale.md)); never edited by hand |
| `gui/notify.c`, `gui/notify_core.c`, `sdk/include/notify.h` | notification store and queue, toasts and history panel, `notify` command |
| `gui/dnd.c` | drag and drop: the one drag, its data, the plate beside the pointer ([below](#drag-and-drop)) |
| `gui/evqueue.c`, `gui/instances.c`, `gui/inputmethod.c`, `gui/pointer.c` | the event queue of a window; one instance per app ([apps.md](../apps/apps.md#one-instance)); input methods ([text-input.md](../ui/text-input.md)); pointer settings ([pointer.md](../ui/pointer.md)) |
| `gui/session.c`, `gui/setup.c`, `gui/admin.c` | login, lock and first-start screens and the administrator dialog, all drawn by the display server ([login-lock.md](../ui/login-lock.md)) |
| `gui/splash.c` | boot, shutdown and panic screens, on the same display ([boot-screen.md](../ui/boot-screen.md)) |
| `gui/hotkeys.c`, `include/hotkeys.h` | the table of system shortcuts, asked by `key_event()`; the user can give most of them other keys (`keyboard.shortcuts`), and System Settings asks for them with `WIN_TEXT_SHORTCUT` ([text-input.md](../ui/text-input.md#other-keys-for-a-shortcut)); key repeat and the Caps Lock key follow `keyboard.*`; host test |
| `gui/winswitch.c`, `gui/switcher.c` | the [window switcher](../ui/window-switcher.md): when it opens and what keys do; the panel |
| `gui/discovered.h` | the apps in app folders, from a table made at build time; `discovered_find(id)` looks one up ([app-layout.md](../development/app-layout.md)) |
| `sdk/include/uitheme.h` | the colours and metrics shared by the display server and the Rust toolkit |
| `gui/app_gtest.c` | C smoke tests: `gtest` (`gtest api`: the window API without a window), `guistress`, `rotest`. Only in an image built with `-DINPUT_INJECT_TEST` (`TEST=1` sets it): `gtest inj ...`, the commands `tools/inject-test.py` drives |
| `sdk/include/display.h`, `drivers/display_core.c`, `drivers/display.c` | the display interface and its ramfb backend ([display-interface.md](display-interface.md)) |
| `drivers/vinput.c` | input devices ([drivers.md](../drivers/overview.md)) |

## The display server task

The server is the service `gui`, started by init like any `SERVICE()`. It is a kernel task, not a process.
The `win_*` functions are kernel functions: an app that is a process reaches them through the `C3_win_*` system
calls (its C library provides the same names, `sdk/user/lib/win.c`), while kernel code, and apps on amd64, call
them directly. One recursive mutex protects the server's state. The whole path from an app to the screen:
[kernel/compositor-and-windows.md](../kernel/compositor-and-windows.md).

Start-up: `splash_display` (`display_open`, [display-interface.md](display-interface.md), with the boot screen
on it) gives the display; without one the task sleeps forever and `win_available()` stays false (see
[Without a display](#without-a-display)). The screen size is the display's, read once here. One off-screen
buffer of screen size is allocated: `scene` (the composed picture, equal to what is on the screen apart from
the pointer and the notification overlay, which are painted into it only while a rectangle is presented). Boot
ends at the login screen ([login-lock.md](../ui/login-lock.md)).

The loop blocks between passes until it has something to do ([When the loop wakes](#when-the-loop-wakes)). A
pass:

1. read the waiting input events from `vinput_poll` and handle them (pointer, buttons, keys), then handle the
   events queued by `win_inject` ([Injected input and trusted windows](#injected-input-and-trusted-windows)),
   then key repeat;
2. destroy windows whose owner task has ended (`task_alive(owner, serial)`);
3. collect damage: the rectangles of the screen that changed (what apps presented is taken only when a frame is
   due). The clock damages the bar once a second, a
   dragged window its old and new place, an app's present the presented part of its window where no other
   window covers it; code that does not know better sets `scene_dirty`, which means the whole screen;
4. if there is damage and the frame is due (`next_frame`, a regular grid of the refresh period, see
   `next_frame_after()`; the first frame after a quiet time comes at once): `compose()` redraws the damaged rectangles of `scene` (the flat desktop color,
   windows back to front, top bar, popup, clipped to each rectangle) and hands them to the display with
   `present()`, with the notification overlay and the pointer on top. Otherwise only what a pointer move or a
   change of the overlay touched is presented (a hardware cursor is only told its new position).

Only damaged rectangles are redrawn. Inside a rectangle nothing is drawn behind the opaque part of a window,
and a present from an uncovered window is compared with the scene so that only the rows that really changed
are redrawn. A change is shown in one frame: the hooks for window transitions are there but switched off
([animations.md](../ui/animations.md)). How this works, how it is measured and what it costs:
[compositor-perf.md](compositor-perf.md).

### When the loop wakes

The loop sleeps on a semaphore. `gui_wake()` (any context) posts it; a flag cleared at the start of each pass
keeps at most one post waiting, and since it is cleared before anything is looked at, no change is missed. Who
calls it:

| Source | Where |
|---|---|
| keyboard, pointer (virtio by interrupt, USB from its task) | `vinput_set_notify()` |
| injected input | `win_inject()` |
| a present, the first since the last one was taken | `win_present_rect()` |
| every other window call that changes something (open, close, title, size, menus, stacking, a fetched surface after a resize, watching the list, capture) | the call's end in `gui/compositor.c` |
| the session, the administrator and confirmation dialogs, the end of a session | `gui_unlock()`, `gui_redraw()` |
| settings, notifications, privacy signs | `kernel/settings.c`, `gui/notify.c`, `kernel/privacy.c` |
| a task that ended | the `reaper` task |
| the GPU composer gave up or is back | `gui_redraw()` |

What the loop does by itself has a deadline, all in `loop_wait()`, which returns the time to wake (the frame to the
microsecond, the rest in milliseconds): the next second (bar, lock and login screens,
idle lock, countdowns, expiry), a frame that is due, key repeat, a resized window that is waited for, a resize
drag, apps closing for a shutdown, the composer's room shrinking, the end of a toast or a privacy hold, events
owed to a window whose queue was full. An idle desktop so passes about once a second. A device without an
interrupt is still read every 8 ms (`POLL_MS`).

## Windows

- There is no fixed number of windows ([how many](#how-many-windows)). A window has a title, a position, a client
  size and a pixel buffer of `w * h * 4` bytes owned by the kernel. The server draws the frame (title bar, buttons, a 1 pixel
  border, rounded corners; windows have no shadow); the app draws the client area.
- `win_create(title, w, h)` returns an id or -1 (no display, or [no memory](#how-many-windows) for it). The size is clamped to the screen, and to at least 80 x 40. The window belongs to the calling task and
  disappears when that task ends.
- `win_surface(id, &s)` gives a `struct gfx_surface` over the client pixels. The app draws at any time and
  calls `win_present(id)` when a frame is complete.
  When the window is closed by its owner (or a thread of the owner), its pixels are given back at once: the
  pointer from `win_surface` must not be used after `win_close`. An app that runs as a process has the pages
  mapped and keeps them until it lets go. An app that runs inside the kernel (the C test apps) draws through the plain pointer: when somebody else removes its window
  (another task, or a second click on the close button) or a resize replaces the buffer, the old pixels are
  parked and given back only when the owner has ended, so it never draws into memory that belongs to
  somebody else. At most 8 buffers are parked (`MAX_PARKED`); beyond that a buffer is never given back and a
  line says so on the console.
- `win_wait(id, &ev, timeout_ms)` returns 1 with an event, 0 on timeout, -1 when the window is gone. Each
  window has a queue of 256 events in which pointer moves merge and keys and buttons keep their place, so
  the server never blocks on an app and a slow app loses no key ([text-input.md](../ui/text-input.md), "Queues").
- Waiting for events: a waiter sleeps on its window's semaphore without the server lock, so the window
  can be destroyed just before it falls asleep. The window keeps a list of who waits (task id and serial),
  written before the lock is given up and cleared after waking. A queued event and `destroy()` post the
  semaphore once per live entry, so a task that is woken and then killed before it runs takes nothing from
  the others; an event queued while nobody is listed needs no post, because the next `win_wait` finds it.
  A closed window's memory is kept while a live task is in that list: the list counts its users, so a sleeper
  never wakes to memory that is something else by then. The server loop frees it afterwards (`reap_dead`).
  - At most `WIN_MAX_WAITERS` (4) tasks can sleep on one window. A `win_wait` that would be one more returns
    -1 at once (the same value as for a window that is gone). `win_poll` never sleeps and is not counted.
  - A task killed while asleep leaves its entry behind. `task_alive(id, serial)` tells: such an entry is
    ignored and used again.
  - Wake-ups nobody needs (the events were taken without sleeping, a killed waiter's) are dropped by the
    next task that goes to sleep when no other is listed, so they do not add up and a lone waiter is woken
    once per event.
  - `gtest waitrace` (image built with `SOC_CFLAGS=-DWIN_WAIT_TEST`, run by
    `tools/gui-headless-test.py --display --waitrace`) forces these cases.
- Events (`enum win_event_type`): text (`CHAR`), keys with modifiers (`KEY`), pointer (`MOUSE_MOVE`,
  `MOUSE_DOWN`, `MOUSE_UP`, `SCROLL`) in client coordinates, `MOUSE_LEAVE` (see `win.h`: once when the pointer is
  no longer over a window that was told it was), `CLOSE`, `FOCUS`, `MENU`, `RESIZE`, `MOVE`, `SESSION` (the
  screen was locked or unlocked) and `OPEN` (the running app was launched again). Pointer
  events arrive with the Mouse settings already applied (button swap, scroll speed and direction, and the
  click count of a button press in `key`): [pointer.md](../ui/pointer.md).
- Close: the close button sends `WIN_EV_CLOSE`; the app answers with `win_close`. If the app has not read
  the request after 2 seconds, a second click on the button is a force close: the process or app that owns the
  window is ended with all its windows (`task_kill_serial`). A system task is not ended; only the window goes.
  The button goes through `request_close` in `gui/compositor.c`. Log out, restart and shut down send the same
  event with the reason in `key` to the apps' windows and never force anything by repeating it
  ([lifecycle.md](../ui/lifecycle.md)). A window also gets it when the window it was put over goes away (below).
  **Planned:** closing from Task Manager and the bar.
- `WIN_EV_THEME` (16): the user changed dark mode or the accent color. `down` is 1 for dark, `key` the accent
  as 0xRRGGBB of the theme now in force. `compose()` compares what it reads for drawing with what the windows
  were told and marks every window, minimized ones included; `theme_flush()` delivers. At most one waits per
  window (`evq_push` replaces it), it never takes the room kept for keys and buttons, and none is delivered
  while the screen is locked. Only the display server sends it. An app without the toolkit reacts to it instead
  of asking the settings again and again; toolkit apps are only woken. `gtest theme` checks it.
- When a window goes away (`win_close`, a force close, the end of its app) its whole event queue is
  cleared with `crypto_wipe`, so typed keys that the app did or did not read do not stay in the window table.
  An entry of the injected-input ring is cleared as soon as it is taken out. An event the app has read stays
  in the queue's memory until the slot is reused or the window goes away.
- Maximise is offered only after `win_set_resizable(id)`; the app must then handle `WIN_EV_RESIZE` by calling
  `win_surface` again. Windows can be moved, minimised and raised.
- A resizable window can also be resized with the mouse, by any edge or corner. The grab area is invisible:
  6 pixels outside the frame and 3 inside, and within 14 pixels of a corner both edges follow. It does not
  exist for a maximised window, a question set with `win_set_over`, a trusted prompt, or behind a window that
  covers the point. No edge leaves the screen or goes under the top bar (with the pointer at the side of the screen or on the
  bar, the dragged edge goes all the way there), and the client area stays at least
  as large as `win_set_min_size(id, w, h)` says (default 240 x 160, or the created size if smaller). The app
  gets `WIN_EV_RESIZE` while the drag goes on; the next size waits until it has called `win_surface`. A press
  on a grab area is not delivered to the app. Over a grab area, and for the whole drag, the pointer is one
  of four resize shapes; which shape shows elsewhere, and how pointers move:
  [pointer.md](../ui/pointer.md#shapes-and-motion).
- `win_set_menus(id, spec)` declares the window's menus as text; the display server shows them in the top bar
  ([The top bar](#the-top-bar)) and reports a choice as `WIN_EV_MENU`. The format is documented at the prototype
  in `win.h`, the limits in `gui/appmenu.h` (the parser is `gui/appmenu.c`, tested by `tools/test-input.sh`).
  An item whose label starts with `!` (`"\t!Paste\tCtrl+V"`) is disabled: shown in the dim color, and a click
  on it sends nothing. An item with a third field `c` or `u` can be checked and is or is not; a menu with such an
  item keeps a slot for the check mark in front of every label. To change either the app gives the spec again;
  the number of every item stays the same.
- `win_raise(id)` brings one of the app's own windows to the front, restores it and focuses it. Only the app
  that has the focused window may, never while a trusted window is on screen or the session is not active
  (`WIN_ERR_PERM`); operation 9 of `C3_win_ctl`.
- `win_launch` of an app that already runs brings it forward instead of starting it again, and may queue
  `WIN_EV_OPEN` for `win_take_open`. `win_set_document(id, path)` names the file a window shows
  ([apps.md](../apps/apps.md#one-instance)).
- `win_create_ex(&opts)` is `win_create` with options (`struct win_opts`: `size`, `flags`, `title`, `x`, `y`,
  `w`, `h`); `win_create` is a call of it with no flags and `WIN_POS_AUTO`. See
  [Windows with options](#windows-with-options).
- Shared services: `win_clip_set/get` (one UTF-8 clipboard, up to 1 MB (`CLIP_MAX`), kernel-owned so it outlives
  the app; only the app that owns the focused window may use it; earlier copies are kept in the
  [clipboard history](../ui/text-input.md#clipboard-history), which pastes by sending the window `WK_PASTE`; reading
  needs the `clipboard` permission except for a [paste](../security/sandbox-design.md#paste-by-the-users-own-action)),
  `win_launch(command_line)` (start an app as a background task), `win_screen_size`.

A minimised window is told nothing: its program goes on running and may draw, which nobody sees. A program for which
drawing is costly asks with `win_minimized(id)` (`Ui::minimized` in meokit) and leaves it out.

### How many windows

Memory is the only limit. Nothing is set aside for windows that are not open.

```mermaid
flowchart LR
    C["win_create"] --> B{"the app's windows<br/>under 1/4 of RAM?"}
    B -- no --> R["-1, and one notification<br/>'Not enough memory'"]
    B -- yes --> S{"the pool stays above<br/>its reserve?"}
    S -- no --> R
    S -- yes --> A["pages for struct win<br/>pages for the pixels"]
    A --> L["list of windows, oldest first<br/>hash by id<br/>order[] back to front"]
    D["win_close / the task ends"] --> G["pixels given back,<br/>out of hash and order[]"]
    G --> W{"a task still<br/>asleep on it?"}
    W -- no --> F["reap_dead frees struct win"]
    W -- yes --> K["kept until it wakes"] --> W
```

- **Where a window lives.** `struct win` is whole pages of its own (mostly its event queue), not the kernel heap.
  All of them form one list in the order they were opened, so ids rise along it; `by_id()` uses a hash, and
  `order[]`, back to front, has room for 64 ids built in and moves to pages, doubled as needed, beyond that. `for_each_win` walks the list; its body
  may close windows, because a closed one stays linked until the server loop frees it.
- **The budget** (`memory_for`). The windows of one app, counted by app id so that more processes do not help,
  may take a quarter of RAM, their own pages and their pixels. Programs without an app id are counted by task.
  A question of the system is its own app, so it opens whatever another one has taken.
- **The reserve.** No window is made or enlarged from the part of the page pool that is kept back: an installed
  or user program stops at `page_reserve_kb()`, a program of the system at `PROC_RESERVE_KB`, the floors of
  their other memory ([kernel.md](../kernel/overview.md)).
- **A refusal** is `-1` from `win_create` (`-EAGAIN` from the system call). The user is told once by a
  notification, and again only after some window has closed. A resize or maximize without memory leaves the
  window as it was.
- **Per frame and per event** nothing grows with the square of the number: what covers what is decided against a
  few front windows (`mark_hidden`, `layers_prepare`), a rectangle is cut around windows a few times at most
  (`damage_visible`), and whether a window has an entry in the dock is kept (`chips_update`), not searched for.
- **The GPU composer** has a layer for at most 16 windows (`WINLAYERS_MAX`). With more in sight the CPU composes,
  and no transition runs while more than 16 are shown, so a frame never has more than 96 layers.
- **The window lists** of the dock and the top bar show 12 rows and scroll, with the wheel and the arrow keys.
  The dock takes every open app ([dock.md](../ui/dock.md)); its arrays start at 32 apps and grow.
  `win_list()` and `win_capture_targets()` say how many there are when called with `NULL, 0`.
- **Still fixed**, outside the display server: there are 128 tasks (`MAX_TASKS`).

`tools/window-limit-test.py` tests it with the program `user/tests/winmany.c`.

### Interface size

The screen can be drawn at 90, 100, 125 or 150 % (`ui.scale`). Window places, sizes, events and everything an app
says stay logical; the scene, damage, the pointer, capture and injected input are real screen pixels. Where which is
used, and what a change does to open windows: [ui-scale.md, "Windows"](ui-scale.md#windows).

## The list of open windows

`win_list()` answers the windows that have a chip on the top bar, of the signed-in user only, back to front: an
id, whether it has the focus, whether it is minimized, the app's id and the system's name for it, place and
size. No title and nothing of the content. Not listed: trusted windows and dialogs of the system; nothing at
all while the screen is locked or a trusted prompt is up, and nothing to a program of another user than the
signed-in one. `win_list_icon()` answers the icon of a listed
window's app, as many bytes as its format has (14408, or 2696 for an older package). The list has no largest size: `win_list(NULL, 0)` returns how many windows there are, so that a
caller can make room for all of them (`WIN_LIST_MAX` is gone).

Both need the permission `windows` ([sandbox-design.md](../security/sandbox-design.md)); a process started with rights
taken away (`PROC_NO_*`) cannot call them. After a `win_list()` call made while the caller has a window, its
windows, later ones too, get `WIN_EV_WINDOWS` (17, no data) when the answer would differ from the last one: a
window opened, closed, focused, minimized, restored, or moved or resized (once, at the end of the drag), and
also after an empty answer (locked screen, trusted prompt) once there is something to list again. At most one
waits in a queue. The permission is checked again before each one is sent.

### Window thumbnails

`win_thumbnail(id, pixels, max, &w, &h)` answers a small picture of a window that `win_list()` shows, for a
dock or a switcher. A permission of its own, `window-thumbnails`, **on top of** `windows`: any app may ask, the
user answers once and can take it back in Privacy; a restricted process cannot call it.

- **Size:** one rule, not the caller's: the window is reduced by a whole factor of at least 4, larger when needed
  for the long side to be at most 240, by area averaging.
- **Private windows:** `win_set_no_capture(id, true)` keeps a window out. Set it before the secret is drawn; it
  holds at once and the cached picture is dropped. Taking it back holds from the next present. The window a
  private one is a question of, and the questions over a private one, are kept out with it. KeyApp's windows
  and trusted windows are always out. The toolkit sets the mark for a window from the first frame that builds a
  password field until a frame without one has been shown, also when the app then shows that text in a plain
  field; `ui.no_capture(true)` does it for secrets drawn any other way. **An app that draws its own password
  fields (a browser first of all) must call `win_set_no_capture` itself:** before the field is drawn, and take it
  back only when a whole frame without it is in the window. Screen capture reads the same mark
  ([below](#capture)).
- **Never:** screen locked, a trusted window or prompt on screen, another user's window. A window that was ever
  private also gives no picture while a resize waits for it. Every call checks all of this again,
  also when it answers from the cache.
- **Cost:** at most one copy of a window's pixels per frame time for the whole system (otherwise
  `WIN_THUMB_LATER`), one new picture of a window per second, none while the window presented nothing. The copy
  is made under the display server's lock and freed after use; scaling happens outside it. While a
  resize waits for the app, the picture is of what the screen holds.

## Windows with options

Made for Sticky Notes ([notes.md](../apps/notes.md)), which uses them.

**`struct win_opts`** starts with `size`, which the caller sets to `sizeof(struct win_opts)`. The struct may
grow at its end. The server accepts a size from `WIN_OPTS_MIN` (32, the first version) to `WIN_OPTS_MAX` (128)
and refuses the call (-1; `-EINVAL` from the system call) when a flag is unknown or when a byte beyond the
fields it knows is not 0. So an option of a newer header is never silently ignored by an older system, and
an unused option is always 0. One function, `win_opts_valid` in `gui/compositor.c`, does this check for the
kernel call and the system call. A struct shorter than the one the server knows (possible once the struct has
grown) is completed with 0 for the fields it lacks. The system call copies the options from the process once
and checks and uses only that copy.

| Field | Meaning |
|---|---|
| `flags` | `WIN_F_TITLE_TABS` ([tabs in the title bar](#tabs-in-the-title-bar)), `WIN_F_FRAMELESS`, `WIN_F_NO_CHIP`, `WIN_F_BOTTOM`, `WIN_F_OVERLAY`, `WIN_F_COVER`, `WIN_F_FLOATING` (for a process these six need a program of the system image, else `-EPERM`), `WIN_F_NO_FOCUS`, `WIN_F_POPUP` |
| `title` | as for `win_create`; `NULL` is `""` |
| `x`, `y` | top left corner of the frame on the screen, or `WIN_POS_AUTO` for the usual placement. A given position is moved so that the whole window is on the screen and below the top bar |
| `w`, `h` | client size, clamped as for `win_create` (at least 80 x 40; an overlay may be 20 high; a frameless window asked to be 24 to 39 high stays so) |

- **`WIN_F_FRAMELESS`**: no title bar and no buttons (its menus are in the top bar like any window's). The server draws only a 1 pixel
  border with the rounded corners of every window, in the accent colour while the window has the focus, as on other
  windows. There is no shadow, as on any window. The border lies over the outermost pixels of the client area. A
  frameless window that covers the screen (as wide as it, and as high as what is below the top bar or more) has
  square corners, so that nothing behind it shows. A future full-screen window such as a lock screen must not get
  rounded corners. With `WIN_F_POPUP` as well, for a menu in a window of its own, the corners are square and the
  border has the normal border color also while the window has the focus. Focus, raising on a click and the removal
  of the window when its app ends work as for any window. There is no close button: the app offers its own control
  and calls `win_close`. The window still gets `WIN_EV_CLOSE` from the other sources of a close request (see Close
  above) and must answer it. It has no buttons to minimise or maximise it; the user can minimise it only through
  its cell in the dock.
- **`WIN_F_FLOATING`** (programs of the system image only): a floating panel. A frameless one keeps the normal
  border color also while it has the focus and may be as narrow as 24 pixels; with `WIN_F_NO_FOCUS` it opens on
  top, not below the focused window.
- **`WIN_F_COVER`**: the whole screen, the top bar included (no bell or notification over it either), without frame or chip; position and size are
  ignored. While it is shown the top bar is neither drawn nor clickable. Trusted windows stay above it. For an
  overlay the user leaves at once, such as the screenshot selection.
- **`WIN_F_NO_FOCUS`**: the window opens without the keyboard focus and directly below the focused window,
  never above it. If no window has the focus it opens on top, still without focus. It is never put above a
  trusted window ([Injected input and trusted windows](#injected-input-and-trusted-windows)). A later click focuses and
  raises it like any window. The login and lock screen is not a window: while it is up the server draws only
  that screen and gives it all input, so no window can be above it, whatever its flags.
- **`WIN_F_NO_CHIP`**: no entry of its own in the dock. Choosing the app's window from the dock brings its
  chipless windows forward under that window. If no window of an app has an entry, its oldest window gets one
  in spite of the flag, so every window can be reached from the dock. The flag does not hide the app anywhere
  else: Task Manager lists processes, not windows. Starting the app again from the Start menu follows the
  app's instance rule ([apps.md](../apps/apps.md#one-instance)).
  If no window of the app has an entry in the dock (the desktop's app: its bottom window never gets one), the minimise button
  of its chipless windows does nothing, since no entry could bring them back.
- **`WIN_F_OVERLAY`**: a box of the system over the desktop for a moment, such as [quick search](../ui/search.md). It
  implies `WIN_F_FRAMELESS` and `WIN_F_NO_CHIP`, has square corners and the accent border while it has the focus, and
  cannot be resized by the pointer. It is not an app's place: never an entry in the dock or the list of open windows,
  and while it has the keyboard the top bar keeps the menus of the topmost ordinary window. The server asks it to
  close (`WIN_EV_CLOSE`) on a press outside of it and when the screen is locked.
  `win_app_list_at(index, &app)` (`sdk/include/win.h`, system programs only) gives such a box the list of "All apps":
  name, what to launch and icon.
- **`WIN_F_BOTTOM`**: the desktop. The window covers the whole screen and stays under every other window. The top
  bar is drawn over its top 24 rows; a repaint there repaints the bar, and the pointer over the bar never reaches
  the window. Its program keeps everything but the background below the bar, and a window set over it stands in the
  middle of what is below the bar. A click focuses it without raising it, and no window opens below it. It has no
  frame and never an entry in the dock, whatever other windows its app has, and `win_begin_move`, `win_resize`,
  `win_set_resizable` and `win_set_trusted` do nothing to it or fail. A window set over it (`win_set_over`, a
  question of the desktop) is a window of its own: it has an entry in the dock unless it asks for `WIN_F_NO_CHIP`
  (the desktop's questions do), and closing it gives the focus back to the bottom window. The position and size in
  the options are ignored. It opens without the focus, and does not get it either when the focused window closes or
  is minimized. There is at most one at a time; a second request fails while the owner of the first is alive. The
  login and lock screen covers it like any window. Its pixels take one of the 12 window slots and
  `width * height * 4` bytes.
- **`win_begin_move(id)`** starts the drag that a press on the title bar starts, for a window that has none.
  It works only while the left button is held after a press inside that window (the window that has the
  pointer grab) and the window is not maximised; otherwise it returns -1. The window then follows the pointer
  through the same code as a title bar drag, the app gets no `WIN_EV_MOUSE_MOVE` during the drag, and the
  button release sends `WIN_EV_MOVE` and then `WIN_EV_MOUSE_UP`.
- **`WIN_EV_MOVE`** (`x`, `y` = new position of the frame) is sent once when a drag ends, for title bar drags
  too, and only if the position changed. It is not sent when the server moves a window for another reason
  (maximise, restore, `win_resize`). A drag keeps at least a strip of the window on the screen and never puts
  it under the top bar, as before.
- **Opening size:** a resizable window that has shown nothing yet is made smaller to fit the work area (at
  `win_set_resizable`, and again at `win_set_min_size`), never below its minimum size; the app gets `WIN_EV_RESIZE`.
- **`win_get_rect(id, &r)`** fills `struct win_rect`: `x`, `y` of the frame, `w`, `h` of the client area.
- **`win_work_area(&r)`** fills `r` with the part of the screen for windows: below the top bar and beside the
  dock. A dock set to stay hidden takes nothing of it. A window that places itself near an edge of the screen
  (the Capture app's control bar and thumbnail) uses this instead of the screen size, so the dock does not
  cover it. A process calls `C3_win_work_area` (0x103E); Rust apps use `win::work_area`.
- **`win_resize(id, w, h)`** sets the client size, clamped to 80 x 40 and to the screen, through the code that
  maximise uses: new pixel buffer, `WIN_EV_RESIZE`, and the app calls `win_surface` again. It does not need
  `win_set_resizable`. A maximised window stops being maximised and goes back to the position it had before,
  with the new size. The window is moved if it would not fit on the screen any more. -1: window gone or no
  memory (the window is then unchanged).

For a process the calls are `C3_win_create_ex` (0x101F) and operations 3 (`win_begin_move`), 4 (`win_resize`)
and 5 (`win_get_rect`) of `C3_win_ctl`. As for the other window calls, a process can name only windows it
created; the options, the title and the output pointer are copied in and out by the kernel. Rust apps use
the safe wrappers in `sdk/rust/meokit/src/win.rs` (`win::create`, `begin_move`, `rect`, `resize`); `ui::run` makes
its own window, so such a one is run with `ui::attach` or `ui::Window`.

**Test programs:** `gtest api` covers the kernel calls. `wintest`
(`user/tests/wintest.c`, in an image built with `TESTS=1`) checks the system call path from a process: refused
options, bad pointers, ids of another process, the limit of 8 windows, `get_rect` and `resize`. Its modes
`drag` and `chips` open windows for the checks that need a pointer (moving, `WIN_EV_MOVE`, the chip rules);
the head of the file lists them. They pass on ARM64 QEMU. amd64 is built, not run. The mode `scale` changes the
interface size under a window smaller than a resize allows; it passes on amd64 QEMU and was not run on ARM64.

### A window over another program's window

A system program may start another one and let it put a window over one of its own: the file chooser over the
app that asks. The starter names the window in `c3_spawn.over_win`; the kernel refuses one that is not the
starter's. The child then calls `win_set_over(its window, that window)`, which works only for that one window,
only when both programs are system programs (the child not restricted), and only for the direct child.

The pair behaves as a window and its question: no cell of its own in the bar, raised and minimized together. In
addition, because the two are different programs:

- the window underneath takes no input (client area, keys, wheel, menus) while the other is there; its title
  bar still works, so it can be moved, minimized or closed;
- the upper window moves with it and gets `WIN_EV_CLOSE` when it goes away;
- when the upper program ends, however it ends, the window underneath takes input again at once, as nothing
  about the block is stored;
- a trusted window stays above both;
- the window underneath may have questions of its own at the same time: the upper program's window stays above
  them when the group is raised (the file chooser that a Print dialog asked for);
- the upper window may have one question of its own (`win_set_over`), which goes, rises and moves with the
  three. No other window can be a question of a question;
- a system program that marks its lower window trusted after the upper one opened would still have its input
  blocked by it, so it must end the other program first;
- the upper window cannot be moved over another window, and it may be resized and maximized if its program
  handles that. Dragging the lower one never takes the upper one's title bar off the screen.

`win_set_over` returns -1 when it refuses: a window that has a question cannot become one (so there are no
circles), and a window that is itself a question (or trusted) takes no guest.

## The middle button

`WIN_EV_MOUSE_DOWN` and `WIN_EV_MOUSE_UP` with `button = 3`, with position, modifiers and click count like the
other two. It does less than they do, so that an app that does not use it loses nothing:

- The press goes to the window whose client area is under the pointer, focused or not. In a window with tabs in
  its title bar the tab strip is part of that area. The release goes to the window that got the press, wherever
  the pointer is by then; until then that window also gets the pointer's moves, unless another button holds them.
- It gives no focus, raises nothing, moves and resizes nothing, and no drag can start from it.
- Nothing is sent from a title bar, a menu, the top bar, the dock, a notification or another surface of the
  system, while a popup is open, or while a window or a file is being dragged. `mouse.swap_buttons` does not apply.
- Injected input has it as `WIN_INJ_BUTTON` code 3, under the same [rules](#injected-input-and-trusted-windows).

An app that acts on a button must compare the number: `button != 1` is not "the secondary button".

## Tabs in the title bar

**Experimental.** A window made with `WIN_F_TITLE_TABS` carries its app's tabs in the title bar, so an app with a
tab strip gives its content one row less. The bar keeps its height and its look. The app draws the tabs, with the
toolkit's widget; the display server decides where they may be.

```text
 column 0         64                              64 + width              w - 48        w
 | window buttons | the app's strip (its pixels,  | free: the system's bar, moves and  |
 |    system      |  its input)                   |        maximizes the window        |
```

- **The surface** begins at the top of the frame: `y = 0` is the border row and every size of the window (create,
  `win_resize`, `win_set_min_size`, `WIN_EV_RESIZE`, `win_get_rect`) includes the 26 rows of the bar.
- **What is shown of the bar's rows** is only the strip: from column 64, as wide as `win_set_tabs_width` last
  said, and never over the last 48 columns. The rest of those rows is drawn by the system, whatever the app drew
  there. A narrower width applies at once, a wider one with the next present. The strip is all 26 rows, the line under the bar included, so that the active tab can join the content.
  The top row lies under the border.
- **Input** in the bar reaches the app only inside the strip. Everywhere else in the bar a press moves the window,
  a double click maximizes it (or restores it), and no event is sent. A press in the strip never moves the window
  and is not counted for that double click. The grab area of the top edge wins over the strip.
- **The title** is drawn while the width is 0, the start. The window keeps its title and app name for the dock
  and the window list in any case. A thumbnail of the window shows it without the bar.
- **Full screen** has no bar: the flag does nothing there, the surface is the screen, and the app asks
  `win_is_fullscreen` after `WIN_EV_RESIZE`.
- **Never on a system window.** The flag is refused together with `WIN_F_FRAMELESS`, `WIN_F_NO_CHIP`,
  `WIN_F_POPUP`, `WIN_F_BOTTOM`, `WIN_F_OVERLAY`, `WIN_F_COVER` or `WIN_F_FLOATING`, and such a window can be
  neither a question over another (`win_set_over`) nor trusted. Password and permission dialogs never have tabs,
  and the system's part of a bar never holds anything from the app.

**Pinned tabs.** A `Tab` with `pinned` set is narrow (a pitch of 33 columns), shows its picture alone (without
one, the start of its title) and has no close button and no speaker. The pinned tabs are those at the start of the
list, and the app keeps them there (the flag on a tab after an unpinned one is not looked at); a drag and its line
keep to the tab's own group. Where pinned tabs would leave no room for the others, only some are shown, the active
one among them, and the arrow lists all. Off, the default, nothing changes. `Ui::title_tabs` takes the same `Tab`,
so an app of the toolkit can pin too; Lara, which draws with the widget itself, does.

### The toolkit's widget

`sdk/rust/meokit/src/titletabs.rs` has the sizes, the hit testing, moving, closing and the drawing, needs only `core`
and `alloc`, and draws through its `Paint` trait, so a program with drawing code of its own can include the file.
Such a program leaves the strip framed also while its window is maximized (the frame line stays), and `Paint::icon` must know the
speaker names that `sound_icon` returns.
`ui::run_with_title_tabs` opens the window and `Ui::title_tabs` shows the strip
([ui-guide.md](../ui/ui-guide.md#tabs-in-the-title-bar)). `make UI_GALLERY=1` puts the sample `tabsdemo` in the image.

| Rule | |
|---|---|
| Width | 160 pixels; all shrink together to 64, the active one to 96. A width includes the 1 pixel line after the tab |
| Active tab | a 2 pixel line on top, under the window's frame: in the accent, in the line color when the window is not in front |
| Narrow tabs | below 96 only the active tab has a close button and titles are cut without "…"; at 64 there is no speaker, and none on the active tab at 96 |
| Speaker | the speakers of the top bar's sound block (`spk2`, `spkmute`); a click asks the app to mute |
| "+" | dim like the titles of the other tabs, in the text color under the pointer |
| Too many | those around the active one are shown, and an arrow lists all; at most 32 |
| The list | 216 pixels, 22 pixel rows: a tick at the active tab, its picture, its title, a speaker at one with sound; its right edge is the arrow's, it starts on the line under the bar with no top line of its own, and the arrow is filled with the accent while it is open |
| Closing | widths stay until the pointer leaves the strip, so several can be closed in one place |
| Moving | a tab dragged more than 6 pixels sideways; the tab follows the pointer and a line in the accent marks its new place |
| Own shape | `Ui::title_tabs_with` takes a function that draws one tab; sizes, events and hit areas stay |

## Window switcher

Leader+Tab shows a picture of every window over a blurred copy of the screen; letting go of Leader chooses
one. Keys, rules and pieces: [window-switcher.md](../ui/window-switcher.md).

## Full screen

`win_set_fullscreen(win, 1)` makes a window cover the whole screen: its client area is the screen, with no frame,
title bar, menu strip, top bar or dock, and the bar reacts to nothing. The app is told the new size with
`WIN_EV_RESIZE`, as for every change of size; `win_set_fullscreen(win, 0)` puts the window back where it was, with its
size and maximized state. `win_is_fullscreen(win)` says which it is. One window at a time can be full screen: the one
with the keyboard.

**Entering** takes a real key press or a click in that window (also on an item of its menu) within the last second,
and one press allows one action: an entry, or a window of
[Show in Files](../security/sandbox-design.md#where-the-checks-happen), which asks for the same press. Injected input and
auto-repeat do not count. It is refused with `-C3_EPERM` for a
window that is not focused, is a question over another one, is frameless or trusted, or while the session is
locked, and with `-C3_EAGAIN` while a prompt of the system or the shutdown panel is up.

**The system ends it** by itself, before the first frame of anything that must be seen:

| When | |
|---|---|
| the window loses the focus | another window is opened or raised |
| the Super key | when it is let go, or with the next key or button; not with Tab, which shows the [window switcher](../ui/window-switcher.md) over the window. The key is not passed to the app; Esc belongs to the app |
| a trusted window, the administrator or a confirmation dialog | before it is drawn |
| the lock screen | Super+L and Ctrl+Alt+Backspace work as everywhere |
| the shutdown panel | |
| the window closes | |

While a window is full screen nothing is animated and the idle lock is not held off by it. Only two things of the
system are drawn over it:

- **An alarm or timer that rings** (`NOTIFY_F_ALARM`): its card, where it stands under the top bar, until it is
  answered or ends. Its buttons work; a click elsewhere on it does nothing. It takes no keyboard focus, and the window
  stays full screen. Every other notification goes to the history only; a live one waits and is shown afterwards.
- **The privacy signs** while something records ([privacy-indicator.md](../ui/privacy-indicator.md)); a click on one opens
  who records.

For about 3 seconds after entry the display server draws "Press [paw] to leave full screen" at the top, over the
window. For an app that is not of the system image the line comes back for 3 seconds with the first key press, click
or pointer move after a minute without input.

The app may hide the pointer with `win_hide_pointer(win)`; it comes back with the next movement, and then stays at
least 1 second whatever the app asks.

**Direct scanout.** Where the display can show a buffer of the app as it is (`present_buffer()`,
[display-interface.md](display-interface.md): virtio-gpu today; Intel is planned with
[D5](display-performance-design.md)), a full screen window is not composed: the display reads the window's own
buffer, and a frame costs the display server only the flush of what changed. That holds while nothing of the system
stands over the window: not during the line of the first seconds, an alarm's card, a privacy sign, a menu, the window
switcher's panel, a prompt or the lock screen, nor while the pointer is drawn by the CPU (it is hidden, or the display
draws it), nor while a screenshot or a capture waits for a whole scene. The window's buffer must be a whole screen of
the display's pitch. The first frame of any of those is composed again, from all of the screen; the pages the display
read keep a reference until it has let them go. `gui/compositor.c` `direct_window()`. Measured (QEMU, virtio-gpu,
800x600, `gameload full` drawing the whole window every frame at 60 Hz, 2 ms of work): display server CPU 922 to 509 ms
over the run with `-icount 1` (instruction counts, two runs each, both alike to 0.5%), 241-327 to 79-161 ms on HVF;
the frames shown and their intervals are unchanged.

A game that turns its view with the mouse locks the pointer instead, in a window or full screen:
`win_set_pointer_lock(win, 1)`, under the same rule as entering full screen (focused, a real key press or click
within the last second, no prompt, not a dialog). The pointer is hidden and stays (moved into the window first if it
was not over it); each move of the device comes as `WIN_EV_RAW_MOTION` with the counts unscaled, and the event queue
adds up those that wait. Focus loss, Esc, the Super key, a system prompt and the lock screen end it
(`WIN_EV_POINTER_LOCK` down 0). Test: `tests/cases/55_pointer_lock.py`.

Anything that takes the keyboard or would stand above the window ends full screen, also when the window itself is
minimized by the system. When there is no memory for the old size at that moment, the display server tries again.

The rules of entering and the line are in `gui/fullscreen.c` (host test `tests/host/fullscreen_test.c`), the rest in
`gui/compositor.c`, section "full screen". In the running system: `tools/fullscreen-test.py`.

```mermaid
stateDiagram-v2
    Window --> FullScreen: set_fullscreen(1) after a key press or click
    FullScreen --> Window: set_fullscreen(0), Super, focus loss, prompt, lock, shutdown panel
```

## Injected input and trusted windows

Input that does not come from an input device (a remote agent, a script) enters in one place, is marked on
its way to the apps, and is kept away from windows that ask the user for a decision.

**Entry point.** `win_inject(&ev)` takes a `struct win_inject` (12 bytes of plain data: type, down, code,
x, y): a pointer position in screen pixels, a button, a key as a Linux evdev code, or scroll lines. It checks
the values (`WIN_INJ_BAD`), asks `win_inject_allowed(uid of the caller)` (`WIN_INJ_DENIED`) and appends to a
ring of 64 entries (`WIN_INJ_FULL`) under disabled interrupts. It never touches a window. The display
server task empties the ring in its loop right after the device input (`inject_drain`) and gives every entry
to `handle()`, the function that handles device events, so hit-testing, focus, dragging, menus and popups
behave the same. `win_inject_dropped()` counts the events that policy dropped; the caller is not told, since
`win_inject` has returned 0 long before.

**The flag.** While an injected entry is handled, `push_event()` sets `WIN_EV_INJECTED` (0x80, bit 7 of the
`mods` byte of `struct win_event`; the struct did not change) on the events of these types: `CHAR`, `KEY`,
`MOUSE_MOVE`, `MOUSE_DOWN`, `MOUSE_UP`, `SCROLL`, and the `FOCUS`, `CLOSE`, `MENU` and `MOVE` events the
injected input causes. `RESIZE` and every type that is not about input never carry it, whatever caused them. Device
input never carries it. The caller of `win_inject` supplies no flag, so it can neither set nor clear it.
Modifier bits are now tested with `&` or masked with `WIN_MOD_MASK` (0x0F; `WIN_MOD_LEADER` is one of
them, [text-input.md](../ui/text-input.md#global-shortcuts)); `mods` was 0 on pointer moves
before and may now be 0x80.

Differences from device input, all on purpose:

- Injected keys do not auto-repeat (send the key again).
- Modifier keys are kept apart: an injected Ctrl changes injected keys only, and a modifier held on the real
  keyboard does not change injected keys. Caps Lock and Num Lock are one state for both.
- `WIN_INJ_POINTER` moves the one pointer. The next report of the real pointing device moves it back to
  where that device is.
- The mouse settings (speed, scroll direction, swapped buttons) are not applied to injected input
  ([pointer.md](../ui/pointer.md)).

**Trusted windows.** `win_set_trusted(id)` marks a window whose content the user must decide on alone (a
permission prompt, a password dialog). Only a system process may call it (`win_caller_is_system()`: kernel
code, or a process started from the read-only system image, `struct proc.is_system`), and only for its own
window; otherwise it returns `WIN_ERR_PERM`. The mark cannot be removed and ends with the window; marking a
marked window again changes nothing. Marking centres the window on the screen. A marked window has no chip
on the top bar and cannot be minimised. For a process it is operation 7 of `C3_win_ctl`, Rust apps use
`win::trust` (in `ui::run`: `ui.trust()`). The permission prompt (`permd`) marks its window and asks nothing
if it cannot. The administrator's password dialog is not such a window: the display server draws it itself,
and every injected event is dropped while it is up ([login-lock.md](../ui/login-lock.md)). Kernel code asks
`win_trusted_showing(&rect)` whether such a window is on screen and where its frame is (for example to set it apart
from everything else).

The mark does not make the dialog look different: an app can still draw a window that looks like it. Such a
window grants nothing, but it can ask for a password.

**Drop rules** (`inject_blocked()`, the first statement of `handle()`, so before hit-testing: no focus
change, no raise, no drag, no popup, no event to any window). An injected event is dropped and counted when

- the session is not active (`session_state()` is not 1; see the hooks below) or the administrator dialog is
  up, or
- it is a pointer event (move, button, scroll) that would reach a trusted window: one is under the pointer
  (for a move: under the place it moves to), holds the pointer grab, is being dragged, owns the open window
  menu, or belongs to the top bar cell under the pointer, or
- it is a key and any trusted window is on screen (not minimized), whichever window has the focus.

When an event is dropped, buttons and modifiers that injected input was holding are released without an
event, so a drag started by injection does not stay attached to the real pointer.

**A parked pointer.** While the last pointer move was an injected one (`pointer_parked`), the pointer is not
where the person at the machine put it. A real button press on a trusted window is then dropped together
with its release (`parked_click()` in `handle()`): no event, no focus change, no raise, no drag. So a
permission prompt that opens under a pointer the injector left behind cannot be answered by a click made
without looking. Any motion reported by the pointing device ends the state (`pointer_device_moved()`, the one
call for absolute and relative motion). Real clicks on ordinary windows and real keys are not affected, and
these drops are not counted in `win_inject_dropped()`: the injector reads that count, and it would tell it
that somebody is clicking on a prompt.

**Stacking band.** Trusted windows stay above all ordinary windows: raising an ordinary window (`raise()`),
alone or with its questions, or creating one puts all of them below the lowest trusted window
(`order_sink()`), and marking a window moves it to the top and gives it the focus. **The focus stays there**
until the trusted window is gone: a click on an ordinary window or on the desktop, a new window or a raise
moves no keyboard input away from it (`set_focus()`); only another trusted window can take it. The clicked
window still gets the pointer events.

**Session and system actions.** `input_may(action)` answers whether the input event being handled may
trigger `INPUT_ACT_RESTART`, `INPUT_ACT_SHUTDOWN`, `INPUT_ACT_LOGOUT` or `INPUT_ACT_LOCK`: for injected input
only lock is allowed, and a refusal is counted as a drop. Every handler of such an action in the display
server, whether a menu item, a button or a keyboard shortcut, must call it first. Today these are Restart,
Shut down and Log out in the menus and the quick controls, and Ctrl+Alt+Backspace (log out). The other
system shortcuts are in docs/ui/text-input.md.

**Hooks.**

| Function | Defined | Default |
|---|---|---|
| `win_inject_allowed(uid)`, `win_caller_is_system()` (`sdk/include/sandbox.h`) | `kernel/sandbox.c` where apps are processes: the caller is the system, or a first-party app allowed Input Control; and the *Remote development* switch (`privacy.remote_dev`) is on, and the caller's user is signed in with the screen unlocked. Weak definitions in `gui/compositor.c` serve the builds without the process layer | root only; kernel code and system-image processes are system |
| `session_state()` | `gui/session.c` (`include/session.h`: 0 nobody signed in, 1 active, 2 locked) | - |

**What the flag guarantees, and what not.** A process (an app on ARM64) reaches the display server only
through system calls, there is no system call for `win_inject`, and the event queues are kernel memory: an
app can neither inject input nor change the flag of an event it is given. Code that is linked into the
kernel image is not held by any of this: services, the C commands in `apps/` and `gui/`, and on the
architecture without the process layer (x86-64 today) every app. Input that QEMU sends (the monitor's
`input-send-event`, a VNC client) arrives through the virtio input devices and counts as real.

**Test.** `tools/inject-test.py` ([build.md](../development/build.md#check-a-change)) boots a test image (`make ...
SOC_CFLAGS=-DINPUT_INJECT_TEST`; a `TEST=1` build has it too), sends real input through QEMU and injected input through `gtest inj`, and
checks the flag on every event type, the drop rules, the counter, the stacking band, `win_set_trusted`,
the power menu, the screenshot shield and the queue wipe. The test image also has knobs for what cannot be
produced otherwise: a `session_state()` that pretends to be locked or signed out, and a caller that is not
the system (for `win_set_trusted`) or is another maker's app (for injection and screenshots). Who may capture
the screen or inject input is the rule of `sdk/kernel/sandbox_core.c`, tested on the host (`tools/sandbox-test.sh`).
The tests make an account and sign it in first (`useradd tester`, `session login tester -n`), because the
system boots to the first-start screen.

**Planned** in the Rust toolkit (`sdk/rust/meokit`): a name for the flag (`EV_INJECTED`) and a way to ask whether
the current event was injected. The toolkit keeps the whole `mods` byte of a key, so a comparison with 0
misreads an injected key: the arrow keys of a slider (`ui.rs`) and F2 in Files (`explorer.rs`) do not match
there. Code tests single modifier bits instead.

**Planned:** system calls. They come on top of the process layer and need: for `C3_win_inject`, a copy-in
of the struct with its size given explicitly (refuse any other size), the permission class `PERM_INPUT`
at the gate and `win_inject_allowed()` applied in the kernel as today. No Rust binding exists for it yet.

## Screenshots

`win_screenshot(dst, dst_pitch, dst_w, dst_h, flags)` copies the screen into the caller's buffer: XRGB8888,
`dst_pitch` bytes per row (a multiple of 4, at least `dst_w * 4`), placed at the top left and clipped to the
smaller of the screen and the buffer. It returns 0 or `WIN_SHOT_NODISPLAY`, `WIN_SHOT_BAD` (arguments),
`WIN_SHOT_DENIED` (`win_screenshot_allowed(uid)`), `WIN_SHOT_BUSY`. The hook's weak default in
`gui/compositor.c` allows system callers only. Where apps are processes `kernel/sandbox.c` replaces it: the
system, or a first-party app allowed Screen Recording, and only with *Remote development* on and the caller's
user signed in (a locked screen does not refuse).

- **Source.** The composed back buffer `scene`, never the display. The pointer and the notification
  overlay (bell, toast, history panel) are in it only while the display server presents, under the lock the
  copy takes, so they are **not in a screenshot**. Windows, the top bar and an open menu are.
- **Never stale.** While a redraw is pending (`scene_dirty`, or the damage list is not empty) the scene may
  show a window where it no longer is. The call then waits, without the lock, for the display server to
  compose (10 ms steps, at most about half a second, then `WIN_SHOT_BUSY`). It does not compose itself:
  composing belongs to the display server task. Pixels an app presented after the last frame are not in the
  picture.
- **Privacy shield.** One function, `capture_shield()`, decides what a capture must not show, and every
  capture path has to call it on its copy before it releases the lock. With `WIN_SHOT_REMOTE` (a picture
  for a remote user or an agent) the whole frame of every trusted window is a flat block of `WIN_SHOT_BLANK`
  (0x808080), and while the session is not active or the administrator dialog is up the whole picture is that
  colour. Private windows
  (`win_set_no_capture`, KeyApp's) are flat blocks in every picture, with or without the flag.
- **Cost.** The lock is held for the copy and the shield only: 1.92 MB for the whole 800x600 screen. The
  display server cannot compose and no `win_*` call that takes the lock proceeds during that copy.
- **Shape.** `capture_rect()` already takes a source rectangle in screen pixels (half-open), so a capture
  of one window or of a rectangle is a crop of the same path.

**Planned:** a system call. It needs the permission class `PERM_SCREEN` at the gate and
`win_screenshot_allowed()` in the kernel, `WIN_SHOT_REMOTE` forced for a caller that is not system, the
size arguments checked against the screen before anything is allocated (`dst_pitch * dst_h` without
overflow), and a bounded copy-out: capture into kernel memory first, release the display server's lock, then
`copy_to_user` row by row, because a user page may fault and the display server must never wait for an app.

### Waiting on several windows

`win_wait_any(ids, n, timeout_ms)` is for an app with several windows (Sticky Notes): it sleeps until one of
up to `WIN_WAIT_ANY_MAX` (1024) windows has an event or is gone, and returns that window's id, 0 when nothing
happened in time, or -1 (bad list, or a window already has `WIN_MAX_WAITERS` sleepers). It takes no event: the
app reads with `win_poll` or `win_wait`, which return -1 for a window that is gone; such a window is left out of
the next call. When several are ready it names a gone one before one with events, and else the first of the
list, so an app looks at all of them after every wake.

It keeps the rules of `win_wait`: the task is entered, by id and serial, in the waiter list of every window
under the display server's lock, after all queues were looked at under the same lock, and it leaves all of them
before it returns. A closed window with a live waiter keeps its memory until then. The task sleeps on a semaphore of its own
(one per task slot) and gets one post however many of its windows have something. A task killed while asleep
leaves entries that are dead by their serial, as with `win_wait`: they are never posted and their places are
free. For a process the call is `C3_win_wait_any` (0x1032) and takes the process's own windows only; the C
library first returns a window whose events it has already taken from the kernel.

## Capture

`win_capture(req, dst, dst_pitch, dst_w, dst_h, out)` is what an app uses: the screen, a rectangle of it
(`WIN_CAP_RECT`) or one window (`WIN_CAP_WINDOW`), with `win_capture_targets()` listing the windows. The rules
are at the prototypes in `sdk/include/win.h`; in short:

- **Who.** `win_capture_allowed(uid)` (weak in `gui/compositor.c`, the sandbox's where apps are processes):
  system apps and apps the user granted Screen Recording (third-party apps too: they are asked at the first
  call and can be switched off in System Settings), only while their user is signed in and the screen is
  unlocked. Asked on every call. While the system asks for an administrator's password: `LOCKED`.
- **Never shown.** Trusted windows (permission and password prompts) and private windows (those of
  [Window thumbnails](#window-thumbnails): `win_set_no_capture`, KeyApp's, and a question tied to one) are flat
  blocks in a screen or rectangle capture, are not listed and cannot be captured by id. Checked for every
  frame.
- **The sign.** A capture that succeeds for an app that is not part of the system reports `PRIV_SCREEN`: the red
  screen sign is in the top bar while the captures go on, and at least 2 s
  ([privacy-indicator.md](../ui/privacy-indicator.md)).
- **GPU compositing** (off by default): a layer per window leaves the composed frame incomplete, so a screen or
  rectangle capture first has one whole frame composed; if that does not happen in about half a second,
  `WIN_CAP_BUSY`. One window is read from its own buffer and needs no frame.
- **One window** is drawn from its own buffer with title bar and frame (`draw_window`), so it is whole when
  covered or partly off screen. Menus and questions that are windows or lie over it are not in it. The app
  draws into that buffer directly, so a capture taken while it draws can hold a half drawn frame, as the
  screen itself can.
- **Buffer.** Exactly the size of the source, else `WIN_CAP_SIZE`; `*out` says the size.
- **The recording cell.** `win_set_recording(id, on)` (programs of the system image only) hides the window and
  puts a red cell with a stop square and the time in the top bar; a click sends the window `WIN_EV_CLOSE`.
- **Processes.** `C3_win_capture` (0x1035) and `C3_win_capture_targets` (0x1036), both gated by
  `PERM_SCREEN`. The kernel takes the picture into its own memory and
  copies it out after the display server's lock is released.

Shortcuts (`gui/hotkeys.c`): PrtSc or Super+Shift+5 opens the Capture app, Super+Shift+3 takes the screen,
Super+Shift+4 starts an area (Ctrl+Alt+Shift works in place of Super). Nothing behind a locked screen.

## Drag and drop

An app starts a drag while a mouse button it was told about (`WIN_EV_MOUSE_DOWN`) is still held on its window.
The display server keeps the one drag (`gui/dnd.c`), draws a plate (22 px high, a border in the accent line
colour, 16 px right of and 10 px below the pointer's tip) with the item's icon, label and, small and dim, the word of
the answer beside the pointer, and tells the window under the pointer. The calls, structures and events are in
`sdk/include/win.h` ("Drag and drop"); the boundary between `dnd.c` and the compositor is `gui/dnd.h`. No toolkit
widget and no system app uses it on this branch (**Planned**).

```mermaid
sequenceDiagram
    participant S as source app
    participant D as display server (dnd.c)
    participant T as target app

    D->>S: WIN_EV_MOUSE_DOWN
    S->>D: win_drag_begin(id, desc), data copied
    D->>S: WIN_EV_MOUSE_UP (the drag has the press now)
    D->>T: WIN_EV_DRAG (no names; ch = drag serial)
    opt system programs only
        T->>D: win_drag_peek(serial)
    end
    T->>D: win_drag_answer(op, word)
    Note over D: button released
    alt the target accepted
        D->>T: WIN_EV_DROP (ch = one-time token)
        opt sandboxed target, files
            T->>D: win_drag_open(token, index)
        end
        T->>D: win_drag_take(token)
        D->>S: WIN_EV_DRAG_END (down = op)
    else it did not answer, or refused
        D->>T: WIN_EV_DRAG_LEAVE
        D->>S: WIN_EV_DRAG_END (down = 0)
    end
```

**While a drag is on.** No window gets pointer moves or button events; other buttons are ignored; the wheel
still scrolls the window under the pointer; popups are closed when it starts. `WIN_EV_DRAG` is sent when the
drag enters a window, the pointer moves over it, or a modifier changes without a move; at most one waits in a
queue. The server never waits: a window that has not answered refuses, and an answer holds until the next one or
until the pointer leaves. The pointer stays the arrow wherever a release would drop, for a move and a copy
alike (the word on the plate says which); where nothing can be dropped (no target, the answer "none", or a window
that has not answered for about 100 ms) it is "not allowed". Entering a window leaves the pointer as it was until
then, so that it does not flash on the way to a window that accepts; the server sets a timer for this only during
a drag. A release that nothing takes shakes the pointer once (3 pixels, 0.25 s) and the plate goes at once. A window that
takes a drop of files comes to the front with the keyboard, so that a question it then asks is not hidden behind the
source; a refused or cancelled drop and a private drag change nothing, and so does a drop on the desktop's
window (`WIN_F_BOTTOM`).

**Kinds.** `WIN_DRAG_FILES` carries `count` absolute paths, each ending in NUL (at most 1023 bytes each, no
trailing `/`). `WIN_DRAG_PRIVATE` carries any bytes, and `DRAG` and `DROP` go to the source window alone, also
with the pointer outside it (reordering a list, a tab). `WIN_DRAG_TEXT` is reserved and refused.

**Data and token.** At most 1 MiB (`WIN_DRAG_DATA_MAX`), in whole pages, freed on every ending. A drop moves it
under a one-time token that belongs to the target window's program: it ends with a successful
`win_drag_take()`, the next drag, the window's end, or after 10 seconds (checked by the once-a-second work the
server does anyway: an idle system wakes no more often).

**Cancel.** Esc, the lock screen, a prompt of the system (the administrator dialog, a confirmation, a trusted
window) and the end of the source window. The target gets `WIN_EV_DRAG_LEAVE`; the source gets `DRAG_END` with
0, unless it is the source window that ended.

**Who may do what.**

| Program | Start | Receive |
|---|---|---|
| of the system image | files and private | full paths; may `win_drag_peek` while the drag is over its window |
| other (an installed app, a program run by its path) | private; files that pass the [sandbox's check](../security/sandbox-design.md#files-that-are-dragged) | base names; a read-only descriptor of each dropped file (`win_drag_open`); no peek |
| restricted or masked (rights mask, restriction level), a helper of a package | no | no |

- Source and target belong to the same user. Trusted windows are never a target and cannot start a drag.
- A drag made by injected input (`win_inject`) keeps `WIN_EV_INJECTED` on `DRAG`, `DROP` and `DRAG_END` and
  cannot be dropped on a program that is not of the system image, or on a trusted window.
- A files drag of a program that is not of the system image starts only if every path passes the sandbox's check,
  so that a system app is not given a path its source could not open; the descriptors a sandboxed target gets
  are checked again at the open ([rules](../security/sandbox-design.md#files-that-are-dragged)). `win_drag_open()` gives
  each of the first 256 items once, and nothing while the screen is locked or a question of the system is up.

The limits: one drag at a time, one token, a label of 47 bytes cut to 220 pixels, an icon of 16 x 16 pixels.
`tools/dnd-test.py BUILD` tests it on a test image with the program `user/tests/dndtest.c`.

## Without a display

The `win_*` calls are safe at any time: before the server task is ready, and on a machine without a
framebuffer (QEMU without `-device ramfb`), where it never becomes ready. The server's lock is initialized
where it is defined (`RMUTEX_INIT`), not by the task, and the window table starts empty, so no call depends
on the task having run. No call waits for a display.

| Call | Result while there is no display server |
|---|---|
| `win_available` | false |
| `win_create`, `win_create_ex` | -1 |
| `win_surface`, `win_wait`, `win_poll`, `win_begin_move`, `win_get_rect`, `win_resize`, `win_raise`, `win_set_over`, `win_set_document`, `win_set_trusted` | -1 (as for a window that is gone) |
| `win_close`, `win_present`, `win_present_rect`, `win_set_title`, `win_set_menus`, `win_set_resizable`, `win_text_input` | nothing happens |
| `win_clip_set`, `win_clip_get`, `win_clip_size`, `win_clip_has` | -1 (no task owns the focused window); 0 for a sandboxed app that may not read the clipboard |
| `win_screen_size` | the size that would be asked for from the display (`GUI_W`, `GUI_H` at build time, default 800x600) |
| `win_inject`, `win_screenshot` | `WIN_INJ_NODISPLAY`, `WIN_SHOT_NODISPLAY` |
| `win_launch` | starts the command as usual; a GUI app then prints `no display` and ends |

`gtest api` makes these calls with an id that is not a window and from a task that owns no window, and
`tools/gui-headless-test.py` runs it on a boot without a framebuffer ([build.md](../development/build.md#check-a-change)).

## The top bar

The server draws and handles all of it ([design-system.md, "Top bar"](../ui/design-system.md#top-bar)). From the
left: the logo cell, which opens the Start menu, and the menus of the window that has the keyboard. At the right:
the privacy signs while something records ([privacy-indicator.md](../ui/privacy-indicator.md)), the notification bell,
CPU and memory figures (memory: what programs and the kernel hold, the figure of Task Manager), the network
interface, the clock and the quick controls cell. When the menus leave no room, a narrow screen drops the network
name, then the memory, then the CPU figure; a menu is never dropped.

**The menus** are File, Edit, View, the app's own, Window and Help (`gui/barmenu.c`). The app declares its items
with `win_set_menus` (parsed by `gui/appmenu.c`); the system adds:

| Menu | What the system adds |
|---|---|
| File | "Close window" and "Quit" (every window of the app is asked to close), with their Leader keys ([text-input.md](../ui/text-input.md#global-shortcuts)). Present even if the app declares no File menu. A window with `WIN_F_TITLE_TABS` whose File menu declares "Close tab" with the key `Leader+W` gets that key itself, once per press, and "Close window" reads Leader+Shift+W |
| Window | "Minimise", "Maximise", and the app's windows, the active one checked |
| Help | "Keyboard shortcuts" and "About `<app>`" (name, version, id: the version the package system gives, the OS's for a system app). Items an app declares under Help are not shown |

When no window has the keyboard, the bar shows the menus the desktop declares, and nothing is added. A question of
the system has no menus, and no menu opens while one is on the screen. F10 opens the first menu (in the Terminal
the key goes to the program); Up, Down, Left, Right, Enter and Esc work in it, and the pointer over another title
switches to that menu. The Start menu and the quick controls are as before:

While folders of the signed-in user are served on the network a teal cell stands left of the bell; its menu
(`P_SHARE`) lists them, stops all of it and opens System Settings, Sharing ([sharing.md](../network/sharing.md)).

- The **Start menu** has a search field, the apps of `start_apps[]` marked pinned as a list, "All apps" (a grid
  of all of them and of installed package apps), About This Computer, System Settings, Lock and Log out, Restart
  and Shut down. Adding a system app to it is a row in `start_apps[]` in `gui/compositor.c`; an app that is not
  in the image is left out.
- The **speaker** left of the clock (builds with `AUDIO=1`) opens the sound popup:
  [audio-design.md](../system/audio-design.md#the-sound-control).
- The **quick controls** have tiles for the wired network, dark mode and quiet (do not disturb), the user's
  name, and buttons for System Settings, Lock, Log out and power (Restart, Shut down).

Apps, their windows and the list of an app's windows are in the dock: [dock.md](../ui/dock.md). The login and lock
screens have a bar of their own.

## Theme

`sdk/include/uitheme.h` is the single source for colours (light and dark palettes, accent colours) and metrics
(bar height, title height, radii); what each is for: [design-system.md](../ui/design-system.md). The server reads
`ui.dark` and the accent from the settings registry on every composition ([settings.md](../system/settings.md)). The
Rust toolkit has the same values in `sdk/rust/meokit/src/theme_tokens.rs`, generated from the header by
`sdk/tools/gentheme.py`, and reads the settings through `settings` and `ui::theme`, so apps follow the system theme
without code. The boot, shutdown and panic screens have fixed colours of their own.

## Drawing library

`struct gfx_surface` is a pixel pointer, size, stride, clip rectangle and interface size ([ui-scale.md](ui-scale.md)). Pixels are `0xAARRGGBB`; windows
and the framebuffer are opaque XRGB. Every function clips to the surface and to the clip rectangle.

| Group | Functions |
|---|---|
| Surface | `gfx_surface_init`, `gfx_clip`, `gfx_clip_reset`, `gfx_blit` |
| For the display server | `gfx_clip_base` (all drawing stays inside one rectangle, also across `gfx_clip_reset`), `gfx_fill_hole` and `gfx_shadow_hole` (leave out what the caller covers next; the server draws no shadows today) |
| Shapes | `gfx_clear`, `gfx_fill`, `gfx_rrect`, `gfx_rrect_border`, `gfx_shadow`, `gfx_gradient_v`, `gfx_line` |
| Text | `gfx_text`, `gfx_text_n`, `gfx_text_width`, `gfx_text_width_n`, `gfx_font_height`, `gfx_font_advance`, `gfx_utf8_next`, `gfx_glyph_find` |

Text is UTF-8 in pre-rendered atlases of JetBrains Mono, one per face (body and bold 8 x 20, small and
semibold 7 x 18, large 16 x 38), made by `sdk/tools/genfont.py` into `sdk/gui/gfx_fontdata.c`. A face is one table of glyphs sorted by
code point over a few sparse ranges; a glyph stores only the inked part of its cell.

| Face | Characters |
|---|---|
| body, bold | ASCII; Latin-1 and Latin Extended (U+00A0-024F); Vietnamese (U+1EA0-1EF9); `– — ‘ ’ ‚ ‛ “ ” • … −`; arrows `← ↑ → ↓ ➜`; `● ❯ ✓ ✗`; box drawing and block elements (U+2500-259F) |
| small | the same without `➜ ❯ ✗` and without U+2500-259F |
| semibold | exactly the characters of small; JetBrains Mono SemiBold, for the top bar, window titles and the dock (`UI_FONT_BAR`) |
| large | ASCII, Latin-1, Latin Extended-A, Vietnamese, `– — ‘ ’ ‚ ‛ “ ” • …` |

Box drawing characters and block elements are not taken from the font: `tools/boxglyphs.py` draws them into
the 8 x 20 cell so that a line reaches the edge of its cell exactly where the line of the next cell starts
(light lines 2 px, heavy 4 px, double two 2 px strokes 2 px apart; shades are an even tone). They exist once,
in the body face, and the bold face shows the same ones. There are no Powerline symbols (U+E0A0-E0D4).

`gfx_glyph_find(font, cp, &bits)` gives the glyph that `gfx_text` would draw and its coverage bitmap, for
code that places glyphs itself, such as a terminal grid; printable ASCII is found by index, the rest by
halving the table. A code point a face does not have gives the glyph of `?`. A new character needs a range in
`sdk/tools/genfont.py` and the atlas generated again; `tools/font-test.sh` checks on the build machine that every
character above is found, that anything else gives `?`, and that lines join from cell to cell. `gtest font`
shows them on the screen. The Terminal app draws its grid with the body face too ([terminal.md](../apps/terminal.md)).

## Rules for changes

- The display server runs in the kernel image: it must never block on an app. Apps are only ever signalled
  through their event queue and semaphore.
- Take the server lock for every access to window state from a `win_*` function; never call back into an app
  while holding it.
- A `win_*` function must not need anything the server task sets up (buffers, the framebuffer) unless it has
  found a window first: apps and services call it before the task is ready and when there is no display.
- Pixel buffers and anything that must outlive an app are allocated with `OWNER_KERNEL`.
- No floating point. No dependency on a machine: `gui/` talks to hardware only through `sdk/include/display.h`,
  `vinput_poll` and the HAL.
- A change to `win.h` or `gfx.h` also changes the Rust bindings in `sdk/rust/meokit/src/sys.rs` and `gfx.rs`, and
  the docs here and in [ui-guide.md](../ui/ui-guide.md).

## Limits

As many windows as memory holds ([how many](#how-many-windows)); 16 of them as GPU layers; one screen whose size is fixed while the system runs (the display's; with QEMU ramfb the size
asked for at build time with `GUI_W`, `GUI_H`, default 800x600); software rendering only; one pointer, no touch
gestures; US keyboard layout; no drag and drop between apps; clipboard is text only.

A process has its windows' pixels mapped and asks for everything else with system calls
([syscall-design.md](../kernel/syscall-design.md)).
