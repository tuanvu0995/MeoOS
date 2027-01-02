# Archives: zip, tar and gzip

Read this when you list, extract or create archives, change `rust/archive`, or add a format.

State: the library `rust/archive`, the commands `tar`, `gzip`, `gunzip`, `zcat`, `zip`, `unzip`
([archive-commands.md](../system/archive-commands.md)) and the Archiver app ([archiver.md](archiver.md)) exist. **Planned**:
the entries in Files, and the formats xz, zstd, bzip2 and 7z (reading).

## Shape

```
 archive commands, Archiver app          own the files, the windows, the messages
        |  implements Fs, Source, Sink
 rust/archive    Extract, Compress       jobs, one small step at a time
                 Reader, Writer          one interface over the formats
                 zip  tar  gzip          the containers, written for this project
                 deflate                 -> miniz_oxide (the only dependency)
```

The library is `no_std` with `alloc`, forbids `unsafe`, and makes no system call. A program hands it three things:

| Trait | Is | Note |
|---|---|---|
| `Source` | archive bytes, read by position | without a size it is a stream (a pipe): tar and gzip work, zip does not |
| `Sink` | archive bytes, written in order | zip also needs `patch`, to fill in sizes afterwards |
| `Fs` | the file calls of a job | no call may follow a symbolic link in the last part of a path |

Files never parses archives. It starts the Archiver, a process of its own, so a bug in a parser cannot take a file
manager with it.

## Using it

A job does at most 32 KB of data or one entry per `step`, so a window calls it from its frame loop, draws
`progress()`, and calls `cancel()` when asked:

```rust
let reader = Reader::open(Box::new(source), "photos.zip")?;
let options = ExtractOptions { tag: pid, max_bytes: free_space, max_name: 63, ..Default::default() };
let mut job = Extract::new(reader, "/home/meo/Downloads", "photos.zip", options);
while !job.step(&mut fs)? { /* draw job.progress(), or job.cancel(&mut fs) */ }
job.result();   // Some("/home/meo/Downloads/photos")
job.skipped();  // entries left out, with the reason
```

`ExtractOptions::within` and `only` take a part of an archive: the chosen files and folders of one of its folders.

`Compress` works the same way: it measures the input first, then writes. `Compress::new` puts a new archive beside the
files, under a free name; `Compress::to_sink` writes into a sink of the caller, such as a pipe (tar only) or a file
that the caller renames itself. `GzipReader` and `GzipWriter` handle a plain `.gz` without an archive inside.
To list an archive, call `Reader::next_entry` until it returns `None`. The complete example is `rust/archive/examples/arc.rs`.

Two steps are not small: removing a large unfinished folder after Cancel, and reading a folder with very many files.

`ZlibReader` unpacks a bare zlib stream, checksum included, for formats such as PNG, so that no other crate brings its
own decompressor. With LTO a program that uses only this does not carry zip or tar.

### Where the files go

| `Place` | For | Behaviour |
|---|---|---|
| `Tidy` | a double-click | Unpacks into the hidden folder `.extract-<tag>` next to the result, then renames. One top item moves out as it is; several stay together in a folder named after the archive. A taken name gets a number (`photos 2`). `__MACOSX/` is dropped, and so are the `._name` files that macOS tar adds (AppleDouble, known by their first bytes, not by the name alone). An error or Cancel leaves nothing. |
| `Merge` | commands | Into the destination and the folders already there. Each file gets a hidden name first and is renamed when complete. Existing files are replaced only with `overwrite`. After an error or Cancel the unfinished file is removed and the files completed before it stay. |

`Compress` writes `.compress-<tag>` and renames it at the end. A process that is killed leaves its hidden file or
folder behind: the program, not the library, removes old ones.

## Formats

| Format | Read | Write |
|---|---|---|
| zip | stored and deflated entries, zip64, data descriptors, data in front of the archive (self-extracting files) | deflated, level 6; zip64 when an entry, the archive or the number of entries needs it |
| tar | v7, ustar, GNU long names and large sizes, pax `path`, `size`, `mtime` | ustar; a pax header in front of an entry that does not fit |
| gzip | several members; zeros or other data after the last one are ignored | one member |
| tar.gz | as tar | as tar |

