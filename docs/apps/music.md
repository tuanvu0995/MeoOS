# Music

The system's music player: a library with albums, artists, songs and playlists, a queue, and playback that goes on
when the window is closed or the screen is locked.

**Status:** the decoders (`rust/audiodec`, `rust/songfile`) and the part without a screen or sound (`rust/musiccore`) exist, with host
tests. The app (`music`) has the window, plays and shows album pictures (ARM64). **Planned:** a scanner program of its
own, volume keys and USB drives.

## Parts

| Part | Where | State |
|---|---|---|
| Decoding files | `rust/audiodec`, [audio-decoding.md](audio-decoding.md) | done |
| Library, scan, search, playlists, queue, saved state | `rust/musiccore` | done |
| Any song file, `.m4a` included: tags, cover, sound | `rust/songfile`, over `rust/audiodec` and `rust/c3container` | done |
| Reading tags and covers in a process of its own, for Files too | `rust/song-helper`, [audio-decoding.md](audio-decoding.md) | library done, program Planned |
| Playback engine: decoding ahead, gapless, seek, volume | `rust/music/src/engine.rs` | done |
| App: window, scan, playback | `rust/music` | done |
| Scanner program: `musiccore::scan` in a process of its own, tags from the song helper | | Planned |

`musiccore` has no OS calls and takes case and accents away with `rust/textfold`, as [quick search](../ui/search.md) does. The app gives it bytes and gets bytes, and implements `scan::Disk` for the scan.

## The window

The layout is that of the design boards, at 880 x 560 with the title bar; the pages follow a resized window. The
sidebar leads to Albums, Artists, Songs, Favourites, Recent, Most played and the playlists ("+" makes one; the
right button renames or deletes one). The search field shows the matching songs in place of the page.

| Input | Does |
|---|---|
| Double click a row, or Enter | plays the list from there |
| Right button on a row | Play, Play next, Add to queue, Add to playlist, Favourite, Show in Files, Remove from playlist |
| Space | play or pause (when no field or button has the focus) |
| Play, Space or the menu with nothing played yet | starts the songs the page shows: on Albums all albums as listed, on Artists the chosen artist's. With none the button and the item are off, as are Play and Shuffle at the head of an empty list. The media keys reach Music only once a song was started ([media-controls.md](../ui/media-controls.md)) |
| Up, Down, Delete | move the selection; take the row out of the playlist |
| Click a column name (Songs, search) | sorts; again turns the order |

**Menus** (`rust/music/src/menus.rs`). An item does what its button does, and is disabled when it could do nothing;
the buttons stay in the window.

| Menu | Item | Shortcut | |
|---|---|---|---|
| File | New playlist... | Ctrl+N | |
| | Add folder... | | |
| | Show in Files | | the folder of the selected song, else of the song that plays |
| Playback | Play or pause | Space (shown; the window handles it, so a text field gets its spaces) | |
| | Previous, Next | | |
| | Shuffle, Repeat all, Repeat one | | checked while on |
| View | Albums, Artists, Songs | | the page shown is checked |
| | Queue | Ctrl+U | checked while the queue is shown |

