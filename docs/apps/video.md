# Video playback

The design of the Video app and what exists of it.

**Status.** The app plays AV1, VP9 and VP8 from .webm, .mkv, .mp4, .mov and .m4v files, with sound (Opus,
Vorbis, MP3, FLAC, uncompressed; a film with AAC sound plays without sound:
[audio-decoding.md](audio-decoding.md#patents)) and subtitles. It runs as two processes, and the one that reads the film has no rights
(section 1.4). It fills the screen when asked and
starts a film where it was left. In the amd64 build, H.264 and H.265 pictures and AAC sound play when the
[codec add-on](#15-the-codec-add-on) is installed; MeoOS itself ships none of these decoders.

**Tried** with the add-on: in QEMU on amd64, with test films ([section 3](#with-the-codec-add-on)). **Not tried:** on
a real PC. On ARM64 the app does not use the add-on.

## 1. The app

`video [FILE]`, in the Start menu under "All apps"; Files opens videos with it. One window per film, and each launch
is one of its own.

| Input | Does |
|---|---|
| click on the picture, Space | pause and play |
| the full screen button, F, F11, double click on the picture | full screen and back; a double click leaves the film playing or paused as it was |
| Esc | closes an open menu, else leaves full screen |
| Left, Right | 5 seconds back or forward |
| Up, Down | volume up or down by 5 |
| slider | click or drag; key frames are shown while dragging, the exact picture after |
| volume icon and slider | a click on the icon mutes and unmutes; the slider sets the volume of this film |
| Ctrl+O | open another film with the system's Open window |

The menus:

| Menu | Items |
|---|---|
| File | Open... (Ctrl+O), Open subtitles..., and Close, which the system adds |
| Playback | Play or pause; Back 5 seconds, Forward 5 seconds; Mute or unmute |
| View | Full screen |

The keys shown beside an item without Ctrl (Space, Left, Right, F) are the ones the window handles itself. The list is
the same from the first frame on, because a restricted player cannot send another one. The window without a film has
File with Open... alone.

The window opens as large as the film, or as fits on the screen. The bar lies over the picture, hides two seconds after
the pointer last moved, and stays while the film is paused. The full screen button is at its right end. A film
without sound has no volume controls. Muted, or with the slider at
0, the icon shows that.

While a film with sound has no output (no sound device, or one that takes nothing: [audio-design.md](../system/audio-design.md)),
the volume controls show a red struck-through speaker and are off (also Up and Down), and the film plays on
([design-system.md](../ui/design-system.md), "No sound").

The volume is the one of the app's own sound stream, not the system's. It is stored in `~/.appdata/video/volume` when
the window closes.

**Full screen** is the system's ([gui.md, "Full screen"](../graphics/gui.md#full-screen)). The picture fills the screen keeping its
shape. The pointer hides with the bar. Subtitles are in the large letters, their box 48 pixels above the bottom of the
screen whether the bar is there or not. When the system ends full screen (Super, another window, the lock), the film
goes on in its window.

**Where a film was left** is remembered and the next opening starts there, without a question or a message. A film is
the same one while its path, size and modification time are. The player sends the position when it pauses or ends, about
every 10 seconds while it plays, and as it closes; the front part keeps the last 50 in `~/.appdata/video/positions`,
written through a temporary file and a rename. The first 10 seconds and the last twentieth of a film are not kept, nor
anything of a film under 2 minutes; a film seen to its end is forgotten (`video-core/src/resume.rs`).

A minimised window goes on playing sound; its pictures are decoded, to keep up, but not converted or drawn.

Subtitles come from the text tracks of the file, from a .srt or .vtt file beside the film with the same name, or from
"Open file..." in the menu, which asks with the system's Open window. That window lists video files for a film and
.srt and .vtt files for subtitles, with "All files" as the other choice. The track that the author marked is on from the start, and a file beside the film goes
before it. Styles and positions are dropped. Letters that a file keeps with their marks apart (Unicode NFD) are joined
when they are read, for Latin and Vietnamese (`video-core/src/compose.rs`).

### 1.1 Structure

| Part | Contents |
|---|---|
| `rust/video-core` | `Player`: the time, jumps, what is decoded next and what is shown; `sound` puts the sound at its place; `pcm`, subtitles, `compose`, `volume`, `resume`, `wire` (the messages between the processes), labels. No window, no system calls, tested on the host |
| `rust/video` | the program: `front/` the front process; `player` and `view` the player process and its window, `film` the opened file, `decoder` joins `videodec` and `audiodec` to the player of `video-core` (another decoder would be a variant), `speaker` the loudspeaker, `bar`, `menu`, `picture`; `refusal` the dialog |
| `rust/video-decoder` | the decoder program of the [codec add-on](#15-the-codec-add-on); in `rust/video`, `remote` is the player's end of it, `front/addon` starts it and `raw` has the system calls of both |
| `rust/c3container`, `rust/videodec`, `rust/c3video` | reading files, decoding pictures, colours and timing |
| `rust/audiodec`, `rust/c3audio` | decoding sound and playing it, shared with the Music app |

The program is a crate of its own because it contains C libraries and needs the vector registers: `CRATE_APPS` in
`user/user.mk` builds it for `aarch64-unknown-none`, and on amd64 for `x86_64-unknown-linux-musl` (only as a way to
compile with the vector registers, as for Music). No other app is affected.

### 1.2 Keeping time

The player drives everything from one thread: `View::advance` decodes between two frames, at most 12 ms at a time,
and stops when a picture is due. The decoder uses further threads inside one picture
([video-decoding.md](video-decoding.md#threads)). One picture can take longer than that, and the window does not answer
until it is done. Up to 8
pictures wait decoded, at most 48 MB of them (one is allowed whatever its size), which covers slow key frames.

The clock never waits for the decoder. Late pictures are dropped. When the decoder is more than a second behind, all
up to the next key frame are left out; without a key frame in reach a film without sound plays slower instead. A paused
film costs nothing: no frame is asked for.

**With sound, the sound is the clock.** Frame `n` given to the loudspeaker after the last jump belongs to film time
`target + n / rate`; the time of the film is what has been heard, smoothed by `c3video::Clock`, and the pictures wait
for the first sound. In every slice the sound comes first: about 300 ms are kept in the loudspeaker's queue. Picture
packets that are read on the way to the next sound wait in a queue (at most 2,000 packets and 64 MB), so a slow picture
never holds the sound back; when the decoder is a second behind, it goes on at a key frame from that queue.

The rules that keep sound and picture together:

- After a jump, reading starts earlier by the longer of the container's and the codec's preroll (Opus: 160 ms), and
  what lies before the target is decoded and thrown away.
- Sound that starts later than the film, has holes or ends early is filled with silence. Differences of up to 40 ms in
  the times of packets are not holes: Matroska rounds its times to milliseconds.
- The samples a container marks as padding at the end of a packet are cut.
- Without a sound track or device, for a codec that is not decoded, or after the device is lost, the system clock takes
  over where the sound was. No message is shown.
- At the end the sound is played out and the film stops on its last picture. With a sound output that takes nothing
  the system drops the samples at their normal pace, so the film runs on; no message is shown
  ([audio-design.md](../system/audio-design.md), "A device that stops").
- Of several sound tracks the one marked as default is played, else the first.

A jump decodes from the key frame before it. After 1.5 seconds of that the film goes on from where the decoder got to.

### 1.3 Limits

- Sound at a rate the sound device does not take (above 48 kHz) is not played. Uncompressed sound in floating point or
  32 bits is not either. Of more than two channels of uncompressed sound, only the first two are played.
- A film of 1280x720 does not fit on a 1280x800 screen with its frame, so it is scaled, which costs more than 1:1.
- Subtitles show ASCII, Latin-1, Latin Extended-A, Vietnamese and common punctuation; other letters are "?", and so are
  marks that make no such letter.
- After a jump, a subtitle that began before the key frame is missing until the next one, if it was not read before.
- Colours stored as red, green and blue are shown wrong; HDR looks pale.
- A file that cannot be played gets one of two texts: the missing codec, or "This format is not supported.", also when
  it is damaged beyond use or cannot be read.

### 1.4 Reading strangers' files

A film, its sound and its subtitles come from anywhere, and the decoders are large C libraries. So **no byte of such a
file is parsed by a process that has rights**. Music and Photos can follow the same pattern.

| Process | Started as | Does | Never |
|---|---|---|---|
| front | `video [PATH]` | opens files by path, reads subtitle files as bytes, keeps the volume and where films were left, shows the empty window, the Open window and the failure dialog, starts players, stays until its player ends | parses anything |
| probe | `video --previews`, without any permission | says how large the film is | opens a file: the front hands it the ranges it asks for |
| player | `video --player ...`, with the film as descriptor 3 and two pipes | opens its window and the sound device, sets its title and menus, **gives up its rights**, then reads, decodes, draws and plays | opens a path, a window or a device, starts a program, reads the clipboard or a setting |

**The order in the player** (`video/src/player.rs`, `view.rs`):

1. Take what was handed in: the film (read only) and the pipes; on the PC also the pipes and the picture memory of the
   [codec add-on](#15-the-codec-add-on), which is mapped to read and its descriptor closed.
2. Open the sound device, without a format (`c3audio::output::SoundDevice`).
3. Open the window at the size it was told, with its title and menus, and send one frame.
4. `meokit::sandbox::restrict_player()` ([sandbox-design.md](../security/sandbox-design.md), "Restricted processes"). When it
   fails, the player says so and ends: it plays nothing.
5. Only now read the first byte. The sound device gets its format from what the file says.

What the player cannot do afterwards it must do before, or ask for. It cannot change the size of its window, which is
why the size is asked of the probe first. It cannot read settings, so its volume and where to start are arguments.

**The pipes** (`video-core/src/wire.rs`): a message is a byte of kind, four bytes of length and that many bytes.

| Player to front | Front to player |
|---|---|
| ready; failed, with one of four reasons; open another film; add a subtitle file; the file had subtitles or not; the volume; the figures of `--stats`; a film plays on screen or no longer, with the window's number; where the film is and how long it is; which decoders of the codec add-on it needs | a subtitle file (name and bytes, at most as large as `c3container` reads); never mind; end |

The front trusts nothing: a player may have been taken over. Every message of the player has a fixed length of at most
13 bytes and carries numbers only, never a path or a text that the front would show or open. Anything else ends the
player. The sizes of the probe are checked too.

**The idle lock.** While a film plays in a window that is not minimised, the front holds off the
[idle lock](../ui/login-lock.md#idle-lock) for that window, because the restricted player may not; the screen locks as
usual once the film is paused (also for the Open window) or has ended.

**Rules for a program that does this.**

- Decide before the lock what the process needs for its whole life; open it, then lock, then read.
- Let the unrestricted side be small and parse nothing. Give it the paths and the user's choices.
- Never let a file be handed to the locked process. Video declares `multiple_instances`, so a launch always starts a
  new pair: a restricted process cannot take an argument ([apps.md, "One instance"](apps.md#one-instance)).
- Nothing but messages goes to the pipe: a library that prints to standard output would break them.

**A player that ends.** Its front collects it and ends. A player that dies before it was ready gets the failure dialog.
"Open..." starts a new player and ends the old one only when the new one is ready, so a file that cannot be played
leaves the film that is shown.

`video --check-restriction FILE` starts a player that locks itself and then tries to open a file, a window, the
clipboard, a program, a thread and a local socket; it prints what worked, which must be `0x0`. A player has one thread
when it locks itself, which `restrict_player()` requires; the decoder's threads are made afterwards and are under the
same restriction ([sandbox-design.md](../security/sandbox-design.md#threads)).

The restriction is the same on ARM64 and amd64.

| Codec | Library | Where |
|---|---|---|
| AV1 | dav1d | in the system |
| VP8, VP9 | libvpx | in the system |
| H.264, H.265 (pictures), AAC (sound) | FFmpeg, these three decoders only | the [codec add-on](#15-the-codec-add-on), amd64 |

Other sound is decoded by `rust/audiodec`, the library of the Music app (docs/apps/audio-decoding.md).

### 1.5 The codec add-on

MeoOS ships no H.264, H.265 or AAC decoder, in binary or in source. The user's computer may hold Debian's own build of
FFmpeg 9.1 in `/data/codecs/ffmpeg63/lib/` (every library it needs and the glibc loader, in one folder), with
`/data/codecs/ffmpeg63/version` beside it. Software installs it ([codecs.md](../packages/codecs.md)): when a film's pictures need
it, the front part runs `software --codecs "<film name>"`, waits, and plays the film when that ends with status 0.
**Planned:** use of the add-on on ARM64, where it can be installed today ([codecs.md](../packages/codecs.md)).
**Planned:** an add-on of another FFmpeg major, as an older one is after a system update that moved on, counts as
installed here: the film is refused as an unsupported format and Video does not offer to install it again.

Installed means that the version file and the loader, `lib/ld-linux-x86-64.so.2`, are there. A decoder that cannot be
loaded still starts and then ends with status 127: the film is refused with the codec's name, or, for sound alone,
plays without sound.

`/system/apps/video-decoder` is a program of the system that holds no FFmpeg code: it is linked against empty stand-ins
of the libraries (`rust/video-decoder/stubs.txt`) and loads the user's copy. It is compiled against FFmpeg's headers
(`third_party/ffmpeg-headers`, the only code that knows FFmpeg's structures is `src/ff.c`) and refuses libraries of
another major version.

```mermaid
sequenceDiagram
    participant F as front
    participant P as player
    participant D as video-decoder
    F->>F: makes two pipes per stream and the picture memory
    F->>P: starts, with the film and its ends
    P->>P: maps the memory, gives up its rights, reads the film's header
    P->>F: Needs (pictures, sound)
    F->>D: starts on the other ends, rights mask NO_FILES NET WINDOWS SPAWN
    D->>D: loads libraries, maps the memory, restricts itself
    D->>P: Ready
    P->>D: Config (the codec's set-up data from the film)
    D->>P: Opened, Done
    loop every packet
        P->>D: Packet
        D->>P: Picture or Sound, then Done
        P->>D: Release (a picture's slot)
    end
    P->>F: Ready
    F->>F: closes the ends it kept
```

- **One process for each stream**, so a slow picture does not hold up the sound. The front part starts them only when
  the player asks, and the same player goes on: the window does not close and open again.
- **Without the add-on**, a film whose pictures need it ends its player; the front part asks Software for the add-on
  and, when that succeeds, starts a new one, else says which codec is missing. A film of which only the AAC sound
  needs it plays without sound, as before.
- **A decoder's life is its player's.** It ends when its pipe closes; the front part ends one that does not.
- **The protocol** (`video-core/src/codec.rs`) is messages of kind, length and payload. The player sends one request
  (`Config`, `Packet`, `Flush`, `End`) and reads until `Done` or `Failed`. It sends nothing, the film's set-up data
  included, before the decoder says `Ready`, which it does only once its rights are gone. At the end of the film `End`
  brings out the pictures FFmpeg holds back for reordering.
- **Pictures** go through a memory file of two slots that cannot be resized: 4:2:0, 8 or 10 bits, at most 4096x2304.
  The decoder writes it, the player maps it read-only and copies a picture out once; a slot's plane sizes follow from
  the width, height and depth alone, so no offset or stride is taken from the decoder. Sound goes through the pipe as
  16-bit stereo; more channels are mixed down by the decoder.
- **Nothing the decoder says is trusted**: every number is checked, and a decoder that ends, sends nonsense or does not
  answer in 10 seconds (20 for its start) is given up. The film then stops where it is; lost sound is silence.
- **`video --check-restriction FILE`** also runs `video-decoder check`, which restricts itself the same way and tries to
  open a path, a socket, a process, a pipe, a program and executable memory; it must print `0x0`.
- **FFmpeg has one thread** (`THREADS` in `video-decoder/src/lib.rs`): the decoder may not make any
  ([codecs.md](../packages/codecs.md#video-decoder)).

## 2. The crate `rust/c3video`

`no_std` with `alloc`, no dependencies, no `unsafe`, no floating point.

| Module | Contents |
|---|---|
| `picture` | `Picture`: borrowed Y, U and V planes of 8 to 14 bits, 4:2:0, 4:2:2, 4:4:4 or grey, with colour matrix and range |
| `convert` | `Converter::draw`: a picture to XRGB8888 at any size and rotation in one pass; `fit`: the largest size with the right shape |
| `clock` | `Clock`: the time in the film, following the sound; `choose`: which waiting picture to show |

**Conversion.** Bilinear for brightness and colour, 14 bits between the steps. Matrices: BT.601, BT.709 and BT.2020
(non-constant luminance). Limits: a picture shown at less than half its size skips source rows and columns, which can
show jagged edges; HDR video is shown without tone mapping, so it looks pale.

**Timing.** The sound sets the pace. Small differences between the sound position and the clock are evened out, an
eighth at a time; one above 100 ms is followed at once. A picture stays until the next one is due, however long that
is, and pictures that are too old are dropped, never shown late one after the other.

## 3. Cost

`cargo run --release --example speed` in `rust/c3video`, one thread of an x86-64 host at 2.3 GHz, per picture:

| Picture | Shown at | SSE2 | AVX2 (`-Ctarget-cpu=x86-64-v3`) |
|---|---|---|---|
| 1920x1080 | 1920x1080 | 6.3 ms | 2.0 ms |
| 1920x1080 | 1280x720 | 5.7 ms | 3.6 ms |
| 1280x720 | 1920x1080 | 11.8 ms | 7.6 ms |
| 3840x2160 | 1920x1080 | 13.5 ms | 9.4 ms |

The loops are plain Rust, written in 16-bit steps so that the compiler turns them into vector instructions. For that:

- build the crate with `opt-level = 3`: an app's `Cargo.toml` needs `[profile.release.package.c3video]` with that line;
- build the app for `aarch64-unknown-none`. The soft-float target has no vector instructions.

### In MeoOS

QEMU with HVF, 2 cores, 1280x800, on an Apple M2 Pro that was **busy with other work** (load 65 to 87 on 10 cores), so
these are upper bounds. Films of 30 pictures a second, 12 to 13 seconds, shown at 1270x714:

| Film | Processor time per picture | Shown | Dropped | Memory of the program |
|---|---|---|---|---|
| VP9 1280x720 | 25 ms | 381 | 3 | 31 MB |
| AV1 1280x720 | 24 ms | 371 | 14 | 38 MB |
| VP9 1920x1080 | 28 ms | 379 | 6 | 57 MB |
| AV1 1920x1080 | 29 ms | 368 | 17 | 69 MB |

There are 33 ms for each picture. In other runs under the same kind of load up to half were dropped. Paused: 0.0 %. The
program is 1.3 MB. `video --stats FILE` prints the pictures shown and dropped when its window closes. `video --bench
frames|clock|shown FILE` is for measurements (docs/graphics/frame-timing.md): it plays from the start with that pacing, leaves
no position behind, closes at the end of the film and adds whether the window was full screen.

These figures are from that busy computer, from the player before it had sound and ran as two processes. To measure
again, on a computer that is otherwise idle (Apple silicon, ffmpeg installed):

```bash
make SOC=qemu-virt AUDIO=1 TEST=1 GUI_W=1280 GUI_H=800 BUILD=build-video-perf && C3_SMP=2 C3_QEMU_EXTRA="-M virt,gic-version=3,highmem-ecam=off -accel hvf -cpu host" python3 tools/video-perf.py build-video-perf
```

It plays VP9 and AV1 films of 1280x720 and 1920x1080 and prints for each the processor time of the player, the
pictures shown and dropped, the memory of both processes and the load of the computer.

On the PC build (amd64, C decoders without assembly): QEMU with KVM, 4 cores, 1280x800, on a Xeon E5-2696 v4 at
2.2 GHz that had other work (load 4 to 7). Films of 30 pictures a second, 20 seconds, one run each. The player used one
whole core and could not keep up:

| Film | Processor time per picture | Shown | Dropped |
|---|---|---|---|
| VP9 1280x720 | 33 ms | 491 | 109 |
| VP9 1920x1080 | 33 ms | 356 | 236 |
| AV1 1280x720 | 33 ms | 404 | 196 |
| AV1 1920x1080 | 33 ms | 216 | 363 |

This says nothing exact about a real PC, whose cores are much faster than that machine's. Compiling the decoders with
`-O3` did not give a clear gain (two runs, within what the load explains) and made the program 0.5 MB larger.

### With the codec add-on

amd64, QEMU with KVM, 4 cores, on the Xeon machine above with other work (load about 10). Films of 30 pictures a
second, 12 seconds, a moving test pattern with AAC sound, in the window Video opens on an 800x600 screen (so the
pictures are shown smaller than they are), one run each. FFmpeg comes with its assembly and runs on one thread.

| Film | Shown | Dropped | Underruns |
|---|---|---|---|
| H.264 1280x720 | 360 | 0 | 0 |
| H.265 1280x720 | 359 | 1 | 0 |
| H.264 1920x1080 | 357 | 3 | 0 |
| H.265 1920x1080 | 356 | 4 | 0 |

A test pattern is easier to decode than most films.

## 4. Tests

`cargo test` in `rust/video-core` (the player, with decoders that mark every picture and a stand-in for the
loudspeaker; the messages, also damaged at random; the list of where films were left) and in `rust/c3video`.

`tools/video-restrict-test.py BUILD` covers the two processes in MeoOS: the restriction, opening another film, from
the window and from Files (also while the first is still starting), subtitle files, a killed player, files that cannot
be played, and the user's own maximising, resizing and minimising. With `--only idle`, on a build with the session test's
hooks (the script says how), it checks the idle lock: a playing film holds it off; a paused, minimised or ended one
and the Open window do not.

`tools/video-codecs-test.py BUILD CODECS` covers the [codec add-on](#15-the-codec-add-on) on amd64, with Debian's
libraries and clips from `tools/video-codecs-debian.py` (never committed): every codec, jumps, full screen, the end,
damaged files, killed decoders, a decoder that hangs before it is ready, libraries of another FFmpeg major, a library
that cannot be loaded, the add-on missing and both restriction checks. It does not use the network: the download
through Software is tested by `tools/codecs-test.py` ([codecs.md](../packages/codecs.md)).

`tools/video-screen-test.py BUILD` covers full screen (F, F11, Esc, Super, the button, the double click) and that a
film starts where it was left, and takes the screenshots of full screen.

`tools/video-sound-test.py BUILD` plays clips in MeoOS, in QEMU with its sound written to a file: every sound format,
two windows, a minimised and a dragged window, an output that has stalled, a machine without a sound device, and a clip that flashes and beeps
together, to measure the offset between picture and sound. Measured on an Apple M2 Pro with HVF and 2 cores, 320x180 VP9
with Opus, on a busy computer (load 10 to 30): at the start and after two minutes within 10 ms; after jumps a mean of 1
to 35 ms, single readings up to 140 ms off; no underrun while the window was dragged.

In
`rust/c3video`, `cargo run --example yuv2ppm` converts one raw picture for comparison: against FFmpeg
6.1 the colours of a smooth picture differ by at most 2 of 255, and a grey test picture is identical. On hard edges
between strong colours they differ more, because the two enlarge the colour planes differently.