The contents decide the format, not the file name. Only an all-zero file needs its name: `empty.tar` is a tar.

* **Names** that are not UTF-8 are read as code page 437, the old zip encoding. Zip names made on systems with another
  code page come out wrong; the files are intact.
* **Attributes.** Only "executable" is kept: files get mode 0644 or 0755, folders 0755, always owned by the user who
  extracts. Times are listed and written into new archives, but not set on extracted files, because the file system
  keeps no modification times yet.
* **Not supported**, with a clear error and nothing left behind: encrypted zip (`Error::Encrypted`), other zip methods,
  zip in several parts (`Error::Unsupported`). Sparse tar entries are skipped and reported.
* **Large files.** Sizes are 64 bits throughout. What the running system can store depends on its file system.

## Safety

An archive is hostile input. The rules live in `src/name.rs` and `src/extract.rs`:

1. **Paths.** An absolute path, `..`, a backslash, a control character, a name longer than `max_name`, a path over 1024
   bytes or more than 100 levels deep: the entry is skipped and reported.
2. **No links, no devices.** They are skipped, so no later entry can be written through one. A link that is already in
   the destination is not followed either.
3. **Nothing is overwritten**, except in `Merge` with `overwrite`. Of two entries with the same name the first is kept
   in `Tidy`.
4. **Bombs.** Written bytes are counted against `max_bytes`, which the program sets from the free space, and created
   files and folders against `max_entries`. Zip entries that share data, the trick behind the worst zip bombs, are an
   error.
5. **Checksums.** Zip and gzip checksums and sizes are verified. In `Tidy` nothing appears in the destination before
   everything was verified. tar itself has no checksum of its contents.
6. **Memory** stays at about 0.2 MB to read and 0.4 MB to write, whatever the archive says. Creating a zip also
   keeps about 60 bytes and the name for each file.

Names that differ only in case, or only in how an accented letter is encoded, are different files, because the MeoOS
file systems treat them so. Source packages for Linux rely on this.

Left to the programs: refusing system folders as a destination, removing old hidden files, choosing the
messages, and limits of the sandbox ([sandbox-design.md](../security/sandbox-design.md)).

## Tests

No QEMU is needed.

| Command | Checks |
|---|---|
| `cargo test --release` in `rust/archive` | round trips, hostile archives, archives cut at every byte, 20,000 randomly damaged archives, the need for stack |
| `ARCHIVE_FUZZ=1000000 ARCHIVE_SEED=7 cargo test --release random_damage` | more rounds, from another start |
| `python3 tools/archive-test.py` | archives from Python, `tar` and `zip` are read; ours are read by Python, `tar` and `unzip` |
| `python3 tools/archive-test.py --large` | the same with an archive over 4 GB (14 GB of disk, some minutes) |

The test file system in `tests/common/mod.rs` panics when a job leaves the destination or goes through a link, so
every test is also a safety test. Without `--release` the stack test is left out: the compressor's 64 KB state is
built in place only when optimised.

## Cost

Measured with `opt-level = "s"` and LTO: a program with both jobs and all formats is 87 KB of aarch64 code, of which
`miniz_oxide` is 26 KB (with `adler2`, which it always pulls in and this library does not call). The jobs run on a stack of 32 KB. On one 2020s x86 server core, text is compressed at about
30 MB/s and extracted at about 180 MB/s; not measured on MeoOS yet.

`miniz_oxide` (Rust, MIT, Zlib or Apache-2.0) was chosen over an own DEFLATE because it is safe code, widely used
and tested, and small. The containers are ours because the available crates need `std`, hold
the directory in memory, or do not let a caller stop between two steps.

## Adding a format

A single-stream compression (xz, zstd, bzip2) becomes another variant of `Stream` in `src/tar.rs`, next to gzip, and
is recognised by its first bytes in `Reader::open`. A container (7z) becomes a variant of `Inner` in
`src/reader.rs` with `next`, `read` and `leave`, as `src/zip.rs` has. Then: its extension in `archive_stem`, a seed in
`random_damage`, an archive made by another program in `tools/archive-test.py`, and the table above. RAR is left out: the
licence of its source does not allow what a free system needs.
