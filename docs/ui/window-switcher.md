# Window switcher

Leader+Tab shows the panel of window pictures over a blurred copy of the screen. Two pieces:

- [gui/winswitch.c](../../gui/winswitch.c) ([header](../../gui/winswitch.h)): when the switcher opens, what it lists,
  what the keys and the pointer do and when it goes away. The display server (`gui/compositor.c`, section "the
  window switcher") calls it and answers its `winswitch_host_*` questions about windows.
- [gui/switcher.c](../../gui/switcher.c) ([header](../../gui/switcher.h)): the panel. It draws, keeps the selection
  and keeps the pictures.

## Using it

| Keys | |
|---|---|
| Leader+Tab, Ctrl+Alt+Tab | open on the window used before the current one |
| with Shift | open on the least recently used one |
| Tab, Shift+Tab, Right, Left | next, previous; wraps at the ends. Tab and the arrows repeat while held |
| Up, Down, the wheel | one row |
| letting go of Leader (or of Ctrl or Alt), Enter, a click on a cell | choose |
| Esc | close and keep the window that has the keyboard |

Ctrl+Alt is for hosts that keep the logo key in a virtual machine. Where the Settings make Alt the Leader key,
Leader+Tab is Alt+Tab. System Settings > Keyboard lists the shortcut as "Switch window".

- **Quick tap.** Letting go within 120 ms (`WINSWITCH_DELAY_MS`) switches at once: nothing is drawn and nothing
  is allocated. Without memory for the panel, the switch goes on the same way, without it.
- **Order:** by last use of the keyboard. A question counts for its window. Minimized windows are listed and
  restored when chosen. Not listed: the desktop, overlays (quick search), popups, floating panels, covering
  windows, trusted windows and questions.
- **While it is open** no window gets a key, a click or a move, the windows are not drawn (what apps present is
  dropped; the screen is drawn anew afterwards), and no notification is painted over it. A window opened
  meanwhile is not added; a closed one leaves the panel.
- **Never open, and closed at once:** the lock and login screens, a trusted window, the administrator or a
  confirmation dialog, the shutdown panel. It does not open while a button is held or something is dragged.
  Injected keys follow the same rules; only injected releases end a switch that injected keys began.
- **Full screen:** the panel is drawn over the window, which stays full screen until another window is chosen.
- **Private content:** a window kept out of captures, KeyApp and a window with a focused password field get no
  picture, and are filled flat in the scene before it is blurred.
- **The backdrop** is made from the scene the display server has composed already; only what changed since the
  last frame is drawn first, and all of it after window layers or a moving window, which the scene does not hold.
- **A composer that draws window layers:** there are none while the switcher is open; the CPU composes.

```mermaid
stateDiagram-v2
    [*] --> Closed
    Closed --> Waiting: Leader+Tab, nothing forbids it
    Waiting --> Closed: let go (switch without drawing), Esc
    Waiting --> Panel: 120 ms, or an arrow
    Waiting --> Waiting: no memory for the panel
    Panel --> Closed: let go, Enter, click (switch); Esc; lock or prompt
```

On a multitouch trackpad ([pointer.md](pointer.md#trackpads)) three fingers up open the panel, which then stays
until a click, Enter or Esc, three fingers down close it, and three fingers left or right choose.

## The panel

It does not know what a window is: the caller gives it an
id, a title and an icon per window, in the order to show them, and the content to make pictures from. It has no
globals, no timers and no locks. Its limit on windows is memory.

```mermaid
classDiagram
    class compositor {
        window list, content, keys, lock
    }
    class winswitch {
        delay, order of use, keys
    }
    class switcher {
        +switcher_open(env, count)
        +switcher_set_item(index, item)
        +switcher_step() switcher_wheel() switcher_hit()
        +switcher_next_wanted() switcher_put_thumb()
        +switcher_blur(screen)
        +switcher_draw(dst, clip, dark)
        +switcher_take_dirty()
        +switcher_close()
    }
    class switcher_env {
        screen_w, screen_h
        alloc() free()
    }
    class item {
        id, title, app, icon
        private_window
        thumb
    }
    compositor --> winswitch : events
    winswitch --> switcher : calls
    switcher *-- switcher_env : copy
    switcher *-- "count" item
    switcher ..> gfx_surface : draws into
    switcher ..> appicon_draw : icons
```

## One use of it

```mermaid
sequenceDiagram
    participant D as display server
    participant S as switcher
    D->>S: switcher_open, switcher_set_item for every window
    D->>S: switcher_step(SWITCHER_NEXT)
    D->>D: fill private windows flat in the scene
    D->>S: switcher_blur(scene), once
    D->>S: switcher_put_thumb for every switcher_next_wanted(visible_only)
    loop each frame while Leader is held
        D->>S: keys and pointer: step, wheel, select
        D->>S: switcher_put_thumb, at most SWITCHER_THUMBS_PER_FRAME
        D->>S: switcher_take_dirty, then switcher_draw each rectangle
    end
    D->>S: switcher_selected_id, switcher_close
```

## Layout

The panel is centred on the screen. Its colours and states are in
[design-system.md](design-system.md#window-switcher).

| | Pixels |
|---|---|
| cell | 192 x 146 |
| picture box, at 8 from the cell's left and top | 176 x 110 |
| between cells | 6 |
| from the panel's outer edge to the cells (the 1 px border lies within) | 8 |
| columns, visible rows | at most 6 and 3; fewer when the screen is small or there are fewer windows, at least 1 |

A panel of 6 by 3 is 1198 x 466. An incomplete last row starts at the left.

## Selection and scrolling

The first window given is selected at open; the caller steps once to reach the window before the current one.
Next and previous wrap at both ends. Up and down move one row and stop at the first and the last; from the row
above an incomplete last row, a column that the last row lacks leads to its last window. The view scrolls by
whole rows to keep the selection in it. The wheel scrolls the view, and the selection keeps its column and moves
into view, so that what would be activated is always on screen.

## Pictures

A picture is made from the window's content (no frame, no title bar), in its own proportion, to fit 176 x 110;
a smaller window is not enlarged. Each pixel of the result is the mean of four samples of the content, so the
time does not depend on the size of the window.

Pictures are kept for the visible rows, one row above and one below: at most `SWITCHER_THUMBS_MAX` (30), at
most 30 x 176 x 110 x 4 bytes = 2.3 MB. The others are freed as the view moves, and made again when it returns.
`switcher_next_wanted()` names the windows that lack one, visible cells first. The caller makes the visible ones
before the first frame and then a few per frame.

The 48 px app icon stands in place of the picture of a private window (never given one), of a window that has
nothing to show, and while a picture is not made yet or there was no memory for it.

## Backdrop

`switcher_blur()` takes one copy of the screen at a quarter of its width and height and runs two box filter
passes of radius 2 over it. `switcher_draw()` scales the part of it that is being redrawn back up (bilinear);
under the opaque panel nothing is computed. The copy is not refreshed: what changes behind the switcher does not
show until it opens again. The blur is in integers and uses no other buffer than one line.

**Private windows** must be filled with a flat colour in the surface given to `switcher_blur()`: a blurred
picture of a secret still tells something about it.

## Memory

One block at open holds the state, the items, the backdrop and the blur line: about
`screen_w * screen_h / 4` bytes plus about 100 bytes per window (about 520 KB at 1920 x 1080). Each picture is a
block of its own. `switcher_open()` returns `NULL` when the block cannot be had; a picture that cannot be had
leaves the icon. Every block is overwritten with zeros before it is freed.

## Caller's duties

- Hold the display server's lock around every call.
- Keep an `icon` pointer valid until `switcher_remove()` of that window or `switcher_close()`.
- Call `switcher_remove()` when a window closes. Windows opened while the switcher is up are not added.
- Close it when the screen locks or a trusted prompt appears.

## Test

`tools/test_switcher.c`, run by `tools/test-input.sh`: layout, selection, scrolling, hit test, which pictures
are kept, their sizes, the backdrop, clipped drawing, and that every block is wiped and freed. The shortcuts are
in `tools/test_hotkeys.c`. In the running system `tools/window-switcher-test.py`: keys, order, quick tap,
cancel, minimized, private and closing windows, full screen, trusted prompts, injected keys, more than 50
windows, the lock.
