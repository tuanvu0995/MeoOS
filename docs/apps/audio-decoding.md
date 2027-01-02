# Audio decoding

`rust/audiodec` turns compressed audio into 16-bit interleaved stereo, the format `/dev/dsp` takes. It is a library
without OS calls, for every app that plays sound: Music opens files with it, Video hands it the packets of a film's
sound track. Its tests run on the host.

**Status:** the crate, its host tests and builds for `aarch64-unknown-none` and `-softfloat`. No app uses it yet, and
it has not run inside the OS.

## What it reads

| Codec | `AudioFile` (whole files) | `Decoder` (packets) | Limits |
|---|---|---|---|
| MP3 (MPEG 1, 2, 2.5 layer III) | `.mp3` | yes | |
| FLAC | `.flac` | yes | up to 8 channels, 24 bits (cut to 16) |
| Vorbis | `.ogg` | yes | up to 8 channels |
| Opus | `.opus` | yes | channel mapping family 0: mono and stereo. Output is always 48 kHz |
| PCM, A-law, µ-law, ADPCM | `.wav` | no | |

`.m4a` is an MP4 file: `rust/songfile` below reads it. There is no AAC decoder ([Patents](#patents)).

More than two channels are mixed down (`src/downmix.rs`: centre and rear at -3 dB, no low-frequency channel). The sample rate is
never changed: the system mixer does that.

## Any song: `rust/songfile`

`songfile` puts `audiodec` and the container reader `rust/c3container` behind one interface, so that an app does not
care which one a file needs. Apps that play or show songs use this crate; `audiodec` alone is for packets.

| Call | For |
|---|---|
| `describe(source)` | codec, length, title, artist, album, cover and more, without decoding: the scan of Music, previews in Files |
| `Song::open(source)`, then `next_chunk`, `seek` | playing; `.m4a` starts and ends exactly with the music |
| `cover_rank(file_name)` | the picture that serves as cover for the songs in its folder: `cover`, `folder`, `front`, `album`, as `.jpg`, `.jpeg` or `.png` |

- `describe` stops with an error after reading 32 MB, which bounds its memory too. A cover above 8 MB is left out, a
  text is cut at 1 KB. For one-minute files it read 1 to 15 KB plus the cover (MP3, FLAC), 125 KB (Ogg) or 250 KB
  (`.aac`). The cover is the picture file as embedded; decode it in a process that may crash.
- `describe` runs no decoder and no C code. Its crates have no `unsafe` code of their own; small libraries below them
  (`hashbrown`, `bytemuck`, `smallvec`, `spin`) do.
- ALAC, the lossless codec of some `.m4a` files, is not supported.
- `cover_id(bytes)` names an embedded cover by a hash, so the songs of an album share one thumbnail.

## The helper for songs: `rust/song-helper`

Programs that only list songs (Files, the scan of Music) do not parse them: a damaged file could end the program. They
start a helper process that has no file rights and talk to it with `thumbs::Client` and `Kind::Media`
([images.md](images.md), "Previews"). The helper asks for the ranges it needs and answers with title, artist, album,
length, the cover's `cover_id` and the cover scaled to the size asked for.

- `song_helper::serve(pipes, unzip)` is all of its work. The program around it (standard input and output as pipes, the
  zlib reader of the `archive` crate as `unzip`) is **Planned**; starting it needs `spawn` with pipes.
- Longest side 0 asks for the texts only, which is what a scan wants.
- The artist of the album stands in for a missing artist. A cover that cannot be shown makes the request fail, with the
  texts and the length still in the answer.
- Reads below 16 KB are served from a block of that size, because each question is a trip through two pipes. The test
  files took 8 trips or fewer.
- Size: 447 KB in a soft-float program without the zlib reader.

## Interface of `audiodec`

```rust
let mut file = AudioFile::open(source)?;      // source: your impl of audiodec::Source (read, seek, len)
let tags = file.tags();                       // title, artist, album, track, year, cover...; call it once, first
let info = *file.info();                      // codec, rate, channels, frames
file.seek(30 * u64::from(info.rate))?;        // exact to the frame
while let Some(chunk) = file.next_chunk()? {  // chunk.start: frame number, chunk.samples: left, right, left...
    play(chunk.samples);
}
```

```rust
let mut decoder = Decoder::open(Codec::Aac, &config, rate, channels)?;
decoder.decode(packet, &mut pcm)?;            // appends to pcm, returns the number of frames
decoder.flush();                              // after a jump; start decoder.preroll() frames before the target
```

- `config` is the codec's setup data as the container stores it; the table is at `Decoder::open`.
- An error of `decode` concerns that packet alone. Go on with the next one.
- `AudioFile` cuts the silence that encoders add at both ends, so songs of one album join without a gap. With `Decoder`
  that is the caller's work, because the container knows the amounts. `Decoder::delay` is what the Opus setup data
  says; ignore it when the container reader has applied it already, as `c3container` does.

## Inside

| Part | Where |
|---|---|
| MP3, FLAC, Vorbis, PCM; readers for MP3, FLAC, Ogg, WAV; tags | [Symphonia](../../third_party/symphonia/README.c3os), Rust without `unsafe` in the parts used, changed to build without `std` |
| Opus | [libopus](../../third_party/opus/README.c3os), C, the fixed-point decoder; the one `unsafe` module is `src/opus.rs` |
| Tags in one form, covers | `src/tags.rs` |
| Seeking, encoder padding | `src/file.rs` |

Why these: Symphonia covers four codecs, their files and their tags in one memory-safe package. It has no Opus
decoder; libopus is the reference and small. Writing decoders of our own would add tens of thousands of lines that
read hostile files.

`build.rs` compiles libopus with `aarch64-elf-gcc` (or `x86_64-elf-gcc`), or with the compiler that `AUDIODEC_CC`
names; for the host with `cc`.

## Hostile files

A song from the network is untrusted input. `tests/damage.rs` damages good files at random, repairs Ogg checksums so
that the damage gets through, and plays and seeks in the result. A panic, more than 48 MB of memory or more than five
seconds fails the test. A short run is part of `cargo test`; a long one:

```
AUDIODEC_FUZZ_SECONDS=600 cargo test --release --test damage
```

These runs found five faults in Symphonia, all in damaged Vorbis and WAV headers; `port.py` fixes them. After the last
fix about 690,000 damaged Vorbis and WAV files passed. MP3, FLAC and Opus never failed. This does not prove that no
fault is left. Therefore:

- libopus is C, so a fault in it could write to memory: decode in the app's own process, never in a system service.
- An app that scans a whole folder should expect a panic: remember which file it is reading and skip it next time.

## Measurements

Size, everything linked into one program with link-time optimisation, `opt-level = "s"` (libopus `-O2`):

| Target | All codecs |
|---|---|
| `aarch64-unknown-none` | 637 KB |
| `aarch64-unknown-none-softfloat` | 660 KB |

Speed and largest heap use, one minute of 48 kHz stereo noise and tone, on one core of an x86-64 cloud machine (not
yet measured in MeoOS; expect much lower figures in soft-float programs, except for Opus and FLAC, which use integers):

| Codec | Times real time | Heap |
|---|---|---|
| FLAC | 1021 | 191 KB |
| Vorbis 160 kbit/s | 785 | 1785 KB |
| MP3 192 kbit/s | 429 | 462 KB |
| Opus 128 kbit/s | 363 | 220 KB |

## Patents

Not legal advice. MP3's patents have expired. FLAC, Vorbis and Opus are free to use. AAC has a patent pool that
is still active, so MeoOS ships **no AAC decoder**, neither as a binary nor as source
([public-release-checklist.md](../project/public-release-checklist.md)).

What a user sees:

- **Music** lists `.m4a` files with their tags and `.aac` files by name, marks them "Can't play" and passes over
  them ([music.md](music.md)).
- **Video** plays the picture of a film with AAC sound by the system clock, without sound and without a notice,
  unless the [codec add-on](video.md#15-the-codec-add-on) is installed (amd64).

## Changing it

- Tests: `cargo test` in `rust/audiodec`, `rust/songfile` and `rust/song-helper` (`SONG_HELPER_ROUNDS=300000` for a longer run
  with damaged files). `tests/fixtures/make.py` writes the test files again (needs ffmpeg).
- A new Symphonia or Opus version: the first lines of `third_party/symphonia/port.py` and `third_party/opus/vendor.py`.
