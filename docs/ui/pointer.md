# Pointer, mouse and trackpad

The pointer's shapes and motion, what the Mouse settings do and where, and what a [trackpad](#trackpads) does. For anyone who changes how the pointer moves, designs the
Mouse page of System Settings, or adds a pointer device. Status: tested on the host and in QEMU (see
[Tests](#tests)). The acceleration was tuned by calculation, not yet with a real mouse.

## Shapes and motion

One set of shapes for the light and the dark theme: white with a dark outline, a soft shadow and smooth edges.
Over links and for dragging they are hands; the spinners have a pink arc.

```
 tools/pointers/*.svg ── gen.py (development computer) ──► gui/cursor_art.c (committed)
 app: win_set_cursor(id, shape) ──► gui/compositor.c: which shape now (pointer_shape)
                                       └─► gui/cursor.c ◄── gui/cursor_anim.c: how it looks at this moment
                                              ├─ software: blended into the frame, only the pointer's area
                                              └─ hardware cursor: a new image for the display (64 x 64 at most)
```

### Which shape

The display server decides, in this order:

1. Login, lock, the administrator dialog and other trusted prompts: the arrow. No app can change it.
2. A drag and drop: the arrow where a release would drop, "not allowed" elsewhere
   ([gui.md](../graphics/gui.md#drag-and-drop)).
3. A window being resized, or the pointer on a grab area: the resize shape of those edges.
4. A window dragged by its title bar: the arrow.
5. Over the content of the topmost window (with a button held: only of the window it was pressed in): the
   shape that window asked for with `win_set_cursor`.
6. A program that was started and has no window yet, where the shape would be the arrow: the arrow with a
   spinner (`WIN_CURSOR_PROGRESS`), for at most 5 seconds.
7. Else the arrow.

An app cannot change the pointer anywhere but over its own content.

### Apps

`int win_set_cursor(int id, int shape)` (`sdk/include/win.h`, `enum win_cursor`; `C3_win_ctl` operation 15) holds
until the next call. In Rust, a `ui::run` app calls `ui.set_pointer_shape(Pointer::..)` in every frame in
which the shape applies; an app with its own event loop calls `meokit::win::set_pointer(id, shape)`.

| Where the toolkit and the apps set one | Shape |
|---|---|
| Text fields, text areas | `Text` |
| Terminal, over the text | `Text` |
| Desktop, while icons are dragged | `Grabbing` |

The other shapes are there for apps to ask for. **Planned**, as the parts they belong to do not exist yet: `Link`
over links (no link widget), `ResizeColumn` on table headers (columns cannot be resized).

### Motion

Motion is a function of the time, worked out as the server goes round its loop. A pointer at rest is not
redrawn and nothing runs for it; a change redraws only the pointer's own area, at most once every 16 ms.

| When | What |
|---|---|
| `Progress`, `Busy` shown | the pink arc turns once in 0.9 s, 12 pictures |
| A button is pressed | the pointer shrinks to 82 % and back, 0.16 s |
| The shape changes | the new one grows from 70 %, 0.14 s |
| A button is released over `NotAllowed`, or a drag is released where nothing takes it | one shake of 3 pixels, 0.25 s |
| The pointer is shaken left and right (four turns of strokes of 40 pixels or more, no button held) | the arrow grows to 2.8 times, about 0.13 s, and goes back 0.4 s after the last turn |

The shadow is part of the picture, so a hardware cursor looks the same as the software one. Sizes between the
drawn ones are made in `cursor_scale` (bilinear, colours weighed by alpha).

### Changing a drawing

The sources are `tools/pointers/*.svg`, 24 x 24, with the hot spot in the first comment. All of them are drawn
for this system. `python3 tools/pointers/gen.py` needs `rsvg-convert` (librsvg) and writes `gui/cursor_art.c`
(about 140 KB of pixels in the image); commit both. A new shape needs its SVG, a value at the end of `enum
win_cursor`, the same value in `Pointer` (`sdk/rust/meokit/src/win.rs`) and a row in `SHAPES` in `gen.py`.

## Where it happens

Every setting is applied in **one place, the display server** (`gui/compositor.c`, function `handle`), before
an event reaches a window. The rules themselves are pure logic in `gui/pointer.c` (`include/pointer.h`),
tested on the host by `tools/test_pointer.c` and `tests/host/pointer_accel_test.c`.

```
 device ─► drivers/vinput.c ─► ring (inputring.c) ─► display server: handle()
                                                      ├─ buttons: swap ──────────► hit-testing, WIN_EV_MOUSE_DOWN / UP
                                                      │           click count ───► WIN_EV_MOUSE_DOWN.key (1 or 2)
                                                      ├─ wheel: natural, speed ──► WIN_EV_SCROLL.y
                                                      └─ relative motion: speed, acceleration ─► pointer position
```

Consequences:

- Apps need no code for any of it, and it is the same in every app, also in apps with their own event loop
  (Terminal, Task Manager).
- A change takes effect at once. The display server re-reads the settings when `settings_version()` changes
  (it checks every turn of its loop), and the next event is already treated with the new values. Apps are
  separate processes and have nothing to re-read.

## Settings

Registered in `kernel/settings.c`; a value outside the range is refused by `setting_set_int`. The display
server clamps what it reads as well, so a damaged settings file cannot make the pointer unusable.

| Key | Type, range | Default | Effect |
|---|---|---|---|
| `mouse.speed` | int, 10-400 (percent) | 100 | pointer distance per mouse movement. **Relative pointers only** (see below) |
| `mouse.acceleration` | bool | 1 | slow movement is finer, fast movement goes further. Relative pointers only |
| `mouse.scroll_speed` | int, 25-400 (percent) | 100 | wheel steps delivered per step of the wheel |
| `mouse.double_click_ms` | int, 200-900 (milliseconds) | 450 | two presses closer together than this are a double click |
| `mouse.natural_scroll` | bool | 0 | 1: the content follows the fingers (the wheel direction is reversed) |
| `mouse.swap_buttons` | bool | 0 | 1: the right button is the primary button, the left one the secondary. The middle button is never swapped ([gui.md](../graphics/gui.md#the-middle-button)) |

Any value in the range is accepted, e.g. 25, 50, 75, 100, 150, 200, 400 for the two speeds and every multiple
of 50 for the double-click time.

Rust: `settings::get_int("mouse.speed", 100)`, `settings::set_int(..)`, `settings::get_bool` / `set_bool`.

### Pointer speed

- Applies to **relative motion** (`EV_REL` x and y, a mouse). The pointer moves `counts x speed / 100 x gain`
  pixels, where the gain is that of the acceleration (below), or 1 with it off; the fraction that does not make a whole pixel is kept for the next movement, so slow movement is
  not lost at low speeds and the pointer returns to where it was when the mouse does.
- Mice send from about 400 to several thousand counts per inch, and the system cannot ask how many. The
  setting is there to make up for that.
- The pointer stays on the screen. At an edge the kept fraction is dropped, so the pointer turns round as
  soon as the mouse does.
- **Absolute devices are not affected**: a tablet reports positions, not movement. The pointer device of
  the QEMU machines (`virtio-tablet`) is absolute, so on QEMU as it is started today **this setting does
  nothing**. A relative virtio mouse (`-device virtio-mouse-device`) is handled.
- **The position of an absolute device** is a signed value, 0 to 32767 across the screen. One outside that
  range is put on the nearest edge (`ptr_abs`). QEMU's macOS window reports such positions, negative ones
  included, while a button is held and the Mac's pointer has left the window.
- **Is there a relative pointer?** `win_pointer_info(id)` (C; `C3_win_ctl` operation 3) returns the bit
  `WIN_PTR_RELATIVE` once a relative pointer (not a trackpad) has moved since boot. In Rust: `ui.pointer_is_relative() ->
  bool`, cheap enough to call every frame. It is run-time state of the display server, not a setting:
  nothing is stored and nothing can set it. Nothing wakes an app when it changes; a page that is open
  sees it at its next redraw (the next event in its window, or the half-second tick of `ui::run`). A mouse
  that is plugged in but has not moved yet is not known.
- **For a driver of a relative device** (the USB and Bluetooth mice do this in `drivers/hidinput.c`, the MacBook trackpad too, with its
  fingers turned into movement and wheel steps in `drivers/usb/usb_hid_apple.c`): report movement as `EV_REL` code 0 (x) and 1 (y) followed
  by `EV_SYN`, through `vinput_put()`, and keep no position of your own. The display server then owns the
  position, applies the speed and keeps the pointer on the screen. The driver ring adds relative movements
  up, so they take no room in it.

### Acceleration

Without it one count of the mouse is one pixel at every pace. With a mouse of 1000 counts per inch or more, a
hand that is not quite still then moves the pointer by several pixels, and small targets are hard to hit.

`ptr_moved()` measures how fast the mouse moves; `ptr_motion()` multiplies by the gain for that speed:

| Mouse speed (counts per second x `mouse.speed` / 100) | Gain |
|---|---|
| up to 500 | 0.4 |
| 3000 | 1 (as without acceleration) |
| 12000 and more | 2.2 |

with straight lines between the points (`curve` in `gui/pointer.c`).

- **The speed is counts over time**, not counts per event: a mouse that reports 125 times a second and one that
  reports 1000 times get the same path from the same movement. It is a mean over about 12 ms. Movements less
  than 1 ms apart are measured as one, because events that waited are read together. After 40 ms without
  movement the mouse counts as having been at rest.
- **The motion itself is not smoothed or delayed.** Every count is applied when it arrives; only the gain
  depends on what came before.
- The time is the moment the display server reads the movement; the events carry none.
- The speed setting comes before the curve: a mouse with twice the counts at half the speed feels the same.

### A click is not a drag

A press moves the pointer a little. A window or its edge, and the selection in text fields, text areas and
Terminal, follow the pointer only once it is 4 pixels from the place of the press in either direction
(`ptr_dragged`; `is_drag` in `sdk/rust/meokit/src/ui/textmouse.rs`; `DRAG_SLOP` in Terminal). Then they catch up
with it. The press and the release are still delivered where the pointer is. This holds for every pointer
device, absolute ones included.

### Scrolling

- A wheel step becomes `speed / 100` steps for the window, fraction kept: at 50 every second step of the
  wheel scrolls, at 250 the steps alternate between 2 and 3. Nothing is rounded away.
- Natural scrolling reverses the sign first.
- `WIN_EV_SCROLL.y` is what the app gets (positive = up). What one step means stays with the app: one row in
  a list, three lines in a text area or in Terminal. A trackpad also sets `x`, the distance in logical pixels
  ([Trackpads](#trackpads)).

### Buttons

- With the swap, the right button is reported as button 1 (primary) and the left one as button 2, before
  the display server does anything with it: title bars, menus and apps all see the swapped buttons.
- A release is always reported as the button its press was reported as. Changing the setting while a
  button is held therefore cannot leave a button stuck, and two held buttons are never reported as the
  same one.

### Double click

- Measured in one place: the display server stamps the click count on every `WIN_EV_MOUSE_DOWN`, in the
  event's `key` field: 2 for the second press of a double click, else 1.
- A double click is two presses of the same button (after the swap) in the same window, less than
  `mouse.double_click_ms` apart and less than 6 pixels apart in each direction. A third quick press counts
  as 1 again.
- c3ui takes the count from the event (it timed clicks itself before, with a fixed 450 ms). `list` and the
  text widgets use it as before. For any other widget: `ui.click_count() -> u8` is the count of the latest
  press of the primary button and stays until the next press, so a button can ask when it reports its
  click: `if ui.button("Double-click here") && ui.click_count() == 2 { .. }`.
- An app with its own event loop reads `ev.key` of the button-down event.

## Trackpads

A multitouch trackpad (so far the MacBook Pro 2015's, [usb.md](../drivers/usb.md)) is not treated as a mouse. Its driver
turns fingers into what they did (`struct trackpad_touch`, `include/trackpad.h`) and the display server decides
what that means, with the pure logic of `gui/trackpad.c`. Without the multitouch mode the pad is a boot mouse.

```
 fingers ─► drivers/usb/usb_hid_apple.c ─► hidinput_trackpad() ─► events of kind VINPUT_TRACKPAD ─► handle()
            which fingers count, taps,      finger travel, buttons,                     speed, acceleration,
            swipes, a resting thumb         gestures                                    direction, momentum
```

| Fingers | What happens |
|---|---|
| one, moving | the pointer moves; slow movement is fine, a flick across the pad crosses the screen |
| pad pressed | left button; with two fingers on the pad the right button |
| tap with one or two | left or right click (`trackpad.tap`) |
| two, moving | scrolling by pixels, vertical only; it coasts on if the fingers leave while moving |
| three or more, up | the [window switcher](window-switcher.md), which stays open |
| three or more, down | closes the switcher; else shows the desktop |
| three or more, left or right | the window used before, or the one used longest ago |

A thumb resting at the near edge of the pad does not count. Swipes do nothing on the lock screen and while a
system question is up. There is no horizontal scroll, pinch or rotate.

| Key | Type, range | Default | Effect |
|---|---|---|---|
| `trackpad.speed` | int, 25-400 (percent) | 100 | pointer distance for the same finger travel |
| `trackpad.natural_scroll` | bool | 1 | the content follows the fingers |
| `trackpad.tap` | bool | 1 | a tap is a click |

The distance scrolled also follows `mouse.scroll_speed`. System Settings has no Trackpad page yet; the keys are
set with the `settings` command.

**For apps.** `WIN_EV_SCROLL.x` is the distance in logical pixels and `y` the whole wheel steps that it has
completed (72 pixels each, often 0). An app that only reads `y` scrolls in steps; one that reads `x` scrolls
smoothly. c3ui's scroll areas, pickers and tab strips and Terminal read `x`. `win_pointer_info()` has
`WIN_PTR_TRACKPAD` while such a pad is attached.

## Injected events

Events put in by a program instead of a device are planned (bit 7 of an event's `mods` byte marks them; it
is left untouched here). The functions of `pointer.h` take an `injected` argument for them: such events
are not scaled, reversed or swapped, and their clicks are counted apart from real ones (a real click and
an injected one never add up to a double click; two injected ones do). `handle()` passes `false` until
injection exists.

## The Mouse page

`rust/c3apps/src/apps/prefs/mouse.rs` (`prefs mouse`). **Its look is provisional**: there is no design for it yet,
and it is made of the rows other pages have. It only reads and writes the settings, so another page can take its
place without a change to the pointer. What a place of a slider means is in `mouse_rules.rs`: 100 % is in the
middle of the two speed sliders.

| Row | Key or call | Notes |
|---|---|---|
| Pointer speed | `mouse.speed` | not shown while `ui.pointer_is_relative()` is false: a line says so |
| Pointer acceleration | `mouse.acceleration` | the same |
| Scroll speed | `mouse.scroll_speed` | |
| Natural scrolling | `mouse.natural_scroll` | |
| Primary button | `mouse.swap_buttons` | the click that changes it is still handled as it was pressed |
| Double-click time | `mouse.double_click_ms` | a place to try it is missing; it would use `ui.click_count() == 2` |

## Tests

Trackpads: `tools/test_trackpad.c` (curves, fractions, momentum), run by `tools/test-input.sh`;
`tests/host/usb_hid_apple_test.c` (reports, taps, thumb, swipes, Fn); and in QEMU (amd64)
`tests/cases/56_apple_usb.py`, which drives a pretend MacBook keyboard and trackpad over `usb-redir`
(`tests/c3test/applefake.py`): attach, pointer, tap, typing, two-finger scroll and the switcher swipe. The
curves have not been tuned on the machine.

`tools/test-input.sh` runs `tools/test_cursor.c` (nothing changes at rest, the steps and ends of each motion,
what counts as a shake, a wrap of the clock, scaling) and `tools/test_pointer.c`: without acceleration the defaults change nothing; motion at 25, 150 and 400 percent
with fractions kept and no drift when the direction alternates; the screen edge; scroll at 50, 250 and 25
percent and reversed; the swap, changed while one and while two buttons are held, and stray events; the
double-click boundaries (449 and 450 ms, 5 and 6 pixels, other button, other window, a third press, a wrap
of the clock, the limits 200 and 900); injected against real clicks; clamping of out-of-range values, and
that even unclamped values cannot stop the pointer. `tools/test_inputring.c` covers relative motion in the
driver ring.

`tests/host/pointer_accel_test.c` (`make -C tests/host`) covers acceleration: slow, middle and fast movement, a gain
that never falls with speed, the same path at 125, 500, 1000 and 8000 reports a second, events read together,
fractions and the way back, a trembling hand, rest, the edges, the speed limits, acceleration off, and what is a
drag. `tools/test_mouse_rules.rs` (run by `tools/test-input.sh`) covers the sliders of the page.

In QEMU (amd64, `usb-mouse` on xHCI, 800 x 600) 200 slow counts moved the pointer 80 pixels, and 200 without
acceleration; 300 counts in five quick reports moved it 422 pixels, and 300 without. A press with 3 pixels of movement did not move or
resize a window and selected no text in a text field or Terminal; longer drags did. `virtio-tablet` positions
were unchanged. The page's switches and the speed slider were used with that mouse.

In QEMU (ARM64) the following was checked by driving the machine with QMP input events and comparing
screenshots. There is no script for it in the tree.

- With default settings: wheel scrolling, single and double click in Files and Editor.
- `mouse.scroll_speed` 50 and 250 and `mouse.natural_scroll` in Files, Editor and Terminal.
- `mouse.swap_buttons`: buttons, title bar drag and close button; changes while one or two buttons are held.
- `mouse.double_click_ms` 200 and 900: opening a folder in Files, selecting a word in Editor.
- With `-device virtio-mouse-device` added: `mouse.speed` 25, 100 and 400, the screen edges, and
  `ui.pointer_is_relative()`.
- Six apps open, 504 keys typed while the pointer moves: all arrive, `inputstat` counts no loss.
