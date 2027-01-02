# Interface size

The interface can be drawn at 90, 100, 125 or 150 %. Text, lines, corners and icons are drawn at the chosen
size from their sources; nothing on screen is a stretched picture of the interface.

**State.** Built: the drawing layer, the window protocol, the display server, the toolkit, the setting `ui.scale`
and the Display page of System Settings. Tried in QEMU with `ramfb`, where the CPU composes; the GPU composer has
not been run at another size than 100 %. At 100 % the screen is drawn as before the sizes existed, pixel for pixel.

## The idea

A caller thinks in **logical pixels**: the sizes of [design-system.md](../ui/design-system.md). A surface holds
**real pixels** and knows its size in percent (`struct gfx_surface.scale`, set with `gfx_set_scale`; 0 means
100). The functions of [`sdk/include/gfx.h`](../../sdk/include/gfx.h) turn the one into the other, so code that draws does
not change with the size. The size belongs to the surface, not to the system: a sample at another size can be
drawn into a surface of its own.

```mermaid
classDiagram
    class gfx_surface {
        px, w, h, stride : real pixels
        cx0, cy0, cx1, cy1 : clip, real pixels
        scale : percent, 0 = 100
    }
    class gfx {
        gfx_set_scale()
        gfx_px() gfx_px_floor() gfx_px_ceil()
        gfx_line_px()
        fill, rrect, border, line, text() : logical
        gfx_fill_real() gfx_mask_real() : real
    }
    class atlases {
        gfx_fonts : 100 %
        gfx_fonts_scaled : 90, 125, 150 %
        gfx_icons_scaled
    }
    class meokit_Surface {
        the same first fields
        + its own after scale
    }
    gfx --> gfx_surface : draws into
    gfx --> atlases : glyphs and icon masks
    meokit_Surface --|> gfx_surface : mirrors, asserted
```

`sdk/rust/meokit/src/gfx.rs` repeats the fields of the C struct and adds its own after them. Both sides assert the
places of the fields at compile time.

## Rounding

There is one rounding, `gfx_px(v, percent)`: `floor((v * percent + 50) / 100)`. Rust code calls it too; there
is no second copy.

- **Edges, never widths.** A rectangle's real size is `px(x + w) - px(x)`, so neighbours meet without a gap or
  an overlap. The same logical width can differ by one real pixel from place to place.
- **Damage grows outwards** (`gfx_px_floor` of the start, `gfx_px_ceil` of the end; `gfx_clip_base` does it).
  Whatever is drawn inside a logical rectangle stays inside the rounded-out one.
- **Lines.** A 1 px line is 1 real pixel at 90, 100 and 125 %, and 2 at 150 % (`gfx_line_px`); never 0. A
  `gfx_fill` with a side of exactly 1 is taken for a line. Where the edges leave it fewer real pixels than that
  (some lines at 90 and 150 %), it ends where the next logical pixel begins, so content drawn from there on cannot
  cover it, even when drawn later. Because a line's thickness does not follow the edges, it may cover one pixel of
  what was drawn before it; draw lines after their background. Two lines side by side can share a real pixel.
- **A border is drawn with `gfx_rrect_border` (radius 0 for square corners), not with four `gfx_fill`s.** A
  1 px fill is placed as a line of its own and can miss the box it was meant to edge: one real pixel outside it at
  90 % (left or top edge), one inside at 125 % (right or bottom edge).
- **Cells that must tile** (graphs, pictures built from small rectangles) use `gfx_cells`, which rounds by the
  edges alone. At 90 % a cell of 1 can then be empty.
- **Pictures** are not scaled by the drawing layer: `gfx_blit` puts the source's pixels one for one at the
  logical position. Who has a picture decides its size.

## Text

Layout is that of 100 %: `gfx_text_width`, `gfx_font_height` and `gfx_font_advance` are logical and do not
depend on the size. Each glyph is placed at the rounded real position of its logical cell, so columns stay
aligned and a text is exactly its logical width, scaled.

