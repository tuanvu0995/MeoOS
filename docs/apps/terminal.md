# Terminal

The MeoOS shell in a window. Start it from the Start menu (**Terminal**) or
with `terminal &` in a shell. Each window is its own login session of the user who started it.

`terminal <folder>` (from an app: `sys::launch_args("terminal", &[folder])`) opens a window whose first tab
starts in that folder, an absolute path, instead of home. Later tabs start in home. A folder that the user
cannot enter is ignored: the shell starts in home ([pty-design.md](../system/pty-design.md), `pty_spawn_in`).

## Use

| Input | Effect |
|---|---|
| typing, Enter, Backspace, Tab, Shift+Tab, Esc, arrows, Home, End, Insert, Delete, PgUp, PgDn | sent to the session (the Terminal reads raw key events: Tab does not move a focus and Enter and Space press nothing) |
| Shift, Alt or Ctrl with an arrow key, Home, End, Insert, Delete, PgUp, PgDn | the key's sequence with xterm's modifier number: Ctrl+Left is `ESC [ 1 ; 5 D`, Ctrl+Delete `ESC [ 3 ; 5 ~` (Shift+PgUp and Shift+PgDn scroll instead) |
| Ctrl + letter | the control character (Ctrl+C stops the running command, Ctrl+D logs out, Ctrl+L clears, Ctrl+U kills the line) |
| mouse wheel, Shift+PgUp, Shift+PgDn | scroll through the last 500 lines; a scroll bar at the right edge shows the position; its thumb can be dragged, and a click above or below the thumb scrolls one page; typing returns to the live screen |
| drag with the left button | select text, also in the scrollback; a click or new output clears the selection |
| Leader+C, Leader+V, Leader+T | as Ctrl+Shift+C, V and T below; Leader with another key sends nothing to the session, and Ctrl+C stays the interrupt |
| Ctrl+Shift+C | copy the selection (wrapped lines are joined, spaces at line ends are left out) |
| Ctrl+Shift+V | paste the clipboard (a pick from the clipboard history pastes too) |
| maximize button | the grid grows with the window and long lines are wrapped again at the new width; the session is told the new size |
| `exit` or Ctrl+D | end the session and close its tab; with the last tab the window |
| the close button | end every session and close the window |
| Ctrl+Shift+T, or the plus after the last tab | open a tab with a shell of its own |
| Ctrl+Shift+W, or the cross on the tab under the pointer | close the tab and end its session |
| Ctrl+PgUp, Ctrl+PgDn, or a click on a tab | show the previous, next or clicked tab |

The tab strip is shown with two tabs or more; it takes its height from the grid, so the lines are
wrapped and the sessions told when it comes and goes. A window holds up to four tabs, which share the system's four ptys with other
Terminal windows; each keeps its own screen, scrollback and selection. A tab is called `shell 1`, `shell 2`
and so on unless its program sets a title (`ESC ] 0 ; title BEL` or `ESC ] 2 ; ...`). A title longer than the tab has room for (24
characters at most) keeps its end, after `...`. Hidden tabs are read
as the shown one is, so their programs keep running, and they add no wake-ups.

The window opens with 80 x 24 characters. Colors follow the system theme (setting `ui.dark`) and change
live. The look is the one of [design-system.md](../ui/design-system.md), section 9 "Terminal", and every color
and size is a design token (`rust/c3apps/src/theme_tokens.rs`):

| Part | Tokens |
|---|---|
| background, text | `BG`, `TEXT` |
| ANSI colors 0-7 | black `LINE`, red `TEXT_RED`, green `TEXT_GREEN`, yellow `TEXT_YELLOW`, blue `TEXT_BLUE`, magenta `TEXT_PINK`, cyan `TEXT_TEAL`, white `TEXT`; the bright colors 9-15 are the same; bright black (8) is `TERM_BRIGHT_BLACK` |
| selection | fill `PINK`, text `ON_ACCENT` |
| caret | a block of one cell by `UI_DS_TERM_CARET_H` (8 x 16) in `TEXT`, centred in the line (2 px above and below), the character under it in `BG`; filled `LINE` while the window does not have the focus |
| padding | 4 above and below (`UI_DS_SP2`), 8 left and right (`UI_DS_SP4`) inside the 1 px frame |
| scroll bar | in the right padding, only while scrolled back: track `SURFACE` 8 wide (`UI_DS_SCROLL_W`), thumb `LINE` 6 wide (`UI_DS_SCROLL_THUMB`) with round ends, `DIM` while the pointer is on it or it is dragged; the thumb can be dragged, a click on the track scrolls one page towards the pointer |

