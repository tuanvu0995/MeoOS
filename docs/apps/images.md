# Pictures: decoding, editing and saving

Read this when you work on the Photos app, or when a program has to open a picture file (a wallpaper, a
preview, an icon from a file).

Three crates, all `no_std` + `alloc`, without `unsafe`, floating point or panics on bad input, and tested on the
host with `cargo test`:

| Crate | Holds |
|---|---|
| `rust/c3pixel` | pixels and file formats, shared by Photos, Capture, Camera and the desktop |
| `rust/photos-core` | what only the Photos app needs: folder order, zoom and pan, undo, save names |
| `rust/thumbs` | previews made by a helper process, for Files and any program that shows files it did not make |

The window of the Photos app is described in [The Photos app](#the-photos-app).

**Planned:** the helper program around `thumbs::server`, WebP.

## The Photos app

`photos [--edit] [path]`, also in the Start menu. Files and the desktop open pictures in it (the table of
`assoc_rules.rs`). Without a path it shows one button, "Open...", which asks with the
[file chooser](../ui/ui-guide.md#the-file-chooser-open-and-save-as) every app shares; on a kernel without user
processes the path is typed. One Photos runs for each user: opening another picture shows it, with its folder,
in the running window. An edit that is not saved is asked about first ("Save changes to ...?"; Cancel keeps it
and drops the new request). Code: `rust/c3apps/src/apps/photos/` (`viewer`, `editor/`,
`dialogs`, `file`, `canvas`, `lettering`, `start`); it uses `c3pixel`, `photos-core`, `capture-core` and, for PNG,
`archive::ZlibReader`.

**Viewing.** The pictures of the file's folder in the order of `photos_core::folder`. Toolbar: previous, next,
zoom out, the zoom figure, zoom in, fit (on at first), rotate left and right; Edit, Info and Move to Trash at the
right. Status bar: place in the folder, size of the picture and of the file.

| Input | Does |
|---|---|
| Left, Right, Home, End | previous, next, first, last |
| + or =, -, 0, 1, mouse wheel | zoom in, out, fit, 100% |
| drag, double click | move a zoomed picture; switch between fit and 100% |
| E, F2, Delete | edit, rename, move to Trash |
| Ctrl+I | the Info column |
| right click | menu: Edit, Set as wallpaper, Show in Files, Rename, Move to Trash |

Rotating in the viewer changes only what is shown. Editing a turned picture starts with the turn as a change,
so it can be saved.

"Set as wallpaper" gives the file as it is on disk to `crate::desktop::set_wallpaper` ([desktop.md](../ui/desktop.md)),
which keeps a copy of its own; a turn made in the viewer is not part of it.

**Editing.** The first toolbar holds the File menu (Save Ctrl+S, Save as... Ctrl+Shift+S, Cancel Esc), the
tool (Crop, Resize, Draw, Adjust), rotate, flip, undo (Ctrl+Z) and redo (Ctrl+Y or Ctrl+Shift+Z); the second
one the settings of the tool.

* **Crop:** drag the selection or its handles; shapes Free, Original, 1:1, 4:3, 16:9; width and height fields.
* **Resize:** pixels or percent, with or without "Keep proportions".
* **Draw:** pen, line, arrow, rectangle, ellipse, text, pixelate; six paint colors and three widths. Text is
  one line at a time: click, type, Enter (Esc drops it). Its size follows the picture and the width setting.
  Characters beyond ASCII are drawn from a smaller face and look softer.
* **Adjust:** brightness, contrast and color strength. The sliders are previewed on screen and become one
  change when the tool is left or the file is saved.

**Saving.** Save replaces the opened file (through a temporary file, see [Saving](#saving)); it does nothing
when nothing changed. A GIF or BMP is saved with "Save as", as JPEG or PNG. "Save as" never replaces a file
without asking. Leaving with changes that are not saved asks first.

**Speed.** A JPEG is decoded at 1/2, 1/4 or 1/8 of its size when that still covers what the window shows of
it: the size of the whole picture fitted into the window, not of the window. Zooming in or enlarging the
window past the decoded size reads the file again, as large as needed; editing always reads it whole. Each
time a picture is read, Photos prints one line with its sizes and the milliseconds for reading, decoding and
scaling. `c3pixel` is built with `opt-level = 3` in the programs of `rust/c3apps`.

**Limits.** Files up to 64 MB. The app plans with three quarters of the free memory, at most 192 MB: a JPEG
is shown from a smaller decoding, so large photos open on small machines, and a picture is edited up to
(memory planned with) / 16 pixels, at most 12.5 megapixels. Above a limit a dialog says so. An animated GIF
is played while its frames fit; editing takes its first frame.

**Not there yet:** full screen (no window can cover the top bar), copying the picture (the clipboard holds
text only), "Open with..." (no other app shows pictures), and the helper process for decoding. "Save as" is a
dialog of the app, with Format and Quality, and offers only the picture's folder and the usual ones of the home
folder; it does not use the file chooser.

**Info** (a button in the viewer, View > Info, Ctrl+I) opens a column 320 px wide at the right and the picture is fitted into
the rest. It follows the picture shown and has a line for size, pixels, folder and time of the last change, and
below a rule for what the file says about the shot (date taken, camera, lens, exposure, focal length,
position). A value that is not known has no line. The values are read from the bytes loaded for showing
(`thumbs::server::details`), so they are the same text as a preview helper gives. There is no time of creation,
because the system keeps none. The column is not shown in full screen.

## Formats

| Format | Read | Written |
|---|---|---|
| JPEG | baseline, extended and progressive; grey, YCbCr and RGB; chroma factors 1 and 2 | baseline |
| PNG | every colour type, bit depth and interlacing; 16 bits are cut to 8 | 8-bit RGB and RGBA |
| GIF | still and animated, with transparency | no |
| BMP | 1 to 32 bits, channel masks, RLE4 and RLE8, both row orders | no |

Not read: arithmetic coded, lossless, 12-bit and CMYK JPEG; BMP that wraps a JPEG or PNG; colour profiles
and gamma (pixels are taken as sRGB); animated PNG (the still picture is shown).

## Opening a file

`c3pixel::file::info` reads the headers: format, size, EXIF orientation, camera and date.
`c3pixel::file::decode` gives an upright `Picture`. It takes:

* **`Limits`**: longest side and number of pixels, checked before memory is asked for. The default is
  16384 and 64 million pixels, about 256 MB decoded.
* **`need`**: the size the result will be shown at. A JPEG is then decoded at 1/2, 1/4 or 1/8 where that is
  still large enough, which takes a fraction of the time and memory. The other formats ignore it.
* **`unzip`**: the decompressor for PNG. `c3pixel` has none, so that it has no dependencies. The program
  wraps its zlib reader in `png_dec::Unzip`; in MeoOS that is `archive::ZlibReader`.

A `Picture` is an `Image` and a flag `alpha`. With the flag, the top byte of a pixel is its opacity (colour
not multiplied by it); without it the top byte means nothing, as everywhere else in `c3pixel`.

An animation: `gif::Decoder::next_frame` gives each frame composed, with its delay in hundredths of a second;
`repeat` says how often to play it.

`jpeg_dec::decode` is the separate, smaller entry for webcam frames (baseline only, see the module).
`jpeg_dec::photo` is the one behind `file::decode`; keeping them apart keeps Camera small.

## Changing a picture

| Module | Does |
|---|---|
| `orient` | the eight turns and mirror images |
| `Picture::crop`, `Picture::flatten` | cut, or lay on a plain colour |
| `resample` | any size, row by row; `Resampler` computes just a window of the scaled picture |
| `adjust` | brightness, contrast, colour strength |
| `draw` | smooth lines of any width, arrows, rectangles, ellipses, pixelate, painting a text mask |

`resample` refuses a result that would need more than 32 MB of rows at once, which only happens when one
side is squeezed and the other is not.

Text is rendered by the app with the system font and handed to `draw::Mask::from_cover`.

## photos-core

* `folder`: files ending in jpg, jpeg, png, gif or bmp, hidden ones left out, in natural order
  ("img2" before "img10"). Next and previous go around the ends.
* `view`: scale in 1/65536, `Fit` never enlarges, fixed zoom steps from 2% to 1600%. `placement` gives the
  scaled size and window that `resample` computes.
* `crop`: fixed shapes on top of the selection rectangle of `capture-core`.
* `edit`: keeps the opened picture and a list of changes; undo replays the list. Memory is two pictures
  (8 bytes per pixel), the list holds 1000 changes.
* `save`: JPEG or PNG only. A file in another format gets "Save as".

## Saving

Write the bytes from `save::encode` to `save::temporary_name` in the same folder and rename over the target.

An edited JPEG keeps camera and date only. The rest of its EXIF block is dropped on purpose: it holds a small
copy of the picture from before the edit, so a crop would not remove what was cut off, and often the place
where the photo was taken. PNG output carries no metadata.

## Previews: `thumbs`

A program that lists files does not decode them. It sends each file's bytes to a helper process that has no
file rights and gets pixels back.

**The program** wraps a `thumbs::Client` in a `thumbs::driver::Driver` and gives it a `Spawn` (starts the
helper), a `Helper` (its two pipes, non-blocking, and kill-and-wait) and `Files` (load, open, read). Then it
calls `client.want`, `pump(now, files)` from a timer while `busy()`, and `client.get`. The driver replaces a
helper that dies, hangs or answers nonsense.

What the client does underneath, which a program with its own event loop can use directly (it does no input
or output and so never blocks; one client talks to one helper):

1. `want(keys)`: the previews on screen now, visible ones first. Again after scrolling; what is left out is
   not read. A `Key` is path, size, modification time, the longest side wanted and the kind.
2. `next_load()` names a file. For a picture, read it and call `load(bytes, now)`; for a song or video
   (`Kind::Media`) call `open(file_len, now)`. Call `unreadable()` if that fails.
3. Write `output()` to the helper's standard input when the pipe takes data, then `wrote(n)`.
4. Pass what the helper writes to `received`.
5. Media: while `next_read()` names a position and length, read that range and call `read` or `read_failed`.
6. Call `tick(now)` regularly. When `tick` or `received` returns true, kill the helper and start a new one;
   when the helper ends by itself call `failed()`.
7. `get(key)` is `Waiting`, `Ready` (a `Picture`, with `alpha` kept, and the original size), `NoPicture` or
   `Failed`. `media(key)` gives title, artist, album, length and the cover's number, and `original(key)` the size;
   both also for a failed file.

One request is under way at a time. It is given up after 5 seconds without a byte moving either way (20 for a
media file), and after 60 seconds in any case. There is no `poll` yet, so a large file moves through a pipe
one bufferful per timer tick. Finished previews
are cached in memory up to the size given to `Client::new`; when the wanted list does not fit, its end stays
waiting. A cover shared by many songs is one entry when the caller names it after the cover's number.

**Files** shows thumbnails in the icon view (`c3apps/src/previews.rs`). Only the items on screen are asked
for, in the order drawn; a `Key` holds path, size, modification time (asked once for each reading of the
folder, and again when the window gets the focus back) and the tile's side. Each of the three helpers keeps up
to 4 MB of results, starts when there is first something to ask, is ended after 10 s with nothing to do, and
after 3 failures (crashed, hung, nonsense, or could not be started) is not tried again until another folder is
shown. A frame is asked for every 20 ms only while something is awaited. The list view starts no helper. A
picture over `FILE_MAX`, and any file without a preview, keeps its icon. A symbolic link to a file shows that
file's thumbnail; only a regular file is opened, so a link to a device, a link that leads nowhere and a loop of
links keep the icon, and a folder reached through a link is not counted.

**Helper programs** are started with `Command::no_permissions` and call into `thumbs::server`. `rust/thumbs-helper` has
what each of them needs: the standard input and output as `Pipes`, and the decompressor for PNG covers. Videos have one:
`video --previews` ([video-decoding.md](video-decoding.md#previews)); System Settings has one for picture files,
`prefs --previews` (an account's own picture, and the thumbnails of Files), and Music has `music --previews` for
songs and `music --previews pictures` for picture files. A helper of Photos' own for pictures is **Planned**.
Videos and Music are built for arm64 only, so elsewhere their thumbnails are missing. A new
one can be tried with `previewprobe` (images built with `TESTS=1`): `previewprobe 256 video --previews -- FILE...`.

* pictures: `serve` with the two pipes and the zlib adapter;
* songs and video: `serve_media` with a function that gets a `File` (`len`, `read_at`) and returns an
  `Answer`. An embedded cover is scaled inside that helper with `server::preview`, so it never leaves it.

**Details** of one picture are asked for with a key of `Kind::Details` (`max_side` 0) on the client that talks
to a picture helper; `serve` answers it, so every program that serves picture previews also serves these. The
whole file is sent, as for a preview, and nothing is decoded. `get` is then `NoPicture` and `details(key)` gives
`thumbs::Details`: the upright width and height (0 when not known), and as text the date taken, camera, lens,
exposure time, f-number, ISO, focal length and position in decimal degrees. A field the file does not have, or
fills with nonsense, is empty. The values come from the EXIF block of a JPEG file or the `eXIf` chunk of a PNG
file (`c3pixel::exif`, `Exif` and `Shot`); other formats give the size only. A helper for songs or videos
answers `Unsupported`. `Details::exposure_line` joins the last three of exposure to the one line that is shown,
"1/250 s, f/8, ISO 160". The date taken reads
"24 Dec 2026 10:00". Photos shows them in its Info column, Files in its Info window (`apps/info.rs`).

`preview` gives a picture that fits in the asked size and is never enlarged. For a camera's JPEG the thumbnail
in the EXIF block is used when it is large enough and has the photo's shape.

**Protocol** (`thumbs::protocol`, little endian), one reply per request, in order:

| Message | Bytes |
|---|---|
| request | `TQ`, id u32, kind u8 (0 picture, 1 media, 2 details), max side u16 (up to 1024), length u64; a picture's file follows (kinds 0 and 2) |
| read (media) | `TG`, id u32, position u64, length u32 (at most 1 MB) |
| data (media) | `TD`, id u32, status u8 (0 ok), length u32, the bytes |
| reply | `TR`, id u32, status u8, alpha u8, original width and height u32, width and height u16, duration i64 (µs, -1 unknown), cover u64, three text lengths u16, title, artist, album, pixels |

A successful reply for details has no pixels; its title holds the eight text fields of `Details`, in the order
they are declared, with a line feed between them.

Status 0 is success; 1 damaged, 2 unsupported, 3 too large, 4 no decoder, 5 out of memory, all without
pixels.

The client checks every message against its request before using it, because a helper that a bad file has
taken over can send anything. It passes on only ranges inside the file, at most 64 MB for one request; after
that a read is answered with an error, so that the helper can still report what it has.

## Untrusted files

Every picture file is treated as hostile: sizes against `Limits` before allocation, every offset against the
file, at most 100 JPEG scans, never more PNG data unpacked than the size needs. Until the decoder runs in its
own process (previews are designed for that, above; the helper program is **Planned**), a defect in a decoder runs with the rights of the program that opened the file.

## Tests

```sh
cd rust/c3pixel && cargo test --release          # unit tests, fixtures, cut and damaged files
C3PIXEL_ROUNDS=3000000 C3PIXEL_SEED=11 cargo test --release --test pictures random
python3 tools/picture-test.py                    # several hundred files against Pillow
cd rust/photos-core && cargo test --release
cd rust/thumbs && cargo test --release
```

`tests/fixtures/make-pictures.py` regenerates the small files the tests use; they are drawn by the script and
contain no third-party content.

## Size

Linked for `aarch64-unknown-none-softfloat` (`opt-level = "s"`, LTO), code and constant data:

| What a program uses | Size |
|---|---|
| `jpeg_dec::decode` only (Camera) | 10 KB |
| `file::decode`, all formats, without the decompressor | 36 KB |
| decoding, editing, folder, view and saving | 69 KB |

The zlib reader adds about 12 KB where it is not already linked.
