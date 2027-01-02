# Archiver

Read this when you change the Archiver app, or make another program open, extract or compress archives.

The Archiver (`/system/apps/archiver`) shows what is in a `.zip`, `.tar`, `.gz`, `.tgz` or `.tar.gz` file, extracts
it, and compresses files into a zip file. All format code is in the library `rust/archive`
([archives.md](archives.md)). Its look follows the Archiver board of the design
([design-system.md](../ui/design-system.md)).

## Command lines

This is the interface for other programs; the paths are absolute.

| Command | Does |
|---|---|
| `archiver <archive>` | opens a window with the contents |
| `archiver extract <archive>` | extracts beside the archive, then ends (a double-click) |
| `archiver compress <path>...` | writes `<name>.zip` for one item, `Archive.zip` for several, in their folder, then ends |

* `extract` and `compress` show no window when the job takes less than a second; a longer one gets a window with
  its name, `n of m`, a bar and **Cancel**. Cancel, Esc and closing the window remove what was written; the
  result of a job that has already finished stays.
* A message is shown only when the user has to know something: the job failed, or entries were left out.
* The items given to `compress` must lie in one folder.
* Exit status: 0 success, 1 failure, something left out or cancelled by an error, 2 wrong usage.

## What it does with the files

* **Extraction** is `Place::Tidy` of the library: one top item appears as it is, several together in a folder named
  after the archive, a taken name gets a number. After an error or Cancel nothing is left.
* **A new archive** never replaces a file: a taken name gets a number.
* **Extract** in the window takes the selected rows of the folder shown; **Extract all** takes everything. Both
  write beside the archive.
* **System folders** are never extracted into ([archive-commands.md](../system/archive-commands.md#safety) has the list).
* **Leftovers.** A job that was killed leaves `.extract-<pid>` or `.compress-<pid>`. Before a job the Archiver
  removes those in its folder whose process no longer runs.
* **Who may start it.** A process that is not a system app may not. The kernel already lets such an app start
  another program only by name, without arguments ([sandbox-design.md](../security/sandbox-design.md)).

## Window

Toolbar: up, the path (`photos.zip/folder`; a folder may be typed), Extract, Extract all. Table: name, size,
time; a double-click or Enter opens a folder, Backspace goes up, Ctrl and Shift select several rows. Status bar:
number of items and of selected ones with their size, and the size of the archive. At most 100,000 entries are
listed; entries that could not be extracted (links, unsafe names) are not shown.

## Code

| File in `rust/c3apps/src/apps/archiver/` | Contents |
|---|---|
| `mod.rs` | command lines, who may start it, running a job |
| `job.rs` | an extraction or compression in slices, the messages, leftovers |
| `window.rs` | the progress and the message window |
| `browse.rs` | the window with the contents |
| `listing.rs` | rows of a folder, names and times as text; tested on a host |

The work is done in slices from the frame loop, so the windows stay responsive without a thread. Listing is done
the same way, so a large archive fills in after the window opened.

## Not there yet

Passwords, opening a file from inside an archive, adding to an existing archive, and other formats than zip for
new archives. The entries in Files are not part of the Archiver.

## Tests

| Command | Checks |
|---|---|
| `tools/arctool-test.sh` | the rows of a folder and the texts, on a host |
| `tests/run.sh 15_archiver` | both command lines, messages, leftovers, browsing, extracting, Cancel, in QEMU |