The screenshots on this page were taken before this look was applied and will be replaced.
`terminal --colors` shows a chart of the 8 colors and the attributes before the shell starts (the shell has
no command that prints escape sequences):

## Supported control and escape sequences

A small VT100/ANSI subset; everything else is ignored without printing garbage.

| | |
|---|---|
| Control characters | BS, TAB (every 8 columns), LF, VT, FF, CR; BEL is ignored |
| Cursor | `CSI n A/B/C/D` (up, down, right, left), `E`, `F`, `G`, `d`, `CSI row;col H` and `f`, `CSI s`/`u` and `ESC 7`/`ESC 8` (save, restore) |
| Erase | `CSI n J` (0, 1, 2; 3 also clears the scrollback), `CSI n K` (0, 1, 2), `CSI n X` |
| Insert and delete | `CSI n @`, `CSI n P` (characters), `CSI n L`, `CSI n M` (lines) |
| Colors and attributes (`CSI ... m`) | 0 reset, 1 bold, 4 underline, 7 reverse, 22/24/27, 30-37 and 90-97 text, 40-47 and 100-107 background, 39/49 defaults, `38;5;n` / `48;5;n` (256 colors) and `38;2;r;g;b` / `48;2;r;g;b` (true color), also written with colons: reduced to the 16 |
| Scrolling | `CSI top ; bottom r` (scroll region; without arguments the whole screen), `CSI n S`, `CSI n T`; line feed, `ESC D`, `ESC M`, insert and delete line act inside the region |
| Screens and modes (`CSI ? n h` sets, `l` resets) | 1049, 1047, 47: the alternate screen (below); 1: application cursor keys (arrows, Home and End send `ESC O` and a letter); 7: auto-wrap; 2004: bracketed paste (a paste is sent between `ESC [ 200 ~` and `ESC [ 201 ~`); 25: show or hide the cursor |
| Character sets | `ESC ( 0` and `ESC ) 0`: the DEC line-drawing set for G0 and G1 (the bytes 0x60 to 0x7E become lines, corners and symbols, as curses programs draw their frames); `ESC ( B`: ASCII again; SO and SI choose G1 or G0 |
| Other | `CSI n b` (repeat the last character), `CSI 4 h/l` (insert mode), `ESC 7`/`ESC 8` also keep colors, attributes and character sets, `CSI 6 n` (cursor position report), `CSI 5 n`, `CSI c` (answers as a VT102), `ESC D`, `ESC E`, `ESC M`, `ESC c` (reset); OSC strings (window title) and character-set selections are skipped |

Bold text is drawn with the bold face, in the same color: bold is the only emphasis.

**The alternate screen.** A full-screen program (an editor, a pager, also over ssh) switches to a second
screen and back, so that what was on the terminal before it is there again when it ends, scrollback
included. The second screen has no scrollback. 1049 also puts the cursor and the colors back as they
were; 1049 and 1047 start with an empty screen, 47 shows it as it was left. While it is shown there is no
selection and no scroll bar, and the mouse wheel sends arrow keys to the program. Maximize and restore
keep both screens: the main one is wrapped again, the alternate one keeps its top left part.

## How it works

* `rust/c3apps/src/apps/terminal.rs`: window, keys, drawing. `terminal_vt.rs`: the grid, the scrollback
  and the parser with its UTF-8 decoder (no drawing, no kernel calls). A cell is 5 bytes: a code point and
  5 bits each for the two colors and the attributes. Text is drawn in the system font (body and bold face,
  8 x 20 cells); neighbouring cells that look the same are drawn as one piece of text. The window calls
  are the safe wrappers of `sys::win` (`rust/c3apps/src/sys.rs`); the app has no `unsafe`.
* The session runs on a pty: see [pty-design.md](../system/pty-design.md).
* The grid and the scrollback are one ring of lines allocated at start (about 210 KB at 80 columns, plus 10 KB for the alternate screen), so
  scrolling turns the ring instead of copying, and parsing output never allocates.
* Only rows that changed are drawn, straight into the window. When the screen scrolls, the pixels are
  moved up and only the new lines are drawn. An idle Terminal draws nothing (the cursor does not blink
  for that reason).