| Face (logical cell) | 90 % | 125 % | 150 % |
|---|---|---|---|
| body, bold (8) | 7.2 | 10 | 12 |
| small, semibold (7) | 6.3 | 8.75 | 10.5 |
| large (16) | 14.4 | 20 | 24 |

Where the number is not whole, real cells alternate, for example 8 and 9 px for the small face at 125 %. The
glyphs of a face are rendered at the largest size at which every letter and digit fits the narrower cell. Where
that makes capitals more than half a pixel lower than true, which happens to the small and semibold faces at
125 %, the next whole size is taken (15 px, advance 9 for a cell of 8.75), and the glyphs wider than the narrower
cell (W, M, m and a few more) are condensed to it. Their rows stay as hinted. Letter spacing at these faces is
uneven by one pixel.

Box drawing characters are drawn for the widest cell and cut to each real cell, so that lines still join.
`gfx_glyph_find` gives the glyphs of 100 %, for code that places glyphs itself. The Terminal does not: it draws
each run of its grid with `gfx_text`, so its glyphs are those of the size, and it asks only whether a glyph exists.
A row of 20 is 18, 25 or 30 real pixels, always whole, so scrolling by moving pixels stays exact.

## Icons

- **Line icons** (`sdk/gui/icons12.c`) have a mask of their own at every real size, rendered from the same shapes by
  `sdk/tools/design/genicons.py --scaled`. The few masks drawn by hand exist at 100 % only.
- **App icons** are pictures of 16, 24, 32, 48 and 96 px ([`sdk/include/appicon.h`](../../sdk/include/appicon.h)).
  `appicon_draw()` turns the logical size into real pixels with `gfx_px()` and takes the smallest picture that is at
  least that large, one for one or averaged down; only above 96 px is one enlarged. So 32 logical pixels are 40 at
  125 % (from 48) and 48 at 150 % (exact). Packages of format 2 are averaged from their masks the same way.

## Where the atlases are

The atlas of 100 % is as before: part of the image's font section, mapped read-only into every process. The
glyphs of 90, 125 and 150 % and the icon masks of those sizes are in the image **packed**
([`gui/atlas_data.c`](../../gui/atlas_data.c), ordinary kernel data): one block for each size and one for all icon
masks. A block is unpacked into memory the first time it is needed and **stays until restart**, so nobody can be
left with a pointer to memory that is gone and nothing is counted ([`proc/atlas.c`](../../proc/atlas.c)).

```mermaid
flowchart LR
    packed["image: 4 packed blocks"] -->|"first need, once, under a lock"| pages["pool pages"]
    pages -->|read-only| apps["every process, at USER_ATLAS_BASE"]
    pages --> kernel["gfx_fonts_scaled, gfx_icons_scaled of the kernel"]
```

- **Programs.** Every process has the whole range as a shared object (a `VMA_SHARED` range made at exec). The
  system page gives the places in it, so a program's tables are complete from the start: its first read of a
  block faults, and the block is unpacked. The pages count in `RSS_KB` and not in `PRIVATE_KB`.
- **The kernel** draws from the same pages. Its tables are empty until `atlas_use(percent)`, which whoever
  chooses a size calls **before** drawing at it and before telling anybody. The tables are filled first and the
  count is written last (release, read with acquire), as other tasks may be drawing.
- **No memory.** A block needs contiguous pages (150 %: about 150). If they cannot be had, `atlas_use()` answers
  false and the size in use is kept. A program that reads a block which cannot be unpacked is ended, as for any
  page that cannot be had. To keep it from getting there, the kernel marks such a block in the system page
  (`atlas_failed`) and the drawing library then uses the glyphs of 100 % without touching it. A later
  `atlas_use()` tries again.

The packing is a byte-wise LZ77, lossless ([`tools/atlaspack.py`](../../tools/atlaspack.py) has the format,
[`lib/lzunpack.c`](../../lib/lzunpack.c) reads it and checks every length and distance).

