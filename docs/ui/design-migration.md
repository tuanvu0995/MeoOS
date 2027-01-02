# Design migration: what is applied and what each area has to change

The look is defined in [design-system.md](design-system.md) (final, approved by the project owner on 2026-12-24). This page tracks its
application: what is done, the order of the rest, and one hand-off section per owner with the file, the
function, the current value and the new value or drawing rule. Section numbers refer to design-system.md.

## Rules that hold for every hand-off

1. Every color and size comes from `sdk/include/uitheme.h` (`UI_DS_*`) or, in Rust, from the toolkit's theme
   functions, which read the generated `sdk/rust/meokit/src/theme_tokens.rs`. No color literal, no literal size
   of a shared component. A missing value is added to the header first (then `sdk/tools/gentheme.py`).
2. No shadow, no gradient, no transparency, no animation, no timer for an effect.
3. **The interface does not explain** (principle 8). Remove helper paragraphs, hints and captions under
   controls and explanatory sentences in panels, status bars and empty states. A label is a noun or short
   phrase, a button is a verb. A dialog has one bold question and at most one short consequence line; a
   notification a title and at most one short line. Validation errors stay, short, under the field.
4. **Nothing dead on screen** (principle 9). Hide a page, tile or control that has no working feature.
5. Keep behaviour. A restyle does not change what a click or a key does unless its section says so.
6. Check both themes and take screenshots (`settings set ui.dark 1`, `0`).

## Regenerating the Rust tokens

```sh
sdk/tools/gentheme.py             # after any change of sdk/include/uitheme.h; commit both files
sdk/tools/gentheme.py --check     # exits 1 when sdk/rust/meokit/src/theme_tokens.rs is stale
sdk/tools/gentheme.py --contrast  # prints the contrast table; exits 1 when a text pair is below 4.5:1
```

On a merge conflict in `theme_tokens.rs`, resolve `sdk/include/uitheme.h` and run the tool; never edit the
generated file.

## State

All new work is on the branch `ui-design-apply`; `ui-design` and `ui-design-on-bar` are kept as history only.

| Area | State |
|---|---|
| Tokens `UI_DS_*`, generator, `theme_tokens.rs` | merged into `main` |
| Colors of the older `UI_DARK_*` / `UI_LIGHT_*` names, accents, title bar 24, window radius 4, square menus, item 22; toolkit colors from the tokens | on `ui-design-apply` (one commit, revertable) |
| Bar: tokens, line under running apps, quick controls cell, cat logo | on `ui-design-apply` |
| Window frame; all shadows removed | on `ui-design-apply` |
| Menus, start menu and "All apps" | on `ui-design-apply` |
| Desktop background: flat color, no wallpaper buffer | on `ui-design-apply` |
| Quick controls panel, power menu | on `ui-design-apply` |
| Toolkit widgets and sizes, Files, Editor | hand-off: `apps-files-textedit` |
| KeyApp | on branch `keyapp-restyle`; built and run in QEMU with screenshots; differences and limits in [keyapp-design.md](../security/keyapp-design.md), section 7 |
| Task Manager, Terminal, Software, login, notifications, System Settings | hand-offs below |

## Order

1. Done: `ui-design-tokens`, `mono-font-bar` and `compositor-perf` are in `main`.
2. `ui-design-apply`: the theme values and the bar, then one commit per area: window frame; popup and start
   menu; desktop background; quick controls; start-menu search (new keyboard behaviour, last).
3. `apps-files-textedit` applies the toolkit hand-off (widgets, sizes), then each app branch applies its own.

---

## Bar (on `ui-design-apply`)

File: `gui/compositor.c` (`bar_layout`, `cell`, `block`, `draw_bar`, `bar_press`), `sdk/gui/icons12.c`,
`sdk/include/icons.h`. Design: section 8 "Top bar", "Quick controls"; section 4.

Done and compared with the desktop boards (`design-check.py`, sample values, both themes): the design's line
icons, the pinned apps, the mark under apps with a window, the hover fill of the active one, the pink cell of
an open menu, the blocks with their icons, texts and positions, the quick controls cell, the logo. Left:

| Item | State |
|---|---|
| Bell cell | drawn by `gui/notify.c`; the notifications branch draws it with `icon12(.., "bell", ..)` and the 6 px unread dot |
| Text in two cells of the clock | edge smoothing only: for the owner of the project to judge |
| Quick controls panel | not written; the cell still opens Restart / Shut Down |
| 16 px app icons | the cells show the 12 px line icons, as the boards do |

Interfaces for `gui/notify.c`, which its own branch edits:

