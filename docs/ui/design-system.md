# Design system

> **Status: final, approved by the project owner on 2026-12-24; being applied.** This page defines the one look of the whole interface of
> MeoOS: the display server, the toolkit and every
> app. The colors and the frame metrics are live (`sdk/include/uitheme.h`). Shapes that need drawing code (window
> frame, menus, the widgets, each app) follow area by area; [design-migration.md](design-migration.md) says
> what is done, what each owner still has to change and in which order. Until an area is migrated, its
> screenshots differ from this page.

## For AI agents (and anyone in a hurry)

- Read this page before drawing anything. Tokens: `sdk/include/uitheme.h` (C) and the generated
  `sdk/rust/meokit/src/theme_tokens.rs` (Rust). Widgets: [ui-guide.md](ui-guide.md).
- **Hard-coded colors and sizes are not allowed.** No `rgb(...)`, no `0xFF......`, no literal height, padding
  or radius of a shared component in an app or a widget. If a value is missing, add a token to
  `sdk/include/uitheme.h`, run `sdk/tools/gentheme.py`, and describe it here in the same commit.
- Build screens from the patterns in section 9 and the components in section 8. Do not invent a new look for
  a control that exists.
- Never add a gradient, a shadow, a blur, an animation or a second font. The one blur is behind the
  [window switcher](#window-switcher).
- Before you finish, walk through the checklist in section 11.
- Words on screen are labels, not explanations (principle 8). Do not add helper text.
- In an app use the theme functions of the toolkit (`theme::bg()`, `theme::CTRL_H` ...); in the display
  server use the `UI_DS_*` names. Both get their values from the header.
- Hide what does not work: a page or control without a working feature is not shown.

## 1. Principles

1. **Flat.** Solid fills only. No gradients, no shadows, no blur (but for the
   [window switcher](#window-switcher)), no transparency (only the system's password and permission prompts
   dim what is behind them).
   Depth is shown with a 1 px border. (Shadows were also the most expensive thing the display server drew.)
2. **Compact.** Small paddings and low controls, so content gets the room. Sizes come from a short scale.
3. **Fixed-width text everywhere.** One font family, JetBrains Mono. A text that changes (a clock, a counter,
   a percentage) never moves what stands next to it, and columns line up without measuring.
4. **Two themes, one layout.** Dark and light differ only in color values. Accent fills are the same in both.
5. **One source.** Every color, size, radius and state is a named token in `sdk/include/uitheme.h`. Apps take
   their look from the toolkit.
6. **Square by default.** Panels, menus, popups, rows, tabs, bar cells and toasts have square corners.
   Controls (buttons, fields, dropdowns, segmented controls, check boxes, swatches, switches) and windows
   are rounded by 4 px.
7. **No motion.** Hover and selection are instant color changes. Only the text caret blinks. Nothing may need
   regular repaints.
8. **The interface does not explain.** Components and labels explain themselves. A label is a noun or a short
   phrase; a button is a verb. No helper paragraphs, hints or captions under controls; no explanatory
   sentences in panels, status bars or empty states. A dialog has one bold question and at most one short
   consequence line ("This cannot be undone."). A notification has a title and at most one short line.
   Details belong in the documentation or a tooltip. Validation errors stay: short, under the field.
9. **Nothing dead on screen.** A page, tile or control without a working feature behind it is hidden, not
   shown disabled. A group that becomes empty disappears with its separator.

## 2. Where the tokens live

| File | Role |
|---|---|
| `sdk/include/uitheme.h` | the single source: `#define UI_DS_*` (and the older `UI_*` values still in use) |
| `sdk/tools/gentheme.py` | writes `sdk/rust/meokit/src/theme_tokens.rs` from the header; `--check` fails when the file is stale; `--contrast` prints the contrast table of section 3 |
| `sdk/rust/meokit/src/theme_tokens.rs` | generated constants: `UI_DS_CTRL_H` becomes `theme_tokens::DS_CTRL_H`; never edited by hand |

After changing the header run `sdk/tools/gentheme.py` and commit both files. The header holds plain
`#define UI_NAME value` lines only (a number, a `0xAARRGGBBu` color, or another token); the generator reads
nothing else.

## 3. Color

Colors are `0xAARRGGBB`. A token `UI_DS_DARK_X` / `UI_DS_LIGHT_X` is written `X` below.

| Token | Dark | Light | Used for |
|---|---|---|---|
| `BG` | `#2B303B` | `#F2EFE6` | window body, lists, tables, editors, text fields, active tab |
| `SURFACE` | `#343B48` | `#E8E4D8` | title bar, toolbar, sidebar, status bar, inactive tab, normal button, dropdown, tracks |
| `LINE` | `#4C566A` | `#C2BBA8` | borders and separators; pressed control; selection in an inactive window |
| `TEXT` | `#C0C5CE` | `#3B4252` | text and icons |
| `DIM` | `#A7ADBA` | `#505A6B` | secondary text, table headers, shortcuts, status bar, placeholders, inactive window title |
| `DISABLED` | `#65737E` | `#9AA5B8` | disabled text and icons, icon of a minimized window |
| `HOVER` | `#3B4252` | `#DCD6C6` | row, bar cell or control under the pointer; current line of an editor |
| `DESKTOP` | `#20242C` | `#DAD4C3` | desktop background, login screen |
| `BAR_BG` | `#2B303B` | `#EBE7DB` | top bar, menus, start menu, notifications |
| `ON_ACCENT` | `#2B303B` | `#2E3440` | text and icons on a filled accent |
| `DANGER` | `#D9828A` | `#A2434D` | fill of a danger button |
| `ON_DANGER` | `#2B303B` | `#FFFFFF` | its label |
| `DEFAULT_DISABLED` | `#725B70` | `#E0C4CE` | fill and border of a disabled default button |
| `ON_DEFAULT_DISABLED` | `#2B303B` | `#9A9B9B` | its label |
| `DANGER_DISABLED` | `#79565D` | `#CEA2A2` | fill and border of a disabled danger button |
| `ON_DANGER_DISABLED` | `#2B303B` | `#F2EFE6` | its label |
| `DEFAULT_HOVER` | `#D6A5C1` | `#BD7FA2` | fill of a default button under the pointer |
| `DEFAULT_PRESSED` | `#B57A9C` | `#AB6E92` | and while pressed |
| `DANGER_HOVER` | `#CC7780` | `#B5535D` | fill of a danger button under the pointer; its label stays `ON_DANGER` |
| `DANGER_PRESSED` | `#A9525B` | `#8C3841` | and while pressed |
| `BUTTON_DISABLED` | `#303642` | `#ECE9DE` | fill of a disabled normal button |
| `BUTTON_DISABLED_LINE` | `#3D4555` | `#D8D2C4` | its border |
| `ON_BUTTON_DISABLED` | `#6F7581` | `#999DA2` | its label |

The light theme is warm: its backgrounds lean slightly yellow, while text and accents are the same cool
colors as in the dark theme.

Accents (`UI_DS_PINK` ...) are the same in both themes and are used as **fills** with `ON_ACCENT` content.
For **colored text or a thin line** on a background use `TEXT_<NAME>`: in the dark theme it equals the accent
(red excepted), in the light theme it is a deeper variant that stays readable.

| Accent | Fill (both themes) | `TEXT_*` dark | `TEXT_*` light | Meaning |
|---|---|---|---|---|
| `PINK` | `#C98FB0` | `#C98FB0` | `#8C4A70` | **the** accent: selection, default button, active window border, focus ring, active tab, keywords |
| `TEAL` | `#8FBCBB` | `#8FBCBB` | `#3F6F6E` | CPU block, panel titles, info, progress, first data series |
| `YELLOW` | `#EBCB8B` | `#EBCB8B` | `#7A5A12` | memory block, warning, waiting, folders |
| `RED` | `#BF616A` | `#D9828A` | `#A2434D` | marks without text: power cell, failed dot, error strip, field error border |
| `GREEN` | `#A3BE8C` | `#A3BE8C` | `#4E6B3A` | success, ok dot, switch on, packages |
| `BLUE` | `#81A1C1` | `#81A1C1` | `#3F6490` | links, documents, paths, extra data series |

Rules:

- A filled accent carries `ON_ACCENT` content, never `TEXT` and never white. Red carries no text at all: a
  danger button is filled `DANGER` with an `ON_DANGER` label.
- The focus ring, the border of the active window and the line of the active tab follow the accent chosen
  in the settings (`ui.accent`), in its `TEXT_*` variant in the light theme. Pink is the default, so this page
  writes `TEXT_PINK` for them.
- On a `HOVER` fill, secondary text is drawn in `TEXT`, not `DIM`.
- Meaning is fixed: red is error or danger, yellow is warning or waiting, green is success, teal is
  information. Data series take teal, yellow, pink, green, blue in that order.
- No other color values appear anywhere. Shades are not derived by mixing, and nothing is made "disabled" by
  lowering its opacity: it takes the `DISABLED` color. There is no separate "pressed", "subtle", "soft line"
  or "current line" shade: pressed is `LINE`, tables have no zebra rows, every line is `LINE`, the current
  line of an editor is `HOVER`.
- Selection is a solid `PINK` fill with `ON_ACCENT` content, never a translucent tint. No token is
  translucent.

### Measured contrast (`sdk/tools/gentheme.py --contrast`)

Text reaches 4.5:1 or more in every pair below; borders and marks aim at 3:1.

| Pair | Dark | Light |
|---|---|---|
| `TEXT` on `BG` / `SURFACE` / `BAR_BG` / `HOVER` | 7.63 / 6.50 / 7.63 / 5.81 | 8.75 / 7.92 / 8.14 / 6.94 |
| `DIM` on `BG` / `SURFACE` / `BAR_BG` | 5.87 / 5.00 / 5.87 | 6.06 / 5.48 / 5.63 |
| `ON_ACCENT` on pink / teal / yellow / green / blue | 5.06 / 6.34 / 8.46 / 6.48 / 4.91 | 4.78 / 5.99 / 8.00 / 6.13 / 4.64 |
| `ON_DANGER` on `DANGER` | 4.73 | 6.09 |
| `TEXT_*` pink / teal / yellow / red / green / blue on `BG` | 5.06 / 6.34 / 8.46 / 4.73 / 6.48 / 4.91 | 5.49 / 4.92 / 5.54 / 5.30 / 5.24 / 5.31 |
| tooltip: `BG` on `TEXT` | 7.63 | 8.75 |
| `RED` as a mark on `BG` | 3.23 | 3.56 |
| `LINE` on `BG` | 1.79 | 1.67 |

The tool also prints the accent fills and `LINE` against `BG`; in the light theme green, blue and `LINE` are
below 3:1 there. This is accepted by the design and not an open problem: they are fills, marks and borders,
never text, and text uses the `TEXT_*` values, which all pass.

Known limits: `DIM` on `HOVER` would be 4.47 in dark (4.80 in light), which is why the rule above switches to
`TEXT` there. `LINE` is under 2:1, so a border never identifies a control alone: every control also differs
from its background by its fill. The pastel fills are 1.4 to 2.3:1 against the light `BG`, which is why
lines and text use `TEXT_*`. Light `TEXT_TEAL` on `SURFACE` is 4.45, so teal text (panel titles, "ok") stays on
`BG`.

## 4. Type

One family, JetBrains Mono (SIL OFL 1.1), rendered into fixed cells by `sdk/tools/genfont.py`.

| Face | Cell (advance x line) | Tokens | Used for |
|---|---|---|---|
| body, bold | 8 x 20 | `UI_DS_CELL_W`, `UI_DS_LINE_H` | content text, rows; bold for emphasis and titles |
| small | 7 x 18 | `UI_DS_SMALL_CELL_W`, `UI_DS_SMALL_LINE_H` | controls, table headers, tabs, status bar, shortcuts, captions |
| heavier 7x18, SemiBold | 7 x 18 | `UI_FONT_BAR` | menu bar, window titles, dock |
| large | 16 x 38 | `UI_DS_LARGE_CELL_W`, `UI_DS_LARGE_LINE_H` | bold: page heading, login clock, avatar initial, large subtitles in Video |

The width of a text is its character count times the advance. Give widths in cells where practical (a
dialog is 40 body cells wide, a gutter 4). Text is never scaled or letter-spaced. Today the merged tree still
draws Inter (15 px body, 12 px small, 34 px large); the fixed-width font is on the branch `mono-font-bar`.

Text styles with a meaning:

| Style | Look |
|---|---|
| selected text | fill `PINK`, text `ON_ACCENT` |
| link | `TEXT_BLUE`, underlined (the only underline in the system) |
| error text | `TEXT_RED` |
| empty state ("This folder is empty") | one line of `DIM` body text, centred in the empty area; no picture |

**Icons** are drawn on a 12 px grid (`UI_DS_ICON`) with 1.4 px strokes, round caps, no fill, in the color of
the text beside them. In a bar cell the icon is centred in the 24 px cell; in a tile it is drawn at 10 px.
The icons of the display server are the design's whole list, named in `sdk/include/icons.h` (generated by
`sdk/tools/design/genicons.py`; `gtest icons` shows them all): besides those of the bar and the menus, `bin` for a
delete action and, for players and lists, `play pause prev next full unfull sub note disc person heart shuffle
repeat repeat1 mute queue plus clock bars close zip`, and `mouse` and `pic` (a picture); for the picture viewer and editor
`zin zout fit rotl rotr fliph flipv undo redo pen line arrow rect oval text blur link`; `pin` for the
clipboard history; `dots sticky newfolder` for notes; and `warn` (a triangle with an exclamation
mark; its 10 px mask is drawn by hand, see `HAND` in the generator); `leader` (a paw), `pdf` and `fitw`; `info`; for a chat `smile` (emoji), `attach` (a paper clip), `reply`, `ticks` (two
check marks) and `belloff` (muted notifications; `mute` is the speaker). An icon button shows its icon at 10 px (`icon10()`); the Music app's
`disc person heart clock bars play pause prev next shuffle repeat queue vol repeat1 mute` have that size too, as
have `info smile attach reply ticks belloff` (the 10 px masks of `smile attach ticks belloff` are drawn by hand). The file icons `files`, `edit`, `key`,
`note`, `zip`, `pic` and `bin` stand for a file or folder on the desktop and in Files; they also exist at 20,
28 and 36 px (`ICON20`, `ICON28`, `ICON36`; `icon_draw(surface, size, name, ...)`), in the dark icon color on
an accent tile of radius 4 (28 px on a 48 px tile). Those forms are drawn from the same shapes with a 0.9 line
instead of 1.4. `icon_mask(size, name)` gives the coverage
of any of them.

**App icons** are separate from the glyphs above. An app icon is a full-color picture in a soft square (a
superellipse over the whole square) with a gradient of two colors and one large, mostly white glyph; the same
picture in both themes. Files, folders and drives have pictures with an outline of their own (folder, page, drive).
Each picture is drawn for 16, 24, 32, 48 and 96 px, and `appicon_draw()` (`sdk/include/appicon.h`) takes the one
that fits the real size on screen ([packages.md](../packages/packages.md), "Icons").

The user's own Documents, Downloads, Music, Pictures and Videos, the folders of those names directly inside the
home folder, have their own folder pictures wherever Files or the desktop show them (`folder_icon` in
`rust/c3apps/src/folder.rs`, told apart by the whole path). A folder of the same name elsewhere is a plain folder.

| Where | Content |
|---|---|
| `gui/appicons/drawings.py` | every drawing as SVG: the two colors and a glyph for large and for small sizes |
| `gui/appicons/render.py` | renders the drawings to PNG strips (needs Chrome and JetBrains Mono); run after a drawing changes |
| `gui/appicons/*.png` | the system's pictures; `item-<kind>.png` for files, folders and drives; `letters.png` |
| `rust/c3apps/src/bin/<app>/icon.png` | the picture of an app that has a folder of its own |

The build packs them into the image (`tools/genappicons.py`); the kernel unpacks one copy at first use and every
process maps it read-only (`proc/atlas.c`). An app without an icon gets a gradient tile that follows from its id,
with the first letter of its name. `tools/appicon-test.sh` checks the drawing on the build machine.

**Name and logo.** The system is called **MeoOS**.
The logo is a **cat curled into a round shape**, the same mark at every size: the body with two ears, set
to the left of a round back, two plain round eyes, the left one larger, and a short gap that separates the tail
from the body along the bottom. It is asymmetric and has no straight outline. No pupils, no mouth, no legs.

The one source of the shape is [sdk/tools/design/logo.py](../../sdk/tools/design/logo.py): one path on a 12 x 12 grid,
filled with the even-odd rule and **never stroked** (a stroke would close the eyes and the gap). Every copy in the
tree is generated from it; after a change run all three tools:

| Copy | Made by |
|---|---|
| `sdk/gui/icons12.c`: the mark at 10, 12, 20 and 28 px | `sdk/tools/design/genicons.py` |
| `gui/splash_logo.c`: the 96 px mask of the boot, restart, shutdown and panic screens | `tools/design/genbootlogo.py` |
| `CAT` in `rust/c3apps/src/desktop/pictures.rs`: the body without the eyes, in the Hills wallpaper | `tools/design/genwallpapercat.py` |

In the top bar the logo is 20 x 20 px (`UI_DS_BAR_LOGO`) in its 24 x 24 cell, idle and with the menu open; the
other icons of the bar are 12 px. Each size is rendered from the path at that size, never scaled from another.

| Where | Form |
|---|---|
| bar logo cell, idle | `TEXT_PINK` mark on `BAR_BG` |
| bar logo cell with the start menu open; app tile; login screen; About | `ON_ACCENT` mark on a `PINK` tile |
| anywhere a single-color mark is needed | the mark in `TEXT` |

## 5. Space, borders, radii

| Token | px | Use |
|---|---|---|
| `UI_DS_SP0` ... `UI_DS_SP7` | 0, 2, 4, 6, 8, 12, 16, 24 | the only paddings, margins and gaps; 4 is half a body cell, 8 one cell |
| `UI_DS_WIN_PAD_X`, `UI_DS_WIN_PAD_Y` | 8, 6 | padding of window content that is not edge to edge |
| `UI_DS_CTRL_GAP` | 4 | between two controls side by side |
| `UI_DS_PANEL_GAP` | 6 | between panels stacked in a column |
| `UI_DS_BORDER` | 1 | every outline and separator |
| `UI_DS_FOCUS_RING` | 2 | keyboard focus ring, inside the widget bounds; on a control that has a border, the border in the ring's colour and one more line inside it |
| `UI_DS_RADIUS` | 4 | controls |
| `UI_DS_CHECK_RADIUS` | 3 | check box |
| `UI_DS_WIN_RADIUS` | 8 | windows and dialogs, all four corners |
| `UI_DS_RADIUS_NONE` | 0 | everything else |

Two controls side by side are 4 px apart; panels stacked in a column are 6 px apart; a control and its
label 8.

## 6. Heights at a glance

| px | Token | What |
|---|---|---|
| 16 | `UI_DS_SWITCH_H`, `UI_DS_BADGE_H`, `UI_DS_ICON_TILE` | switch; count badge; icon tile |
| 18 | `UI_DS_TAG_H` | tag |
| 20 | `UI_DS_CTRL_H` | push button, icon button, text field, stepper, dropdown, segmented control |
| 20 | `UI_DS_STATUS_H`, `UI_DS_DENSE_ROW_H`, `UI_DS_TIP_H` | status bar; dense table row in a panel; sidebar heading; tooltip |
| 22 | `UI_DS_TABLE_ROW_H`, `UI_DS_MENU_ROW_H`, `UI_DS_TAB_H` | table row and header; menu and dropdown item; tab strip |
| 24 | `UI_DS_ROW_H`, `UI_DS_BAR_H`, `UI_DS_TITLE_H` | list, sidebar and label/control row; top bar; title bar |
| 26 | `UI_DS_ACTION_ROW_H` | table row that holds a button |
| 28 | `UI_DS_TOOLBAR_H` | toolbar |

## 7. States

The general rule; section 8 gives the exact colors per component.

| State | Look |
|---|---|
| normal | as specified for the component |
| hover | fill `HOVER` (default button: `DEFAULT_HOVER`; danger button: `DANGER_HOVER`) |
| pressed | fill `LINE` (default button: `DEFAULT_PRESSED`; danger button: `DANGER_PRESSED`) |
| keyboard focus | a 2 px `TEXT_PINK` ring inside the widget bounds (on a pink-filled widget: `ON_ACCENT`); shown only after keyboard traversal, never after a click; a focused text field also shows its caret |
| selected | fill `PINK`, content `ON_ACCENT`; in a window that is not active: fill `LINE`, content `TEXT` |
| disabled | content `DISABLED`; fill and border unchanged; no hover, no focus. A push button has its own solid disabled colors (see "Push button"), never transparency |
| error | border `RED`; message below in `TEXT_RED` |

Nothing changes size between states, so nothing moves.

## 8. Components

Sizes are pixels; "small" and "body" are the faces of section 4. Each table lists fill / border / content.

### Top bar

```
+----+------+------+------+--------+------+------------+----+--------+---------+-------+----+
|logo| File | Edit | View | Window | Help |  (empty)   |bell| CPU 3% | MEM 9M  | 14:05 | qc |
+----+------+------+------+--------+------+------------+----+--------+---------+-------+----+
```

Height 24 (`UI_DS_BAR_H`), fill `BAR_BG`, no border, no margin. Left: the logo in a 24 px cell (`UI_DS_BAR_CELL`;
it opens the start menu), then the menu titles, small text, 8 px at each side, touching. An open title has the
`PINK` fill; its menu hangs under it, left aligned. No app name. Right, 2 px apart (`UI_DS_BLOCK_GAP`), padding 8
(`UI_DS_BLOCK_PAD`), small text: bell cell, CPU (teal fill), memory (yellow fill), network, Wi-Fi, sound and clock
(plain), quick controls cell (blue fill). Block widths are fixed in cells, so a changing figure never moves a block. Only one
popup is open at a time.

| Cell or block | Fill | Content | Extra |
|---|---|---|---|
| idle cell or title | `BAR_BG` | `TEXT` | |
| hover | `HOVER` | `TEXT` | |
| menu open (logo, title, bell) | `PINK` | `ON_ACCENT` | |
| bell with unread | `BAR_BG` | `TEXT` | 6 px `RED` dot at the top right (`UI_DS_BAR_DOT`) |
| filled block (CPU, memory) | `TEAL`, `YELLOW` | `ON_ACCENT` | icon (`chart`, `mem`), 6 px, text: `12%` (two digits; at most `99%`, so that the block never changes width), `0.62G` (used memory in GiB) |
| plain block (network, clock) | `BAR_BG` | `TEXT` | network: `net` icon and the interface name (`eth0`), or `no net`; clock: no icon, `Thu 24 Dec 13:27` |
| Wi-Fi cell (only with an adapter) | `BAR_BG` (`HOVER` while open) | `TEXT` | 12 px: the full `wifi` sign faint (alpha 0x5A) under the level (`wifi` at -55 dBm or more, `wifi2` -67, `wifi1` -78, else `wifidot`); joining: faint sign and a `BUSY_MARK` dot; not joined: faint; off: faint and `wifislash`. Popup 272 wide: header 28 ("Wi-Fi" bold, switch), the network joined (`PINK` tile, tick) or being joined ("Connecting..." `DIM` small, 10 px cross), "Nearby" caption 20, rows 24 (`LINE` tile, 10 px lock on secured), "Other network...", separator, "Wi-Fi settings..."; a secured row opens a field with a 2 px pink ring and Show / Cancel / Join (primary), "Wrong password." in `TEXT_RED` |
| battery block (only with a battery) | `BAR_BG` (`HOVER` while open) | a drawn cell, 18 x 9 with its tip, filled by the charge (`GREEN` while charging, `TEXT_RED` from 10 % down), 6 px, `78%` | left of the clock; its width is that of `100%`. Popup 232 wide, its right edge on the block's: four 24 px rows, label left and value right: charge, state and time, health, cycles ([pc-boot.md](../platforms/pc-boot.md#battery-charger-and-lid)) |
| quick controls cell | `BLUE` (`PINK` while open) | `ON_ACCENT` sliders glyph | no text |
| power cell (login screen only) | `RED` | `ON_ACCENT` icon | no text |
| Bluetooth cell (with an adapter) | `BAR_BG` (`HOVER` while open) | `bt` rune `TEXT`; `btdev` (a dot at each side) while a device is connected; off: `DISABLED` rune struck through in `DIM` | left of the speaker; popup 272 wide, its right edge 3 px right of the cell's ([bluetooth.md](../drivers/bluetooth.md)) |
| privacy sign (camera, microphone, screen) | `RED` | dark `ON_ACCENT` icon (`cam`, `mic`, `screen`) in both themes | left of the bell, 2 px apart; only while in use ([privacy-indicator.md](privacy-indicator.md)) |

A click on a privacy sign opens a popup `UI_DS_PRIVACY_W` (208) wide under it, its left edge on the clicked
cell, no top border: one 24 px row per app with 8 px at the sides and between the parts (16 px app icon, name,
at the right the 12 px icons of what it uses), no heading; the row under the pointer is `PINK`.

### Window switcher

The panel of Leader+Tab ([window-switcher.md](window-switcher.md)). Fill `BAR_BG`, 1 px `LINE` border, square, no shadow, no animation, centred.

| Part | Look |
|---|---|
| cell | 192 x 146, 6 apart, 8 from the panel's outer edge (the border lies within); selected: fill `PINK` |
| picture | fits 176 x 110, 1 px `LINE` border, corners of radius 2 |
| no picture (private window, or not made yet) | the app icon at 48 px in a box of 176 x 110 with the same border |
| label, 6 under the picture box | app icon 16 px, 6 px, the title in small `TEXT` (selected: `ON_ACCENT`); the pair is centred under the picture, the title cut with an ellipsis only when the pair is wider than 176 |
| scroll thumb, only with more than 3 rows | 6 wide, rounded ends, `LINE`, against the border at the right, at least 16 long, moving from 8 below the top edge to 8 above the bottom edge, no track |

**Blur is used only here.** Behind the panel the whole screen, the bar and the dock included, is blurred: a copy
at a quarter of the width and height, two box filter passes of radius 2, no tint, no animation, made once when
the switcher opens.

### Dock

Icons against the screen's edge, centred on it (left and right: on the part below the bar), with no fill, border,
shadow or separator lines behind them. Cells 40 px with 32 px app icons (small: 24 and 16), touching; 4 px before
the first and after the last; the groups are 9 px apart.

| State | Look |
|---|---|
| idle | the icon alone |
| pointer | `HOVER` behind the cell, radius 4 |
| its menu open | `PINK` behind the cell |
| one window | a `TEXT_PINK` line 2 thick on the edge side: 12 long (small: 8) |
| several | two lines of 7 (small: 5); on `PINK` they are `ON_ACCENT` |
| dragged | the icon at 55 % under the pointer and a 2 px `TEXT_PINK` line where it lands |
| app starting | the icon is pushed like a button: 32, 26, 38, 32 px (small: 16, 22, 16), 0.4 s, ease out |
| Trash with items | 2 px larger for one item, up to the cell's size at 50 |
| "+N" | a box (`BAR_BG`, `LINE` border) behind the text, which would not read on every wallpaper |

The name under the pointer: a 20 high box (`BAR_BG`, `LINE` border, radius 4, small text, 8 px at each side), 4 px
above the cell (left and right docks: beside the dock).

### Start menu

```
+--------------------------+     +------------------------------------------------+
| [ Search apps          ] |     | [<] [ Search apps                            ] |
| [#] Files                |     |    [##]        [##]        [##]        [##]    |
|#[#] Terminal############ |     |   Files      Terminal    Editor     Task Mana..|
| [#] All apps             |     |    [##]        [##]        ...                 |
|--------------------------|     +------------------------------------------------+
| (i) About This Computer  |       All apps: 416 wide, 4 columns of 98 x 64 cells
| [#] System Settings      |
|--------------------------|
|  o  Lock                 |
|  >  Log out              |
|--------------------------|
|  >  Restart              |
|  o  Shut down            |
+--------------------------+       208 wide, under the logo cell
```

208 wide (`UI_DS_START_W`), attached under the logo cell with no gap: fill `BAR_BG`, 1 px `LINE` at the left,
right and bottom, none at the top. From the top:

- a search **Text field** (20 high, fill `BG`, placeholder "Search apps" in small `DIM`) with 8 px above and
  at its sides and 4 px below. The menu has the keyboard while it is open: typing filters the apps by name
  (any app, pinned or not), Backspace deletes, Enter starts the first app left, Esc closes the menu;
- rows 24 high (`UI_DS_START_ROW_H`), padding 8: a 16 px cell with the app icon, or a 12 px line icon
  centred in it, 8 px, the name in body. The row under the pointer has the `HOVER` fill, edge to edge inside
  the border; its text stays `TEXT`. Rows: the pinned apps (Files, Terminal, Editor, Photos, Task Manager, KeyApp);
  "All apps" (`apps`); separator; "About This Computer" (`info`; opens System Settings on About) and "System
  Settings" (its app icon); separator; "Lock" (`lock`), "Log out" (`out`); separator; "Restart" (`fwd`),
  "Shut down" (`power`);
- separators as in a **Menu**: 1 px `LINE` from edge to edge with 4 px above and below; 4 px under the last
  row. Groups have no titles.

A row whose feature is not in the image is left out: an app whose command does not exist, and "Lock" and "Log
out" (with their separator) without the session code (`session_lock()`, `session_logout()`). There is no
"Sleep" row: nothing can sleep yet.

"All apps" switches the popup to a view 416 wide (`UI_DS_APPS_W`) in the same place: a row with a back icon
button (22 x 20, `SURFACE`, 1 px `LINE`, radius 4, the `back` icon at 10 px) and the search field 4 px beside
it, then a grid of four columns. A cell is 98 x 64 (`UI_DS_APPS_CELL_W`, `UI_DS_APPS_CELL`), 2 px from the
next (`UI_DS_APPS_GAP`), 8 px from the sides and the bottom: a 32 px app icon 5 px from the top
(`UI_DS_APPS_ICON_Y`), the name 4 px under it in the small face, centred and cut to the cell. Hover: the cell
filled `HOVER`. Square corners. The grid holds every app of the menu: the pinned ones, then Settings and
Software.

### Quick controls

```
+----------------------------------+
| [ Wired     ] [ Dark mode      ] |   toggle tiles 36 high, two columns 4 apart, radius 4
| [ Quiet     ]                    |   on: PINK + ON_ACCENT; off: SURFACE + LINE
|----------------------------------|
| [#] root              [S][L][O][P]|  user tile and name; icon buttons 22 x 20, 4 apart
+----------------------------------+   288 wide, padding 8, gaps 6
```

The last cell of the bar (sliders glyph on `BLUE`, `PINK` while open) opens a panel 288 wide
(`UI_DS_QUICK_W`) attached under the right end of the bar: fill `BAR_BG`, 1 px `LINE` at the left, right and
bottom, square, padding 8 (`UI_DS_QUICK_PAD`), 6 between its parts (`UI_DS_QUICK_GAP`). From the top:

- a two-column grid of toggle tiles 36 high (`UI_DS_QUICK_TILE_H`), 4 apart both ways, radius 4: a 12 px
  glyph 8 from the edge, 8 px, then two lines of 16 px (`UI_DS_QUICK_LINE`): the name in body and a state word
  in small. On: fill `PINK`, content `ON_ACCENT`. Off: fill `SURFACE`, 1 px `LINE` border, content `TEXT`,
  state `DIM`. Tiles: Wired (`net`), Wi-Fi, Bluetooth, Dark mode (`moon`), Night light, Quiet (`bell`; do
  not disturb);
- two **Slider** rows with a leading glyph and the value: volume, brightness;
- a separator;
- a row 20 high: a 16 px `PINK` tile with the logo at 10 px and the user's name at the left; icon buttons
  at the right (22 x 20, `SURFACE`, 1 px `LINE`, radius 4, icon at 10 px, `HOVER` fill under the pointer):
  System Settings (`gear`), Lock (`lock`), Log out (`out`), Sleep, Power (`power`).

What the tiles and buttons do today: Wi-Fi shows the network's name, "Not joined" or "Off" and
switches `wifi.on`; Wired shows the connected interface (on, its name) or "Off" and opens
System Settings on Network; Dark mode switches `ui.dark`; Quiet switches `notify.dnd`; a tile click leaves
the panel open. Power puts the power menu in the panel's place: a box 208 wide with rows of the start menu
kind, "Restart" (`fwd`) and "Shut down" (`power`).

A tile, slider or button whose feature does not exist is left out (today: Wi-Fi without an adapter, Bluetooth, Night light,
volume, brightness, Sleep; Lock and Log out without the session code).

### Window frame

```
/--------------------------------------------------\  1 px border: TEXT_PINK active, LINE inactive
| (r)(y)(g)              Title                     |  24, SURFACE, 1 px LINE below; corners radius 8
+--------------------------------------------------+
|                    content                       |  BG
+--------------------------------------------------+
```

All four corners rounded by 8 (`UI_DS_WIN_RADIUS`), no shadow: the title bar follows the top corners, and
the content (with a status bar, if any) is clipped to the bottom ones. Dialogs are windows and look the same.
Title bar 24 (`UI_DS_TITLE_H`), fill `SURFACE`, 1 px `LINE` bottom border; with the frame's own border above it
the content of a window starts 26 px below its top edge. Title centred,
small face, clipped before the buttons. Three flat 10 px circles at the **left**, inset 8, 6 px apart
(`UI_DS_TB_DOT`, `UI_DS_TB_X`, `UI_DS_TB_GAP`). A maximized window fills the area under the bar with no gap and
keeps its border and rounded corners, which set it apart from the bar; only a full screen window is square and
has no border. The
app's menus are a 22 px strip on `BAR_BG` under the title bar.

| State | Border | Title | Buttons |
|---|---|---|---|
| active | `TEXT_PINK` | `TEXT` | pink, blue, teal |
| inactive | `LINE` | `DIM` | pink, blue, teal, as in an active window |
| pointer over the buttons | as active | as active | glyphs x, -, + in `ON_ACCENT` inside the circles |
| app cannot be maximized | | | third circle `LINE`, no glyph |

The buttons have colors of their own, the same in both themes, and they do not follow the accent setting:

| Button | Token | Value |
|---|---|---|
| close | `UI_DS_TB_CLOSE` | `#C98FB0` (pink) |
| minimize | `UI_DS_TB_MIN` | `#81A1C1` (blue) |
| maximize | `UI_DS_TB_MAX` | `#8FBCBB` (teal) |

### Pointer

One arrow and four resize shapes, white with a black outline and a shadow one pixel down and to the right,
the same in both themes. The bitmaps and their hot spots are in `gui/compositor.c` (`cursors[]`).

| Shape | Size | Hot spot | When |
|---|---|---|---|
| arrow | 14 x 14 | 0, 0 (the tip) | everywhere else |
| left and right | 17 x 11 | centre | over a left or right grab area, and while resizing from it |
| top and bottom | 11 x 17 | centre | the same for the top and bottom edges |
| two diagonals | 15 x 15 | centre | the same for the corners |

Origin of the arrow: The arrow pointer was made on 2026-12-25 by Claude (Anthropic's AI model) from a small
formula (a dart mirrored on its diagonal); nothing was traced. The older arrow, of unknown origin, was visible
in the design notes at the time and was used only to avoid its shape.

### Push button

```
 ( Cancel )   [ Save ]   [ Delete ]     20 high, padding 10, radius 4, small face
  normal       default     danger
```

Height 20 (`UI_DS_CTRL_H`), padding 10 (`UI_DS_BTN_PAD`), radius 4, small face, label centred: the compact
buttons of Mac OS X 10.10, drawn flat. At most one default button per window or dialog.

| Kind | Normal | Hover | Pressed | Disabled |
|---|---|---|---|---|
| normal | `SURFACE` / `LINE` / `TEXT` | `HOVER` / `LINE` / `TEXT` | `LINE` / `LINE` / `TEXT` | `BUTTON_DISABLED` / `BUTTON_DISABLED_LINE` / `ON_BUTTON_DISABLED` |
| default | `PINK` / none / `ON_ACCENT` | `DEFAULT_HOVER` | `DEFAULT_PRESSED` | `DEFAULT_DISABLED` / the same / `ON_DEFAULT_DISABLED` |
| danger | `DANGER` / none / `ON_DANGER` | `DANGER_HOVER` | `DANGER_PRESSED` | `DANGER_DISABLED` / the same / `ON_DANGER_DISABLED` |

Hover and pressed change the fill only: a default or danger button gets no border in any state, and its label
keeps its color. A disabled button is drawn in the solid colors of the last column; it is never the normal
button made transparent, so it looks the same on every background.

Focus: the 2 px ring, `TEXT_PINK` on a normal button, `ON_ACCENT` on a default one, `ON_DANGER` on a danger
one.

**Icon button**: 22 x 20 (`UI_DS_ICON_BTN_W`), a normal button holding one 12 px icon. **Toggled** icon button
(a view that is on): fill `PINK`, icon `ON_ACCENT`.

### No sound (players)

While nothing comes out (no sound device, or one that takes nothing: [audio-design.md](../system/audio-design.md)), a
player's volume controls stay where they are and are off: the 12 px `nosound` icon (a speaker struck through, not
the `mute` of a volume turned off) in `TEXT_RED` where the volume icon stands, and the slider with its fill and the
outline of its handle in `LINE`, at the level the user set. Neither takes a click, a drag or a key. No words, no
dialog; playing goes on (Music and Video). **Planned:** the name "No sound output" for a screen reader, once MeoOS
has one.

### Segmented control

```
 ( One |#Two#| Three )      20 high, outer radius 4, 1 px LINE between segments
```

Height 20, small face, padding 10 per segment. Chosen segment: fill `PINK`, `ON_ACCENT`. Others: fill
`SURFACE`, `TEXT`; hover `HOVER`. Disabled: all `DISABLED`, the chosen segment filled `LINE`. For a choice
between two to four values or views.

### Text field

```
 [ Search         ]  [ notes.md       ]  [ notes|         ]  [ bad/name       ]
   placeholder         filled              focused             error
                                                               A name cannot contain /
```

Height 20, radius 4, fill `BG`, 1 px `LINE` border, small face, padding 8.

| State | Fill / border / text |
|---|---|
| placeholder | `BG` / `LINE` / `DIM` |
| filled | `BG` / `LINE` / `TEXT` |
| focused | `BG` / `PINK` (the accent) with the 2 px `TEXT_PINK` ring inside / `TEXT`, with a `TEXT` caret 1 px wide (`UI_DS_CARET_W`) and 14 high |
| error | `BG` / `RED` / `TEXT`; the message on the next line, small, `TEXT_RED` |
| disabled or read-only | `SURFACE` / `LINE` / `DISABLED` |
| password | as filled; every character shown as `*` |

Selected text: fill `PINK`, text `ON_ACCENT`. A search field in a toolbar is 136 wide (`UI_DS_SEARCH_W`).

**Number stepper**: a text field 48 wide (`UI_DS_STEPPER_W`) with square corners on its right side, then two
20 x 20 buttons `-` and `+` sharing borders with it (fill `SURFACE`; the last has radius 4 on its right side).

### Dropdown

```
 [ Stable       v ]      closed: SURFACE, 1 px LINE, DIM chevron at the right
 +----------------+
 |#Stable######v##|      open: list on BG, 1 px LINE, 4 px above and below, rows 22
 | Beta           |      chosen row: PINK with a check mark at the right
 | Nightly        |
 +----------------+
```

Closed: height 20, radius 4, fill `SURFACE`, 1 px `LINE` border, small `TEXT`, padding 8, chevron `DIM`.
Hover `HOVER`; disabled `DISABLED` text. Open: a **Menu** of the same width directly below.

### Check box and radio

| Control | Off | On | Mixed | Disabled |
|---|---|---|---|---|
| check box, 14 px (`UI_DS_CHECK`), radius 3 | `BG` / `LINE` | `PINK` / none, `ON_ACCENT` check | `PINK` / none, `ON_ACCENT` dash | off: `SURFACE` / `LINE`; on: `LINE` fill, `DISABLED` mark |
| radio, 14 px circle | `BG` / `LINE` | `BG` / `TEXT_PINK`, 6 px `TEXT_PINK` dot (`UI_DS_RADIO_DOT`) | | `SURFACE` / `LINE`, `DISABLED` dot |

Label in body face, 6 px after the box; a click on the label counts. Hover: border `DIM`.

### Switch

30 x 16 pill (`UI_DS_SWITCH_W`, `UI_DS_SWITCH_H`), 1 px `LINE` border, 14 px round knob
(`UI_DS_SWITCH_KNOB`). Off: track `SURFACE`, knob `DIM`, at the left. On: track `GREEN`, knob `ON_ACCENT`, at
the right. Disabled: track `SURFACE`, knob `DISABLED` in its position. The change is instant.

### Slider

```
 ####O-----------   45%      4 px track, 12 px knob, value in small DIM
```

Track 4 high (`UI_DS_SLIDER_TRACK`), rounded ends, `SURFACE` with a 1 px `LINE` border; the part before the
knob filled `PINK`. Knob: 12 px circle (`UI_DS_SLIDER_KNOB`), fill `BG`, 1 px `DIM` border; `TEXT` border while
dragged. The value stands 8 px to the right in small `DIM`, in a fixed width. Disabled: fill `LINE`. Where a panel
holds several sliders, `slider_row` gives them one track length and one value column against the right edge.

### List of choices

Rows of 24 px in a panel (`choice_rows`), without a header: a 12 px icon centred in a 16 px column, 8 px, the name,
and a detail at the right in small `DIM`. The chosen row is filled `PINK` with `ON_ACCENT` content; the fill reaches
4 px past the text of the other rows on both sides.

### Tab strip

```
+----------+-----------+-----------+-----------------+
|==========|           |           |                 |   2 px TEXT_PINK on the active tab
| notes.txt| main.rs * | todo.md   |                 |   22 high; active on BG, others SURFACE + DIM
+          +-----------+-----------+-----------------+
```

Height 22 (`UI_DS_TAB_H`), square, small face, padding 12 (`UI_DS_TAB_PAD`). Active: fill `BG`, text `TEXT`, a
2 px line (`UI_DS_TAB_MARK`) in `TEXT_PINK` on top, no bottom border. Inactive: fill `SURFACE`, text `DIM`;
hover: fill `HOVER`, text `TEXT`. Tabs are divided by 1 px `LINE`; the rest of the strip is `SURFACE` with a
1 px `LINE` bottom border. An unsaved document shows ` *` after its name; a count is written `Updates (3)`.

### Accent swatch

16 px (`UI_DS_SWATCH`), radius 4, filled with its color; the chosen one has a 2 px `TEXT` border inside it.

### List row, sidebar

```
| PLACES              |   heading: 20, small DIM
| [#] Home            |   row: 24, tile 16 + glyph 10, label 8 px after
|#[#]#Documents#######|   selected: PINK fill, ON_ACCENT text
```

Row 24 (`UI_DS_ROW_H`), square, padding 8 (`UI_DS_ROW_PAD`), body face. Optional 16 px square colored tile
(`UI_DS_ICON_TILE`) with a 10 px glyph (`UI_DS_ICON_GLYPH`) in `ON_ACCENT`. A second, dim text may follow the
label on the same row. A sidebar is a list on `SURFACE` with a 1 px `LINE` right border. Its groups are
divided by a 1 px `LINE` separator with 4 px above and below, as in a menu, and have no titles. A group
heading (20 high, `UI_DS_DENSE_ROW_H`, small `DIM`) is used only where the items need naming, as Places and
Devices in Files. A heading follows the rows before it
with no gap; only the first one of a sidebar has 4 px above it.

| State | Fill | Text |
|---|---|---|
| normal | none | `TEXT` (secondary `DIM`) |
| hover | `HOVER` | `TEXT` (secondary `TEXT`) |
| selected | `PINK` | `ON_ACCENT` |
| selected, window not active | `LINE` | `TEXT` |
| disabled | none | `DISABLED` |

The tile keeps its own color in every state.

### Table

```
 Name ^                  Size  Modified        header: small DIM, 1 px LINE below; ^ sort mark
 v src                     --  24 Dec          tree: v open, > closed
#    main.rs############12.8K##24 Dec########  child indented 16; selected
```

A text that is too long for its cell, in a table or a list, is cut and its last character cell shows `…`;
widths are counted in character cells, nothing is measured.

Rows 22 (`UI_DS_TABLE_ROW_H`), 20 inside a panel (`UI_DS_DENSE_ROW_H`), 26 when a row holds a button
(`UI_DS_ACTION_ROW_H`). The header of the Apps table in System Settings > Notifications is 22 although it sits
in a panel, as its board draws it. Square, body face, cell padding 8. Header: same height, small face in `DIM`, 1 px `LINE`
bottom border, no fill; the sorted column shows `^` or `v` one cell after its title and its title in `TEXT`. A list in its default order (Files: Name, ascending) shows no mark;
it appears once the user sorts by another column or reverses the order.
Numbers right-aligned, text left-aligned, a missing value `--`. A tree column shows `v` or `>` before a
parent and indents each level by 16. No zebra striping, no grid lines. Row states as a list row.

### Scroll bar

8 px track (`UI_DS_SCROLL_W`) filled `SURFACE` at the right or bottom edge. Thumb 6 px wide
(`UI_DS_SCROLL_THUMB`) with rounded ends, centred in the track, fill `LINE`; `DIM` while hovered or dragged.
Minimum thumb length 16. No arrows. A list that fits shows no track.

### Panel (titled border)

```
+- CPU ------------------------+   title on the border: small, TEXT_TEAL, 8 px from the left
| user        12%  [####     ] |   padding 2 / 8 / 6; rows 24 (dense: 20)
| system       3%  [#        ] |
+------------------------------+
```

A 1 px `LINE` rectangle. The title sits on the top border, 8 px from the left, small face in `TEXT_TEAL`, with
4 px of `BG` cleared on each side. Padding: 2 top, 8 left and right, 6 bottom (`UI_DS_PANEL_PAD_*`). Panels stacked
in a column are 6 px apart (`UI_DS_PANEL_GAP`). A **label and control row** inside a panel is 24 high:
label left in body `TEXT`, control or value right-aligned (a value in `DIM`); controls in such rows share one
width, 168 (`UI_DS_FIELD_W`).

### Menu (popup, context, dropdown list)

```
+------------------------+
| New file        Ctrl+N |   rows 22, shortcut small DIM
|#Open recent##########>#|   highlighted: PINK fill; > opens a submenu
|------------------------|   separator: 1 px LINE, 4 px margin
| v Word wrap            |   check mark in the first cell
| Paste           Ctrl+V |   disabled: DIM, no highlight
+------------------------+   BAR_BG, 1 px LINE, square, 184 wide
```

Fill `BAR_BG`, 1 px `LINE` border, square, no shadow, 4 px above the first and below the last item
(`UI_DS_MENU_PAD_Y`). Items 22 high (`UI_DS_MENU_ROW_H`), padding 8, body face; shortcut right-aligned in small
`DIM`. Highlighted (pointer or keyboard): fill `PINK` from edge to edge inside the border, everything on it
`ON_ACCENT`. A disabled item is `DIM` and is never highlighted. A separator is 1 px `LINE` from edge to edge
with 4 px above and below. A shortcut with the Leader key is written paw, plus, key ("[paw]+C"): the `leader` icon at 12 px in the color
of the text, never the word Super, Cmd or Win. A submenu opens at the
right edge, level with its item. Width 184 (`UI_DS_MENU_W`) or the longest item. A menu opens directly under
what opened it; a context menu at the pointer. A menu with items that can be checked keeps a 10 px slot and
6 px in front of every label; a heading is small `DIM` text in a row of its own.

**View menu (Files).** The toolbar has no options button: the View menu holds the views, "Icon size", "Sort by"
(Name, Size, Modified), "Hidden files" (its shortcut is the Leader key and H) and "File extensions". **Hidden files** are names that begin with a dot:
off by default, drawn at 55 % when shown; search, counts and Select all work on what is listed. With
extensions off only the last known extension is left out; folders and hidden files keep their name, and
renaming always shows the full name. The choices are settings (`files.*`), shared by all windows.

**Icon view (Files).** The two buttons at the end of the toolbar switch between list and icons; "Icon size" (Small,
Normal, Large) is in the View menu. Cells flow left to right from 4 px inside the area, with no
gaps; a row is as high as its highest cell, and the space under a shorter cell is empty. A cell: 4 px, the
tile (32, 48 or 64 px, radius 4, glyph 20, 28 or 36 px), 4 px, the name in the small face on at most two
18 px lines, 4 px; it is 80, 96 or 112 px wide and takes 10, 13 or 15 characters a line. A longer name is cut
after the last space, "-", "_" or "." among those characters if at least 5 stand before it; a rest still too
long shows its first (line length - 10) characters, "..." and its last 7. Hover fills the cell with `HOVER`,
selection with the accent (`LINE` in an inactive window), keyboard focus draws the 2 px ring, a drop target
has `HOVER` and a 1 px border in the accent line color; hidden, cut and dragged items are at 55 %. Renaming puts a 72 px field in place
of the name. Dragging over empty space selects what the rectangle touches and scrolls at the edges.

**Info window.** "Info" (Ctrl+I), last in the right-click menu after a separator, opens a window 320
wide with the height of its content, which cannot be maximized or resized, titled with the file name ("3 items" for several). Header (8 px padding):
48 px tile with a 28 px glyph (a picture shows itself instead: at most 48 x 48, its own proportions, centred;
the tile stays until the thumbnail is there and for a file that cannot be decoded), 8 px, the name in bold,
the kind below in `DIM`. Groups start with a 1 px line
and have 6 px above and below, 8 px at the sides. A value row is 20 high (label `DIM`, 80 wide; value cut with
"..."), a row with a drop-down 24 high (drop-down 168 wide, at the right). Groups: Size, Contains (folders),
Pixels (pictures), Location, Modified ("26 Dec 2026 14:34", one item only); for a picture, what its file says about itself (Taken, Camera, Lens, Exposure as "1/250 s, f/8, ISO
160", Focal, Position in decimal degrees; a row per value there is, no group without one); "Open .ext with"
(files that an app opens); Owner, "Owner can" and "Others can" (Read and write, Read, No access), or plain
values for system files. A row without real data is left out. The picture values come from the picture helper (docs/apps/images.md, "Previews"), asked
once for the one file shown; the window opens at once and grows when the answer is there, and when there is
none it stays as it is. A folder is counted a step at a time.

### Dialog

```
+------------------------------------------+
| (r)(y)(g)        Delete                  |   a small window: same 24 px title bar
+------------------------------------------+
| Delete "notes.txt"?                      |   bold body, one line
| This cannot be undone.                   |   DIM
|                      ( Cancel ) [Delete] |   right-aligned, 4 px apart, confirm rightmost (danger)
+------------------------------------------+   padding 8, width 320
```

A small window with the standard frame, padding 8 (`UI_DS_DIALOG_PAD`), width 320 (`UI_DS_DIALOG_W`). A bold
one-line question, a dim explanation, then the buttons right-aligned, 4 px apart, the confirming button
rightmost. A destructive confirmation is the danger button. A dialog that belongs to one window may instead
be drawn inside it (a "sheet") with the same content, a 1 px accent border and corners rounded by 8.

An app's dialog never greys out its window: the window under it only takes no input, and under a dialog that is
a window of its own its title bar is inactive. Only the system's password and permission prompts dim the screen.

A sheet with a title bar that only asks (`form_dialog` with no body: the choices of Calendar's repeating event)
has a 1 px `LINE` line and a 28 px bar under the question for its buttons, and its window buttons are
drawn as on a window of fixed size (pink, blue, `LINE`).

Keyboard: a destructive dialog opens with the focus on Cancel, every other dialog on the confirming button.
Escape cancels. Enter presses the focused button. Tab stays inside the dialog. When it closes, the focus
returns to the widget that had it.

### Notification

```
+-+----------------------------------+
|#| Update ready                 now |   bold title; time in small DIM at the top right
|#| Restart to finish.               |   body face, DIM
+-+----------------------------------+   280 wide, 4 px strip, padding 4 8
```

**Toast.** 280 wide (`UI_DS_NOTIFY_W`), 8 px below the bar and 8 px from the right screen edge
(`UI_DS_NOTIFY_EDGE`). Fill `BAR_BG`, 1 px `LINE` border, square, padding 4 x 8. A 4 px strip
(`UI_DS_NOTIFY_STRIP`) inside the border at the left, full height, in the color of its kind: info `TEAL`,
success `GREEN`, warning `YELLOW`, error `RED`. Title bold body in `TEXT`; the time in small `DIM` at the top
right; the body line in the body face in `DIM`. A click anywhere on the toast dismisses it; there is no close
mark. A notification of an installed app has a third line below the body, `app:<id>` in small `DIM`, on the
toast and in the history; it is never shortened. The system's notifications name no sender.

**Toast with actions** (alarms and timers). The same box with a row of one or two push buttons below the text,
right-aligned, `UI_DS_CTRL_GAP` apart, `UI_DS_SP2` below the text; the last button is the default one. It stays
until answered. Up to three are stacked, `UI_DS_NOTIFY_EDGE` apart, the oldest on top, with an ordinary toast
below them; with the panel open they stand to its left.

**Panel** (opened by the bell cell). 288 wide (`UI_DS_NOTIFY_PANEL_W`), its right edge on the right edge of
the bell cell, attached under the bar with no top border; fill `BAR_BG`, 1 px `LINE` on the other three
sides. A header 32 high (`UI_DS_NOTIFY_HEAD_H`) with "Notifications" in bold, a gear icon button (opens
System Settings on Notifications) and the button "Clear all". Then one entry per 48 px row
(`UI_DS_NOTIFY_ROW_H`), each with a 1 px `LINE` above it and the 4 px kind strip inside the border. Muting an
app is done only in System Settings, not here. A click on a row opens the app of its sender.

**Bell cell.** The `bell` icon; with unread notifications a 6 px `RED` dot (`UI_DS_BAR_DOT`) 4 px from the top
and from the right of the cell.

### Tooltip

Height 20 (`UI_DS_TIP_H`), **inverted**: fill `TEXT`, text `BG`, small face, padding 8, square, no border.
Appears 4 px below its target, after the pointer rests; one line, with the shortcut in parentheses:
`Save file (Ctrl+S)`.

### Progress bar, meter

```
 Memory   [##########            ]   41 / 128 MB     label body TEXT, value small DIM
```

An 8 px flat bar (`UI_DS_METER_H`), square, track `SURFACE`, fill `TEAL` (or the color of its meaning). No
text inside the bar. **Busy** (length unknown): a filled quarter of the track that jumps one quarter to the
right at each progress event of the work, wrapping around; it is not driven by a timer. A **meter** is one
row: label left, value right in small `DIM`, the bar between.

### Status dot, badge, tag

| Element | Size | Look |
|---|---|---|
| status dot | 8 px circle (`UI_DS_STATUS_DOT`), 6 px before its text | ok `GREEN`, waiting `YELLOW`, failed `RED`, off `DIM` |
| count badge | 16 high pill (`UI_DS_BADGE_H`), padding 4, small face | fill `PINK` (count), `RED` with no more than a number (alerts), `TEAL` ("new"); content `ON_ACCENT` |
| tag | 18 high (`UI_DS_TAG_H`), padding 6, radius 4, small face | no fill, 1 px `LINE` border, text `DIM` |

### Capture strip

Camera: a strip of 44 (`UI_DS_CAPTURE_H`) under the preview, with a 1 px `LINE` top border.

| Part | Look | Code |
|---|---|---|
| shutter, 32 (`UI_DS_SHUTTER`), centred | a ring in `DIM` (`TEXT` under the pointer) around an `ACCENT` disc; disabled: `DISABLED` ring, `LINE` disc | `ui.shutter(rect, enabled)` |
| last photo, at the left, 8 px in | the thumbnail in a 1 px `LINE` border (`TEXT` under the pointer) | `ui.picture_button(x, y, w, h, pixels, version)` |
| the flash | the preview filled with `UI_DS_FLASH` for a moment, in both themes | `theme::flash()` |

### Toolbar and status bar

Toolbar: 28 high (`UI_DS_TOOLBAR_H`), fill `SURFACE`, 1 px `LINE` bottom border, 8 px side padding
(`UI_DS_TOOLBAR_PAD_X`), 20 px buttons and fields 4 px apart. One field may stretch; what follows it is
right-aligned.
Status bar: 20 high (`UI_DS_STATUS_H`), fill `SURFACE`, 1 px `LINE` top border, small `DIM`, padding 8. Left:
counts or position. Right: state.

### Desktop

Solid `DESKTOP`, the same in every part of the screen that no window, bar or popup covers. There is no
wallpaper picture and no buffer for one; the display server fills the color as it redraws.

## 9. App window patterns

### Standard app window

```
+--------------------------------------------------------+
| (r)(y)(g)                 Title                        |  title bar 24
+--------------------------------------------------------+
| [<][>][^]  [ path field ............. ] [ search ]     |  toolbar 28   (optional)
+--------------------------------------------------------+
| tab one | tab two * |                                  |  tab strip 22 (optional)
+-----------+--------------------------------------------+
| PLACES    |                                            |
| [#] Home  |                content                     |  sidebar on SURFACE (optional), content on BG
| [#] Docs  |                                            |
+-----------+--------------------------------------------+
| 7 items, 1 selected (4.1K)              12.3 MB free   |  status bar 20
+--------------------------------------------------------+
```

Order from the top: toolbar, tab strip, then sidebar and content side by side, then the status bar. Every
part is optional, but the order never changes. These strips run edge to edge; only free-form content (a form,
a settings page) gets the window padding 8 x 6. A window has one default button at most.

### Files

Toolbar: back, forward, up as icon buttons (22 x 20); the path field, which stretches; a search field
(136); a list or icons segmented control. Sidebar, 152 wide with its divider (`UI_DS_FILES_SIDEBAR_W`):
sections Places, Pinned (only while a folder is pinned) and Devices. A drop target has the hover color and a
1 px ring in the accent line color (`TEXT_PINK`), also on the current row (which loses its accent fill meanwhile), a
whole list the ring only; the place a folder would be pinned is a 2 px line in the same color. Dragged rows and
tiles have no selection fill. A pinned folder that is not there and was clicked has `HOVER`. Content: a table Name / Size
(right-aligned) / Modified with 22 px rows; tiles: folders yellow, documents blue, packages green. Status:
`7 items, 1 selected (4.1K)` left, free space right. Context menu on right-click.

### Editor

Toolbar: New, Open, Save (Save is the default button), a Find field at the right. Tabs: one per open file,
` *` when unsaved. Editor on `BG`: a 32 px gutter (`UI_DS_GUTTER_W`) with right-aligned line numbers in `DIM`,
the current line filled `HOVER`, a 2 px caret (`UI_DS_EDITOR_CARET_W`), keywords in `TEXT_PINK`. Status: `Ln 12, Col 4` left; language,
encoding and line ending right.

### Terminal

A tab strip (only with two tabs or more), then the text on `BG` with padding 4 x 8. Prompt: user in `TEXT_GREEN`, path in `TEXT_BLUE`, the
symbol in `TEXT_PINK`. Warnings `TEXT_YELLOW`, errors `TEXT_RED`, "ok" `TEXT_TEAL`. Block caret 8 x 16 (`UI_DS_TERM_CARET_H`) in
`TEXT`. Selection: fill `PINK`, text `ON_ACCENT`. The eight ANSI colors map to the accents (black `LINE`,
white `TEXT`); the bright variants are the same colors, except bright black, which has a value of its own
(`UI_DS_DARK_TERM_BRIGHT_BLACK` `#818C9A`, `UI_DS_LIGHT_TERM_BRIGHT_BLACK` `#6F7787`) so that the hints and
suggestions of programs can be read.

The caret is centred in the 20 px row. In a window that is not active it is drawn in `LINE`. A scroll bar is
shown only while the view is scrolled back.

### Task Manager

Titled panels (CPU, Memory, Disk, Network, Processes) on `BG`, 6 px apart in a column. Inside: meters and dense 20 px table
rows; graph lines take the data-series colors. The selected process row is pink; End task is the danger
button.

### System Settings

```
+------------------------------------------------------------------+
| (r)(y)(g)                System Settings                         |
+--------------------+---------------------------------------------+
| [ Search settings ]| +- Device --------------------------------+ |
|#[#]#General########| | Computer name          [ meoos-pc     ] | |
| [#] Appearance     | | Language               [ English    v ] | |
| [#] Display        | +-----------------------------------------+ |
| [#] Sound          | +- Startup -------------------------------+ |
| ...                | | Reopen windows after login         (o=) | |
|                    | +-----------------------------------------+ |
|                    |                    ( Restart ) [ Shut down ]|
+--------------------+---------------------------------------------+
  sidebar 208          panels 6 px apart, rows 24, buttons bottom right
```

Window 720 x 480 at least (`UI_DS_SETTINGS_W`, `UI_DS_SETTINGS_H`). Sidebar 208 (`UI_DS_SIDEBAR_W`) on
`SURFACE` with a 1 px `LINE` right border: a search field on top (4 px around it), then one 24 px row per page
with a 16 px icon tile, in five groups divided by separators without titles: (General, Appearance, Display,
Sound) | (Network, Wi-Fi, Bluetooth) | (Notifications, Keyboard, Date & Time) | (Privacy, Users) |
(Storage, Updates, About). Page on `BG` with padding 6 x 8: a column of titled panels 6 px apart, each made of
24 px label and control rows (label left, control right, controls 168 wide). A row of buttons is
right-aligned at the bottom of the page, 4 px apart, the main action rightmost. A page has no heading: the
selected sidebar row names it. A change of a switch, a dropdown or a segmented control takes effect at once;
pages with text fields or risky values have Apply (default) and Revert.

Pages, in sidebar order, with their tile color. "Today" says what the current `prefs` app and the settings
registry (`kernel/settings.c`) already provide; everything else is **shown when the feature exists**: a page
or row without a working feature is hidden (today the pages Sound, Keyboard and Privacy, Wi-Fi and Bluetooth
without an adapter, and every row marked planned), and a sidebar group whose pages are all hidden disappears
with its separator. No backend key is invented for the design.

| Page (tile) | Panels and rows | Buttons | Today |
|---|---|---|---|
| General (blue) | **Device**: Computer name (field), Language (dropdown), Region (dropdown). **Startup**: Reopen windows after login (switch), Default browser (dropdown), Default text editor (dropdown). **Power**: Turn display off after (dropdown), Sleep after (dropdown), Power button (dropdown) | Restart, Shut down (danger) | restart and shut down exist in the bar's power menu; the rest planned |
| Appearance (pink) | **Theme**: Mode (Light, Dark, Auto: segmented), Accent colour (swatches), Follow sunrise and sunset (switch). **Text**: Font (dropdown), Size (Small, Normal, Large). **Desktop**: five pictures of 80 x 50 (2 px border, accent on the chosen one), Picture (name, "Choose..."), Position (Fill, Fit, Centre: segmented), Show icons (switch), Icon size (segmented), Show app names in the bar (switch), Density (Compact, Comfortable) | Reset, Apply (default) | `ui.dark` (light or dark), `ui.accent` (7 choices), the `desktop.*` keys ([desktop.md](desktop.md)); Auto, font, size, density planned |
| Display (teal) | **Screen**: Display (value), Resolution (dropdown), Scale (100, 125, 150, 200 %: segmented), Refresh rate (dropdown). **Brightness and colour**: Brightness (slider), Night light (switch), Night light schedule (dropdown), Warmth (slider). Note in `DIM`: a new resolution is kept only after it is confirmed within 15 seconds | Revert, Apply (default) | information only: the resolution is fixed at build time |
| Sound (yellow) | **Output**: Device (list of choices), Volume (slider), Mute (switch), Balance (slider). **Input**: Device (dropdown), Input volume (slider), Level (meter). **Alerts**: Play a sound for notifications (switch), Alert volume (slider) | Test sound | no audio driver: the page says so |
| Network (green) | **Wired (eth0)**: Status (dot and value), Configure IPv4 (Automatic, Manual: segmented), IP address, Subnet mask, Router, DNS servers (fields; values when automatic). **Other**: Hardware address (value), Proxy (dropdown), Firewall (switch) | Renew lease, Revert, Apply (default) | read-only details of every interface; firewall exists as a command |
| Wi-Fi (blue) | **Wi-Fi**: Wi-Fi (switch), Ask before joining new networks (switch). **Networks**: table Name / Signal / Security with a Join button or "Joined" per row (26 px rows) | Forget, Join other..., Details | Wi-Fi service (`wifi.on`, `wifi.ask`, `C3_wifi_*`) |
| Bluetooth (teal) | **Bluetooth**: Bluetooth (switch), Visible as (value). **My devices**: table Name / Type / Status with Connect or Disconnect per row. **Nearby**: table Name / Type with Pair per row | Forget device | `bt_service.h` through `C3_bt_status` / `C3_bt_request` ([bluetooth.md](../drivers/bluetooth.md)); a passkey shows in a window "Pair with <name>" with Cancel |
| Notifications (red) | **General**: Do not disturb (switch), Quiet hours (dropdown), Show message preview (dropdown), Keep on screen for (dropdown). **Apps**: table App / Banners / Sound / In list with a switch in each cell | Clear all notifications | on branch `notifications-settings`: Do Not Disturb and one switch per app |
| Keyboard (yellow) | **Typing**: Layout (dropdown), Delay before repeat (slider, ms), Repeat rate (slider, per second), Caps Lock acts as (dropdown). **Input languages**: table Language / Method / Switch. **Shortcuts**: table Action / Keys | Add language, Restore defaults | planned (US layout only today) |
| Privacy (green) | An app list 144 wide at the left, a 1 px `LINE` divider, and at the right the permissions the selected app declares, one per 24 px row, each with a segmented control Ask / Allow / Deny. Only permissions the app asks for and the system enforces are listed; each list scrolls when there are more than fit. System apps are not listed. **Lock**: Require password after sleep (switch), Lock screen after (dropdown), Lock KeyApp after (dropdown) | Reset all permissions (danger) | planned |
| Users (pink) | **Accounts**: table User (16 px picture) / Type / Last login. **(selected user)**: Picture (56 high, 48 px, Change...), Full name (field), Password (Change... button), Account type (dropdown), Log in automatically (switch), Home folder (value) | Remove user (danger, at the left), Add user, Apply (default) | list users, change a password, add a user |
| Date & Time (blue) | **Clock**: Set time automatically (switch), Time server (field), Date and time (value, or fields when manual), Time zone (dropdown). **Format**: 24-hour time (switch), Show seconds in the bar (switch), Show date in the bar (switch), First day of week (Monday, Sunday: segmented) | Sync now, Apply (default) | Set time automatically (`time.auto`), time server, date and time, time zone by city (`time.zone`), 24-hour time (`menubar.clock24`), Sync now, Apply; the other format rows are planned |
| Storage (yellow) | **Disks**: one meter per partition (System: read-only, replaced as a whole by updates; Data). **Data by kind**: table Kind / Size. **External**: one row per device with its state | Clear cache, Mount, Open in Files | data partition usage, Reset all settings |
| Updates (green) | **This system**: Version and slot, Status, Verify (dot and value), Previous system. **Settings**: Check automatically (switch), Download in the background (switch), Channel (Stable, Beta: segmented). **History**: table Version / Installed / Result | Roll back to (version), Check now, Restart to update (default) | version text only; the A/B update commands exist |
| About (teal) | Logo tile, name and "Free software, without any warranty.". Panels **System**, **Computer**, **Graphics**, **Disks**, **Network** (values in `DIM`; a 4 px bar under the system disk), which scroll above the buttons | Licences (planned), Copy details | the rows that an app can read ([settings.md](../system/settings.md#about)) |

Existing settings without a row above: Reset all settings (belongs under General as a danger button with a dialog).
`ui.transparency` is dropped: the design has no transparency.

**Services** (after Privacy) is a page of its own, since the system alone has more than six services: a panel
**Background tasks** (a table Task, with the app's 16 px icon 8 px before the name / State with a status dot,
128 wide / Run with a switch in each cell, 32 wide; 8 px between columns and after the last one; the chosen row is
filled with the accent; below it, without a line between, one short line about the chosen task, "Starts at login",
"Runs on a timer", "Stopped at 20:31, error 1" or "Background is off in Privacy", with a "Show log" button; a task
that is not allowed has its switch off and disabled; without tasks the panel only says "No tasks") and a panel
**System services** (Service / State, 128 wide / At boot, 64 wide; 24 px rows; it ends after its last row). The
dot of "Off" and "Not allowed" has the dim text color.

### KeyApp

Toolbar: Add (default), Edit, Delete, a search field, Lock at the right. Category sidebar 128 wide. Item list
232 wide with 24 px rows (name plus dim secondary text) and a 1 px `LINE` right border. Detail pane: titled
panels with 24 px label and value rows; the password field has a Copy button. Status: item count left, lock
state right.

### Software

Tabs: Installed, Available, Updates (n). A table App / Source / Version / Size / action, with 26 px rows and
one button per row: Update is the default button, Install and Remove are normal. A meter row shows the
running download. Status bar.

The **Source** column is 88 wide, in `DIM`. It shows `Built-in` for an app of the system itself and is
empty for every other app. The meter row is 28 px under its 1 px top line, all of its text in the body font: what
is being done at the left, the bar from 242 px, and the bytes right-aligned in a 104 px column at the right edge,
8 px after the bar. The bar therefore stays in place while the numbers change, and grows with the window. Whether an app is built in is decided by the verified system signature or by its
being part of the system image, never by a name the package gives itself. The install dialog has a row
"Source" only for such a package. No other origin label is shown anywhere; System Settings,
Privacy, shows none.

### Login and lock screen

```
                     13:27
               Thursday, 24 December
              /----------------------\
              |   [<]  [ S ]  [>]    |   48 px pink tile; back and forward with several accounts
              |         meo          |   bold
              | [ password ] [Log in]|   field and default button side by side
              | Wrong password       |   error or wait line, only when there is one
              \----------------------/   264 wide, 1 px LINE, radius 4, padding 12
+-----------------------------------------------------+
| MeoOS 0.4                              EN  net [pwr]|   bar 24 at the bottom
+-----------------------------------------------------+
```

`DESKTOP` fill. The clock in the large face and the date in body, centred. A box 264 wide
(`UI_DS_LOGIN_BOX_W`), fill `BG`, 1 px `LINE` border, corners rounded by 4, padding 12 (`UI_DS_LOGIN_PAD`): a
48 px square pink tile (`UI_DS_LOGIN_AVATAR`) with the user's initial in `ON_ACCENT`, the user name in bold,
then the password field and the default button "Log in" side by side. There is no hint line. An error or a
wait line ("Wrong password") appears under the field in small `TEXT_RED`, and the box grows downwards for it.
With several accounts, back and forward icon buttons stand beside the tile. A 24 px bar at the bottom:
version left; input language, network and the red power cell right. The power cell opens a **Menu** upwards
with Restart and Shut down. The language cell is hidden while there is only one input method.

The lock screen is the same box for the user who is logged in: the button reads "Unlock", and there are no
account buttons and no power cell.

## 10. Do and do not

| Do | Do not |
|---|---|
| take every color from a token | write `rgb(...)` or a hex value in an app or a widget |
| use the heights of section 6 | invent a height "that looks right" |
| show depth with a 1 px `LINE` border | add a shadow, a gradient or transparency |
| fill selection with `PINK` and write on it in `ON_ACCENT` | use white or `TEXT` on an accent |
| use `TEXT_*` for colored text and thin lines | use an accent fill color for text on a light background |
| keep rows, panels, menus and windows square | round anything but a control |
| size things in cells when text decides the width | measure text to lay out columns |
| give a window one default button | make two buttons pink |
| put a destructive action behind a dialog with the focus on Cancel | make the destructive button the default |
| repaint on events only | run a timer for an effect |
| name things: a noun for a label, a verb for a button | add a sentence that explains a control |
| put details in the documentation or a tooltip | write hints, captions or paragraphs on screen |
| hide what has no working feature | show a dead or permanently disabled control |

## 11. Checklist for a new app screen

1. Which pattern of section 9 is it? Start from the standard app window and leave out what is not needed.
2. Strips in the fixed order: toolbar 28, tabs 22, sidebar | content, status bar 20.
3. Every control is a toolkit widget. A missing widget is added to the toolkit, not drawn in the app.
4. No color literal and no size literal of a shared component in the app's file (search for `rgb(`, `0xFF`).
5. One default button at most; destructive actions use the danger button and a dialog.
6. Text: body for content, small for controls, headers and status, bold for titles. Numbers right-aligned.
7. Selection pink with `ON_ACCENT` text; hover `HOVER`; disabled `DISABLED`.
8. Every action reachable by keyboard; Tab order follows the layout; the focus ring shows on traversal.
9. Check both themes (`settings set ui.dark 1` and `0`) and a maximized window.
10. No timer other than the caret blink; the window repaints only on events.
11. Read every word on the screen: only labels, values and at most one consequence line in a dialog. Remove
    hints, captions and explanations.
12. Nothing shown is without a working feature.
13. Take screenshots in both themes and compare them with the sketches here.

## 12. Changing the design

A change of the look is a change of this page and of `sdk/include/uitheme.h` in one commit, followed by
`sdk/tools/gentheme.py`. Colors must keep the contrast of section 3 (`sdk/tools/gentheme.py --contrast` exits with an
error while a text pair is below 4.5:1). A new component gets a section here with its sizes, its colors per
state and a sketch before it is drawn in code.

## 13. What existed before the design

The audit that led to this design, measured on `main` and on the open branches on 2026-12-24 before any
value changed. What each area
still has to change is in [design-migration.md](design-migration.md).

### Current values

| Item | `main` | Open branch | Design |
|---|---|---|---|
| UI font | Inter, proportional: 15 px body, 12 px small, 34 px large | `mono-font-bar`: JetBrains Mono 8x20, 7x18, 16x38 | JetBrains Mono |
| Bar height | 26, rounded 24x20 chips with margins | `mono-font-bar`: 24, square cells | 24, square cells |
| Bar colors | `UI_*_BG_ALT`, blocks from the Tokyo Night palette | `mono-font-bar`: `UI_*_BAR_*` slate and pastel | the same slate and pastel |
| Title bar | 20, same color as the body, no border | unchanged | 24, `SURFACE`, bottom border |
| Window | radius 8, shadow, 1 px border | unchanged | square, no shadow, pink border when active |
| Menus | radius 4, shadow, item 24, accent highlight with radius 3 | unchanged | square, no shadow, item 22, pink highlight |
| Toolkit padding / gap | 14 / 8 | `apps-files-textedit`: 6 / 4 | 8 x 6 / 4 |
| Toolbar / status bar | none / 28 | `apps-files-textedit`: 28 / 20 | 28 / 20 |
| Control height / radius | 34 / 8 | `apps-files-textedit`: 24 / 3 | 20 / 4 |
| List row / table row | 32 / 28 | `apps-files-textedit`: 22 / 22 | 24 / 22 (20 in a panel) |
| Palette | Tokyo Night dark, iOS-like light (`UI_DARK_*`, `UI_LIGHT_*`) | same | section 3 |
| Accent | 7 choices (`ui.accent`), default blue | same | pink |

### Values outside the shared theme

| Where | What |
|---|---|
| `gui/compositor.c` | window and menu shadows (`gfx_shadow`, 2 calls); wallpaper gradients and translucent circles (`gfx_gradient_v`, 8 literals); white 20 % hover overlay on the logo and power chips; literals for chip gaps (3, 4, 6), popup widths (140, 170), popup paddings (2, 7, 10, 14, 32), icon tile 18 and glyph 10, highlight radius 3; pointer colors |
| `gui/notify.c` | colors all from `uitheme.h` (`SURFACE`, `TEXT`, `TEXT2`, `LINE`, `HIGHLIGHT`, `ON_COLOR`, the bell from `UI_*_BAR_*`), the accent from the settings; `STRIP_W` 3 and the row paddings are local |
| `gui/session.c` (branch `login`) | sizes in `UI_LOGIN_*` (card 248, pad 12, field 26, avatar 44); offsets 3, 5, 6, 8 literal; veil alpha literal |
| `sdk/rust/meokit/src/ui.rs` on `main` | the whole palette again as 23 `rgb()` pairs in `mod theme`, not read from the header; `PAD 14`, `GAP 8`, `CTRL_H 34`, `RADIUS 8`; 38 `rgb()`/`rgba()` literals in widgets (switch knob and shadow, scroll thumbs, dialog veil and shadow, icons); every widget size literal |
| `sdk/rust/meokit/src/theme.rs` (branch `apps-files-textedit`) | palette as 42 literals mirroring the header by hand; sizes as constants; `ui.rs` there has 3 literals left (graph fill alpha, two dialog veils) |
| `apps/prefs.rs` | 10 sidebar colors and 10 wallpaper colors as `rgb()`; accent swatches read from settings |
| `apps/taskmgr.rs` | one graph color literal; on branch `taskmgr`: a private light and dark palette (18 literals) and private metrics (`M 4`, `PADX 7`, `LEFT_W 236`), drawn without toolkit widgets |
| `apps/terminal.rs` | 21 palette values copied from the header as constants, ANSI colors derived by mixing; own font atlas and cell size; `PAD 3`, `THUMB_W 2` |
| `apps/keyapp.rs` (branch `keyapp`) | no color literals; about a dozen literal sizes |
| `apps/explorer.rs`, `text_editor.rs`, `counter.rs`, `hello.rs` | no color literals |

### Visible inconsistencies today

- Three palettes at once after the open branches merge: Tokyo Night (windows, apps, Task Manager's private
  copy, Terminal's private copy), slate and pastel (bar on `mono-font-bar`), iOS colors (Settings sidebar,
  toolkit `danger` and `green`, light accents).
- Two corner styles: radius 8 windows, cards and controls against a square bar; menus radius 4; chips radius 3.
- Shadows under windows, menus, dialogs and the switch knob; none on the bar, toasts or panels.
- Four control heights: 34 (toolkit), 24 (popup items), 22 (menu strip), 20 (bar chips and toast buttons).
- Selection color differs: accent blue in lists and menus, pink in the bar (`mono-font-bar`), `LINE` gray in
  Terminal.
- The bar is nearly black (`#16161E`) while windows are `#1A1B26`; in light mode the bar is gray and the
  status blocks are saturated, unlike the pastel blocks of the dark theme.
- Text in the bar and title uses the small face, menus the body face, toolkit buttons bold body.
- Settings still shows a "Translucent menu bar and menus" switch and wallpaper choices; neither has an effect
  (the desktop is the flat `DESKTOP` color).

### Gap list per app

Against the patterns of section 9. "merged" is `main`.

| App | State | Gaps |
|---|---|---|
| Files (`explorer.rs`) | merged | no toolbar strip (three large buttons in the padded body); no sidebar; rounded bordered list on `SURFACE` with 32 px rows instead of an edge-to-edge table; no Size or Modified column, no sorting; a button row at the bottom (New folder, New file, Rename, Delete, Open) that belongs in the toolbar and the context menu; folder icons blue gradient-style drawings instead of yellow tiles; controls 34 high, radius 8 |
| | `apps-files-textedit` | has the toolbar, edge-to-edge sortable table (Name, Size, Type), context menu, status bar. Left: sidebar (Places, Devices); search field; list or icons control; icon tiles; toolbar buttons as 22 x 20 icon buttons; row 22 kept; control 24 to 20 |
| Editor (`text_editor.rs`) | merged | padded body with rounded buttons and a file-name field instead of a toolbar; editor in a rounded box with a 2 px accent focus border; no tabs; gutter present but on a separate fill; status text mixes hints and position |
| | `apps-files-textedit` | has the toolbar, edge-to-edge editor, undo and redo, status bar. Left: tabs per file; Save as the default button; Find field; gutter 32 right-aligned `DIM`; current line `HOVER`; keyword color; status split position left / language, encoding, line ending right |
| Terminal (`terminal.rs`) | merged and `terminal-on-processes` | no tab strip; padding 3 instead of 4 x 8; own font atlas and cell (not the UI font); palette copied from the old header; bright ANSI colors made by mixing; selection gray instead of pink; prompt not colored (the shell prints it plain) |
| | since `terminal-tabs` | follows section 9; tabs are numbered (the shell sets no title); prompt not colored |
| Task Manager (`taskmgr.rs`) | merged | segmented tabs 36 high, zebra table in a rounded box with 28 px rows, 34 px buttons, graph color literal; not built from panels |
| | `taskmgr` | panels with titles in the border and dense rows as specified, but drawn by hand with a private palette (old Tokyo Night values) and private metrics; panel title blue instead of teal; border `COMMENT` instead of `LINE`; needs the toolkit `group`, `meter`, `table` and the tokens |
| System Settings (`prefs.rs`) | merged | sidebar rows 34 high with rounded selection in accent blue and round-cornered icon squares in ten literal colors; 34 px large heading; segmented control 36 high; swatches 28 with rounded corners; gradient wallpaper previews 56; switch 46 x 26 with a knob shadow; translucency switch for a setting that the bar branch removes |
| Counter, Hello (`counter.rs`, `hello.rs`) | merged | examples: follow the toolkit automatically; only the 34 px title face to replace by a bold body title |
| KeyApp (`keyapp.rs`) | `keyapp` | built on the old toolkit (34 px controls, radius 8): three panes exist; needs the toolbar with Add as default, sidebar 128, list 232 with dim secondary text, detail as titled panels, status bar with lock state |
| Software | `packages` | no window app yet (command line only): build it from the Software pattern |
| Login and lock (`gui/session.c`) | `login` | card 248 with a veil over the wallpaper and a round avatar; needs the 264 box with border, square pink tile, large clock and date, bottom bar |
| Notifications (`gui/notify.c`) | merged | toast and panel share one box 320 wide (`UI_NOTIFY_W`) instead of 280 and 288; 3 px from the bar and the edge instead of 8; strip 3 wide, inset and in the accent, instead of 4 wide, at the border and in the color of the kind; body text in `TEXT` instead of `DIM`; mute and unmute buttons in the panel; the bell is a filled glyph and its cell turns pink when unread, instead of the `bell` line icon with a red dot |
| Top bar (`gui/compositor.c`) | merged | 26 high with rounded chips and margins, proportional font |
| | `mono-font-bar` | matches the pattern; only token names differ |
| Start menu, menus (`gui/compositor.c`) | done on `ui-design-apply` | none left in the start menu, "All apps" and the menus |
| Window frame (`gui/compositor.c`) | merged | radius 8, shadow, title bar 20 in the body color with no line, border `LINE` whether active or not; buttons already at the left with the right colors and spacing |