| Block | Unpacked | Packed, in the image |
|---|---|---|
| 90 % faces | 242 KB | 88 KB |
| 125 % faces | 439 KB | 136 KB |
| 150 % faces | 590 KB | 159 KB |
| icon masks (all three) | 202 KB | 59 KB |

The packed blocks are about 440 KB of the image and of RAM at any size. 125 % in use adds its faces and the
icons, about 640 KB.

The system's icon art (format 3, about 800 KB, about 280 KB packed) is one more packed block beside these. It
does not depend on the interface size; it is unpacked before the first program runs and mapped with the atlases
(`proc/atlas.c`, `appicon_art()`).

## Windows

### Rules

1. All an app says or hears is **logical**: sizes, positions, events, damage, popup places, tab widths. Only a
   window's buffer has a real width, height, stride and scale.
2. `gfx_px` of stage 1 is the only rounding, in the server and the toolkit. Damage rounds outwards.
3. Buffers in real pixels are asked for when the window is made. The server stretches the others.
4. After a change the old picture is shown stretched until the app presents a new one. Without memory the old
   buffer stays. A window is never lost.
5. Real pixels count against the window memory budget (`win_cost`, `gui/compositor.c:696`).
6. Screenshots and capture are real screen pixels. Test input (`win_inject`) is real screen pixels.
7. No existing field changes meaning.

### What is new

| Kind | Name | Meaning |
|---|---|---|
| window flag | `WIN_F_REAL_PIXELS` = 512 | the app draws real pixels; an older system refuses the unknown bit, so the library retries without it |
| call | `C3_win_surface_scaled` = 0x1120 `(id, struct c3_surface_scaled *out)` | the pixels of a flagged window, with their size in percent |
| struct | `struct c3_surface_scaled { struct c3_surface s; int32_t scale, w, h; }` | `s.w`, `s.h`, `s.stride` are real (the buffer); `scale` 90 to 150; `w`, `h` the logical client size. `struct c3_surface` (`sdk/include/c3os_syscall.h:301`) is not changed |
| call | `C3_ui_scale_prepare` = 0x1121 `(percent)` | `atlas_use()` for a program that draws a sample: 0 or `-ENOMEM` |
| event | `WIN_EV_SCALE` = 23 | to flagged windows: `key` = percent, `x`, `y` = logical client size; fetch the surface and redraw. At most one waits |
| system page, at the end | `uint32_t ui_scale` | the size **in effect** (the setting may be refused) |
| setting (`kernel/settings.c:24`) | `ui.scale`, `S_INT`, default 100 | values other than 90, 100, 125, 150 mean 100 |

`screen_w`, `screen_h` of the system page (read by `win_screen_size` of programs, `sdk/user/lib/win.c:160`) and the
work area are logical. At 100 % this is what they are now. In the kernel the drivers and the composer
(`proc/composer.c:613`) need the real size under a name of its own.

For a flagged window the library's `win_surface` returns a `gfx_surface` with real `w`, `h`, `stride` and `scale`
set. `win_present_rect`, `win_set_tabs_width`, `win_resize`, `win_get_rect`, `WIN_EV_RESIZE`, `WIN_EV_MOVE` and
pointer events stay logical.

### The setting

The display server sees `settings_version` change and reads `ui.scale` (`size_follow` in `gui/compositor.c`). A
value without atlases means 100. A size
that would leave less than **800 x 600 logical** (`floor(real * 100 / percent)`) is not applied: the size in
effect stays (at boot: 100), and the Settings page offers only the sizes that fit. So 1280x800 goes up to 125 %,
800x600 takes 90 and 100. Before applying, the server calls `atlas_use(percent)` outside its lock (it may sleep);
false keeps the size in effect. The same order at boot, before the first frame.

The Display page draws its sample itself: `ui_scale_prepare(p)` (`C3_ui_scale_prepare`), then an own surface with
`gfx_set_scale(&sample, p)`, copied into its window one for one; the toolkit does it all in `Surface::sample`.
**When the call fails the sample is drawn at the current size**: a program that draws a size which could not be
unpacked is ended.

