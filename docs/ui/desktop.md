# Desktop: icons, shortcuts, wallpaper

The desktop shows the files of `<home>/Desktop` as icons on a grid, over a picture or a flat colour.

**State:** the program `desktop` shows the icons and works on them, over one of the built-in wallpapers or a
flat colour or a picture file of the user, makes and opens shortcuts, and takes and gives files by drag and
drop.

Code: `rust/c3apps/src/apps/desktop/` (the program), `rust/c3apps/src/desktop/` (cells, saved places,
shortcut files, built-in pictures, placing a picture: no screen needed, host tests in `tools/test-desktop.sh`;
`choice.rs` there holds the wallpaper settings and `own.rs` the user's own picture).

## The program

- A system program in a window at the bottom level (`WIN_F_BOTTOM`, [gui.md](../graphics/gui.md)): under every window,
  no frame, no cell in the bar, focused only by a click. Its pixels are the window's buffer and a back buffer,
  `width * height * 4` bytes each. The window is the whole screen: the top 24 rows lie under the top bar and
  hold only the wallpaper; icons, menus, the rename field and questions stay below it.
- Every graphical session starts it (`gui/session.c`); it is not in `session.autostart`. When its window goes
  away while somebody is signed in it is started again, at most 3 times a minute.
- It shows Trash and the files of `<home>/Desktop`; hidden files are left out. The folder is read again every
  2 seconds (there is no notice when a file changes) and with F5. A folder that cannot be read shows Trash
  alone.
- Places are saved in `<home>/.desktop-positions`, in the format below.
- Settings: the `desktop.*` keys ([settings.md](../system/settings.md)).

| Action | Pointer | Keys |
|---|---|---|
| Select | click, Ctrl or Shift click, a rectangle from the empty desktop | arrows, with Shift; Ctrl+A |
| Open (folder: Files, file: its app, shortcut: its target, Trash: Files on `<home>/.trash/files`) | double click | Enter |
| Move icons | drag | |
| Move or copy files (below, "Drag and drop") | drag onto a folder, Trash, the desktop or a window | |
| Rename | menu | F2 |
| Copy, cut, paste (with Files) | menu | Ctrl+C, Ctrl+X, Ctrl+V |
| Move to Trash | menu | Del |
| Delete for good, after a question | | Shift+Del |
| New folder, shortcut, text or Markdown file | menu "New" | Ctrl+Shift+N (folder) |
| Shortcut to a file or folder of the desktop | menu "Create shortcut" | |

The menu of the empty desktop also has "View" (icon size, "Show icons"), "Sort by" (name, type, size: Trash
first, then folders, then files), "Open in Terminal" and "Change wallpaper..." (opens the Appearance page of
System Settings). When the Trash cannot take an item because of its volume, the desktop asks before
deleting it. A paste that takes long shows its progress with a Cancel button; unlike Files it has no window of
its own, and the desktop answers nothing else meanwhile.

## Drag and drop

The icons are a source and the desktop a target of the toolkit's [drag and drop](ui-guide.md#drag-and-drop), in
`apps/desktop/drag.rs`. The display server draws what is dragged (icon, name or number of items, a word); the
dragged icons stay where they are, at 55 %, until the drag ends. A drag starts like any other: the button held
and the pointer moved 4 px.

| Dropped on | What happens |
|---|---|
| A folder icon | The files move into it; from another drive they are copied. Ctrl copies, Shift moves |
| Trash | The files move to the Trash, never deleted: what a drive's Trash does not take stays, and a window says so |
| Empty desktop, the desktop's own icons | The icons move there (free places, as many cells as the pointer went) |
| Empty desktop, the desktop's own icons with Ctrl | A second one of each, at that place |
| Empty desktop, files from elsewhere | They move or are copied to the desktop folder, and stand at that place |
| A window that takes files (Files, the Editor) | As that window decides |

- What a drop on a folder does is `drag_rules::verdict`, the rule Files uses: a folder is refused onto itself
  and into its own subfolder, and files onto the folder they are in, unless Ctrl asks for copies. A shortcut is
  a file, so it is no target.
- Trash alone can only be moved about on the desktop. Selected together with files it moves with them there;
  on a folder, Trash or a window only the files go.
- A drag that stays 0.8 s on a folder opens it in Files, and can go on into that window.
- The folder or Trash under the pointer has the hover colour and a 1 px accent ring; over the empty desktop
  the desktop has the ring, unless only icons are moved about. Nothing is animated.
- Files are moved and copied by the queue of Files' pastes (`transfers.rs`), in slices between the frames,
  with the same "Copying" or "Moving" window, the same question for a taken name and the same Stop. Signing out
  and shutting down wait for it ([lifecycle.md](lifecycle.md)). The desktop's window goes on taking input
  meanwhile; the copy waits while the desktop has a question of its own open.
- A folder that is renamed, moved or put in the Trash from the desktop takes its pins in Files' sidebar along.
- Escape ends a drag without doing anything, and so does locking the screen.

## Cost

Measured at 1920 x 1080 in QEMU on an emulated core (no hardware acceleration), 21 icons:

| What | Whole frame drawn | Only what changed (now) |
|---|---|---|
| Memory of the process with its window | 15.5 MB | 15.5 MB |
| Processor time, idle for 30 s | 0.13 s | 0.12 s |
| 100 pointer moves over the icons | 2.4 s | 0.21 s |
| One drag of 40 steps | 2.7 s | 0.64 s |
| 20 clicks | 4.6 s | 0.17 s |

The desktop asks the toolkit to redraw only the area whose drawing commands changed
(`Ui::redraw_changed_only`, [ui-guide.md](ui-guide.md)).

These figures were measured on a flat colour; the wallpaper's cost is not measured.

A question is a window of 360 x 120 in the middle of the desktop, with no icon in the top bar. Since no icon
could bring it back, its minimise button does nothing; a window opened meanwhile can cover it.

## Wallpaper

The screen's logical size changes with the [interface size](../graphics/ui-scale.md); the desktop then lays its icons on
the new grid and places the picture again (`Desk::follow_screen`).

Four pictures are built in: Hills (the default, with the cat), Sea, Peaks and Moss. Each is a list of flat
shapes (discs, lines of land, the outline of the cat in curves) with a light and a dark colour per shape, in `pictures.rs`, after the
design's drawings; they follow the theme. There are no image files: `pictures::Painter` computes the rows the
toolkit asks for (`Surface::paint`), so only what is redrawn is computed, and besides the shapes it keeps one
height per column and piece of land.

System Settings, Appearance, "Desktop" has the choices; each applies at once, for the signed-in user:

- **The pictures:** "None" (the theme's desktop colour) and the four. The line "Picture" names the chosen one.
  Its "Choose..." button opens the shared file chooser, which lists pictures and starts in Documents; the
  chosen file is taken as a picture of the user's own (below). When it cannot be used, a dialog says why.
- **Position:** `Fill` covers the screen and cuts off what sticks out, `Fit` shows the whole picture with the
  desktop colour around it, `Centre` does not scale (the built-in shapes are written for 1280 x 800).
- **Show icons** and **Icon size**, the same as in the desktop's "View" menu.

The picture is placed on the whole screen and drawn on all of it, behind the top bar too. The login screen
keeps its flat colour.

**A picture of the user's own:** "Choose..." in System Settings, "Set as wallpaper" in the menu of a picture
file on the desktop, or, for other apps, `crate::desktop::set_wallpaper(path)`. PNG, JPEG, GIF (its first frame) and BMP, at most 32 MB
and, but for JPEG, no more pixels than a twelfth of the memory that may be used ([images.md](../apps/images.md)). The
system keeps its own copy in `<home>/.wallpaper`, so the file may be moved or deleted afterwards. Position
applies as above; transparent parts show the desktop colour. Choosing another picture in System
Settings leaves the copy, but Settings cannot choose it again.

The desktop decodes the copy itself, with `c3pixel`, and keeps only the pixels that show (up to 4 bytes per
pixel of the screen); it does so again when the choice or the theme changes, and answers nothing meanwhile.
The design has a helper process without permissions do the decoding; there is none for pictures yet, so a
defect in a decoder would run with the desktop's rights (**Planned**). `c3pixel`, `archive` and `miniz_oxide`
forbid `unsafe` and hold no C, so a damaged file can end the desktop (a panic, or memory running out) but
cannot write outside its buffers.

What is checked before memory is requested:

| Limit | Value | Where |
|---|---|---|
| File size | 32 MB, and a quarter of the memory that may be used | `own::read` |
| Longest side | 16384 pixels | `c3pixel::picture::Limits` |
| Pixels | 64,000,000; for PNG, GIF and BMP also a twelfth of the memory | `Limits`, `own::read` |
| Memory that may be used | three quarters of what is free, at most 192 MB | `picture_file::budget` |

A JPEG has no memory limit of its own: it is decoded at a fraction of its size where the screen allows it,
and an allocation that fails ends the decoding.

The first built-in picture stands in when the copy cannot be shown. A file `<home>/.wallpaper.decoding` exists
while the desktop reads and decodes it: if the desktop ended then, the next one does not try again until
another picture is taken. That also holds when something else ended the desktop at that moment.

A file opens as it does in Files: with the app for its type or the one the user chose
([rust/c3apps/src/assoc.rs](../../rust/c3apps/src/assoc.rs); an archive is extracted beside itself). A file that
no app opens is told in a window.

## Shortcuts

"New > Shortcut..." asks what the shortcut opens (an app: the system's apps of the start menu and installed
ones; or a file or folder by its path) and its name. "Create shortcut" in the menu of a file or folder makes
one beside it, under the nearest free name.

A shortcut to an app shows the app's icon, one to a file or folder the icon of its kind, both with an arrow in
the lower left corner. Opening starts the app, or opens a folder in Files and a file as above.
The target is always a separate argument. A shortcut whose app or target is gone asks to move it to Trash.
"Show original" opens Files on the folder the target is in. The menu of a shortcut has Open, Show original,
Rename and Move to Trash; Ctrl+C and Ctrl+X copy and move the shortcut file itself.

## Shortcut files

A shortcut is a file named `<name>.shortcut`. The ending is not shown. Its content is UTF-8 text, at most
1200 bytes:

```
shortcut 1
app=terminal
```

or

```
shortcut 1
path=/home/meo/Documents
```

- The first line is the format's name and version. A file with another version is not opened.
- Exactly one target. `app` is an app id (`a-z`, `0-9`, `-`, 1 to 31 bytes). `path` is absolute, at most
  1023 bytes, without control characters and without `.` or `..` parts.
- Lines with other keys are skipped, so a later version can add some.
- The Editor was called TextEdit: `app=textedit` in a shortcut made then is read as `app=editor`. The file is
  not rewritten, and its name (which is what the desktop shows) stays.
- **A shortcut never holds a command line**, and none may be added to the format. An app with access to the
  Desktop folder can create files there; with a command line, one click on such a file would run anything as
  the user. Whoever opens a shortcut passes the target as a separate argument, never inside a command string.
- `shortcut::parse` returns nothing for an invalid file. It does not check that the target exists.

## Icon positions

`positions::Positions` keeps a cell per file name. As text, one line per file, sorted by name:

```
positions 1
0 0 notes.md
3 4 my file.txt
```

The numbers are column and row from the top left, from 0 to 999. The name is the rest of the line. Lines that
make no sense are skipped, and at most 1000 positions are kept. A name with a line break is not remembered.

Rules, all in `positions.rs`:

- New items take the first free cell, column by column from the left.
- A stored cell outside today's grid (smaller screen, larger icons) is kept, and the item is shown in a free
  cell until its own fits again.
- Dropped items move by the same number of cells. A taken cell gives the nearest free one. A drop stores the
  cell of every visible item, so nothing else moves later.
- Two items never share a cell. When every cell is taken, the remaining items are not placed.

## Icon sizes

| Size | Tile | Drawing | Cell | Characters per line |
|---|---|---|---|---|
| Small (default) | 32 | 20 | 80 x 80 | 10 |
| Normal | 48 | 28 | 96 x 96 | 13 |
| Large | 64 | 36 | 112 x 112 | 15 |

Pixels, except the last column. The grid has 4 px of free space around it. Constants: `grid.rs`.

## Placing a picture

`wallpaper::place` says which size a picture is scaled to and which part of it shows where:

- `Fill` covers the screen and cuts off what sticks out equally on both sides. `Fit` shows the whole picture
  with background colour beside it. `Centre` does not scale.

`c3pixel::resample` computes that part.

## Against the design

Compared at 1280 x 800, light and dark (`DesktopLight`, `DesktopItemsLight` and their dark forms). Tiles,
drawings, name plates, selection, the menus and the question window stand where the boards put them. What
differs:

- Text and drawing edges are smoothed differently by the system and by the browser that renders the boards; a
  name can stand one pixel to the side of the board's.
- The boards' menu example shows the "New" submenu 25 px lower than its row and 200 px wide. The shared menu
  widget opens a submenu level with its row, 184 px wide.
- The "New shortcut" window has its path typed in; there is no file chooser.
- The "Copying" window has a maximize button, which Files' has not.
- Not built: "Add to desktop" in the start menu, and these rows of
  the item menus: "Open with...", "Compress", "Empty Trash".

## Planned

- Decoding the user's picture in a helper process.
- "Add to desktop" on an app of the start menu.
- "Info" in the File menu, once Files has its Info window.

## The dock and the desktop's menus

Icons keep off a [dock](dock.md) that does not always hide: the grid starts beside it. While no window has the
keyboard the top bar shows the desktop's menus: File (New folder, New shortcut..., New text file, New Markdown file,
Open in Terminal; the bar has no submenus, so there is no "New" row with them under it) and View (the three icon
sizes, sorting by name, type or size, and "Show icons"). The rest of what the desktop does is in its right-click
menu and on its keys.
