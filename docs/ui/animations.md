# Window transitions

Short transitions when a window opens, closes, is minimized, restored, maximized or put back.

**Status:** transitions run with and without a composer. Without one (the usual case: no GPU desktop) the CPU
draws them into the scene. With one, the composer draws them
([gpu-compositor.md](../graphics/gpu-compositor.md#window-transitions)). The CPU drawing was checked on amd64 QEMU; host
tests cover the timing module (`include/anim.h`, `gui/anim.c`), the table of running transitions
(`gui/winanim.c`) and the CPU's zoom (`gui/winlayers.c`).

## What moves

The effects chosen for MeoOS. Opening takes 200 ms, everything else 160 ms.

| Change | Effect | Curve |
|---|---|---|
| Window opens | grows out of the place that was clicked while fading in (see below) | ease out |
| Window closes | shrinks to 85 % while fading out | ease in |
| Minimize, restore | shrinks into the app's icon in the dock and fades; restore is the way back | ease in-out |
| Maximize, put back | a snapshot of the window is stretched from one rectangle to the other; the app redraws at the final size | ease in-out |
| Menus and panels | instant | |
| Notification toasts | instant | |
| An app is starting | its dock icon is pushed down and pops up ([dock.md](dock.md#an-app-that-is-starting)) | ease out |
| Toggle switch knob, list selection highlight | slides. **Planned**, in the Rust toolkit | |

The last row is inside an app's own window, so it belongs to the toolkit (`rust/c3apps/src/ui.rs`), not to the
display server or this module. Nothing of it is built.

### Where a window grows from

1. The last press of a pointer button, if it was less than 5 s ago and no key was pressed since: a dock icon, a
   file on the desktop or in Files, a menu row, a button. One press is used by one window.
2. Otherwise, for the first window of an app (started by keys, or by a command): the app's cell in the dock.
3. Otherwise: 85 % of its own size, in its own place.

Popups, overlays (the search box), the desktop itself and menus never move.

## When it runs

`winanim_on()` is the gate: the setting `ui.animations` (default on). While the CPU composes, each moving
window is a picture that `winlayers_zoom()` draws at its pose into the damaged parts of the scene: nearest
source pixel, no filtering, so a frame costs about one fill of the window's area. With no transition running
nothing is added to a frame.

## The module

It only does arithmetic: no drawing, no clock, no timer, no allocation, no floating point.

- The caller owns a `struct anim_set` (`ANIM_MAX` = 4 transitions at once; when it is full the next change is
  shown at once) and passes the monotonic time in microseconds.
- A *pose* is a screen rectangle and an opacity. A transition goes from one pose to another along an integer
  cubic ease curve; progress is fixed point (`ANIM_ONE` = 65536).
- Idle costs nothing: with no transition running, `anim_active()` is false and there is nothing to wake up for.
- A frame that comes late jumps to where the transition should be by then; a transition never runs longer
  because frames were slow.

### Interruption and reversal

`anim_start` on an id that is already moving continues from the pose it has at that moment, so nothing jumps.
Turning back (close while opening, restore while minimizing, unmaximize while maximizing, and the other way
round) takes as long as the part already covered, at least one frame. Another kind of change takes its full
time. Asking for the running kind and target again changes nothing.

### Input

- A closing or minimizing window takes no input (`anim_takes_input`).
- An opening or restoring window takes input at once and is hit-tested at its **final** rectangle, not at the
  pose being drawn. The same holds while it is maximized or put back.

## In the display server

`gui/winanim.c` (`gui/winanim.h`) keeps the table: at most `ANIM_MAX` transitions and, for the ones that need
it, a **picture** of the window's frame. `gui/compositor.c` (the section "window transitions") tells it what
happened and redraws the areas it returns.

| Where | What happens |
|---|---|
| `win_create_ex` | `ANIM_OPEN` |
| `destroy` | `ANIM_CLOSE` with a picture taken before the pixels are released, by any cause: the app, a force close, an app that ended |
| `minimize_window` | `ANIM_MINIMIZE` towards the app's cell in the dock, the questions over the window too |
| `raise` / `raise_app` of a minimized window | `ANIM_RESTORE` from the cell |
| `draw_from` without a composer, or with one and more than `WINLAYERS_MAX` (16) windows shown | the moving windows are blended at their place in the stack |
| `toggle_maximize` | `ANIM_MAXIMIZE` / `ANIM_UNMAXIMIZE` from a picture of the old size |
| Main loop | while something runs: one step per frame (`FRAME_US`), damaging the pose left and the pose to draw. After the last step there is no further frame |
| `win_core` | empty for a moving window, so it hides nothing: no occlusion, no hole in what is drawn behind it |
| `win_unobscured` | false while anything moves: a present is not compared with the scene |
| Title bar drag, resize | the window's transition ends: it is where the pointer puts it |
| Session shield, administrator dialog, `win_set_trusted` | every transition ends |

Menus, popups and notifications are never passed to it.

Rules, and keep them when changing this:

- **Off costs nothing:** with the setting off nothing is started, so the table stays empty, no picture is
  allocated and no frame, window field or buffer is added. **Idle** (on, nothing moving) is the same.
- **Security surfaces appear at once:** the login and lock screens are not windows and end everything. A trusted
  window never moves, and while one is on screen, or the administrator dialog is up, or the session is locked,
  nothing starts. A window is marked trusted after it is created, so marking it ends its opening transition.
- **Input** needs no extra rule in the display server: a closing window is already destroyed and a minimizing
  one is already marked minimized, so neither is hit-tested or has the focus. An opening, restoring or
  resizing window takes input at its **final** rectangle.
- **Screenshots:** a remote capture still blanks trusted windows. They never move, so the rectangles
  `capture_shield` blanks stay right.
- **Pictures:** every transition has a picture of the window's frame, taken only when the gate is open and freed
  with it. With a composer they must fit side by side in a room of the screen's size (`winanim_set_room()`); without
  memory or room for one the change is shown at once. A killed app does not change this: the picture belongs to the
  display server.

## Drawing them

A composer draws each running transition at its pose, over a scene that leaves the window out
([gpu-compositor.md](../graphics/gpu-compositor.md#window-transitions)). It needs a layer for every window above a moving one,
so with more than `WINLAYERS_MAX` (16) windows shown the CPU draws the transitions into the scene, as it does
without a composer, and the composer shows that scene. A transition is never dropped for the number of windows. **Planned:** a screenshot that shows the composed
result, and `tools/guiperf.py` figures with the setting on and off.

## Security screens

This must hold, with or without a composer: a lock screen, an administrator prompt or a
permission prompt that appears while a transition is running must appear at once, never behind or inside it.
`tools/anim-qemu-test.py` checks it ([Test](#test)); the rule above
([Security surfaces appear at once](#in-the-display-server)) says what the hooks do.

## Test

`tools/anim-test.sh` builds `gui/anim.c` and `gui/winanim.c` for this computer and checks the curves, timing,
reversal, the input rules, the gate, the full table, the places of the pictures and that every picture is freed once.

Building with `SOC_CFLAGS=-DWIN_ANIM_TEST` (in a build directory of its own, or after touching
`gui/winanim.c`) adds an `[anim]` line to the server log when a transition starts, finishes or is cancelled.

`tools/anim-qemu-test.py <build>` runs `animtest` (`gui/anim_gtest.c`, test builds) on a QEMU with Venus, with the
CPU composer of `user/tests/composetest.c` attached: every change (open, close, minimize, restore, maximize,
unmaximize) is interrupted by each of the three prompts, and then nothing may move, the composer may not draw,
the screen must equal the display server's picture and typed keys must not reach the window. It also closes and
resizes a window while it moves, checks `ui.animations` off, ends and stalls the composer during a transition,
and repeats a part with the kernel copying the composer's frames.
