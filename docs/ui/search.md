# Quick search

A small box, opened by a global shortcut, that finds apps, settings pages and files by name.

## Behaviour

| Key | Effect |
|---|---|
| Leader+Space (fallback: Ctrl+Alt+Space) | Open the box; the same shortcut closes it |
| Up, Down | Move the selection |
| Enter or click | Open the selected app, settings page, file or folder |
| Ctrl+Enter or Leader+Enter | On a file or folder: open the folder that holds it in Files |
| Esc, a press outside, or losing the keyboard | Close |

- The shortcut does nothing while the screen is locked, nobody is signed in or a question of the system (a
  permission prompt, the password question) is up. Locking closes the box.
- Apps are those of "All apps", installed packages included. Settings pages are those of System Settings.
- Files come from the signed-in user's home folder only. The box runs as that user, so the kernel's
  permission checks apply. Hidden entries (names starting with a dot) are skipped, and links are not followed.
- Matching ignores case and accents. Every typed word has to occur in the name, in any order.
- Order: apps, settings pages, then files; at most 8 rows, and files keep at least 4 of them when enough match.
  Within a group: the whole name, then the start of the name, the start of a word, inside a word; then
  files nearer to the home folder, then shorter names.
- A file opens in the app Files would open it with ([rust/c3apps/src/assoc.rs](../../rust/c3apps/src/assoc.rs));
  when no app opens it, its folder is shown.

## Box

480 pixels wide, centred, its top at 144 pixels, a 1 pixel accent border and square corners: a
`WIN_F_OVERLAY` window ([gui.md](../graphics/gui.md#windows-with-options)). It shows the text field alone until something
is typed, then 24 pixel rows with a line between apps, settings pages and files. The right column names
"Settings" or the folder of a file, with `~` for the home folder. "No results" appears only when every folder
has been read.

## No index, no background service

The home folder is scanned when the box opens, level by level, at most 8 ms in a frame so that typing is not
held up, and the names are dropped when the box closes. Nothing runs or is stored while the box is closed. A
persistent index would need a way to learn about file changes, which the VFS does not have, and would cost
memory all the time.

Limits while the box is open: 100,000 entries, 3 MiB of names, 16 folder levels (`Limits::default`). Beyond
them, the deepest files are not searchable.

## Search in Files

The search box of a Files window ([ui-guide.md](ui-guide.md#11-files-and-editor)) uses the same matching and the
same walk as quick search, below the folder shown: level by level, a slice of 8 ms in every frame
(`Finder` in `rust/searchcore`, `apps/explorer_search.rs`). It has no index either: each new text searches
again, and the names are dropped when the walk ends. It gives at most 1000 matches and keeps to the limits
above. Hidden entries are searched only while Files shows them. Links are listed and not followed. The walk
does not enter other drives, `/proc`, `/dev` or a Trash, and a folder that cannot be read has no entries.
Files that are made while the results are listed by other programs are not added.

## How it is put together

```mermaid
flowchart LR
    K["gui/hotkeys.c: HOTKEY_SEARCH"] --> D["display server: toggle_search()"]
    D -- "starts, asks to close" --> B["program search (WIN_F_OVERLAY)"]
    B -- "win_app_list_at()" --> D
    B --> C["rust/searchcore: index, matching, ranking"]
    C --> T["rust/textfold"]
    B -- "launch" --> A["apps, System Settings, Files"]
```

| Path | Holds |
|---|---|
| `rust/c3apps/src/bin/search/` | The program: the box, the folder reader, opening a result. An [app folder](../development/app-layout.md) marked `hidden`, so no list shows it |
| `gui/compositor.c` | The shortcut, closing (press outside, lock) and `win_app_list_at()`, the list of "All apps" for system programs |
| `rust/searchcore` | Name index, step-by-step scan behind the `Folders` trait, matching, ranking, rows and height of the box; `Finder` for Files |
| `rust/textfold` | Folding away case and accents, for any crate that sorts or searches text |

Tests: `tools/test-search.sh` (the two crates, on the host) and `tests/run.sh 42_search` (in QEMU).

Not on amd64 yet: app folders are not built there.

## Measurements (cloud x86-64 machine, not MeoOS)

Block reads to walk a whole generated tree on a freshly mounted SenFS volume (20 files per folder, names only,
2 MiB node cache):

| Files | Folders | Blocks of 4 KiB read |
|---|---|---|
| 10,000 | 520 | 617 (2.4 MiB) |
| 100,000 | 5,200 | 6,168 (24 MiB) |

Index size is 12 bytes per entry plus the names: about 0.35 MiB for 10,000 files.

Matching one query over all names (`cargo run --release --example measure -- <files>` in `rust/searchcore`):
about 1 ms at 10,000 files, about 12 ms at 100,000.

Not measured: the time to walk a large home folder on MeoOS itself (disk latency, VFS permission checks).