- `icon12(surface, name, x, y, color)` in `sdk/include/icons.h`: the 12 px line icons, among them `bell` and
  `gear`. `icon10()` draws the 10 px form that icon buttons show (`gear`, `power`, `back`, `lock`, `out`).
- `bool notify_hover(int x, int y)` in `sdk/include/notify.h`: called on every pointer move with the display
  server's lock held; return true when the hovered item of the overlay changed, and the overlay is then
  repainted once. The display server has a weak default that returns false, so the function is optional.

Kept: `notify_set_bell` at the end of `draw_bar`; the one-popup rule; the cells of minimized windows; the
once-a-second damage for the clock and the figures.

## Window frames, menus, desktop (on `ui-design-apply`)

File: `gui/compositor.c`. All drawing marks damage through the mechanism of `compositor-perf`; no full
redraw is added. Behaviour stays: buttons at the left, drag, maximise, minimise, close request, modal
click-through block, one popup at a time, bell position.

**Window frame** (`draw_window`). Design: section 8 "Window frame". Done: no shadow (`SHADOW_PAD` 0), all
four corners rounded by 8, a 1 px border in the chosen accent when the window is active (its text variant in
the light theme) and `LINE` otherwise, the title bar on `SURFACE` with a line under it (`UI_TITLE_H` is 26:
border, 24, line), the title in `TEXT` or `DIM`, the buttons 9 px from the left edge, the menu strip on
`BAR_BG` with a square pink fill under the open title. Compared with the boards on empty windows of the
boards' sizes (`gtest win TITLE W H`): borders and corners pass in both themes and no exact pixel differs
in any title bar. Left in the title bars, for the owner of the project to judge:

- edge smoothing of the title text;
- a title whose width and the window's width differ in parity ("System Settings" in a 520 px window): the
  board centres it on half a pixel, the display server draws whole pixels, so the text sits half a pixel off;
- edge smoothing of the two top corners in the light theme, where the border is darkest against the
  background.

The boards show no menu strip under the title bar; windows of the current apps have one.

**Popup menus** (`draw_popup`, `popup_geometry`, `item_at`, `build_popup`). Design: section 8 "Menu".

| Item | Now | New |
|---|---|---|
| Shadow | removed | |
| Box | radius `UI_POPUP_RADIUS` (now 0), fill `SURFACE`, 2 px inner margin | square, fill `BAR_BG`, 1 px `LINE`, `UI_DS_MENU_PAD_Y` 4 above and below |
| Item | `UI_ITEM_H` (now 22); highlight: accent pill inset 2, radius 3 | `UI_DS_MENU_ROW_H` 22; highlight: `PINK` across the full width, square; text `ON_ACCENT` |
| Padding, icon | text at x+10 or x+32; tile 18, glyph 10 | padding `UI_DS_ROW_PAD` 8; 16 px app icon, label 8 px after it |
| Shortcut | small `TEXT2`, 14 from the right | small `DIM`, 8 from the right |
| Separator | 1 px, inset 10, `UI_SEP_H` 7 | 1 px `LINE`, full width inside the border, 4 px above and below (9 high) |
| Width | 170 or 140 minimum | `UI_DS_MENU_W` 184 minimum |

**Start menu** (`build_popup` for `P_START`, `start_apps[]`, `popup_activate`, `popup_key`). Done: design
section 8 "Start menu". The list and the "All apps" grid (`P_APPS`, `draw_apps`) share `start_apps[]`; an
app is shown when its command exists (`start_shown`), "Lock" and "Log out" when the session code is linked
in (weak references to `session_lock()` and `session_logout()`, so the rows appear when the `login` branch
is merged, without a change here). The search field takes the keyboard while the menu is open.
A `DESIGN_SAMPLE` build shows every row
and app of the boards, also those that are not in the image.

**Quick controls** (`P_QUICK`: `quick_layout`, `draw_quick`, `quick_activate`). Done: design section 8
"Quick controls". Tiles today: Wired, Dark mode (`ui.dark`), Quiet (`notify.dnd`). Buttons: System Settings
and Power always; Lock and Log out when the session code is linked in (weak references, as in the start
menu). The name is that of `session_user()` when it exists, else the user the display server runs as. Power
opens the power menu (`P_POWER`) in the panel's place. There is no sleep call, so Sleep stays hidden. A
`DESIGN_SAMPLE` build shows the boards' values (`eth0`, `meo`, all four buttons).

**Desktop** (`draw_from`). Done: every part of the screen that nothing covers is filled with
`UI_DS_*_DESKTOP` as it is redrawn. The wallpaper buffer of screen size is gone (4 MB less at 1280 x 800).
The setting `ui.wallpaper` has no effect any more and is offered nowhere. Wallpaper pictures are drawn by the
desktop, not the display server ([desktop.md](desktop.md)).