The server keeps two rules:

- `atlas_use(percent)` before the size is announced, and at boot before anything is drawn at it. False: the old
  size stays.
- `WIN_EV_SCALE` is never sent, and `ui_scale` never set, for a size that is not unpacked.

### Where the server is logical and where real

| Logical | Real |
|---|---|
| `struct win` x, y, w, h and every saved place | `dmg[]`, the scene, what is sent to the display |
| hit testing, dock, bar and menu layout, popup places | the pointer `rmx`, `rmy`, composer layers, the composer's room, transition poses |
| events and calls | buffers of flagged windows, thumbnails, the switcher's pictures, capture |

`GUI_W`, `GUI_H` in `gui/compositor.c` are the logical screen, `screen_w`, `screen_h` the real one. `damage()` takes
logical rectangles and rounds them outwards, `damage_real()` takes real ones. The scene has the size set, so the
chrome is drawn by the same calls as before; what is placed by a window's real geometry is drawn with the surface's
scale taken off for the moment (`draw_window`).

The pointer is real, with a logical copy `mx`, `my` for hit tests: `gfx_unpx(p) = floor((100 p + 49) / percent)`,
the logical pixel whose real span holds `p`.

**A window is rounded from its own corner.** Its real place is `px(x), px(y)` and its real size `px(w), px(h)`,
never `px(x + w) - px(x)`: the buffer must not change size when the window moves. The server draws the frame and
title bar into a view of the scene that begins at that corner, so frame and client round alike, on the CPU and in
the window's GPU picture. The client area begins `px(26)` real rows below the corner of a titled window. Events
inside a window are `gfx_unpx(pointer - px(corner))`. Damage of a window is taken
from its **real** rectangle: rounding its logical one outwards can miss a pixel.

What this costs:

- At 90 % a logical pixel is smaller than a real one: one logical coordinate in ten holds no real pixel, so the
  pointer never reports it. Targets one logical pixel wide must not exist.
- At 125 and 150 % a window moves in steps of logical pixels and cannot stand at every real one.
- `px(floor(real * 100 / percent))` can fall one real column or row short of the screen: backgrounds, the bar and
  the desktop fill to the real edge (where something else reaches it, `scene_smear` repeats the last column or
  row), and the pointer there counts as the last logical pixel.

### A change of size

`size_change` in `gui/compositor.c`, with the atlases unpacked already:

1. Whatever follows the pointer or the keyboard ends: a drag, a menu, the switcher, transitions.
2. The logical screen and the work area are computed again. Full screen, covering and desktop windows take the new
   screen, maximised ones the new work area; a resizable window that no longer fits gets smaller; all others keep
   their logical size and are kept reachable.
3. Each window whose buffer no longer matches gets a new one through `resize_client`, the same function as for any
   resize, one window after the other. The new buffer holds what the window showed, stretched by the change of
   scale and cut or filled for a change of size, so the window looks complete at once. The budget compares the new
   buffer with the old one, so the old one never makes it refuse. The smallest size of a resize does not apply to
   this step: a thin tool bar or a narrow panel gets its new buffer too.
4. No memory: the window keeps its buffer, which is drawn stretched to its place. The next change tries again.
5. Flagged windows get `WIN_EV_SCALE` (only the newest waits in the queue). Every window that got a new buffer
   gets `WIN_EV_RESIZE`, as always, also when its logical size is the same. The app fetches the surface and draws; until it presents, the stretched copy is shown (as
   for any resize, for 500 ms at most; an app that hangs has not drawn into its new buffer, which still holds it).

A window without `WIN_F_REAL_PIXELS` keeps a buffer at 100 %, which is stretched when it is drawn (bilinear, the
composer's arithmetic, `winlayers_blend`: each source row is stretched across once and kept for the rows below that
need it, with the same pixels as the shader). It hears nothing unless its logical size had to change.

### The GPU desktop

