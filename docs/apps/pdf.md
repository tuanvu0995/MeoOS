# The PDF viewer

The app **PDF** (`/system/apps/pdf`) shows PDF documents: pages one under another, previous and next page, a
page number to go to, zoom from 10% to 400% and fit to width, and [Print](print.md). It opens `.pdf` files from
Files; a protected file asks for its password. Started without a file it opens a small window that offers **Open...**, the
[file chooser](../ui/ui-guide.md#the-file-chooser-open-and-save-as). ARM64 only, as apps cannot start programs on
amd64 yet.

**Planned:** text search and selection.

A file given at the start that cannot be opened shows only the error, and **OK** ends the program.

## Two programs

| Program | Built from | Rights |
|---|---|---|
| `pdf` | the app folder `rust/c3apps/src/bin/pdf/`: `view.rs` (the window), `layout.rs` (where pages stand), `doc.rs` (the helper) | a system app |
| `pdfrender` | `rust/pdfrender/` | none: started with `Command::no_permissions` |

A PDF file is data that must not be trusted, and a renderer of it is large. So the file is parsed and drawn
only by `pdfrender`, which can compute and use its two pipes and nothing else
([sandbox-design.md, "Restricted processes"](../security/sandbox-design.md#restricted-processes)). The app reads the file
and writes it to the helper; the helper answers with page sizes and then with the pixels of the rectangles it is
asked for. The protocol is `sdk/rust/meokit/src/pdfproto.rs`, compiled into both. A helper that crashes, sends
nothing for 20 seconds or runs past its memory limit is shown as "The file is damaged."

## Limits

| Limit | Value |
|---|---|
| File | 64 MB |
| Pages | 4096 |
| Memory of the helper | 256 MB |
| Drawn squares the app keeps | 24 of 512 x 512 pixels (24 MB at most) |

## The renderer

The helper uses [hayro](https://crates.io/crates/hayro) 0.10.0, with its embedded standard fonts and CJK
character maps: a document that does not carry its own fonts would be blank without them. See
[third-party-notes.md](../project/third-party-notes.md).

hayro needs Rust's `std`, so `pdfrender` is the one program of the system that is not built like the apps: it
is an ordinary static-PIE Linux program for musl ([syscall-design.md, "Programs of other
toolchains"](../kernel/syscall-design.md#programs-of-other-toolchains)), built by `user/user.mk` for
`aarch64-unknown-linux-musl`.

Size of the program: **4.7 MB** (an empty program built the same way is 0.34 MB). Time to draw an A4 page on the
ARM64 computer used for development, outside MeoOS: text 3 ms at 96 dpi and 13 ms at 300 dpi, a scanned page
18 ms and 49 ms. Peak memory there: 8 to 41 MB at 96 dpi, 40 to 127 MB at 300 dpi.

## Tests

| Test | What |
|---|---|
| `python3 tools/pdfrender-test.py` | builds the helper for this computer and talks to it as the app does |
| `tools/test_pdflayout.rs` (`tools/test-input.sh`) | page layout, zoom, paper names |
