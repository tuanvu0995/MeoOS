# Archive commands: tar, gzip, gunzip, zcat, zip, unzip

Read this when you use these commands, change them, or write another program that extracts or creates archives.

The six commands are one program, `/system/apps/archive-tool`, that looks at the name it was called by. The names
are aliases in the program loader (`aliases` in `proc/exec.c`), so `which tar` shows the program. All format code is
in the library `rust/archive` ([archives.md](../apps/archives.md)); there is no second compressor or parser.

| File | Contents |
|---|---|
| `rust/c3apps/src/apps/arctool/` | the commands: `args.rs` (command lines), `tar.rs`, `gzip.rs`, `zip.rs`, `mod.rs` (messages, shared jobs) |
| `rust/c3apps/src/arcfs.rs` | the library's `Fs`, `Source` and `Sink` over the system's file calls; for any program that uses the library |
| `rust/c3apps/src/arcpath.rs` | absolute paths, names inside archives, the system folders |

## Commands

| Command | Does |
|---|---|
| `tar -c [-z] [-v] [-f a.tar] [-C dir] file...` | create; `-z` compresses with gzip; names are taken in `dir` |
| `tar -x [-v] [-f a.tar] [-C dir]` | extract into `dir` (default: here), replacing files that exist |
| `tar -t [-v] [-f a.tar]` | list; `-v` adds type, execute bit and size |
| `gzip [-cdfk] [file...]` | `name` becomes `name.gz`, and `name` is removed |
| `gunzip [-cfk] [file.gz...]` | `name.gz` becomes `name`, `name.tgz` becomes `name.tar` |
| `zcat [file.gz...]` | unpack to the output |
| `zip [-r] archive.zip file...` | create a new archive; `.zip` is added to a name without a dot; `-r` takes folders |
| `unzip [-l] [-o] [-d dir] archive.zip` | list (`-l`), or extract; existing files are kept unless `-o` |

* `tar` also takes the old form without a dash (`tar czf a.tgz dir`). Without `-f`, or with `-f -`, the archive is
  the input or the output.
* `tar -x` and `tar -t` find out the format from the contents, so `-z` is not needed to read. A zip file can be
  read this way too, from a file only.
* `gzip`, `gunzip` and `zcat` without a file, or with `-`, work from the input to the output. `-c` writes to the
  output and keeps the file, `-d` unpacks, `-k` keeps the file, `-f` replaces an existing one.
* Exit status: 0 success, 1 failure (also when only some entries or files failed), 2 wrong usage.
* Errors go to the error stream as `name: path: reason`.

```sh
tar -czf project.tgz project
tar -czf - project | tar -xzf - -C /tmp/copy
cat notes.tar.gz | gunzip > notes.tar
zip -r photos.zip Pictures
unzip -d /tmp/photos photos.zip
```

## Safety

The rules of the library apply ([archives.md](../apps/archives.md#safety)). The commands add:

* **System folders.** Nothing is extracted into `/bin`, `/data`, `/dev`, `/etc`, `/proc`, `/system` or `/var`, and
  nothing new is created directly in `/`, not even by root and not through `tar -C /`. The check is made on every
  file and folder that extraction would create or replace, not only on the destination.
* **Space.** Extraction and `gunzip` of a file write at most the free space less a reserve (2 %, at least 256 KB),
  so that a small archive cannot fill the disk to the last block.
* **Complete or absent.** A new file (`tar -cf`, `zip`, `gzip`, `gunzip`) is built under the hidden name
  `.compress-<pid>` and renamed when complete; extracted files use `.extract-<pid>`. An error removes it.
* **No accidents.** `gzip`, `gunzip` and `zip` do not replace an existing file (`gzip -f` and `gunzip -f` do).
  `zip` never adds to an existing archive. An archive that lies in a folder being packed does not contain itself.

## Limits

* Ctrl-C ends the program at once, so the unfinished hidden file (`.compress-<pid>` or `.extract-<pid>`) stays.
  It is replaced by the next run that gets the same process id, and can be removed by hand.
* When the output is redirected with `>` and the disk fills up, the shell reports the write error; the command
  cannot see it and ends with status 0.
* The terminal is not told apart from a pipe: `gzip` with no file reads what is typed (end it with Ctrl-D), and
  compressed data written to the terminal is not refused.
* Members cannot be picked out of an archive, and there are no compression levels.
* Modification times are not kept, because the file system has none: new archives carry none.

## Tests

| Command | Checks |
|---|---|
| `tools/arctool-test.sh` | command lines, path handling and system folders, on a host |
| `tests/run.sh 14_archive` | every command in QEMU: round trips, pipes, existing files, an archive with hostile paths |
