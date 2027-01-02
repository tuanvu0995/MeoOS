# Rust apps: the `meokit` and `c3apps` crates

How the Rust side is organised, how it reaches the kernel and how an app is built and registered. The toolkit
model and widget reference are in [ui-guide.md](../ui/ui-guide.md); this page is the structure underneath.

## What the crates are

There are two `#![no_std]` crates with `alloc`. `sdk/rust/meokit` is what an app is built from: the entry point,
panic handler and allocator, the bindings and the toolkit. `rust/c3apps` holds the system apps and uses meokit
by path, the way an app from outside would; meokit never depends on it. `c3apps` is a library with the code of
every app, and one small entry file per app in `src/bin/`. Cargo builds **one program per app**
(`src/bin/<name>.rs`), linked against the C library for apps (`user/lib`, `libc3.a`), which makes the system
calls. The build puts the programs into the read-only system image as `/system/apps/<name>`; each runs as a
user process of its own ([syscall-design.md](../kernel/syscall-design.md)).

- Profile: `opt-level = "s"`, LTO, `panic = "abort"`, one codegen unit (`Cargo.toml`).
- Toolchain: stable, pinned by `rust-toolchain.toml` to the channel and target.
- Dependencies: none outside the repository today. The rule for adding one is in
  [coding-style.md](../development/coding-style.md#4-rust-style).
- The make rules are in `user/user.mk`; the target triple comes from `arch/<arch>/arch.mk`.

An app that draws with Vulkan adds `sdk/rust/meovk` and is linked against glibc
([vulkan-package.md](../graphics/vulkan-package.md#3-rust)).

## Modules

All modules are in `sdk/rust/meokit/src`, except `pty.rs`, `apps/` and `bin/`, which are in `rust/c3apps/src`.
The "C side" column names the header whose functions the module binds. In a process these are implemented
by `user/lib` on top of system calls, with the kernel's names and prototypes.

| Module | Role | C side |
|---|---|---|
| `sys.rs` | allocator, panic handler, `println!`, time, sleep, `launch`, `show_in_files` ([sandbox-design.md](../security/sandbox-design.md#where-the-checks-happen)), clipboard, `kill_task`, argument conversion | `kernel.h`, `win.h` |
| `chooser.rs`, `chooserproto.rs` | the file chooser every app shares: `choose_open`, `choose_save`, `choose_save_as`; what it and the asker say to each other | ([ui-guide.md](../ui/ui-guide.md)) |
| `fs.rs` | `read_dir`, `read`, `read_max`, `read_to_string`, `write`, `create_dir`, `remove`, `rename`, `stat`, `exists`, path helpers, `disk_usage`; `File` (open for read, write, append or read/write; `read`, `write_all`, `seek`, `sync`; closed when dropped; `inherited(number)` takes one that the starting program passed); errors as `fs::Error` | `vfs.h` ([filesystem.md](../system/filesystem.md)) |
| `gfx.rs` | `Surface` with shapes, text and clipping; colour helpers | `gfx.h` ([gui.md](../graphics/gui.md)) |
| `net.rs` | `interfaces()`, `resolve`, `TcpStream`, `UdpSocket`, `NetError` | `netinfo.h`, lwIP sockets ([network.md](../network/network.md)) |
| `ssh.rs` | `Session` (key exchange, login, one session channel), `Secret`, key and known_hosts helpers; client side only | the SSH library `lib/ssh/`, `sdk/include/ssh.h` ([ssh-client-design.md](../network/ssh-client-design.md)) |
| `settings.rs` | typed get/set, `version()`, accent colour, time and account helpers used by System Settings (the time synchronisation among them: `time_sync`, `sync_time`, `set_time_server`), the time zone table (`time_zone_table`, open to every program) | `settings.h` ([settings.md](../system/settings.md)) |
| `notify.rs` | `notify(title, body)` | `notify.h` ([notifications.md](../ui/notifications.md)) |
| `share.rs`, `qr.rs` | folders shared on the local network and the sharing server's sockets ([sharing.md](../network/sharing.md)); a QR code of a short text | `share.h` |
| `random.rs` | `fill`, `bytes` from the kernel generator; fail when it is not seeded | `kernel.h` |
| `process.rs` | `Command` with pipes, `pass(number, file)` for an open file, `Child` ([apps.md](apps.md#starting-programs)); system apps only | `c3os_syscall.h` (`C3_spawn`) |
| `pty.rs` | `Pty`: open, spawn a shell, resize, read, write | `pty.h` ([pty-design.md](../system/pty-design.md)) |
| `alarm.rs` | alarms of the calling app: `set`, `list`, `cancel`, `dismiss` | `alarm.h` ([alarms.md](../system/alarms.md)) |
| `tz.rs` | time zone table reader: zone names, UTC to local time and back, city search; pure, no kernel calls | none ([clock.md](clock.md)) |
| `ui.rs` | c3ui: the immediate-mode toolkit (`ui::run`, `ui::attach` for a window the app created, `Ui`, widgets including `list_two_line` and `title_strip`, `theme`, menus) | `win.h` |
| `capture.rs` | `capture`, `targets`: the screen, a rectangle or a window as pixels | `win.h` ([gui.md](../graphics/gui.md#capture)) |
| `win.rs` | windows with options, outside the toolkit: `create` (frameless, no chip, no focus, placed by the app, covering), an event loop of the app's own, `begin_move`, `rect`, `resize` ([gui.md](../graphics/gui.md#windows-with-options)) | `win.h` |
| `editor.rs` | text editing logic shared by `text_input` and `text_area`, soft wrap; `Editor.wrap` and `Editor.paper` | none |
| `sandbox.rs` | permission status and requests, the app manifest macro | `sandbox.h` ([sandbox-design.md](../security/sandbox-design.md)) |
| `audio` (the crate `rust/c3audio`) | sound: `Player` and the never-waiting `output::Output` over `/dev/dsp`, master volume and mute over `/dev/mixer`; tested on the host | `sdk/user/lib/audio.c` ([audio-design.md](../system/audio-design.md#device-files)) |
| `recorder.rs` | Voice Recorder's names and rules without a window; tested on the host | none |
| `wav.rs` | WAV files with 16-bit PCM: header, parser, book-keeping of a recording; tested on the host (`tools/audio-test.sh`) | none ([audio-design.md](../system/audio-design.md)) |
| `notestore/` | the note store for Notes and Sticky Notes: Markdown files, folders, trash, safe save, search ([notes.md](notes.md)) | through `fs.rs` |
| `notestate/` | what Notes and Sticky Notes decide without drawing: save timing, `windows.conf` ([notes.md](notes.md)) | through `notestore` |
| `clock/` | what Clock decides without drawing: texts, stopwatch, timer, alarm rules, its data file; tested on the host (`tools/clock-test.sh`) | none ([clock.md](clock.md)) |
| `apps/` | one file per app (`pub fn main(args)`), listed in `mod.rs` | |
| `bin/` | one entry file per program: `meokit::app!(c3apps::apps::<name>::main);` | |

Do not declare `struct vstat` or `struct vdirent`, or the functions that fill them, anywhere but in
`meokit/src/fs.rs`; use `fs::metadata` and `fs::read_dir`. The system writes the whole struct into the caller's
memory, so a copy that has fallen behind `include/vfs.h` overwrites the stack of the program.
`tests/cases/24_file_structs.py` fails on such a copy.

## Memory, panics and lifetime

- The global allocator calls `kmalloc`/`kfree` of the C library: the heap of the process. Everything the app
  leaks is gone when the process ends. Alignments above 16 bytes are refused.
- A panic prints `[rust] app panicked: ...` and ends the process: only that app. Its windows are closed by
  the kernel. There is no unwinding, so destructors do not run on a panic.
- The stack is 1 MB of reserved address space; pages appear as they are touched.
- No floating point in the apps of `c3apps`: the target is soft-float. Avoid `f32`/`f64`.
- An app is one process driven by its event loop. Work that needs more cores goes into threads with `meokit::thread`
  and `meokit::sync` ([apps.md, "Threads of a program"](apps.md#threads-of-a-program)); the window stays with the
  first thread.

## How an app becomes a command

A new app can be a folder, `src/bin/<name>/`, that needs no line anywhere else: [app-layout.md](../development/app-layout.md),
which also says what rights it gets and which names are free. The files below are the older layout.

```
rust/c3apps/src/apps/<name>.rs    pub fn main(args: Vec<String>)
rust/c3apps/src/apps/mod.rs       pub mod <name>;
rust/c3apps/src/bin/<name>.rs     #![no_std] #![no_main]
                                  meokit::app!(c3apps::apps::<name>::main);
gui/compositor.c (optional)       a row in start_apps[] puts it in the Start menu
```

The file name in `src/bin` is the command name. `make` builds every program of `src/bin`, strips it and links
it into the system image (`tools/mksysimg.py`); nothing else is registered. The shell finds a program when a
word is neither a built-in command nor a package; `win_launch("name args")` starts it from the desktop;
`cat /proc/procs` lists the running ones. The model to copy is `apps/counter.rs` with `bin/counter.rs`; the
step-by-step recipe is in [ui-guide.md](../ui/ui-guide.md#2-hello-window-in-20-lines). A program that returns an
exit code writes its own `main` (see `bin/nettest.rs`).

## Apps in the tree

| Command | File | What |
|---|---|---|
| `capture` | `bin/capture/` (an app folder), crates `rust/capture-core`, `rust/videoenc` | Capture: screenshots and screen recording ([capture-design.md](capture-design.md)) |
| `explorer` | `apps/explorer.rs`, `folder.rs` (the view of one folder, apart from what is done with the items) | Files |
| `editor` | `apps/text_editor.rs` | Editor |
| `filechooser` | `apps/filechooser.rs` | Open and Save as, started by `meokit::chooser` ([ui-guide.md](../ui/ui-guide.md)) |
| `notes` | `apps/notes.rs` | Notes ([notes.md](notes.md)) |
| `stickynotes` | `apps/sticky.rs` | Sticky Notes |
| `photos` | `apps/photos/` | Photos ([images.md](images.md)) |
| `terminal` | `apps/terminal.rs`, `terminal_vt.rs` | Terminal ([terminal.md](terminal.md)); draws its own cell grid instead of using c3ui widgets |
| `taskmgr` | `apps/taskmgr.rs` | Task Manager |
| `recorder` | `bin/recorder/` (an app folder), `recorder.rs`, `wav.rs` | Voice Recorder ([audio-design.md](../system/audio-design.md#voice-recorder)) |
| `prefs` | `apps/prefs.rs` | System Settings; `prefs <page>` opens a page, `prefs privacy <app id>` with that app chosen |
| `archiver` | `apps/archiver/` | Archiver ([archiver.md](archiver.md)) |
| `archive-tool` | `apps/arctool/` | `tar`, `gzip`, `zip` and the like ([archive-commands.md](../system/archive-commands.md)) |
| `keyapp` | `apps/keyapp.rs`, crate `rust/keyvault` | KeyApp, the encrypted vault ([keyapp-design.md](../security/keyapp-design.md)) |
| `music` | crate `rust/music` | Music ([music.md](music.md)); not in `c3apps`, see below |
| `video` | crates `rust/video`, `rust/video-core` | Video ([video.md](video.md)); not in `c3apps`, see below |
| `wget`, `curl` | crates `rust/wget`, `rust/c3https` | download over HTTP and HTTPS ([https.md](../network/https.md)); not in `c3apps`, see below |
| `hellogui`, `counter`, `notifydemo` | `apps/hello.rs`, `counter.rs`, `notifydemo.rs` | examples |
| `awk` | crate `rust/awk` | the awk language ([awk.md](../system/awk.md)); a crate of its own because its numbers are floating point |
| `nettest` | `apps/nettest.rs` | command-line check of the network and random APIs |

## An app in a crate of its own

An app that needs vector code or C libraries is not part of `c3apps`: its libraries would be built for every app. It
is a crate `rust/<name>` with a program of the same name, listed in `CRATE_APPS` in `user/user.mk`, and depends on
`meokit` like any other. It is built for `USER_HF_RUST_TARGET` (`aarch64-unknown-none`; on amd64 `x86_64-unknown-linux-musl`, where `USER_CRATE_APPS` in `arch/x86_64/arch.mk` lists the apps ported so far): `f32`, `f64` and vector
registers work, because the kernel saves them for every process. No function of `libc3.a` or meokit passes a
floating-point number, so the program can use both. An architecture without that target does not get the app. The
model is `rust/video`.
The registers are checked by `fpprobe` (in the image with `TESTS=1`; `tools/music-qemu-test.py` runs six at once on
four cores, on amd64 with xmm or ymm registers and MXCSR). By hand, four at once on two cores,
`fpprobe 1 15 & fpprobe 2 15 & fpprobe 3 15 & fpprobe 4 15 &`, must each say `ok`; with the restore removed from
`switch_user_state` on purpose, all four say `FAIL`. `ONLY=<name>` works for it too ([build.md](../development/build.md#working-on-one-app)).

## Rules

- `unsafe` and `extern "C"` belong in the binding modules; apps and widgets call safe wrappers. A new kernel
  function gets its wrapper in a binding module first. (Three places do not follow this yet; see
  [code-audit.md](../project/code-audit.md).)
- Wrappers return `Result` or `Option`, not raw negative integers.
- A binding must match the C prototype exactly. When a C struct or function in `include/` changes, the
  `#[repr(C)]` mirror and the `extern` declaration change in the same commit; nothing checks this for you.
- Strings passed to C are NUL-terminated copies made in the wrapper; C never keeps a pointer into Rust memory
  after the call returns.

## Programs with Rust's full std

The apps above are `#![no_std]`. A program built with the full `std` for Linux also runs, unchanged: the kernel
answers Linux's system calls ([syscall-design.md](../kernel/syscall-design.md)). Build it static for musl:

    cargo build --release --target x86_64-unknown-linux-musl      # amd64
    cargo build --release --target aarch64-unknown-linux-musl     # arm64

Both give a static-PIE program, which is what MeoOS loads. A program linked to a fixed address below the place
programs are loaded (`USER_BASE`: 4 GB on arm64) is refused; link it as static-PIE. On a Mac, the linker is
`rust-lld` (`CARGO_TARGET_<TRIPLE>_LINKER=rust-lld`; on arm64 also the `rcrt1.o` start file and `-pie`, as
`tools/proc-test.py` builds its test programs). Run from a terminal as an ordinary program, it has the sandbox of
one: for files, the network and other programs it needs the developer tools ([developer-tools.md](../packages/developer-tools.md)).

Threads and their locks, time, files and folders with symbolic links, pipes, other programs, panics with
backtraces, TCP and UDP (also on 127.0.0.1) and AF_UNIX sockets by name all work; Rust's own tests of `core`,
`alloc` and `std` pass, apart from the ones below. Left out: IPv6, abstract AF_UNIX names, descriptors sent to an
AF_UNIX name, the TCP options `SO_LINGER` and `TCP_QUICKACK`, `pidfd_open`, `splice` and `rseq` (std goes without
the last three).

## Limits and plans

The system image is one read-only unit: a system app is updated with the system. A memory-safety bug in an
app's `unsafe` code stays inside its process. Third-party apps are installed and
updated on their own from signed packages ([packages.md](../packages/packages.md)). **Planned:** a system-call crate in place of the C library.
