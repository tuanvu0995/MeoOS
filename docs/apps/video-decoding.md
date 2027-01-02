# Video decoding

`rust/videodec` turns AV1, VP9 and VP8 packets into pictures. [c3container](media-containers.md) supplies the packets,
[c3video](video.md) draws the pictures.

**Status:** used by the Video app. H.264 and H.265 are not in this library: on the PC the
[codec add-on](video.md#15-the-codec-add-on) decodes them, in a program of its own.

## Interface

```rust
let mut decoder = Decoder::open(Codec::Av1)?;                // or open_threaded(Codec::Av1, cores)
decoder.send(&packet.data, packet.time)?;           // one whole packet, in the order of the file
while let Some(shown) = decoder.next()? {           // shown.time, shown.picture
    converter.draw(&shown.picture, 0, &mut screen, stride, width, height);
}
decoder.flush();                                    // after a jump; go on with a key frame
```

- A picture borrows the decoder's memory until the next call. Convert or copy it before going on.
- An error concerns one packet. Go on with the next one; pictures may be wrong or missing until a key frame.
- Pictures are limited to 8192x4352 pixels. Larger ones give `Error::TooLarge`.
- A stream whose colours are stored as red, green and blue is decoded, but `c3video` shows it in wrong colours.

### A still picture for file lists

`poster::poster(source, max_width, max_height)` opens a file and returns the size at which it is shown, its length, and
one image: the cover inside an MP4 file (as JPEG or PNG bytes), or else the last key frame within the first tenth,
turned the right way and scaled down. It decodes no more than that frame, or up to 32 packets where the file is
damaged. When this build has no decoder for the codec, the image is `Err(Failure::NoDecoder)` and the size and length
are still right. Covers in Matroska files are not read.

It reads the file's header and one place in the middle, 1 to 3 MB for a Full HD clip. A recording without a stated
length is stepped through once: 33 MB for two hours, the worst case.

Decoding runs C code on untrusted files, so call this in a sandboxed helper program and never in the file manager.
`cargo run --release --example poster -- VIDEO OUT.ppm` shows the result.

### Previews

`rust/video-thumbs` joins `poster` to the preview protocol in [images.md](images.md#previews-thumbs): `handle` answers
one media request with the picture, the size and the length, and the helper reads the file only through the program
that asked. A cover is scaled inside the helper. A file without a decoder here, or with damaged pictures, still gets
its size and length. A request with a side of 0 asks for those two only: nothing is decoded. A size above `thumbs::protocol::ORIGINAL_MAX` is left out, because the client takes it for
nonsense.

The helper is the Video program itself, `video --previews`, because the decoders are most of either; the preview part adds
86 KB to it. It opens no window and no file. The program that wants previews starts it like this, sets both pipes to
non-blocking and gives them to a `thumbs::driver::Driver` with requests of `Kind::Media`:

```rust
Command::new("video").arg("--previews").no_permissions()
    .stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null).spawn()
```

`rust/c3apps/src/bin/previewprobe.rs` is a complete example. In MeoOS under QEMU a 1280x720 film took 100 to 170 ms, one
without a decoder 7 ms (busy host).

## Inside

| Codec | Library | Notes |
|---|---|---|
| AV1 | [dav1d](../../third_party/dav1d/README.c3os) 1.5.4 | all profiles, 8 to 12 bits, film grain |
| VP8, VP9 | [libvpx](../../third_party/libvpx/README.c3os) 1.15.2 | decoders here (the VP8 encoder beside them is [rust/videoenc](capture-design.md#4-recording)'s); VP9 profiles 0 to 3, 8 to 12 bits |

Both are C, unmodified, and the ones that browsers and media players use. The Rust port of dav1d needs `std`.

- `src/glue.c` joins both libraries behind five functions; `src/ffi.rs` repeats its declarations. Only `src/lib.rs`
  contains `unsafe` code.
- `build.rs` compiles everything with `<arch>-elf-gcc`, or with the compiler that `VIDEODEC_CC` names; for the host
  with `cc`. ARM64 gets the NEON code, other machines plain C.
- On amd64 MeoOS decodes with the C code of both libraries, as compiled for baseline x86-64 (SSE2). Their x86 assembly
  is not vendored: it is built with `nasm`, which the PC's build machine does not have. Adding it means vendoring
  `src/x86` of dav1d and the x86 files of libvpx with a configuration of its own, installing `nasm`, and choosing the
  code by the processor's features.
- NEON is used in soft-float programs too. That is safe because no function passes floating-point numbers and the
  kernel saves the registers of each process. It must not be linked into the kernel.
- From the program the libraries need only `malloc`, `calloc`, `realloc`, `free`, `abort`, `memcpy`, `memset` and
  `memcmp`. `freestanding/` holds the C headers they include, and `src/setjmp.S` (ARM64) and `src/setjmp_x86_64.S` the
  jump that libvpx uses to leave a damaged frame.
- Threads are optional (section "Threads"). `freestanding/pthread.h`, `semaphore.h` and `sched.h` are the part of
  POSIX that the libraries use, over the threads of the C library (`sdk/include/c3thread.h`).

## Threads

`Decoder::open` works in the caller's thread. `Decoder::open_threaded(codec, n)` lets dav1d and libvpx use up to `n`
threads, at most 4. Either way every packet gives the same pictures at the same time: nothing is delayed or held back.

| Codec | With threads | Not used |
|---|---|---|
| AV1 | dav1d's workers on tiles and on the filters inside one picture (`max_frame_delay` 1) | pictures in parallel: it would delay the first picture after a jump and need draining at the end |
| VP9 | tiles, and rows inside a tile (`VP9D_SET_ROW_MT`), the loop filter beside them | |
| VP8 | none | its workers wait for each other by spinning |

The Video player asks for one thread per core. With its first thread that stays within the 8 a restricted player may
have ([sandbox-design.md](../security/sandbox-design.md#threads)). The preview helper (`video --previews`) stays in one thread.
When the threads cannot be made, the player decodes without them.

## Hostile files

A video from the network is untrusted input and these are large C libraries, so the player gives up its rights before
it decodes (see [video.md](video.md)). `tests/damage.rs` damages good streams at random. A short run is part of
`cargo test`; a long one:

```
VIDEODEC_FUZZ_SECONDS=600 VIDEODEC_FUZZ_SEED=7 cargo test --release --test damage -- --nocapture
```

58,000 damaged streams ran on x86-64 with gcc's address and undefined-behaviour checks: no memory error. Some VP9 data
made sums overflow in libvpx's inverse transforms, so `build.rs` compiles with `-fwrapv`. 13,000 more ran through the
ARM64 build for MeoOS under `qemu-aarch64`, without a crash or a hang; the assembly itself has no such checks. This
does not prove that no fault is left.

## Measurements

Code and tables for ARM64, linked with `--gc-sections`: 1.14 MB for the three codecs, and 146 KB of zeroed memory.

One thread of an x86-64 cloud machine at 2.3 GHz, plain C, 1920x1080 at 30 pictures a second (synthetic, 6 to
14 Mbit/s):

| Codec | Decode, average | Longest | Convert and draw 1:1 | Peak memory of the program |
|---|---|---|---|---|
| AV1 | 22 ms | 166 ms | 12 ms | 44 MB |
| VP9 | 26 ms | 57 ms | 10 ms | 35 MB |
| VP8 | 12 ms | 64 ms | 10 ms | 24 MB |

This is the slow path: the same clips take FFmpeg 4 to 12 ms with the assembly for that machine. With NEON, on an
Apple M2 Pro under macOS, busy with other work, one thread, 1920x1080: AV1 11 ms, VP9 17 ms, the longest picture 60 to
119 ms; converting and drawing 1:1 4 ms.

## Changing it

- Tests: `cargo test` in `rust/videodec` and in `rust/video-thumbs`, then `python3 tools/video-test.py`: 22 clips in
  every size, bit depth and colour format, each pixel equal to FFmpeg's. Its help shows how to check the ARM64 code on
  another machine.
- A new library version: the first lines of `third_party/dav1d/vendor.py` and `third_party/libvpx/vendor.py`.
