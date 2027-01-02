# Helper programs of installed apps

An installed app may start programs that came in **its own package**. A helper runs as that app and never with
more than the app has; it can be given less.

**State.** The kernel part (the call, identity, the rights mask, limits) is built; host tests cover its pure logic
and `tools/helpers-qemu-test.py` runs it on ARM64. Everything marked **Planned** here is not written.

## The call

It is `C3_spawn` ([syscall-design.md](../kernel/syscall-design.md)), same structure. What differs for a caller that is not
a system app:

| Field | For an installed app |
|---|---|
| `program` | the **bare name** of a helper (letters, digits, `-` and `_`, 1 to 31 characters, the first a letter or a digit). The kernel turns it into `/data/apps/<its own id>/libexec/<name>`. A helper of a library the app depends on is named by its whole path |
| `cwd`, `label` | must be `NULL`: the helper starts in the caller's folder; labels name service instances |
| `argv`, `envp`, `fds` | as for a system app (`USER`, `HOME`, `C3_APPDATA` and `XDG_CACHE_HOME` stay the system's) |
| `mem_max_kb` | the helper's limit; never more than the caller's own |
| `flags` | `C3_SPAWN_NO_PERMS` and the rights mask below |
| `group` | the process group, as for a system app ([kernel/signals.md](../kernel/signals.md#process-groups)); joining one that is not the caller's own is `-EPERM` |

Who may: a program loaded from `/data/apps/<id>/` (the app itself or one of its helpers), or a helper of a library
running as the app. A development build or a loose program has no package and gets `-EPERM`, as every other
non-system caller does.

| Error | Meaning |
|---|---|
| `-EPERM` | not an installed app, or the caller is restricted or may not start programs (`C3_SPAWN_NO_SPAWN`) |
| `-EINVAL` | not a bare helper name, `cwd` or `label` given, unknown flag, the terminal for a masked helper |
| `-ENOENT` | the package has no such helper |
| `-EAGAIN` | 16 children of this process (64 for a system or developer program), or 24 processes made by the whole app for this user, or no free task slot left to apps |

## Package layout

```
/data/apps/<id>/
  app.elf              the program the user starts
  libexec/<name>       helpers: ELF programs, directly in this folder
  ...                  other files
```

The signature of a package covers every file, so it covers every helper: a helper cannot be added or changed
without the publisher's key, and `/data/apps` is writable by root only.

**Helpers of a library.** What the sandbox's `perm_helper_allowed` allows may be started as a helper too: without
the sandbox only the app's own `libexec/`, with shared library packages also the `libexec/` of a library the app
depends on. Such a helper runs as the calling app, with its id, manifest, permissions, restrictions and memory
limit; `p->exe` is the helper's path, so the jit permission is asked about it. The app's program and what runs as
its helper may ask.

A file under `libexec/` **runs only as a helper** of its own app, or of an app that depends on its library. Started
any other way (a shell path, a system app's `C3_spawn`) the loader refuses it with `-EACCES`. It is no app: it has
no id of its own, no Start menu entry, and `C3_launch` cannot name it.

**Planned, installer** (packages owner, `kernel/pkg.c`, `sdk/kernel/pkg_format.c`, `sdk/tools/c3pkg.py`): refuse a
package whose `libexec/` holds a sub-folder, a name that is not a helper name, a file that is no ELF program for
this processor, or more than a set number of helpers. Until then a bad helper is only refused when it is
started.

## Identity

The same app id and uid as the app, from where the file was loaded. So:

* the same grants: what the user allowed the app, its helpers have (less their mask), and a change in Settings
  applies to all of them at once;
* the same data folder (`C3_APPDATA`), the same name in notifications, logs and `/proc/procs` (`EXE` tells them
  apart);
* the manifest is **the app's**, from `app.elf`. A manifest inside a helper is ignored; it can neither add to
  nor shrink what the app holds;
* **a helper never puts a question to the user.** A permission that is not decided yet is refused to it. The
  app asks from the process that has the window (`sbx_request()`) before it needs the helper to use it;
* starting a helper does not reset the back-off of unanswered questions.

## Rights

    rights of a helper = what the app is allowed  AND  the restriction level  AND NOT the mask

The mask is chosen by whoever starts the helper, set before its first instruction, never removed, and inherited:
a grandchild gets its parent's mask plus its own flags. Nothing can clear a bit.

| Flag | The helper has no |
|---|---|
| `C3_SPAWN_NO_FILES` | paths, except reading its own package (below) and the [libraries](../security/sandbox-design.md#shared-libraries-of-an-app) its app depends on (and, for named system programs, the [codec folder](../security/sandbox-design.md#the-codec-folder)): no other file, no listing, make, rename, remove or `chdir`; no data folder variable |
| `C3_SPAWN_NO_NET` | network sockets (`-EACCES` from the socket layer; local sockets stay), resolver, network information |
| `C3_SPAWN_NO_WINDOWS` | windows, window descriptors, the clipboard, settings reading |
| `C3_SPAWN_NO_SPAWN` | `C3_spawn` |

`C3_SPAWN_NO_PERMS` stays what it was (the **compute** level: the shortest table of all, no mask needed). A
helper may still restrict itself further to the **player** level.

**One gate, fail closed.** A process with a level or a mask is asked about in one place, `proc/restrict.c`,
before any permission. A masked process has only the calls listed there for it, and each entry says which right
it needs. A call that is not listed is refused to every masked process, whatever its mask: launching apps,
notifications, changing settings, the clock, users, power, installing, alarms, the keychain, and every call added
later until somebody adds it to the table. A helper started with no flags is not masked and has every call the
app has. A mask does not stop a helper from making anonymous memory executable (the two levels do): it is about
rights, not about the code it may run. Writable memory that is also executed (a JIT) is an exception of its own,
declared per program by the package: [sandbox-design.md](../security/sandbox-design.md#running-generated-code-jit).

### Loading code without the files right

The programs of a package may be built against glibc and carry their interpreter and libraries in the package,
so a helper without files still has to read them. It may `openat`, `newfstatat` and `faccessat` paths **under
`/data/apps/<its own id>/`**, for reading only; every other path, and every flag that writes, creates or
truncates, is `-EACCES` (`user_path()` in `proc/syscall.c`, `helper_own_file()`).

* The check is on the normalized absolute path (no `.` or `..` left), and no path is relative to a directory
  descriptor. The path is resolved before the check, so a symbolic link stands for its target
  ([links-design.md](../system/links-design.md)); a package cannot contain one.
* The data folder of the app (`<home>/.appdata/<id>`) is not under the package, so nothing from it can be
  opened.
* `/data/apps` is writable by root only, so what is read there is what the publisher signed.

**Planned** (not written: there is no dynamic loading yet), and binding for whoever writes it:

* `PT_INTERP` of a program of a package is accepted only when it names a file under that package
  (`helper_own_file()`). The programs are then started by the loader, never by naming the interpreter in
  `libexec/`.
* File `mmap`: a mapping is never writable and executable; an executable mapping is made only of a file under
  the process's own package, not of any other descriptor it was given; no later `mprotect` adds execution to a
  writable or foreign mapping.
* The environment and arguments of a helper are its parent's choice (`LD_LIBRARY_PATH`, `LD_PRELOAD`). They are
  passed on: the paths they can name are limited by the two rules above to the package, and a parent that can
  choose them already runs code of that app with at least the helper's rights.

The **compute** level (`C3_SPAWN_NO_PERMS`) has no path call at all, so it fits static programs only: a
dynamically linked helper is narrowed with the mask.

A network helper is `NO_FILES | NO_WINDOWS | NO_SPAWN` (leave out `NO_FILES` if it keeps a cache on disk); a
page renderer is all four, and so is an image decoder.

## Descriptors

A helper gets the descriptors listed in the request and nothing else. **A descriptor is a right of its own**:
who receives an open file can use that file, whatever the mask says about paths. That is delegation by a process
that had the right, and it is how a renderer without files reads a font or writes a download.

| Object | Can be given |
|---|---|
| file, pipe end, eventfd, local socket (when merged) | yes |
| terminal | not to a masked or restricted helper |
| folder, network socket, window descriptor | no (they have no `ref` operation). This is what keeps a helper without network from using a socket of its parent; keep it so |

### Nothing crosses to another app

A descriptor moves only from a parent to its child, or over a local socket both ends of which were inherited
that way. Today there is no path between two apps: pipes and socket pairs have no names, and `/proc` shows no
descriptors or memory. **Planned** work must keep it so:

* **Socket names** (`bind`, `connect`): a name belongs to (app id, uid); another app neither sees nor connects
  to it. Connections to system services go by a list of names the system owns. Descriptors (`SCM_RIGHTS`) over a
  connection between two apps are refused, except to and from a system service that is written for it.
* **Sending descriptors** takes only what can be given to a child, as today on the `unix-ipc` branch.
* **Shared memory**: anonymous only (`memfd_create` and `mmap` with `MAP_SHARED`), no names and no `/dev/shm`.
  It is shared by passing the descriptor, is never mapped executable, and its pages count toward the limit of
  each process that maps them.

## Limits

* 16 children per installed app's process, and **24 processes made per app and user**, by `C3_spawn`, `fork` or
  `vfork`, children and grandchildren together, ended ones not yet waited for included. A process is counted against
  the app that made it, also after it runs another program. Counting and taking the slot are one step.
* What installed apps and developer programs make never takes the last 24 free task slots, which stay for the system.
* A helper's memory limit is never above its parent's. There is no limit for an app as a whole.
* **Helpers end with their parent**, and so does the whole tree: when the app's program ends, nothing of it
  stays. Updating or removing the package stops every process of the id.

## What Ladybird needs, and what is still missing

The browser is to be the official glibc build with its libraries inside its package.

| Need | State |
|---|---|
| start its helpers from its own package, under its identity | this document |
| renderers without files and network | the mask |
| `PT_INTERP` and file `mmap` | **Planned**, rules above |
| local sockets between the processes, descriptors over them, more than 32 descriptors | branch `unix-ipc`, not merged |
| threads | branches `processes-threads-smp` / `unix-ipc`, not merged |
| shared memory for bitmaps | **Planned**, not started |
| a package of about 200 MB with more than 176 files | branch `big-packages`; today 32 files and 32 MB ([packages.md](packages.md)), the disk is 128 MB |
| `posix_spawn` over `C3_spawn`, the path of its own helpers | a C library layer; not started |
| `epoll`, signals | not there |

## The GPU

A helper has the GPU when its app has it. To keep it away from one, the process gives it up itself with
`C3_drop_gpu` ([gpu-device.md](../graphics/gpu-device.md#giving-up-the-gpu)): a parent does that in a `fork` child before
`execve`, or the helper as the first thing it does. It is not a bit of the rights mask.

## Merging with other work

Merge order: threads, then `unix-ipc`, then this.

* **Threads.** `clone`, `futex`, `set_robust_list`, `sigaltstack` and `sched_getaffinity` go into the masked
  column of `proc/restrict.c`; of these only `futex` exists here, the others get their rows when they land. The
  mask is per process, so it covers every thread. This relies on the process work to hold: `clone` makes threads
  of the same process only (if `vfork` is added, `clone` itself refuses it to a restricted process; to be
  confirmed there), new threads are as restricted as the process, their stacks count against its memory limit,
  and one process cannot fill the task table.
* **Sockets.** The table gives every masked process the socket calls (198 to 212, 242). Who refuses a `NO_NET`
  process is the rest of the gate: here every socket call needs the network permission, and `syscall_dispatch()`
  answers `-EACCES` for it. On `unix-ipc`, which brings local sockets, `sendmsg`, `recvmsg` and `accept4`,
  `net/net_syscalls.c` asks `proc_no_net(p)` (`include/proc.h`) and refuses every family that leaves the machine;
  at the rebase keep this branch's `proc_no_net()`. Named sockets, keyed by (uid, app id, name), come later. Two things this rests on, for whoever changes the socket layer:
  a family that leaves the machine has **no `ref`** (so its socket cannot be given at spawn or sent over a local
  socket: `read` and `write` on a socket ask nothing), and every new kernel call that reaches the network gets no
  masked row, or one that needs `NET`, as `net_info` and `net_resolve` have.
* **Packages.** The checks of `libexec/` and larger limits are on `big-packages`.
* **Display server.** A window of a helper carries the app's id, so launching a running single-instance app may
  choose a helper's window. Helpers that draw no window of their own are not affected.

## Open questions

1. Should helpers be able to open windows at all? Ladybird does not need it; refusing it for every helper would
   be simpler. Today it is the parent's choice (`C3_SPAWN_NO_WINDOWS`).
2. A limit on the memory of an app as a whole, so that 24 helpers cannot take the page pool.
3. Should a system app have helpers with the same rules, instead of starting other system programs?

## Tests

`make -C tests/host` covers the table (`restrict_test.c`) and the helper names and paths (`helper_test.c`).

`tools/helpers-qemu-test.py` builds a test image, packages `user/tests/helpertest.c` as an app with helpers and as
a second app, installs both and checks on ARM64 with two cores: the call and the identity, what is refused, that
the grants are the app's, every flag, the reading limit and ways around it, inheritance (mask and memory), both
limits, that helpers end with their parent, and that a helper never puts a question to the user.
