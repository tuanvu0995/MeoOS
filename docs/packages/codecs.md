# Media codecs: the optional add-on

**Debian's own FFmpeg, downloaded by the user's computer straight from Debian.** MeoOS hosts and rebuilds nothing,
and ships no H.264, H.265 or AAC decoder of its own. VP8, VP9, AV1, Opus and Vorbis are built in already. The
programs that use the add-on to play those formats are their owners' work. **The Video app uses it on amd64**
([video.md](../apps/video.md#15-the-codec-add-on)): tried in QEMU with test films, not on a real PC. On ARM64 the add-on can
be installed and Video does not use it. This is not legal advice.

Built for **amd64** and **ARM64**, each with pinned lists of its own, from the same Debian snapshot; other computers
are offered nothing.

## What is installed

    /data/codecs/ffmpeg63/version       the version of the list it was installed from, one line
    /data/codecs/ffmpeg63/lib/          every library, flat, and Debian's loader; owned by root

The folder exists only when it is complete. A program that uses it starts Debian's loader from `lib/` and points it
at the same folder: nothing of the system's own C library is mixed in.

| Lists 9.1-3+20261225 | amd64 | ARM64 |
|---|---|---|
| FFmpeg | 9.1 (`libavcodec.so.63`, `libavutil.so.61`, `libswresample.so.7`), Debian `7:9.1-3` | the same |
| glibc and its loader | 2.44, Debian `2.44-6` (`ld-linux-x86-64.so.2`) | the same (`ld-linux-aarch64.so.1`) |
| Libraries | 99, from 89 packages | 98, from 88 packages |
| To download | 48.1 MiB | 43.3 MiB |
| Installed | 128.1 MiB | 106.8 MiB |

The packages that only **write** video or sound (`libx264`, `libx265` and others) cannot be left out: `libavcodec`
names them, so the loader refuses it without them.

Its icon is `rust/c3apps/src/apps/mediacodecs.icon.txt`, converted with `sdk/tools/c3pkg.py icon` and compiled into
Software.

## The pinned list

`codecs/ffmpeg63-<arch>.list` (and, for [the browser](#the-browser), `codecs/gstlibav-<arch>.list`), with `<arch>`
`amd64` or `arm64`, names one Debian snapshot, each package with its place in the archive, size and SHA-256, and each
library with the name it gets, size and SHA-256. It holds no file of Debian.

    python3 tools/codecs-list.py --snapshot <time> --keyring <Debian's archive keys> --arch <arch> \
        -o codecs/ffmpeg63-<arch>.list --gstreamer codecs/gstlibav-<arch>.list

The lists are of Debian **testing**. Unstable can hold newer builds of the same versions, linked against other
libraries, so a list made from it is not the same list.

`tools/codecs-list.py` runs on a developer's computer. It takes the index of the snapshot only if the signature of
`InRelease` verifies against the keyring, then follows `DT_NEEDED` from the three FFmpeg libraries and the loader.
The lists are compiled into the kernel (`tools/c3pkg/c3pkg.mk`) and into the Software app (`rust/pkgcore`), so new lists arrive with a
system update.

## Installing, updating, removing

In **Software**: "Media codecs" is offered in the **Available** tab and, once installed, listed in **Installed**
with Source "Debian" and Remove. Installing and removing take an administrator's password (the actions
`codecs-install` and `codecs-remove`, target `Media-codecs`). The window that installs is a process of its own:

    software --codecs ["<film name>"]

It asks (with "This video needs them to play." when a player names the film), shows the download, and ends with status **0** when the
codecs are installed and **1** when not. It works while another Software is open. This is how a player asks for
them: Video does so on amd64.
If they are already installed in the offered version it ends with 0 at once.

It is **not** a package of the kind in [packages.md](packages.md), so `pkg_dependencies()` does not report it: the
sandbox has a rule of its own for it: the libraries in the folder are read like the system's, by every app
([sandbox-design.md](../security/sandbox-design.md#the-codec-folder)).

In a root shell: `pkg codecs` (what is installed), `pkg codecs install <folder>`, `pkg codecs remove`.

```mermaid
flowchart LR
    S[Software] -->|consent, begin| K
    S -->|thread| P[pkgcore codecs, as the user]
    P -->|HTTPS| D[snapshot.debian.org]
    P -->|checked, unpacked files| F[~/.downloads/codecs/stage]
    F -->|commit| K[kernel: pkg_codecs.c]
    K -->|hash while copying, one rename| C[/data/codecs/ffmpeg63/]
```

1. **`pkgcore::codecs::fetch`** (`rust/pkgcore/src/codecs.rs`), in a thread of Software, without privileges: downloads each package of the
   list, checks size and SHA-256, reads `data.tar.xz` out of the `ar` file (`rust/archive` for tar,
   [`xz4rust`](../project/third-party-notes.md) for xz) and writes the listed libraries into one folder. A download that stopped
   is continued, and a package that is already unpacked is not fetched again.
2. **The kernel** (`kernel/pkg_codecs.c`) trusts none of that. For every file of its own copy of the lists it copies
   the prepared file into a folder only root can write, hashing while it copies, and refuses the whole install if one
   differs. Then the version is written, the disk is synced and the folder gets its name by one rename. An older
   version is moved aside just before and deleted after; a power cut between the two leaves the old one, put back at
   boot.
3. **Updating** is the same with a newer list: the new folder replaces the old one as a whole.

The system call is `C3_pkg_codecs` (0x10D1, `sdk/include/pkg.h`): state, begin (uses up the consent), commit, remove.
It needs the "system" permission class. The consent given at "begin" lasts an hour for that program.

Disk space: about twice the installed size and one package are needed while installing.

## Video decoder

The kernel's rules for the system program `/system/apps/video-decoder` ([video.md](../apps/video.md#15-the-codec-add-on)) are
built:
started without files, network, windows and spawning, it reads `/data/codecs/ffmpeg63/lib`
([sandbox-design.md, "The codec folder"](../security/sandbox-design.md#the-codec-folder)). The glibc loader and every library
it needs, `libc` included, are in that folder: a link out of it opens nothing.

It loads the libraries, maps the shared memory and closes its descriptor, restricts itself to the player
level while it still has one thread, and only then opens the codec (whose set-up data comes from the file) and reads
packets. With the rights mask and the player level together it can still:

| | Calls |
|---|---|
| memory | `brk`, `mmap` (anonymous; no file), `mprotect`, `munmap`, `madvise`, none executable |
| descriptors it kept (pipes, files read-only) | `read`, `readv`, `pread64`, `lseek`, `fstat`, `write`, `writev`, `fcntl`, `close`, `ppoll`, `ioctl` with `FIONBIO` and playback requests |
| itself | `getpid` and the like, `set_tid_address`, `sched_yield`, `sched_getaffinity`, `futex`, `umask`, signal handlers and masks, resource limits, `uname`, `exit`, `C3_set_tls` |
| other | time and sleep, `getrandom`, `C3_log`, `C3_time_format`, `C3_batch`, `C3_sbx_restrict` |

No path, socket, window, new descriptor, signal to a task or new thread. This is narrower than the compute level
(which has `dup`, `pwrite64`, `ftruncate` and `kill`), so no call to enter that level is needed. `abort()` cannot
signal itself: the program ends with `exit`.

**Missing:**

| Missing | Today |
|---|---|
| decoding threads | a process with a rights mask cannot `clone`, so FFmpeg has to use one thread. Proposed: let a codec reader, once restricted, `clone` and `set_robust_list` (the player level limits it to 8 threads); FFmpeg's threads are then made under the level when the codec is opened |
| threads made before restricting | `C3_sbx_restrict` refuses (`-EBUSY`). Allowing it needs every other thread out of its system call while descriptors and mappings are checked |

Whether one thread decodes 1080p fast enough has not been measured.

A process that maps a memory file another one can still write must require `F_SEAL_SHRINK` (`F_GET_SEALS`) before
mapping it: after a shrink, the first touch of a page past the new end ends the process that touches. The contents
can still change under the reader, so it copies what it checks. `F_SEAL_WRITE` cannot be added while the file is
mapped.

## The browser

Lara's engine (the library package `webkit`, [packages.md](packages.md#the-first-library-webkit)) decodes through
GStreamer, so it needs GStreamer's FFmpeg plugin, `libgstlibav.so`. It is a **second part** of the add-on with a list
of its own, `codecs/gstlibav-<arch>.list`:

| | gstlibav list 1.28.10 |
|---|---|
| Plugin | Debian `gstreamer1.0-libav` 1.28.10, same snapshot as the first list |
| Also | `libavformat.so.63`, `libavfilter.so.12` and what they load beyond the first list |
| Libraries | 71, from 63 packages |
| To download | 31.0 MiB more (amd64), 28.6 MiB (ARM64) |
| Installed | 66.1 MiB more (amd64), 60.9 MiB (ARM64) |

**When it is fetched.** Only where `webkit` is installed (the kernel looks for `/data/apps/webkit/pkg.info`): the
library is what brings GStreamer, and Lara cannot be installed without it. Its files go into the same folder,
`/data/codecs/ffmpeg63/lib`, and the installed version ends in `+gst1.28.10`.

* Codecs installed with `webkit` there: both parts at once.
* `webkit` installed **later**: Software offers "Media codecs" again, and downloads the second part only. The files
  already installed are taken from the installed folder, checked like any other. Nothing is downloaded without the
  user asking: it needs an administrator, as every install does.
* `webkit` removed: the installed part stays and nothing is offered.

**What the loading process has to have.** The second list leaves out what the engine brings itself, and what only
that needs (`PROVIDED` in `tools/codecs-list.py`): glibc (2.43 or newer), GStreamer 1.28 and its base libraries,
GnuTLS, OpenSSL and the Kerberos GSS library. An engine without one of these cannot load the plugin.

**What the browser has to do** (**Planned**, in Lara; [sandbox-design.md](../security/sandbox-design.md#the-codec-folder) has what
the sandbox allows):

* Put the folder **after** its own libraries in the loader's path (it holds a whole C library), add it to
  `GST_PLUGIN_PATH` (the plugin is the only file there whose name ends in `.so`), keep the GStreamer registry where
  it can be rebuilt, and work as before when the folder is not there.
* The browser cannot ask whether the codecs are installed (`C3_pkg_codecs` is for system programs), nor open
  `software --codecs` (an app may start a program without arguments only): offering the download from a page is not
  possible yet.

## Security updates

Debian fixes FFmpeg often, and a pinned list does not move by itself: each fix needs a new list from a new snapshot
and a system update. **Without somebody who does this, users keep decoders with known flaws**, on files from the
network. It is the main cost of this design.

## What other parts have to provide

| Owner | What |
|---|---|
| sandbox | read and execute access to `/data/codecs/ffmpeg63` for the programs that decode (Video's decoder, `lara`), and to nobody else |
| Video, `lara` | using the libraries. Video does: its program `video-decoder` ([video.md](../apps/video.md#15-the-codec-add-on)) and `software --codecs "<film>"`; `lara` does not yet |
| Administrator dialog | wording of `codecs-install` and `codecs-remove` |

## Open

1. Who makes the new lists.
2. That downloading Debian's build leaves MeoOS clear of the patent question is a reading, not a checked fact.
3. The ARM64 lists have not been tried with a film: the install is tested, decoding with these exact files is not.