A window's picture in the composer's room has the window's real size, and a stretched client is stretched into the
picture by the CPU. One window takes one of the 16 places at every size. A present of a stretched window draws its
whole picture again. **Planned:** a second layer for the client of a stretched window, so that the GPU stretches it.

### Screenshots, capture, thumbnails

`win_screenshot`, `WIN_CAP_SCREEN`, `WIN_CAP_RECT`, `WIN_CAP_WINDOW`, `struct win_capture_info` and
`struct win_capture_target` are real pixels. A selection overlay converts its logical events with `gfx_px`.
Thumbnails and the switcher sample the buffer by its own width, height and stride (`win_picture`,
`compositor.c:5416`); the least reduction is counted against the logical size, so text stays unreadable.

### The server's helpers

[`gui/winscale.c`](../../gui/winscale.c) holds what needs no window: the choice of the size (`winscale_effective`), a
window's scale by its flag, the real client size, damage mapped outwards inside the window's own pixels, and the
pointer.

### The toolkit and the programs

A toolkit window is made with `WIN_F_REAL_PIXELS`; `Surface.w` and `.h` stay logical, `real_size()` is the
buffer, and the second buffer of a window (`Ui::double_buffer`) has the same size and scale. On `WIN_EV_SCALE` it
takes the new surface as after a resize. What does not go through the drawing library:

| Where | What it does at another size |
|---|---|
| `sdk/rust/meokit/src/gfx.rs`, `blit`, `paint` | stretched by nearest pixel (`stretched`) |
| `gfx.rs`, `row_mut` | real rows: the caller must know |
| `gfx.rs`, `move_rows` | moves the real rows those logical ones start at |
| `gfx.rs`, `sample` | a surface of its own at another size, copied one for one |
| `sdk/rust/meokit/src/ui/frame.rs`, caret, blink, publish; `ui.rs`, `fill_edge` | work in real pixels; what is presented is converted back to logical |
| pictures made of 1x1 squares (icons, avatars, covers) | `Surface::cell` / `gfx_cells`, which tiles |

**Stretched for now:** Lara, which makes its own windows. Editor, Calendar, Task Manager, Files and Settings draw
through the toolkit and follow, and so does the Terminal, which has its own event loop and opens its window with
`win::create`.

**An app with pictures of its own** lays out in logical pixels, computes each picture for the real pixels of its
place and draws it with `realpx::paint` (`rust/c3apps/src/realpx.rs`, over `sample`), which copies one for one.
Photos does so: the zoom, the pan, the crop frame and the stroke under the pointer are in real pixels, so 100 % is
one pixel of the picture to one pixel of the screen at every interface size. PDF scrolls in logical pixels and asks
for its pages at the zoom times the interface size: a page at a zoom of 100 % grows with the text beside it. Capture
keeps the picture of the screen and the selection on it in real pixels, turns its events into them, and lays out
its bar and labels in logical ones. Camera fits its preview to the real pixels of its place, and makes the thumbnail
of the last photo anew for each interface size. Video opens a film's window at the film's size in logical pixels and
converts each frame for the real pixels of its area.

## Making and testing

```sh
sdk/tools/genfont.py --scaled Regular.ttf Bold.ttf SemiBold.ttf > gui/gfx_fontdata_scaled.inc
sdk/tools/design/genicons.py --scaled > gui/gfx_icondata_scaled.inc
tools/ui-scale-test.sh            # the unpacker and the blocks, rounding, tiling, damage, columns, identity of 100 %
tools/ui-scale-test.sh <folder>   # also writes sheet-90.ppm ... sheet-150.ppm there
```

`tests/host/test_winscale.c` (part of `tools/ui-scale-test.sh`) covers the choice of the size and the mapping.
There is no QEMU test case for the display server at another size yet (**Planned**): set `ui.scale` on a screen of
at least 1440x900 (`make ... GUI_W=1440 GUI_H=900`) to see all four.

On a running system `atlastest` (`make TESTS=1`, part of `tools/proc-test.py`) draws at other sizes from several
programs at once.
