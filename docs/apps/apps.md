# Apps: the app model and the C app API

What an "app" is in MeoOS, and the C interface (`include/c3os.h`) that kernel-side commands and services are
written against. **New apps are written in Rust**: see [ui-guide.md](../ui/ui-guide.md) and
[rust-apps.md](rust-apps.md). This page is for maintaining the C side and for understanding how any app runs.

## The app model

- **A desktop app is a program**: an ELF file in the read-only system image (`/system/apps/<name>`) or
  installed under `/data/apps/<id>/`. Starting it creates a **user process** with its own address space; it
  reaches the kernel only through system calls ([syscall-design.md](../kernel/syscall-design.md)). A fault, a panic or a
  runaway allocation ends that process and nothing else.
- **Shell tools and services** are functions linked into the kernel image and registered as shell commands
  (`APP()`, `SERVICE()` below). They run as kernel tasks and are trusted code.
- Both kinds are started the same way: by name from the shell, from the Start menu or with `win_launch`.
- The system image is read-only at run time ([immutable.md](../system/immutable.md)); an app changes only files on the
  data partition, subject to the Unix permissions of the user who started it
  ([filesystem.md](../system/filesystem.md#owners-and-permissions)) and, for an installed app, to the permission sandbox
  ([sandbox-design.md](../security/sandbox-design.md)).
- Each app's private data lives per user in `<home>/.appdata/<id>/`, created when the app starts and handed
  to it as `C3_APPDATA`; `XDG_CACHE_HOME` is the folder `cache` inside it.

| Kind | Language | Where | Examples |
|---|---|---|---|
| Desktop apps (programs) | Rust | `rust/c3apps/src/apps/`, one entry file each in `src/bin/` | Files, Editor, Terminal, Task Manager, System Settings; Video is a crate of its own, `rust/video` |
| Services | C | next to their subsystem (`gui/`, `kernel/`, `apps/`) | `gui`, `settingsd`, `syslogd` |
| Shell tools written as apps | C | `shell/cmd_unix.c`, `kernel/`, `gui/` | `find`, `du`, `update`, `settings`, `notify` |
| Examples | C | `apps/` | `hello`, `threads`, `timer` (legacy, see the end) |

All apps are written in Rust; there are no new C apps ([coding-style.md](../development/coding-style.md#1-hard-rules)). The C
programs under `user/tests/` (`chello`, `socktest`, `ptytest`) are **test programs** for the system call layer
and the C library that the Rust apps sit on. They are not apps and not a model for one, and only an image
built with `make TESTS=1` contains them (the test tools build it themselves).

A new system app is a folder under `rust/c3apps/src/bin/` ([app-layout.md](../development/app-layout.md)).

Third-party apps are installed from signed packages ([packages.md](../packages/packages.md)) and run as processes in the sandbox.

## Defining an app in C

```c
#include "c3os.h"

APP(hello, "[name]", "print a greeting")
{
    printf("Hello, %s!\n", argc > 1 ? argv[1] : "world");
    return 0;
}
```

| Macro | Meaning |
|---|---|
| `APP(name, usage, help)` | a command; the block is the body of `main(argc, argv)`; return `USAGE` to print the usage line |
| `APP_STACK(name, usage, help, bytes)` | the same with a stack other than the default 8 KB |
| `SERVICE(name, help)` | root-only app that init starts at boot and restarts when it ends |
| `APP_DEFINE(name, usage, help, flags, stack)` | the general form (`CMD_ROOT`, `CMD_SERVICE`) |

The macro places a `struct cmd` in the `.apps` linker section; `help`, `which`, `/bin` and the shell find it
there. Nothing else is registered. A `.c` file in a directory the build already scans needs no Makefile
change.

## How an app runs

- **Its own task.** The shell starts the app and waits. Scheduling is preemptive (10 ms time slice), so a
  looping app does not block the network, other sessions or other apps of equal or higher priority.
- **Ctrl-C** ends the foreground app. `app_raw(true)` delivers it as key 3 instead.
- **Cleanup is automatic.** When an app ends, is killed or faults, its threads stop and its memory, open
  files and windows are released ([kernel.md](../kernel/overview.md#tasks)).
- **Stack:** 8 KB by default. Keep large buffers in `malloc` memory or `static` variables.
- **Identity:** the app runs with the uid and gid of the task that started it.

## Background and services

| How | Effect |
|---|---|
| `app &` | the shell starts it in the background; stop it with `kill <pid>` |
| `app_background()` inside the app | the app hands the terminal back and keeps running; later output goes to the console |
| `SERVICE(name, help) { ... }` | init starts it at every boot and restarts it when it ends |

A background app has no keyboard: `getchar()` and `readline()` return -1.

    service                     # list services and their state (root)
    service status sysmon
    service stop sysmon         # until the next boot, or "service start"
    service restart sysmon
    service disable sysmon      # do not start at boot (stored in /etc/services.off)
    service enable sysmon

A service that ends is started again after a delay that grows from 1 s to 60 s; after ten quick ends in a row
it is left `failed` until `service start <name>`. The command, the states, and how root adds a service with a
file in `/etc/services.d` are in [services.md](../system/services.md).

## One instance

One instance of an app runs for each user. Starting it again from the Start menu, the bar, Files or another
app (`win_launch`, `app_launch`, `sys::launch`) brings the running one to the front, restored if it was
minimized, and hands it the argument. An app that must run several times says so in its manifest:

| Where | How |
|---|---|
| system app (`src/bin/<name>.rs`, or `main.rs` of an app folder) | `meokit::app_manifest!([], multiple_instances);` |
| SDK app (`package.conf`) | `instances = multiple` ([package-conf.md](../sdk/package-conf.md)) |

Without a manifest, or without that line, an app has one instance. Today `terminal` and `explorer` (Files)
allow several: they have no tabs, so a second window is a second instance. `editor` has one instance and a tab for
each file: a launch with files opens or shows their tabs, and waits while a question is up. `video` allows several too: its
window belongs to a restricted player, which could not take a handed argument ([video.md](video.md)).

**One window per file.** An app that runs several times tells the display server which file each window shows
(`win_set_document`, in Rust `ui.set_document(path)`). Launching the app with that file then
raises the window instead of starting another instance.

**Receiving the argument.** The app gets `WIN_EV_OPEN` on its window and fetches the argument with
`win_take_open` (in Rust, `ui.open_requested()`, or `ui.open_requested_args()` for all the arguments, read
every frame: what is not read is dropped). A launch
without an argument only brings the window forward. System Settings turns to the page named; Software installs
the package given. A relative path means what it meant to the caller: the caller's directory comes with it
(`ui.open_requested_path()` joins the two; C: the second string of `win_take_open`).

**Rules.**

- The display server decides, in `win_launch` (`gui/compositor.c`, table in `gui/instances.c`), so two
  launches at once give one instance. An app that is starting is remembered for 60 seconds; one that has not
  opened a window by then is forgotten and the next launch starts another.
- Arguments that can no longer arrive (the app ended, did not start in time, or could not be started) are
  reported with a notification, checked once a second.
- Whether an installed app may run several times was read when it was installed or at boot (the sandbox's
  app table); a launch reads no file for it.
- A running app is recognized by its windows, so one started from a shell or at sign-in counts.
- An installed app named by its program, `/data/apps/<id>/app.elf`, is a launch of that app (the notifications
  use this form: no shell command can take its place). Not so when a system program has the same id.
- An instance that restricted itself ([sandbox-design.md, "Restricted processes"](../security/sandbox-design.md#restricted-processes))
  cannot take an argument: a launch with one passes it over, and starts a new instance if no other can take it.
  A launch without an argument still brings it forward. An argument that arrives just before an instance
  restricts itself is not taken back, so a program takes what waits for it before that call.
- The window is raised only if the launch comes from the display server itself or from the app that has the
  focus (as `win_raise`), and never over a trusted window or a locked screen. The argument is delivered anyway.
- A launch with an argument fails when the screen is locked, or when 4 arguments already wait for the app.
- An app that stopped responding is brought forward like any other; close it twice to end it. An app that has
  closed its windows and is exiting does not count.
- Typing a program's name in a shell, `Command::spawn` (`C3_spawn`) and services start a new process as
  before.
- The argument grants nothing: a sandboxed app opens the file with its own permissions, and a sandboxed app
  cannot launch another one with an argument.

## Starting programs

A system app can run another program and talk to it through pipes
([syscall-design.md](../kernel/syscall-design.md), "Starting programs"). In Rust:

```rust
use c3apps::process::{Command, Stdio};

let mut child = Command::new("thumbnailer")
    .no_permissions()                            // it parses a file nobody should trust
    .mem_max(64 << 20)
    .stdin(Stdio::File(picture))            // an open fs::File
    .stdout(Stdio::Piped)
    .spawn()?;
let (status, image, _errors) = child.wait_with_output()?;
```

In C: `pipe2`, `c3_spawn`, `waitpid`, `proc_kill` (`sdk/user/include/c3os.h`); read, write and close pipe ends with
`vfs_read`, `vfs_write` and `vfs_close`. A child reads its standard input with `vfs_read(0, ...)`: `getchar` and
`readline` read the terminal.

**Helpers.** Give a helper that reads files from elsewhere `no_permissions()`, a `mem_max` and a time limit
(`try_wait` until it, then `kill`), and drop the pipe ends you do not use.

**Rules.** Wait for every child (`wait` or `try_wait`), or it keeps one of your 16 places. With stdin and stdout
both piped, never write everything before reading: once both pipes are full, both programs wait for ever.

**In an app with a window** nothing may block the event loop, and nothing needs to be asked again and again:
wait for the windows and the child's pipe together.

### Waiting for several things

`meokit::poll` (C: `c3_poll`, `win_event_fd`; [syscall-design.md](../kernel/syscall-design.md)) sleeps until one of
several things is ready, so an app neither wakes on a timer to read a pipe nor adds delay to what arrives.

```rust
let windows = WindowEvents::new()?;
loop {
    let mut poll = Poll::new();
    poll.add(&windows, IN);
    let pipe = poll.add(&out, IN);
    poll.wait(None)?;
    if poll.ready(pipe) != 0 {
        match out.read(&mut buf)? {                         // one read after a wake never blocks
            0 => break,                                     // the child closed its end
            n => data.extend_from_slice(&buf[..n]),
        }
    }
    // then take window events with a timeout of 0 until there is none
}
```

`Event` (an eventfd) wakes such a wait from another program. This loop is for an app that drives its window
with `win_wait` itself; **Planned:** `ui::run`, which owns that wait in the toolkit, does not take other
descriptors yet, so an app built on it still reads a non-blocking pipe on a timer event.

## Threads

```c
static void worker(void *arg) { ... }

int id = thread_start(worker, arg);                         /* 4 KB stack, same priority   */
int id = thread_start_ex("net", worker, arg, 8192, 2);      /* name, stack, priority 1-3   */
while (thread_running(id)) sleep_ms(50);
```

Threads end when their function returns or when the app ends, and allocate memory in the name of their app.
Share data under a mutex (`mutex_t`, `mutex_init`, `mutex_lock`, `mutex_unlock`; recursive) or signal with a
semaphore (`sem_t`, `sem_init`, `sem_wait`, `sem_wait_timeout`, `sem_post`). Never wait in a busy loop.

## Threads of a program

The threads above are kernel tasks of an app inside the kernel. A program (a user process) makes its own with the C
library, `sdk/include/c3thread.h` (`sdk/user/lib/thread.c`), over `clone` and `futex`
([syscall-design.md](../kernel/syscall-design.md#threads)); Rust wraps it as `meokit::thread` and `meokit::sync`.

| What | Calls |
|---|---|
| threads | `c3_thread_create(&t, fn, arg, stack)`, `c3_thread_join(t)`, `c3_cores()` |
| sharing | `c3_mutex_lock/unlock/trylock`, `c3_cond_wait/signal/broadcast`, `c3_once` |

- Without contention a lock makes no system call, and nothing spins. All sleeping is by private futex.
- A thread is one mapping: a guard page, the stack (1 MB unless asked otherwise) and a page with its id, its result
  and its `errno`. `join` frees it, so every thread is joined.
- Memory, files, sockets and time may be used from any thread. **Windows, drawing, the clipboard and the rest of
  `win.h` and `gfx.h` stay on the first thread.** The allocator takes its one lock only once a second thread exists.
- `exit` in any thread ends the process with all of them. A thread that was joined still counts for a moment: a
  `create` right after may answer `-EAGAIN`.
- A process has at most 512 threads, a restricted player 8, the first included.

Tests: `user/tests/threadlibtest.c` in `tools/proc-test.py`.

## The API (`include/c3os.h`)

| Area | Functions |
|---|---|
| Terminal | `printf` `puts` `putchar` `getchar` `key_pressed` `readline` `app_raw` |
| Time | `millis` `sleep_ms`; wall clock in `clock.h` ([time.md](../system/time.md)) |
| Memory | `malloc` `calloc` `realloc` `free` (macros for `kmalloc` and friends: released when the app ends) |
| Strings | `strlen` `strcmp` `strlcpy` `strstr` `memcpy` ... `ksnprintf` `parse_u32` `atoi` |
| Files | `file_read` `file_write` `file_append`, and the `vfs_*` calls ([filesystem.md](../system/filesystem.md)) |
| Threads | `thread_start` `thread_start_ex` `thread_running`, mutexes, semaphores |
| Background | `app_background` `app_in_background`, `SERVICE()` |
| Random | `random_bytes` `random_get` `getrandom` ([network.md](../network/network.md)) |
| Network | lwIP sockets (`#include "lwip/sockets.h"`), `net_resolve` (`#include "net.h"`) |
| Web | `HTTP_ROUTE()` `http_begin` `http_printf` `http_write` `http_arg` |
| Windows | `win.h`, `gfx.h` ([gui.md](../graphics/gui.md)); settings in `settings.h`, notifications in `notify.h` |

`printf` supports `%d %u %x %p %s %c %%` with width, `-` and `0` flags and the `l`/`ll` length modifiers.
There is no floating point.

## Web routes

Any C file in the image can add a route to `httpd`:

```c
HTTP_ROUTE("/api/hello")
{
    char name[32];
    if (!http_arg(req, "name", name, sizeof(name))) strlcpy(name, "world", sizeof(name));
    http_printf(req, "Hello, %s!\n", name);
}
```

`req->method`, `req->path`, `req->query` and `req->body` describe the request (GET and POST; a request with
its body is limited to 1536 bytes, the body to 1024). `http_arg` reads a parameter from the query string or a
form body. The reply defaults to `200 OK` and `text/plain`; call `http_begin(req, status, content_type)`
first to change that. A path ending in `*` matches every path with that beginning. Files in `/var/www` are
served for everything no route matches.

Handlers run inside the web server, in one of 3 worker tasks, with an 8 s deadline per request, and with the
rights of the kernel. There is no TLS and no authentication ([security.md](../security/security.md)).

## Limits

- An app cannot be added, updated or removed without building and booting a new system image.
- No isolation between apps (see "Where this is going").
- 24 tasks in total (apps, threads and system tasks); a non-root user cannot take the last 6.
- Files opened by a thread are closed when that thread ends; memory lives until the app ends.

## Legacy

`apps/` holds C examples: `hello`, `threads`, `timer`, the `sysmon`
service with its `/api/sysmon` and `/api/led` routes. (`blink`, `button` and `i2ctemp`, which only reached
the hardware stubs, have been removed.) `apps/syslogd.c` is a real service that still lives there. They are candidates for removal
or relocation ([code-audit.md](../project/code-audit.md)).