**Opening a file.** `music <path>` plays that file, and the queue becomes that one song. Music starts if it is not
running. With a window, the display server hands it the path and the window stays
([apps.md, "One instance"](apps.md#one-instance)); without one, the new process writes the path into the request
that asks the running player for its window (`rust/music/src/instance.rs`). A start from a shell goes that second
way also while a window is open. A relative path is meant from the caller's folder.

A song of the library plays as that song. Any other sound file plays with its own tags and embedded picture, held
beside the library: it is not added to the library, the index, the pages, the play history or a playlist, and it is
not in the queue after Music was ended and started again, unless a scan has found it by then. A file that cannot be
played (missing, damaged, or of a codec this build leaves out) changes nothing: what plays goes on.

**Scan.** At every start, over `<home>/Music` and the added folders, a few files per frame (30 ms), so the window
keeps answering. It runs inside the app: a file that crashes the reader ends the app, and is marked broken at the
next start.

**Quick controls, the lock screen and media keys** show the song and pause or skip it ([media-controls.md](../ui/media-controls.md)).
Paused without a window, Music waits 10 minutes, then saves and ends; it also saves when it is paused there. At log
out, shut down or restart it does not stay without its window.

**Closing the window** keeps the music playing; the process lives on without a window until the list ends.
Starting Music again asks that process for its window: it opens with the song, position and queue as they are,
and the sound is not touched (`rust/music/src/instance.rs`). A start from a shell while the window is open makes it
close and open again, in front.

**Album pictures** come from the song (embedded) or from `cover`, `folder`, `front` or `album` `.jpg`/`.png` beside
it, and are decoded by helper processes without any permission (`music --previews`, `rust/music/src/covers.rs`,
[images.md](images.md#previews-thumbs)). The tags of the scan are still read inside the app: the protocol of the
helper has no field for track, disc, year, album artist, genre or compilation.

**Without a sound device**, or with one that takes no sound (audio-design.md, "A device that stops"), songs play
on silently by the clock, and the volume controls of the player bar show a red struck-through speaker and are off until the output is back.

**The design boards' songs**, to compare screenshots: `tools/music-fixture.py <folder>` writes them as silent
files with tags, two playlists, favourites and a session, and a `load.sh` with the commands that fetch them into
a running system. Needs ffmpeg.

## Playback

`rust/music/src/engine.rs` has no thread and no window. Its caller calls `pump` again after the time it returns; each
call spends at most 40 ms decoding. The sound stream holds up to 128 KB. The next song is decoded into the same
stream when its rate is the same, so there is no gap; another rate gets a new stream when the old one has played
out. Files above 48 kHz are brought down by an integer factor (the mean of each group of samples). The decoded
song after the audible one is dropped on a seek and asked for again.

**Lossy formats need the floating-point registers.** MP3 and Vorbis are decoded with floating point, so the
app is a crate of its own, built with the vector registers: for `aarch64-unknown-none`, and on the PC (amd64) for
`x86_64-unknown-linux-musl` used as a way to compile only ([rust-apps.md](rust-apps.md)). Built soft-float, as the apps
of `c3apps` are, decoding them took from a third of an emulated core to more than one, with gaps.

`playcheck [-s <ms>] <file>...` (image built with `TESTS=1`) plays files through the engine without a window and
prints the time spent in it. Measured in QEMU (ARM64, two cores, emulated processor, the computer busy with other
work), six seconds of stereo at 44.1 kHz; time in the engine as a share of the length of the song:

| Format | Soft float | Hard float |
|---|---|---|
| WAV | 2 % | 4 % |
| FLAC | 1-3 % | 1 % |
| MP3 | 65-130 %, gaps | 7 % |
| Ogg Vorbis | 36-50 % | 3 % |
| Opus (integer decoder) | 5-6 % | 6 % |

The recordings of the hard-float run had the right pitch and length in every format, and two files cut from one
tone joined without a gap (FLAC and MP3).

**On the PC** (QEMU amd64 with Intel HDA, `tools/music-qemu-test.py`): an MP3, a FLAC and an Ogg Vorbis file play
with the right pitch and length, the player's stream never runs dry and the Music window's position moves. The
machine is emulated, so how fast it decodes says nothing about a real one, and nothing has run on a real PC. Seen
in single runs: one 10 ms period of silence when the emulated audio task was late, and a few silent milliseconds
right after a song's first write.

## Files

The music files belong to the user. The app never writes to them.

| Data | Where | If it is lost |
|---|---|---|
| Music | `<home>/Music`, and folders the user adds | |
| Playlists | `<home>/Music/Playlists/*.m3u8` | user data |
| Favourites, play counts | `<home>/.appdata/music/history` | user data |
| Queue, position, volume | `<home>/.appdata/music/session` | playback starts empty |
| Index | `<home>/.appdata/music/cache/index` | made again by a scan |

Covers are not stored: `thumbs` keeps those in use in memory, and the helper reads one again from a song of the album
when it is wanted. The index holds the `cover_id` of each song.

Write each of them to a new file and rename it over the old one, so that a power cut leaves the old or the new state.

`history`, `session` and the index have one format (`src/records.rs`): UTF-8 text, a record per line, fields parted by
tabs. The first line names kind and version; the last line has the number of records, which shows a file that was cut
short. Fields are read in order and a missing one is empty or 0, so a later version can add fields at the end.

| File | First line | Fields |
|---|---|---|
| index | `senos-music-index 1` | folder (empty: as before, `/`: the root), file, title, artist, album, album artist, genre, length in ms, cover number, size, time of change, year, track, disc, flags (1 compilation, 2 broken) |
| history | `senos-music-history 1` | path, favourite, plays, last played (seconds since 1970) |
| session | `senos-music-session 1` | first record: position in ms, volume, shuffle, repeat (0 off, 1 all, 2 one). Then per song: path, place without shuffle, is it playing |

Playlists are M3U8, so other players can use them. Songs in the music folder have relative paths, others absolute
ones. Paths of Windows programs, `file://` addresses and Latin-1 files are understood. Lines this app does not know
stay with their song. The name of a playlist is its file name.

**Playlists changed by other programs** are read again when one is opened or changed; a change of the app is made
to the file as it is then.

**A music folder that is away or empty** (a drive that is not there yet) costs nothing: the songs stay in the
index, the queue, favourites and play counts stay, and the queue shows "Not found". A root folder that holds nothing
but `Playlists` is treated as unreadable. Songs are dropped once a scan can list their folder, with something else in
it, and does not find them. While the library is empty the session file is not written. The app makes `<home>/Music`
only at its first start, for a new playlist and for "Open Music folder".

## Rules

- **Scan.** A file is read when it is new or its size or time of change differs. While the file system keeps no time of
  change, only the size counts; "scan everything again" reads all files. A folder that cannot be read keeps its songs,
  so a drive that is away does not empty the library.
- **A file that ends the scanner.** The scanner writes down which file it is about to read. If it dies, the next scan
  marks that file as broken and leaves it alone until it changes.
- **Codecs left out.** A file whose codec this build has no decoder for (AAC: there is no decoder) is listed as
  "Can't play" and passed over. The optional codecs of the build are noted beside the index (`cache/codecs`); when
  they differ, the next scan reads every file again.
- **Albums.** Songs with the same album name and the same album artist (or artist, if the file names none) are one
  album. A compilation without an album artist is one album.
- **Sorting and search** ignore case and accents: "dem trang" finds "Đêm trắng". A search needs every word, in the
  title, artist, album or album artist.
- **Queue.** The list that is shown is the list that plays: shuffle mixes it once. "Play next" songs stay in the order
  they were chosen, and shuffle leaves them in front. Switching shuffle off continues the original order from the
  current song. "Next" leaves a song that repeats.
- **A song counts as played** after half of it or four minutes. "Recent" and "Most played" show 100 songs.
- **Limits:** 200,000 songs, 50,000 per playlist, texts of 255 bytes, folders 24 levels deep.

## Measurements

Release build on one core of an x86-64 cloud machine, with made-up songs. Not yet measured in MeoOS.

| | 10,000 songs | 100,000 songs |
|---|---|---|
| Memory for the library | 2.4 MB | 19 MB |
| Index file | 1.6 MB | 17 MB |
| Load the index | 11 ms | 128 ms |
| Make the album list | 21 ms | 299 ms |
| Sort by title | 20 ms | 293 ms |
| Search | 10 ms | 100 ms |

## Tests

`cd rust/musiccore && cargo test`: a pretended disk for the scan, random calls on the queue, damaged state files and
playlists of random bytes.
