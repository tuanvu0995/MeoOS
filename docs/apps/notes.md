# Notes and Sticky Notes

**Notes** is a notebook: folders on the left, a list of notes, a plain Markdown editor. **Sticky Notes** puts
small notes on the desktop. Both keep their data in one place, the *note store*, so Notes can list, search and
edit the sticky notes too. The store is the library `notestore` in `rust/c3apps/src/notestore/`; the apps are
in `rust/c3apps/src/apps/notes.rs` and `sticky.rs`.

**State of the apps:** built into the arm64 image and exercised in QEMU (see [What was checked](#what-was-checked));
built on amd64 before the last rebase, not run there.

The store is a directory of ordinary files. There is no database and no index: anything that can read a file
(the shell, `scp`, Files, Editor) can read a note.

## The Notes app

Command `notes`, in the Start menu under "All apps". One window, 720 x 460:

- **Toolbar:** four icon buttons (new note, also Ctrl+N; new folder; open as sticky; delete) and a 180 px search
  field with a cross inside that clears it. In the trash the four give way to Restore and Empty Trash (which asks
  first).
- **Sidebar:** All notes, the folders, a line, Sticky, Trash, each with a colored tile and its number of notes.
- **List:** two lines per note, title and preview, with a line under each.
- **Editor:** the raw Markdown with soft word wrap, the first line in bold.
- **Search:** what was searched for is marked in yellow in the list and in the open note, and the caret goes to the
  first match of the note that is opened.
- **Status bar:** number of notes (or "found"), and "Saved", "Read-only" or an error.

**Print** (File menu, Ctrl+P) opens the [Print dialog](print.md) for the open note: its raw text, the first line
heavier, and the selected lines alone if wanted.

There is no Save command. A note is written a second after the last change and at once when another note or
folder is chosen, the window loses the focus or is closed. When the window gets the focus back, the list is read
again, and the open note too if it changed on disk and nothing is unsaved. If it changed on disk and there *is*
unsaved text, the text is saved as a second note.

**Open as sticky** moves a note into `Sticky/` under a sticky name (`Store::stick`) and starts
`stickynotes --open <name>`. "Move to Notes" in the sticky's menu brings it back, to the root.

## The Sticky Notes app

Command `stickynotes`. A window without a title bar and without a chip of its own (`WIN_F_FRAMELESS`,
`WIN_F_NO_CHIP`), with rounded corners and a 16 px strip in a darker shade of the paper. The sticky that has the
focus shows the strip's buttons: new (plus, at the left), options (three dots) and close (at the right). The strip
drags the window.

The options are a menu in a window of its own (`Menu` in `sticky.rs`, `WIN_F_POPUP`), 168 wide, under the three
dots, which closes when it loses the focus: the six paper colors (the accents yellow, pink, teal, green, blue and a red, `#D9828A`; text
`#2B303B` in both themes) with a check mark on the current one, "Size" S 160x120, M 200x160, L 260x220, a line,
"Move to Notes" and "Move to Trash".

| Command | Effect |
|---|---|
| `stickynotes` | shows the open sticky, or a new one |
| `stickynotes --open sticky-07.md` | shows that one |
| `stickynotes --restore` | shows the open one without taking the focus; nothing when none is open |

Closing with `×` hides the sticky (the file stays). A close request from the system saves and leaves the sticky
marked open, so that it is restored.

**After signing in.** When a sticky is on screen the app adds `stickynotes` to the user's login items
(`<home>/.login-items`, [login-lock.md](../ui/login-lock.md#login-items)), and the next sign-in runs
`stickynotes --restore`. The entry is removed only when the person leaves no sticky open: `×` on the last one, or
"Move to Notes" / "Move to Trash" on it. Signing out, restarting and powering off are close requests (or end the
process), so they keep it. If the last open sticky disappears in another way (its note is deleted from Notes), the
entry stays and `--restore` exits without showing anything. An app cannot yet tell a close request of a person
from one of the system: no sticky window has a chip, and one closed that way stays marked open.

**Up to 7 stickies at once** (`MAX_OPEN`: the 8 windows one app may have, less one kept for the menu). One process with one window per sticky,
asleep in one wait for all of them ([`win_wait_any`](../graphics/gui.md#waiting-on-several-windows)). Opening one more hides
the one opened longest ago. **One process:** a new `stickynotes` ends a running one (found in `/proc/tasks`) and takes
its place; the running one has saved when it lost the focus.

A close request from the system (`WIN_EV_CLOSE`) saves and ends the program, but no source of one exists yet for a
window without a title bar.

The window state is `<home>/.appdata/sticky-notes/windows.conf`, one line per sticky, written through a
temporary file and a rename: `sticky-01.md x=40 y=60 size=M color=yellow open=1 pinned=0`. `pinned` is kept for
a window level that does not exist yet; there is no "Pin on Top".

The code that draws nothing (when to save, the state file) is in `rust/c3apps/src/notestate/`.

## On-disk layout

The root is `<home>/Notes/` (for example `/home/<user>/Notes`). The caller passes the path; the library does
not know where home is.

```
Notes/
  Shopping.md             a note in the root ("no folder")
  Shopping 2.md           a second note with the same title
  Work/                   a folder: a directory, one level deep only
    Report.md
  Sticky/                 reserved: the notes of the Sticky Notes app
    sticky-01.md
  .trash/                 reserved: deleted notes
    Report.md
    .Report.md.from       where the note came from: "Work/Report.md"
  .Shopping.md.tmp        only while a save is running (or after an interrupted one)
```

- A note is a file `*.md`. Entries whose name starts with a dot, files that do not end in `.md`, and
  directories below the first level are never listed.
- `Sticky` and `.trash` are created when the store is opened. `Sticky` cannot be created, renamed or deleted
  as a folder, and notes are not moved into or out of it.

## File format

A note is UTF-8 Markdown, shown as typed (nothing is rendered). There is no header and no metadata.

- **Title:** the first non-empty line, without leading `#` characters and spaces. A line that is only `#`
  marks counts as empty.
- **Preview:** the next non-empty line, treated the same way, cut to 60 bytes on a character boundary.
- A note without a title is listed under its file name without `.md`.

## File names

The file name of a note comes from its title:

1. Remove `/ \ : * ? " < > |` and control characters; remove leading dots and spaces and trailing spaces.
2. Cut to 40 bytes on a UTF-8 character boundary. If nothing is left, use `Untitled`.
3. Add `.md`. If that name is taken, try ` 2`, ` 3`, ... up to ` 999` before `.md` (`Shopping 2.md`).

When the title changes, the file is renamed by the next save, by the same rules. A file already named
`<title>.md` or `<title> N.md` is not renamed. If the content was written but the rename is not possible (path
too long, no free name), the note keeps its old name and the save still succeeds.

Files in `Sticky/` are never renamed: the Sticky Notes app chooses the names (`sticky-NN.md`) and they stay.

Folder names follow steps 1 and 2; an empty result is an error instead of `Untitled`.

## Safe save

A save writes the whole text to `.<name>.tmp` in the same directory and then renames it over the note. The
file system replaces the target in one step, so an interruption at any point leaves either the old note or the
new one complete, never a half-written one. Opening the store removes leftover `.*.tmp` files in the root, in
every folder and in the trash.

**Current limit:** the VFS has no `fsync` for apps. The step that should force the data to the disk before the
rename is one empty function, `Store::flush` in `notestore/mod.rs`. Until it does something, a power loss
right after a save can lose that save, and the guarantee above depends on the disk writing in order.

## Trash

- Deleting a note moves it to `.trash/`. Its name there is its stem cut to 40 bytes, with the clash rule.
- Before the move, the store writes `.trash/.<name in trash>.from` with the note's old path relative to the
  root: `Work/Report.md`, or `Report.md` for the root. That hidden file is the only record of the origin.
- Restoring moves the note back to that folder under that name (clash rule again). If the folder no longer
  exists, or the record is missing or unusable, the note goes to the root. A folder that was renamed counts
  as gone.
- Emptying the trash removes every file in `.trash/`.
- Deleting a folder moves its notes to the trash and removes the directory. Files that are not notes are not
  touched; the folder then stays and the call returns `NotEmpty`.

## Limits

| Limit | Value | Where |
|---|---|---|
| File or folder name | 255 bytes | `NAME_MAX` (`VNAME_MAX - 1`, `include/vfs.h`) |
| Absolute path | 1023 bytes | `PATH_MAX` (`VPATH_MAX - 1`) |
| Name stem made from a title | 40 bytes | `STEM_MAX` |
| Editable note | 256 KB | `EDIT_MAX` |
| Title in a listing | 80 bytes | `TITLE_MAX` |
| Preview in a listing | 60 bytes | `PREVIEW_MAX` |
| Folder depth | 1 | |

- Nothing is truncated to fit a path. A note must leave room for its temporary file (5 more bytes in the name
  and in the path); otherwise the call returns `PathTooLong`. With a root of at most 16 bytes (`/root/Notes`, the
  folder of user `root`, has 11) every name the store makes fits, in a folder too.
- A note larger than 256 KB is listed with `read_only`, `load` returns its first 256 KB, and `save` refuses
  it (`TooLarge`). A note that is not valid UTF-8 is loaded up to the first bad byte, also `read_only`.
- Memory: a listing reads the first 1024 bytes of each note; a search reads up to 256 KB of one note at a time.
- Search compares characters after `char::to_lowercase`. It does not unify composed and decomposed forms of
  the same letter, and it looks only at the first 256 KB of a note.
- There is no modification time in the file system, so listings are sorted by title without regard to case
  (`sort_hits` is the one place that decides the order).
- There is no lock between the two apps. An app keeps the `Fingerprint` (size and FNV-1a hash of the content)
  it got from `load` and compares it with `fingerprint(path)` before it saves or when it gains focus. If two
  apps save the same note at the same moment, the later save wins.

## The `notestore` API

`use crate::notestore::{Store, KernelFs, ...}`. Notes are named by their absolute path, as returned by the
store; a folder is named by its directory name, and `""` is the root.

| Call | What it does |
|---|---|
| `free_sticky()`, `create_sticky(text)` | the next `Sticky/sticky-NN.md` (lowest free number, up to 99) |
| `stick(path)`, `unstick(path)` | a note becomes a sticky, and back to the root |
| `Store::open(fs, root)` | create the layout if missing, remove stale temporary files |
| `folders()` | folder names, `Sticky` included |
| `list(Some(folder))`, `list(None)` | entries of one folder, or of the root and all folders |
| `search(folder, query)` | `Hit { entry, offset }`: byte offset of the first match in the text |
| `load(path)` | `Note { text, read_only, fingerprint }` |
| `fingerprint(path)` | the fingerprint of the file now; `Fingerprint::of(bytes)` gives it for content in hand |
| `create(folder, text)` | new note, name from the title; returns the path |
| `save(path, text)` | safe save, create if missing, rename on a new title; returns the (new) path |
| `move_note(path, folder)` | move to another folder; returns the new path |
| `trash(path)`, `restore(path)`, `list_trash()`, `empty_trash()` | the trash |
| `create_folder(name)`, `rename_folder(old, new)`, `delete_folder(name)` | folders |
| `title_of(text)`, `title_and_preview(text)`, `file_stem(title)` | the text rules, without a store |

An `Entry` has `path`, `folder`, `name`, `title`, `preview`, `size` and `read_only`. Errors are
`notestore::Error`: `NotFound`, `Exists`, `InvalidName`, `Reserved`, `PathTooLong`, `TooLarge`, `NotEmpty`,
`Io(errno)`. No call panics on bad input.

```rust
use crate::notestore::{Fingerprint, KernelFs, Store, STICKY};

let store = Store::open(KernelFs, "/root/Notes")?;               // the parent folder must exist
let path = store.create("", "# Shopping\nmilk")?;          // /root/Notes/Shopping.md
let note = store.load(&path)?;                             // note.text, note.fingerprint
if store.fingerprint(&path)? != note.fingerprint { /* another app changed it: reload or ask */ }
let path = store.save(&path, "# Groceries\nmilk, eggs")?;  // now .../Groceries.md
let mine = Fingerprint::of(b"# Groceries\nmilk, eggs");    // what the file has after that save
for hit in store.search(None, "eggs")? { /* hit.entry.title, hit.offset */ }
let trashed = store.trash(&path)?;
store.restore(&trashed)?;

// Sticky Notes picks its own file name and saves to it; the name never changes.
store.save(&format!("{}/{STICKY}/sticky-01.md", store.root()), "call the bank")?;
```

File access goes through the trait `Storage` (`read` with a byte limit, `write`, `rename`, `remove`,
`read_dir`, `create_dir`, `stat`). `KernelFs` implements it over `fs.rs`; the tests implement it in memory.

| File | Content |
|---|---|
| `notestore/mod.rs` | `Store` and its operations, limits, `Fingerprint`, `Entry` |
| `notestore/text.rs` | title, preview, file names, case-insensitive search |
| `notestore/storage.rs` | `Storage`, `KernelFs`, `Error` |
| `notestore/tests.rs` | host tests and the in-memory file system |

## Tests

```sh
tools/test-notes.sh
```

Builds `tools/test_notestore.rs` with the host `rustc` and runs it; needs no cross toolchain and no QEMU. The
tests cover names, titles, save and rename, interrupted saves, the trash, folders, listing, search, the size
and path limits, the fingerprint and the sticky names, for `notestate` the save delay and the state file, and for
`loginitems` adding and removing an entry.

The apps have not been run. `KernelFs` was exercised once on ARM64 QEMU with a temporary program that is not in
the tree: create, 50 saves over an existing file, rename by a new title, trash, restore, move into a folder,
and 20 times a hard stop of QEMU while a 60 KB note was being saved in a loop. Each start afterwards found one
whole version of the note and no temporary file. This does not cover a power loss of the host.

## What was checked

On ARM64 QEMU, by hand-driven input and screenshots (no automated test drives the two apps):

- Notes: new note, typing, save after a second and on close, rename by title, soft wrap, new folder, a note in a
  folder, search with the matches marked, delete, trash, restore, empty trash (Enter cancels), content after a
  reboot, "Open as sticky", light and dark.
- Sticky Notes: typing, the six papers, the three sizes, dragging, 7 at once and an eighth hiding the oldest,
  close, `--restore` after a reboot with places, sizes and colors, "Open as sticky" taking over from a running
  `stickynotes`, the options menu (color, size, "Move to Notes", "Move to Trash", closing on a click elsewhere and on
  a second press), light and dark.
- Accounts: the notes, the trash and `windows.conf` are in the home of the signed-in user, not of root, and are
  there again after a restart. A second user starts with no notes and is refused the first one's files.
- With 7 stickies open and nothing happening the process used 0.01 s of processor time in 30 s, and none in 30 s
  with the menu open. The stickies took about 2 MB of pages.

Not checked: `WIN_EV_CLOSE` (nothing sends it to these windows), the same note changed in both apps, a note
over 256 KB, input methods, amd64.

The buttons and sidebar tiles use the design's 10 px glyphs `plus`, `newfolder`, `sticky`, `bin`, `dots` and `close`; the program
name `stickynotes` is also the id of its app icon. There is no "Pin" button (no window level).

## Not built yet

All **Planned**:

- "Pin on Top": needs a window level.
- Renaming and deleting folders in Notes (the store can).
- Sorting by modification time (the file system stores none).
- `fsync` in the VFS, and its call in `Store::flush`.
- A cache of note texts for search (today every search reads the files).
- Deleting a single note from the trash for good.