## Hand-off: `compositor-perf` (drawing speed)

The damage interface that frame, menu, desktop and bar drawing must use is section 6 of
`docs/graphics/compositor-perf.md` on that branch. In short, for the commits on `ui-design`:

- Everything is drawn into `scene` by `draw_from()`, clipped to the rectangle being redrawn. Code that changes
  the screen changes state and marks what is out of date; it does not draw, and it never writes to `fb`.
- Marking (static functions in `gui/compositor.c`, called with the display server's lock held):
  `damage(x, y, w, h)` for a screen rectangle; `damage_win(w)` for a whole window with its frame (before and
  after a move); `damage_in_win(w, x, y, ww, hh)` for a part of a window; `scene_dirty = true` for the whole
  screen, only for rare events (focus or stacking change, popup open or close, minimize, maximize, settings,
  theme), never per pointer move, key or timer.
- Must stay true: `win_bounds()` covers everything `draw_window()` paints; `win_core()` is a rectangle the
  window fills with opaque pixels, and its radius follows the corner constant (4).
- When the shadows go: `SHADOW_PAD` becomes 0 and the `gfx_shadow_hole` call in `draw_from` is removed.
- A hover effect needs its rectangle in `hover_damage()`. The bar is redrawn whole when damage touches it.
- Solid desktop: the copy from the `wall` buffer in `draw_from` becomes a `gfx_fill`, which frees the
  1.92 MB buffer.
- Check for every commit: on the console `guiperf reset`, do the action, then `guiperf`. `damage_px` is the
  average area redrawn per frame (480000 is the full 800 x 600 screen). An untouched desktop must stay at one
  frame a second of 20800 px (the bar). The figures go into the commit's report.

File: `sdk/gui/gfx.c`, `sdk/include/gfx.h`. After the frame and menu commits above, `gfx_shadow` and `gfx_gradient_v`
have no caller in `gui/`; the toolkit calls `shadow` in two widgets (`toggle`, the dialog card) until its hand-off is applied. When
both are done, the two functions and their Rust bindings (`sdk/rust/meokit/src/gfx.rs`) are removed on
`ui-design`. Rounded
coverage (`gfx_rrect`, `blit_rounded_bottom`) stays: windows and controls use radius 4.

## Hand-off: `apps-files-textedit` (toolkit, Files, Editor)

**`sdk/rust/meokit/src/theme.rs`.** Design: sections 3, 5, 6.

| Item | Now | New |
|---|---|---|
| `LIGHT`, `DARK` | 42 literals | values from `crate::theme_tokens`: `bg` = `DS_*_BG`, `bg_alt` = `DS_*_SURFACE`, `surface` = `DS_*_BG`, `highlight` = `DS_*_HOVER`, `line` = `DS_*_LINE`, `text`, `text2` = `DS_*_DIM`, `comment` = `DS_*_DISABLED`, `on_color` = `DS_*_ON_ACCENT`; named colors = `DS_PINK` ... as fills and `DS_*_TEXT_*` as text |
| `pressed`, `subtle`, `soft_line`, `cur_line`, `mix()` | derived shades | not kept, and no token exists for them: pressed = `line`, no zebra rows, soft line = `line`, current line = `highlight` |
| `select()` | accent at 31 % alpha | solid `DS_PINK` fill with `DS_*_ON_ACCENT` text |
| `SP0` ... `SP5` | 0, 2, 4, 6, 8, 12 | add `SP6` 16 and `SP7` 24 (`DS_SP6`, `DS_SP7`) |
| `ICON` | 14 | 16 for tiles (`DS_ICON_TILE`), 12 for line glyphs (`DS_ICON`) |
| long text in a cell | measured and clipped | cut with `…` in the last character cell |
| `accent()` | from `ui.accent` | unchanged source; default is now pink |
| `accent_hover`, `accent_down` | mixed | `DS_<theme>_DEFAULT_HOVER`, `_PRESSED` when the accent is pink; otherwise no change on hover |
| `danger()` | `red` | `DS_*_DANGER` with label `DS_*_ON_DANGER` (new `on_danger()`, already in `ui.rs` on `ui-design`) |
| `focus_ring()` | accent | `DS_*_TEXT_PINK`; on an accent fill `on_accent()` |
| `CTRL_H` | 24 | 20 (`DS_CTRL_H`) |
| `RADIUS` | 3 | 4 (`DS_RADIUS`) |
| `PAD` | 6 | 8 horizontal, 6 vertical (`DS_WIN_PAD_X`, `DS_WIN_PAD_Y`) |
| `ROW_H` | 22 | 24 list (`DS_ROW_H`); tables 22 (`DS_TABLE_ROW_H`), 20 in a panel, 26 with a button |
| `TOOL_PAD`, `CELL_PAD` | 7, 6 | 10, 8 |
| `GAP` | 4 | unchanged between controls side by side (`DS_CTRL_GAP`); panels stacked in a column are 6 apart (`DS_PANEL_GAP`) |
| `HEAD_H`, `STATUS_H`, `TOOLBAR_H`, `SCROLL_W`, `BTN_PAD` | 22, 20, 28, 8, 10 | unchanged |
| new | | `TAB_H` 22, `MENU_ROW_H` 22, `SWITCH_W` 30, `SWITCH_H` 16, `CHECK` 14, `METER_H` 8 |

`theme.rs` stays the only module that apps import; on the branch `apps-design` it is already made of
aliases of `theme_tokens.rs`. `ui-design-apply` also edits `mod theme` in `ui.rs` (colors from the tokens,
`on_danger()`), so that the current apps do not keep the old palette in the meantime. When the two meet, the
merge takes the whole `sdk/rust/meokit/src/ui.rs` of `apps-design`; nothing of the `ui-design-apply` edit of that
file is needed after it.

**`sdk/rust/meokit/src/ui.rs`.** Design: section 8, one subsection per widget.

| Widget | Change |
|---|---|
| `button`, `primary_button`, `danger_button` | height 20, small face, radius 4; normal `SURFACE` with 1 px `LINE`; default `PINK`; danger `DANGER` with `ON_DANGER` label; hover and pressed per the table in "Push button" |
| `tool_button` | the normal button; icon-only form 22 x 20; toggled form filled `PINK` |
| `tabs` | becomes the tab strip (22 high, active on `BG` with a 2 px `TEXT_PINK` line); the current look moves to a new `segmented` |
| `text_input` | height 20, fill `BG`, small face, padding 8; states of "Text field"; error state with a message line |
| `checkbox` | 14 px, radius 3, `PINK` when on; mixed state |
| `toggle` | 30 x 16 pill, `GREEN` when on, knob 14 without shadow |
| `swatches` | 16 px, radius 4, no gradient form |
| `list`, `sidebar` | rows 24, 16 px tile, selected `PINK` with `ON_ACCENT`, `LINE` fill when the window is not active; sidebar on `SURFACE` with separators between groups |
| `table`, `table_view` | no zebra rows; header small `DIM` with a 1 px line; sort mark; tree indent 16 |
| scroll bars | track 8 on `SURFACE`, thumb 6 with round ends in `LINE` |
| `group` | title in the top border in `TEXT_TEAL`, padding 2 / 8 / 6 |
| `progress`, `meter` | 8 px, track `SURFACE`, fill `TEAL`; busy state in steps |
| `dialog`, `dialog_danger`, `prompt` | no shadow; padding 8; bold question, one dim line; no veil; keyboard rules as merged from `input-followup` |
| `popup_menu` | square, `BAR_BG`, rows 22, `PINK` highlight, check mark, submenu mark |
| `tile` (launcher) | 64 px cell with a 32 px app icon and the name |
| `title` (34 px heading) | remove from app pages; a bold body title where one is needed |
| new widgets | dropdown, number stepper, radio, slider, status dot, badge, tag, tooltip, label and control row, empty state |
| `draw_icon` | list icons become 16 px tiles; app icons from the shared shapes (section 4) |

Text to remove (rule 3): `muted(...)` hint lines under controls in every app that uses them.

**Files (`apps/explorer.rs`).** Design: section 9 "Files". Toolbar: back, forward, up as icon buttons, path
field, search field (136), list or icons control. Sidebar: Places, Devices. Table: Name / Size / Modified
(Modified only when the file system keeps dates), rows 22, tiles yellow / blue / green. Status bar: counts
left, free space right; no hint text.

**Editor (`apps/text_editor.rs`).** Design: section 9 "Editor". Toolbar: New, Open, Save (default), Find at
the right. Tabs per file with ` *`. Gutter 32, current line `HOVER`, caret 2 px. Status bar: `Ln, Col` left;
language, encoding, line ending right. Remove the status hint "Ctrl+S saves, Ctrl+O opens the file named
above".

## Hand-off: System Settings (`rust/c3apps/src/apps/prefs.rs`; touched by `notifications-settings`, `apps-files-textedit`, `mono-font-bar`)

Design: section 9 "System Settings". Do this after the toolkit hand-off (it needs `group`, the label and
control row, `segmented`, the new `toggle` and `swatches`).

| Item | Now | New |
|---|---|---|
| Window | 720 x 520 | 720 x 480 minimum |
| Sidebar | 200 wide, rows 34, ten literal icon colors, rounded accent selection | 208, search field, rows 24 with 16 px tiles in the six accents, five groups divided by separators, `PINK` selection |
| Page heading | 34 px title | none |
| Layout | free column of headings, controls and paragraphs | titled panels 6 px apart, 24 px label and control rows, buttons bottom right |
| Pages shown | 10 (11 with Notifications) | only pages with a working feature: General, Appearance, Display, Network, Notifications, Users, Date & Time, Storage, Updates, About; Sound hidden |
| Appearance | mode tabs, 7 swatches of 28, 5 gradient wallpapers of 56, translucency switch | Mode (segmented), Accent colour (16 px swatches), Background colour (flat swatches); translucency removed |
| Desktop & Menu Bar | two switches | page removed: `menubar.clock24` moves to Date & Time; `menubar.show_memory` is removed, the bar always shows memory |
| Texts | paragraphs on Displays, Sound, Storage, Software Update, About; hint lines under the time zone, date and password fields | removed (rule 3); values only |
| Storage | "Reset all settings…" | moves to General as a danger button with a dialog |

Rows of the design without a settings key are not built until the feature exists; the list is the column
"Today" of the page table in section 9. Planned for General: a **Background tasks** panel.

## Hand-off: `notifications-settings` (notifications)

The notifications branch restyles all of `gui/notify.c` itself; `ui-design-apply` does not touch the file.
**Done** except the pressed state of the buttons (the display server reports no release to the overlay); not yet
compared with the boards on screen. The table below records what changed.
It provides `icon12()` and the optional `notify_hover()` hook (see "Bar").

File: `gui/notify.c` (`col`, `layout`, `draw_entry`, `draw_box`, `draw_bell`, `button`). Design: section 8
"Notification", "Top bar".

| Item | Now | New |
|---|---|---|
| Fill | `SURFACE` | `UI_DS_*_BAR_BG` |
| Corners | `UI_POPUP_RADIUS` (now 0) | square |
| Position | `UI_BAR_EDGE` 3 from the bar and the edge | toast: `UI_DS_NOTIFY_EDGE` 8; panel: attached under the bar, right edge on the bell cell, `UI_DS_NOTIFY_PANEL_W` 288, header `UI_DS_NOTIFY_HEAD_H` 32, entries `UI_DS_NOTIFY_ROW_H` 48 |
| Strip | accent, inset by the padding, radius 1 | `UI_DS_NOTIFY_STRIP` 4, flush with the left edge, full height; color by kind: info `TEAL`, success `GREEN`, warning `YELLOW`, error `RED` (needs a kind in the notify call; default info) |
| Padding | `UI_PAD` 6 | 4 x 8 |
| Body text | `TEXT` | `DIM`; one line |
| Buttons | Clear all, Mute, Unmute as chips in `HIGHLIGHT` | a gear icon button and "Clear all" in the header (push buttons: 20 high, radius 4, `SURFACE` with `LINE`); no mute buttons, muting is done in System Settings |
| Bell | chip filled with the accent when unread | bar cell with a 6 px `RED` dot (see the bar hand-off) |
| Empty history | "No notifications" | stays (a short label) |

## Hand-off: `login` (login and lock screen)

The login branch restyles `gui/session.c` itself.

Files: `gui/session.c` (`layout` and the drawing function), `sdk/include/uitheme.h` (`UI_LOGIN_*`). Design:
section 9 "Login and lock screen".

| Item | Now | New |
|---|---|---|
| Background | wallpaper under a `BG_ALT` veil (`UI_LOGIN_VEIL`) | solid `UI_DS_*_DESKTOP`; remove `UI_LOGIN_VEIL` |
| Card | `UI_LOGIN_CARD_W` 248, pad 12 | `UI_DS_LOGIN_BOX_W` 264, `UI_DS_LOGIN_PAD` 12, fill `BG`, 1 px `LINE`, radius 4; grows downwards for an error or wait line |
| Avatar | `UI_LOGIN_AVATAR` 44 | `UI_DS_LOGIN_AVATAR` 48, square `PINK` tile with the initial in `ON_ACCENT` |
| Field | `UI_LOGIN_FIELD_H` 26 with a go button inside | text field 20 high plus a default button "Log in" |
| Above the card | nothing | clock in the large face, date in body, centred |
| Bottom | version text and two text buttons | 24 px bar: version left; input language, network, red power cell right |
| Line under the field | a state or error line ("No password set", "Wrong password") | no hint line; an error or wait line only when there is one, in small `TEXT_RED` |
| Several accounts | | back and forward icon buttons beside the tile |
| Lock screen | | the same box with "Unlock"; no account buttons, no power cell |
| Power cell | two text buttons | opens a menu upwards with Restart and Shut down |
| Language cell | | hidden with one input method |

## Hand-off: `taskmgr` (Task Manager)

File: `rust/c3apps/src/apps/taskmgr.rs`. Design: section 9 "Task Manager", section 8 "Panel", "Table",
"Progress bar, meter".

| Item | Now (branch) | New |
|---|---|---|
| Palette | two private palettes of 8 values and 4 series colors (old values) | theme functions; series teal, yellow, pink, green, blue |
| Panel border | `COMMENT` | `LINE` |
| Panel title | blue | `TEXT_TEAL` |
| Metrics `M` 4, `PADX` 7 | private constants | `DS_PANEL_GAP` 6 between stacked panels, `DS_CTRL_GAP` 4 side by side, `DS_PANEL_PAD_X` 8 |
| Drawing | by hand on the canvas | panels, meters and the table from the toolkit (`group`, `meter`, `table` with dense rows 20) once the toolkit hand-off is applied; the graphs stay hand-drawn, with theme colors |
| End task | button | danger button; confirmation dialog with the focus on Cancel |
| Field `stack_size` | read, never used (compiler warning) | use or remove |

## Hand-off: `terminal-on-processes` (Terminal)

File: `rust/c3apps/src/apps/terminal.rs`. Design: section 9 "Terminal".

State: palette, ANSI colors, selection, padding, font and caret are in place and checked on screen
The tab strip is in place; prompt colors remain later work. Where section 9 and the board are silent: the strip is hidden with one tab, the plus icon after the last tab opens one (not at four), the close icon appears in the right padding of the tab under the pointer, the keys are Ctrl+Shift+T, Ctrl+Shift+W and Ctrl+PgUp/PgDn. Confirmed by the design owner for what section 9 does not spell out: the caret is
centred in the 20 px line (`UI_DS_TERM_CARET_H`, 2 px above and below) with the character under it in `BG`;
the caret of a window without the focus is filled `LINE`; while scrolled back, and only then, the scroll bar
is shown in the 8 px right padding (track `SURFACE`, thumb `LINE` 6 wide with radius 3, `DIM` while hovered
or dragged); default text on an ANSI background color is drawn in `BG`; underlined text has a 1 px line in
the text color; `terminal --colors` shows three rows.

## Hand-off: `keyapp` (KeyApp)

File: `rust/c3apps/src/apps/keyapp.rs`. Design: section 9 "KeyApp". Toolbar: Add (default), Edit, Delete,
search, Lock at the right. Category sidebar 128. Item list 232 with 24 px rows (name plus dim secondary
text). Detail: titled panels with 24 px label and value rows; password field with a Copy button. Status bar:
item count left, lock state right. Replace the literal sizes with theme constants. The file has 8 `muted` or `paragraph` text lines: keep only
those that are an error or a state, remove the explanations (rule 3).

## Hand-off: `packages` (Software)

No window app exists. Build it from section 9 "Software": tabs Installed / Available / Updates (n), with no
tab strip while only Installed has data; table
App / Version / Size / action with 26 px rows (Update default, Install and Remove normal); a meter row for
the running download; status bar. The Source column shows `Built-in` for an app of the system itself (verified
system signature or part of the system image) and is empty otherwise; the install dialog has a Source row
only for such a package. Each package shows its 32 px app icon in the list header and 64 px in the
install dialog; a package without an icon gets the letter tile (section 4). The icon format is the one of
the next section.

## Matching the design

The real interface must match the design exactly. A difference is fixed, not accepted.

**Gate.** A restyled screen is merged only after a pass from the `ui-design` thread. The owner of the screen
fixes a difference and runs the check again. Nobody changes a reference picture, a tolerance or an ignore
area to get a pass.

**Procedure.**

1. Run QEMU with a 1280 x 800 screen, in the theme of the board.
2. Give the window the size and the sample content of the board.
3. Take the picture with the QMP command `screendump`.
4. Compare: `tools/design/design-check.py REF.png SHOT.png --at X,Y --ignore X,Y,W,H --out diff.png`
   (exit status 0 pass, 1 differences, 2 could not run).
5. Look at the difference picture and at the screenshot as well. A pass of the script alone is not enough.

**What is judged.** Areas, borders and separators have the same color, within 2 per channel. Text, icons and
curves sit at the same pixel, not 1 px to a side, with the same color and weight. Edge smoothing may differ.

**Ignore areas.** Allowed only for values that are live: the clock, load, memory, addresses. Every `--ignore`
area and its reason is written into the hand-over of the screen.

**Tools.** In `tools/design/`; both need Python 3 with Pillow, the first also numpy.

| Script | Use |
|---|---|
| `design-check.py REF.png SHOT.png [--at X,Y] [--ignore X,Y,W,H]... [--out DIFF.png]` | compares the part of a screenshot at `X,Y` with a reference picture of the same size; prints PASS or FAIL with the places that differ; exit 0, 1, or 2 for wrong use |
| `design-refs.py <project-dir> <out-dir> [--chrome PATH]` | renders the reference pictures from the design boards with headless Chrome (needs the JetBrains Mono font installed): one picture per board and one per window on a board, plus `index.json` |

The reference pictures are kept outside git, in one folder beside the checkouts that every session on the
machine reads: `../design-refs/` seen from a checkout. It holds
`dark/`, `light/`, `index.json` and a file `VERSION` with the version of the design page it was taken from.
The set to compare with is the "today" set: the design without what has no working feature yet. The design
page is the source of the boards; their generator is not kept in the tree.

Live values would never equal the boards. `make DESIGN_SAMPLE=1` builds a display server whose bar shows
the boards' values (`12%`, `0.62G`, `eth0`, `Thu 24 Dec 13:27`) so that no `--ignore` is needed for them. It
is off by default and must never be set for an image that is used.

**Archiver, 2026-12-25.** The browse window, the progress windows (extracting, compressing) and the three message
windows against their pictures, both themes, a normal 1280 x 800 image with `TEST=1 DESIGN_SAMPLE=1`: no exact
pixel and no text colour differs. The only `--ignore` is the count line and the bar of the two progress windows
(live). Soft cells differ in every picture (26 to 27 of 228 in the browse window, 1 to 5 in the small ones): text at
the same pixel, smoothed differently, and `--` which the board's font joins.

**Bar, 2026-12-24.** The top 24 rows of the desktop boards against a screenshot of the same scene (start
menu open, System Settings and Task Manager running, Task Manager active), sample values, no `--ignore`:
no exact pixel differs in either theme; 4 of 57 soft cells differ, which are the bell cell (`gui/notify.c`,
three cells) and edge smoothing in the clock text. Icons, fills, marks, block positions and texts match.

**Window frames, 2026-12-24.** Title bar, left and right border and bottom edge of four board windows
(System Settings, Task Manager, Editor, Files) in both themes: every border passes; no exact pixel differs
in a title bar; the soft cells left are listed under "Window frames, menus, desktop".

**Start menu, All apps, menus, 2026-12-24.** The start menu of the desktop boards (pointer on Terminal),
the "All apps" view of the menus boards and the context menu of the dialogs boards (shown as the menu of
`gtest menu`, pointer on Copy), each as the part of a screenshot at the popup's place, no `--ignore`. Every
area, border, separator, highlight, icon and text sits at the pixel of the board in both themes. What the
script still reports: the pointer, which the boards do not show (15 to 114 exact pixels beside the marked
row or cell); smoothing of text, which the browser places on half pixels in the 12 px face; the corners of
the 32 px icon tiles.

**Quick controls, 2026-12-24.** The panel of the menus boards against the part of a screenshot at its
place, sample values, no `--ignore`: 1 exact pixel differs in each theme (the pointer, parked in the
corner); the soft cells left (7 of 64 dark, 11 of 65 light) are smoothing of text and of the tile corners.
Tiles, glyphs, texts, separator, user tile and the four buttons sit at the pixel of the board.

**Checklist.** One row per board window and theme. The `ui-design` thread fills it in.

| Screen | Owner | Dark | Light | Commit | Differences left |
|---|---|---|---|---|---|
| Desktop and bar | ui-design | checked | checked | "Desktop: one flat color"; bar as under "Bar, 2026-12-24" | desktop: the pointer only; bar: the bell cell (`gui/notify.c`) and smoothing in the clock |
| Start menu | ui-design | checked | checked | "Start menu, All apps and menus of the design" | smoothing of text (18 and 22 of 144 cells); the pointer |
| All apps | ui-design | checked | checked | same | smoothing of text and of icon corners (15 and 20 of 115 cells); the pointer |
| Quick controls | ui-design | checked | checked | "Quick controls panel" | smoothing of text and tile corners; the pointer |
| Window frame, title bar states | ui-design | not checked | not checked | | |
| Context menu | ui-design | checked | checked | same | smoothing of text; the pointer |
| Files | apps-files-textedit | not checked | not checked | | |
| Editor | apps-files-textedit | not checked | not checked | | |
| Delete dialog | apps-files-textedit | not checked | not checked | | |
| Terminal | terminal-on-processes | not checked | not checked | | |
| KeyApp | keyapp | not checked | not checked | | |
| Software | packages | not checked | not checked | | |
| Install dialog | packages | not checked | not checked | | |
| Login and lock screen | login | not checked | not checked | | |
| Task Manager | taskmgr | not checked | not checked | | |
| Notifications (four kinds, history) | notifications-settings | not checked | not checked | | |
| System Settings: General | System Settings | not checked | not checked | | |
| System Settings: Appearance | System Settings | not checked | not checked | | |
| System Settings: Display | System Settings | not checked | not checked | | |
| System Settings: Sound | System Settings | not checked | not checked | | |
| System Settings: Network | System Settings | not checked | not checked | | |
| System Settings: Wi-Fi | System Settings | not checked | not checked | | |
| System Settings: Bluetooth | System Settings | not checked | not checked | | |
| System Settings: Notifications | System Settings | not checked | not checked | | |
| System Settings: Keyboard | System Settings | not checked | not checked | | |
| System Settings: Privacy | System Settings | not checked | not checked | | |
| System Settings: Users | System Settings | not checked | not checked | | |
| System Settings: Date & Time | System Settings | not checked | not checked | | |
| System Settings: Storage | System Settings | not checked | not checked | | |
| System Settings: Updates | System Settings | not checked | not checked | | |
| System Settings: About | System Settings | not checked | not checked | | |
| Components sheet: every state | apps-files-textedit (toolkit) | not checked | not checked | | |

**For the owner of the project to decide, never accepted silently:**

- edge smoothing of the font, where the system's text rendering cannot equal the board's;
- pages and controls of the design whose feature does not exist yet and which are therefore hidden today
  (Wi-Fi, Bluetooth, Sound, Sleep, Night light and others);
- apps of the design that do not exist yet;
- screens that are smaller than the boards (the default screen is 800 x 600).

## New apps

For an app that does not exist yet (Calendar, Notes and Sticky Notes, Clock, Capture, Voice Recorder, Camera
and later ones):

1. Read [design-system.md](design-system.md) first: the section for AI agents, section 8 (components),
   section 9 (app window patterns) and the checklist in section 11.
2. Build only from toolkit widgets and the constants of `theme.rs`. No color literal, no size literal.
3. Window skeleton, in this order: optional toolbar (28), content, optional status bar (20); an optional
   sidebar on `SURFACE` at the left of the content. Grouped values go into titled panels.
4. At most one default (pink) button per window. Dialogs only through `dialog` and `dialog_danger`.
5. No helper text, hints or captions (rule 3). Nothing is shown without a working feature (rule 4).
6. Check both themes and keep screenshots of each.
7. The app icon follows section 4: one accent tile, a glyph in the two icon colors, stored as an accent
   index and 2-bit masks for 16, 32 and 64 px. Send the icon shapes to the `ui-design` thread for review
   before they are merged.
8. A missing widget or token is requested from the toolkit owner or from `ui-design`; it is not drawn by hand
   in the app.

## App icons: who draws them today

| Place | Code | Change |
|---|---|---|
| Bar cells, start menu rows | `gui/compositor.c`: `draw_glyph` (line glyphs by name), `win_glyph`, tile colors from `pal_color` and `start_apps[].color` | one table of app icons (16 and 32 px) shared by the bar, the start menu and "All apps"; `draw_glyph` keeps only the 12 px status glyphs |
| File lists | `sdk/rust/meokit/src/ui.rs`: `draw_icon` (`Icon::Folder`, `File`, `Text`, `App`, `Up`) | 16 px tiles: folder yellow, document blue, package green |
| System Settings sidebar | `prefs.rs`: `PANES` colors | 16 px tiles in the six accents with a 10 px glyph |
| Packages | none | icon field in the package metadata; letter tile as the fallback |

**Storage format** (from the packages branch, byte layout not final): an icon is an accent index plus three
masks of 2 bits per pixel, for 16, 32 and 64 px. Mask values: 0 = tile color, 1 = dark `#2B303B`, 2 = light
`#F7F4EC`, 3 = reserved. The system draws the rounded tile and one routine draws system and package icons
alike. The fifteen system icons use the same format: a small host tool rasterises the shapes of
design-system.md section 4 into the three masks (the 16 px mask from the simplified drawing). No icon drawing
code is written until the byte layout is confirmed.

Task Manager, Terminal and KeyApp do their own passes after the tokens and the toolkit changes are merged.