* While output streams, the window is updated at most every 16 ms.

* The Terminal is a process of its own and reaches the pty through system calls only. Keys that the
  session's small key buffer does not take at once (a paste) wait in the app and are sent in order;
  answers to the session's questions (`CSI 6 n`) go through the same queue.
* `tools/pty-test.py` tests the app in QEMU: colors in both themes, selection, copy, paste, maximize and
  restore, exit and kill. See [pty-design.md](../system/pty-design.md#testing).
* `tools/test-terminal.sh` runs the tests of the screen model on the host (alternate screen, scroll
  region, resize with both screens, modes, the UTF-8 decoder with split and bad sequences, wide characters,
  colors, and a replay of how the shell's line editor repaints a line that is longer than a row).
* **Comparing with the design.** `tools/terminal-design-sample.txt` holds the text of the design's
  Terminal picture with its colors as escape sequences (it clears the screen first and ends at a prompt
  without a newline). It is not part of the system image: fetch it into the guest (for example with `wget`
  from a web server on the host) and show it with `cat /tmp/sample.txt; sleep 100`, so that the shell's
  own prompt does not follow it while the screenshot is taken. The reference pictures are
  screenshots that are not kept in the repository.

## Known gaps

* **Text is UTF-8; what the font lacks is a box.** Output is decoded as UTF-8 (a sequence may be split
  between two reads; anything that is not UTF-8 gives one box and never swallows the byte after it) and a
  cell holds a code point, so copy gives back the same text and paste passes UTF-8 through unchanged.
  What the font cannot draw is shown as a box, two cells wide for a wide character. The Terminal asks one
  function (`has_glyph` in `terminal.rs`, on `gfx::has_glyph`); the font has Latin with accents, arrows,
  a few marks, and the box drawing and block characters U+2500 to U+259F, which fill their cell so that
  lines and blocks join across cells and rows.
  East Asian wide characters and emoji take two cells, so columns stay aligned; combining marks and
  zero-width characters take none and are not shown. The widths are the shell's (`utf8_width()` in
  `sdk/lib/utf8.c`), so its line editor and the Terminal always count the same. Typed non-ASCII characters are not sent.
* **Selection is basic**: no double-click word selection, and dragging past the top or bottom edge does
  not scroll. Pasting several lines runs them, as in any terminal.
* **Not supported, for full-screen programs**: mouse reporting (modes 1000, 1002, 1006), origin mode (6),
  tab stops that are set and cleared, focus reports (1004) and the window title (OSC strings are skipped).
  The ssh client announces the terminal as `xterm-256color`: what such a description uses and is missing
  here, besides these, is the exact colors past the first 16 (they are reduced to the 16).
* **256 colors and true color are reduced to the theme's 16.** The design palette is the only source of
  colors, so a color of a larger palette becomes the nearest of the 16 slots by hue and lightness (not by
  the values of a theme: a change of theme recolors such text like any other). Two different colors that
  fall on the same slot as text and background would hide the text: it is then drawn in the default
  color. Bright colors look like the normal ones, except bright black text.
* **Resize** keeps the text up to the cursor line; what a full-screen program drew below the cursor is
  dropped, and the program is not told (no SIGWINCH). The window can be dragged to any size from 20 x 4 cells up: the grid follows,
  long lines are wrapped again and the pty gets the new size. The shell's line editor reads the width when
  it prints its prompt, so a line typed after a resize, before the next prompt, can be redrawn wrongly.
* **Polling.** The app waits for window events with a timeout and then looks for session output, because
  no call waits for both. The timeout is 8 ms while keys or output flow and grows in steps (40, 100 ms) to
  250 ms after a quiet second; the first event or byte brings it back to 8 ms. An idle Terminal so wakes
  4 times a second, and output that nothing prompted can appear up to 250 ms late; echo of typed keys is
  immediate, because a window event ends the wait. **Planned:** one `ppoll()` over the window's descriptor and
  the pty, which removes the timeout; the call exists, the Terminal does not use it yet.
* **Tab titles**: the shell does not set one yet, so tabs are numbered and do not show the directory as
  the design's picture does.
* **Typing ahead while a command runs** is read by that command, not kept for the shell. This is how the
  shell works on every terminal.
* At most 4 sessions at once in all Terminal windows together (`PTY_MAX`).
