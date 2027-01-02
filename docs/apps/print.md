# Printing: the Print dialog and "Save as PDF"

One **Print** dialog for every app, in the crate `rust/printkit`. The only destination today is "Save as PDF". Apps
that print: **PDF** (Print, Ctrl+P), **Photos** (the picture's menu, Ctrl+P), **Notes** (File, Print, Ctrl+P) and
**Editor** (File, Print, Ctrl+P). ARM64 only, as the dialog's "Save as" is the file chooser, a program of its own.

**Planned:** real printers as further destinations; keeping the text of a printed PDF document as text.

## For an app

An app prints pictures of pages or plain text.

```rust
struct Pages { /* the document */ }
impl printkit::Source for Pages { /* name, pages, size, render */ }

printkit::dialog::print(ui, "My app", &mut Pages { });   // returns when the dialog is closed
```

`Source::size` is in hundredths of a point (1/7200 inch); `render` returns a whole page at the asked number of
pixels. The dialog asks for small pictures for its preview and for large ones while it saves, one sheet in each
frame.

For text the dialog does the layout:

```rust
struct File { /* the text */ }
impl printkit::text::Lines for File { /* name, count, line, and if it likes folder, current, selection */ }

let options = printkit::text::Options { line_numbers: true, tab_width: 4, bold_first: false };
printkit::dialog::print_text(ui, "My app", &mut File { }, options);
```

| `Lines` | |
|---|---|
| `name` | the file's name: header, title of the PDF file, suggested file name |
| `folder` | where "Save as" starts; empty (the default) for Documents |
| `count`, `line(index, out, runs)` | the lines, one at a time, without line breaks; `runs` give colours (0x00RRGGBB) to byte ranges of the line, the rest is black |
| `current` | the line of the caret, for "Current" pages |
| `selection` | first and last selected line, when "Selection" is to be offered |

The colours should be those of the light theme: the paper is white. The dialog reads every line once when the
paper, the margins, the size or the choice of lines changes, to find where the pages start, and then only the
lines of the pages it shows or saves. It keeps no copy of the text.

### While the dialog is open

`print` and `print_text` return when the dialog is closed; until then the app draws no frame and its timers
wait, so the text cannot change under the dialog. What the system sends the app's window meanwhile is not lost:

| Event | What happens |
|---|---|
| Close, sign out, shut down, restart | the dialog closes; the app gets `close_requested` in its next frame |
| The app is started again with a file | delivered (`open_requested`) after the dialog closes |
| Theme change | the dialog redraws at once, the app's window after the dialog closes |
| Minimise | the dialog is minimised and raised with its window |

The toolkit's `Ui::run_over_yielding` does this; the PDF viewer's questions use it too.

```mermaid
classDiagram
    class Source {
        <<trait>>
        name() str
        pages() usize
        current() usize
        folder() String
        size(page) (u32, u32)
        render(page, width, height) pixels
    }
    class dialog {
        print(over, app, source)
    }
    class Setup {
        paper, margins, scale, pages per sheet
        store() load()
        selection() cells() place()
    }
    class compose {
        sheet(setup, source, pages, index, dpi) Sheet
    }
    class pdf_Writer {
        new(info, password, random)
        page(size, jpeg, pixels)
        finish() bytes
    }
    dialog --> Source
    dialog --> Setup
    dialog --> compose : preview and file
    dialog --> TextDoc : text
    TextDoc --> Lines : line
    TextDoc --> compose : header, sheet
    TextDoc --> pdf_Writer : text_page
    dialog --> pdf_Writer : Save
    compose --> Source : render
    Source <|.. PDF_viewer
    Source <|.. Photos
    class Lines {
        <<trait>>
        name() count() line(index)
    }
    Lines <|.. Notes
```

```mermaid
sequenceDiagram
    participant A as App
    participant D as Print dialog (in the app's process)
    participant C as filechooser
    A->>D: print(ui, source)
    loop every change
        D->>A: render(page, small)
    end
    D->>C: Save...: choose_save_over the app's window
    C-->>D: path
    loop one sheet per frame
        D->>A: render(page, large)
        D->>D: compose, JPEG, add page
    end
    D->>D: fs::save (all at once)
    D-->>A: closed
```

The dialog is a question window over the app's window. The display server lets no window of another program
stand over a question, so the file chooser stands over the app's window too, above the dialog
([gui.md](../graphics/gui.md#a-window-over-another-programs-window)).

## Choices

| Choice | Values |
|---|---|
| Pages | All, Current, Range ("1-3, 5"), and Selection for text with selected lines. Hidden for a document of one page without a selection |
| Include | All, Odd, Even (by page number; only for more than one page) |
| Paper | A4, A5, A3, Letter, Legal, Custom (50 to 600 mm a side) |
| Orientation, Colour | Portrait or Landscape; Colour or Black and white |
| Layout: Margins | None, Narrow (6 mm), Normal (15 mm), Custom (top, bottom, left, right: 0 to 100 mm) |
| Layout: Scale (pictures) | Fit, Actual, Percent (10 to 400); several pages on a sheet are always fitted |
| Layout: Pages per sheet (pictures) | 1, 2, 4, 6, 9 |
| Layout: Font size (text) | 8 to 12 points |
| Header and footer | Title (top left), Date (top right), Page number (bottom centre); for text also Line numbers |
| PDF | Title, Author, Image quality (pictures: 96, 150 or 200 pixels per inch), Password |

Text starts with Normal margins, a size of 10 points, the title and the page number; pictures with no margins and
no header. The choices are kept for the next time, in `~/.printdialog` for pictures and `~/.printdialog-text` for
text, written when a file is saved. The range, the title, the author and the password are not kept, and whether
line numbers start on is the app's choice.

## Text on the page

The font is JetBrains Mono. A row holds as many columns as fit between the margins; a longer line breaks after a
space, or anywhere when a word is longer than a row. Tabs go to the next stop. A character the font does not have
(Chinese, Japanese, emoji) prints as `?`. The font has the characters of the screen's fonts, Vietnamese among
them, and the combining marks of decomposed text (which the small preview leaves out).

| Limit | Value |
|---|---|
| Pages of text in one file | 4096; a longer text is printed in ranges |
| Columns of one line | 1,048,576; the rest is marked `[line cut]` |

## The file

`printkit::pdf` writes PDF 1.7.

- **Pictures** (the PDF viewer, Photos): every sheet is one JPEG picture. So the text of a printed PDF document
  **can't be selected or searched** in the result. Keeping it would mean copying the pages of the document
  instead of drawing them: the render helper would have to hand over their objects (the crate `hayro-write` does
  such copying), and the writer would have to merge them, encrypted when there is a password.
- **Text** (`printkit::text`): real text that can be selected and searched, in an embedded subset of the font,
  with a map back to characters (`ToUnicode`). The content of the pages and the font are compressed. Heavy text
  (a note's title) is the same font filled and outlined.

The font is `third_party/fonts/JetBrainsMono-Regular-print.ttf.z` (19 KB, 40 KB unpacked), made by
`tools/genprintfont.py` and built into the programs that print text. `printkit::ttf` cuts it down again to the
glyphs one file uses, which adds a few KB to the file.

With a password the file is protected with AES-256 (revision 6 of the standard security handler, ISO 32000-2).
The AES and SHA-2 code is that of the crates `aes` and `sha2` ([third-party-notes.md](../project/third-party-notes.md));
salts, keys and initialisation vectors come from the system's random generator. The same password is the owner
password, and no permission is withheld.

The file never replaces the printed document by itself: the suggested name of a printed `x.pdf` is
`x (print).pdf`.

## Tests

| Test | What |
|---|---|
| `cargo test --manifest-path rust/printkit/Cargo.toml` | ranges, sheet layout, composing, wrapping and page breaks of text, the font subset, the structure of the file |
| `python3 tools/print-test.py` | reads a file with a picture page and a text page back with the PDF viewer's renderer, with and without a password |
| `tests/cases/34_pdf.py` | the dialog on the system, saving with a password and opening the result, printing a note, a theme change, minimise and sign-out while it is open |
