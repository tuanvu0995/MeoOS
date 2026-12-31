# Media container files

How MeoOS apps open video and sound files: the crate `rust/c3container`, which takes a file apart into tracks and
packets. It does not decode anything.

**Status.** Used by the Video app ([video.md](video.md)) and, for writing, by Capture
([capture-design.md](capture-design.md#4-recording)). **Planned:** reading .m4a files with it in the Music app.

`webm::Writer` writes what a screen recording needs and no more: one VP8 track, millisecond times, one cluster
in memory at a time (at most 30 s or 4 MB), the duration and the length patched in at the end, no index.

## 1. What it reads

| Files | Module | Notes |
|---|---|---|
| .mp4, .m4v, .m4a, .mov | `mp4` | ordinary and fragmented files; QuickTime sound descriptions 0, 1 and 2 |
| .mkv, .webm, .mka | `mkv` | with or without an index, a duration or known sizes; lacing; header stripping |
| .srt, .vtt | `subtitle` | also the text in SubRip, WebVTT, SubStation Alpha and MP4 text packets; styles are dropped |

`media::Codec` lists the codecs it names. A track with any other codec is still listed, as `Codec::Unknown`, so
that an app can say what it cannot play.

Not read:

- edit lists beyond a delay and one edit with its start and end (of several edits, only the first start is used);
- several sample descriptions in one MP4 track, and compressed QuickTime headers;
- Matroska tracks compressed with zlib (listed as `Unknown`), chapters, tags and attachments;
- encrypted tracks (listed with `encrypted` set; they cannot be enabled);
- MP4 files whose recording was never finished: they have no header, and `open` returns `Truncated`.

## 2. Using it

The app implements `Source` (a length and a read at a position) over an open file and calls:

| Call | Does |
|---|---|
| `Reader::open(source)` | recognises the format by content and reads the descriptions |
| `tracks()` | kind, codec, decoder set-up data, language, name of each track |
| `enable(track, on)` | chooses which tracks `read` returns; all are on at first |
| `read(&mut packet)` | next packet in decoding order; `Ok(false)` at the end. The packet's buffer is reused |
| `seek(time)` | goes to the last video key frame at or before `time` and returns its time |
| `mp4_tags()` | the tags of an MP4 file (title, artist, cover, ...), as raw key, type and bytes |
| `duration()`, `measure_duration()` | the stated length, or the length found by walking over the file |

All times are microseconds in an `i64`. `Packet::time` is the presentation time with edit lists and codec delays
already applied, so it may be negative for sound that only primes a decoder. `Packet::trim_end` says how much sound to
drop from the end of a packet, so that songs follow each other without a gap. In MP4 it comes from the end of the edit
and from the shortened duration of the last AAC, MP3 or Opus sample. `Track::config` has one form per codec whatever
the container; the table is at `media::Codec`.

A screen can stay still for minutes in a screen recording: the time between two frames has no upper limit, and the
last frame stays on until the next one.

## 3. Seeking

- **MP4**: the sample tables give the answer directly. In a fragmented file the first seek reads every fragment
  header once and keeps the start times.
- **Matroska with an index**: the index names a cluster, and the blocks in it are looked at to find the key frame.
  The index is only a hint. If it is missing, damaged or wrong, the next way is used.
- **Matroska without an index**: the reader steps from cluster to cluster by their sizes, reading only the time of
  each, then looks back for a key frame. The positions are kept for the next seek.

After a seek, packets of other tracks begin near the key frame, not exactly at it. The app decodes from the key
frame and drops what comes before the time it wanted.

## 4. Hostile files

The Video app reads files from anywhere, so the crate treats every file as an attack:

- `#![forbid(unsafe_code)]`, no dependencies, and no recursion that a file could deepen;
- a size is compared with the length of the file before memory is reserved for it;
- fixed limits, each a named constant: 64 tracks, 32 MB per packet, 64 MB for an MP4 header, 16 MB for a Matroska
  description or a fragment header, 131,072 samples per fragment, 1,048,576 clusters or top-level boxes;
- damage gives an `Error` or an early end. A damaged Matroska cluster of known size is skipped.

## 5. Cost

Measured on an x86-64 host. ARM64 code size with `opt-level = "s"`: 79 KB, including the parts of `core` and `alloc`
it pulls in. The MP4 tables stay in their packed form: walking all 517,501 packets of a two-hour file took 0.5 s and
13.5 MB of memory in total, header included. Seeking to the middle of the same film as a WebM without an index and
reading the rest took 0.2 s with a warm file cache.

## 6. Tests

| Command | Checks |
|---|---|
| `cargo test` in `rust/c3container` | small clips in `tests/data`, files built by hand, files cut off at every byte, and 4,000 damaged files |
| `C3_FUZZ=4500000 cargo test damaged_files` | the same with more damaged files (use an optimised test profile) |
| `tools/container-test.py` | 24 clips in every supported layout against `ffprobe`: time, size, key flag and CRC of each packet, and seeking |
| `cargo run --example packets FILE` | nothing; prints the tracks and packets of a file |

The clips in `tests/data` were made with FFmpeg from its own test pictures and tones.
