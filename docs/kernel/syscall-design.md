# Apps as processes: the system call interface

Status: **implemented on ARM64 (QEMU virt)**. Every app is a user process with its own address space. It can
reach the kernel only through system calls. The sandbox ([sandbox-design.md](../security/sandbox-design.md)) plugs into one
place of that path. Items marked *planned* are designed but not built. This page is written from ARM64; what amd64 does
differently (addresses, numbers, structures) is in [arch-porting.md](../development/arch-porting.md#amd64).

## The two layers

1. **Process isolation (this document).** An app cannot read or write the memory of another app or of the
   kernel. A bug in an app (bad pointer, panic, runaway allocation) ends that app only.
2. **Sandbox (permissions).** Limits what an app *may ask the kernel to do*. Built on layer 1 by the hooks in
   `include/perm.h`. System apps are exempt.

## Processes

* A process is a kernel task (`struct task`) with `task->proc` set (`struct proc`, `include/proc.h`). The task's
  stack is the process's kernel stack: a system call runs on it as ordinary kernel code, may sleep, and is
  preempted like any task. Interrupts taken in user mode use the same path as interrupts taken in the kernel.
* Each process has its own page tables and ASID. The kernel is mapped in every address space (privileged
  access only, never executable from user mode), so a system call does not switch page tables.
* **The kernel never dereferences a user pointer.** It looks the page up in the process's tables and uses the
  page's own address (`copy_from_user`, `copy_to_user`, `strncpy_from_user`, `user_page` in `proc/umem.c`). A bad
  pointer from an app gives `-EFAULT`; it cannot fault the kernel.
* Memory appears on first use: stack, heap (`brk`) and `mmap` ranges are reserved and get zero-filled pages when
  touched. One process cannot take the whole page pool; the process that runs into the limit is ended,
  nobody else. A program of the user's is stopped when a 128th of the pool is left (4 MB to 64 MB,
  `page_reserve_kb()`), so that the shell, the desktop and the programs of the system still work beside one that
  stopped just short of it; those, and the kernel, may go down to 4 MB (`PROC_RESERVE_KB`).
* **RAM.** The amount of RAM comes from the platform at boot (on QEMU ARM64 from the device tree: `-m`). The
  kernel heap keeps a fixed share (16 MB after the image on ARM64, `KERNEL_HEAP_BYTES`; 64 to 128 MB on amd64);
  everything else is the page pool of processes and window surfaces (`proc/page.c`; the platform lists its ranges
  with `platform_ram_pool()`, and `platform_ram()` ends the heap where they begin). `/proc/meminfo` shows both
  (`KernelHeap`, `PagesTotal`, `PagesFree`). With 128 MB the pool is 95 MB, with 2 GB 2015 MB. All of the RAM is used,
  however much there is (on ARM64 up to 511 GB).
* **Starting one from kernel code**: `proc_exec(name, argc, argv)` turns the calling task into the process and
  returns its exit code. `proc_exec_start()` takes a `struct proc_start` (`include/proc.h`) as well: files in
  place of the terminal for fds 0, 1 and 2 (a log file for a service), extra environment strings, a working
  directory, another user (root only), a label, and `mem_max`, a limit in pages after which a fault that needs
  a new page ends the process and a window surface is refused with `-ENOMEM`. The identity is never passed in.
  `proc_spawn()` does the same in a new task and returns its pid and serial at once.
* **How it ended** is recorded in the task (`struct task_exit`, `include/kernel.h`): the exit code and a
  reason (plain exit, fault with the address, killed or ended with its parent, memory limit, could not be
  started with the errno as the code). `task_wait(pid, serial, &how, timeout)`
  waits for the end and returns the record; `task_exit_hook(fn)` is called for every task that ends. Both
  happen when the dead task is collected (`task_reap`), which also covers a process killed from outside.
  `task_kill_serial()` ends exactly the task that was started (`docs/kernel/overview.md`).
* A new process starts with its registers cleared, the thread pointer included.
* The C library's allocator returns `NULL` and sets `errno` to `C3_ENOMEM` when it cannot serve a request,
  sizes near `SIZE_MAX` included. It is the only user of `errno`: system calls return `-errno` themselves.
* A process ends by `exit`, by a fault (reported on the console with pc and address), by `kill`, or with the
  shell that started it. In every case the reaper releases its pages, page tables, files and windows
  (`proc_destroy`, restartable).
* **Typed text and secrets do not linger in kernel buffers.** Where a system call carries them through a kernel
  buffer (input events in `C3_win_wait`, clipboard text, a line read from the terminal, the password of
  `C3_sys_ctl`, settings values), the buffer is wiped with `crypto_wipe()` before the call returns, on error
  paths too. File and socket data never pass through such a buffer: they go straight to the pages of the process.
* **Nothing old reaches a process.** Every page of the pool is zeroed when it is allocated (`page_alloc`):
  demand pages of heap, stack and `mmap`, page tables, window pixels, the tails of program segments. So what
  a process that ended had in memory never shows up in another one (`chello stain` / `chello clean` in
  proc-test). The kernel heap is not zeroed, so every structure that is copied to a process is cleared first
  and then filled in. Pages are not wiped when they are freed.
* FP/SIMD registers are saved when a process leaves a core and loaded when it gets one (528 bytes each way),
  never lazily: a process can be resumed by another core ([smp.md](smp.md)).

### Starting programs: `pipe2`, `C3_spawn`, `wait4`

A program starts another with `C3_spawn` (`struct c3_spawn`, `sdk/include/c3os_syscall.h`; `proc/spawn.c`): a
program name or path (never a shell line), arguments, optionally an environment, a working directory, a label
and a memory limit, and the list of descriptors the child gets. **Nothing else is inherited.** Descriptors 0, 1
and 2 that are not listed read as empty and discard what is written. Pipe ends, open files (with their position)
and the terminal can be listed; other objects are `-EINVAL`. The request is copied into the kernel once and the
copy is checked; `size` lets the structure grow (extra bytes must be zero, else `-E2BIG`). The environment is
the caller's list; `PATH` is added when missing and `USER`, `HOME`, `C3_APPDATA` and
`XDG_CACHE_HOME` are always the system's.

**Who may, and as whom.** System apps start any program. An installed app starts only the helpers of its own
package, by their bare name, and they run as that app ([helpers.md](../packages/helpers.md): the rights mask
`C3_SPAWN_NO_FILES` and its companions, identity, limits). Everybody else gets `-EPERM`. The child of a system app has the caller's uid and gid; its app id,
whether it is a system app and its permissions come from the file that is loaded, never from the caller. A
program that cannot be loaded after all ends with exit status 127.

**Helpers that read untrusted files** (a photo, a video, an archive) must not have the rights of the program
that starts them: a decoder that is taken over by a crafted file would have them. Start such a helper with
`C3_SPAWN_NO_PERMS`, hand it its input and output as descriptors and set `mem_max_kb`. It has no permission and
is never asked for one; `proc/restrict.c` is the complete list of calls it can make (memory, exit, the
descriptors it was given, facts about itself, time, random numbers), everything else is `-EPERM`. It cannot
make memory executable (`mmap` and `mprotect` refuse `PROT_EXEC`; other processes may, only never writable and
executable at once), `ioctl` is `FIONBIO` and `TIOCGWINSZ` only, the terminal cannot be handed to it, it gets no
data folder, and it cannot clear the flag.

Inside the kernel this is a restriction level of the process (`proc->restrict_level`, one table in
`proc/restrict.c`): it is set before the program's first instruction and never changes. A program can also
restrict itself while it runs, to another set of calls: [sandbox-design.md, "Restricted
processes"](../security/sandbox-design.md#restricted-processes).

**A window over the starter's.** `c3_spawn.over_win` may name a window of the caller; the child may then put
one window of its own over it ([gui.md, "A window over another program's window"](../graphics/gui.md#a-window-over-another-programs-window)).
The number is checked against the caller's windows when the child is started and is not inherited further.

**For whoever starts a helper:** close the pipe ends you do not use (a reader sees the end only when every
writer is closed), set `mem_max_kb`, and do not wait for ever: poll `wait4` with `WNOHANG` against a time limit
and `kill` a helper that exceeds it.

What it still has, so that it is not mistaken for nothing:

* **A descriptor is a right of its own.** A file passed open for writing can be written and truncated; the far
  end of a pipe is whatever its holder does with the data.
* **Read-only memory every process has**: its own program, the font atlas and the shared system page.
* **No limit on CPU time**, and none on memory unless `mem_max_kb` sets one.

**Waiting.** `wait4(pid or -1, &status, 0 or WNOHANG, NULL)` reports own children only. The status is Linux's:
exit code << 8; the signal's number for a child that a signal ended (9 also for the memory limit); 11 for a fault. An ended child keeps its
pid (and a slot of the task table, nothing else) until it is waited for or its parent ends, so a program must
wait for every child. At most 16 children, running or not yet waited for, per process, 64 for a system program
or one with the developer mark (`-EAGAIN`). That bounds one process only, so for every way of starting one there are
two more limits (`proc/spawn.c`, also `-EAGAIN`): the processes that one installed app has made for one user, and all
that those made in turn, are at most 24 together; and what installed apps and developer programs make never takes the
last 24 free slots of the task table. `kill` of an own child needs no permission and can only hit that child. When the parent's process ends, its children are
ended.

**File times.** `utimensat` (also with no path, on a descriptor, and with `UTIME_NOW` and `UTIME_OMIT`; on x86-64
`utime` and `utimes` too), with Linux's rules for who may set what; what shared mappings wrote is written back first.
`stat` still gives whole seconds. SenFS keeps the times; littlefs answers `ENOTSUP`.

**Named pipes.** `mknodat` makes one and `openat` opens it, with the waiting of Linux:
[filesystem.md, "Named pipes"](../system/filesystem.md#named-pipes). A kill or a signal ends the wait (`EINTR`; the call is
made again after a handler with `SA_RESTART`).

**Pipes.** `fstat` of either end says `S_IFIFO`, as on Linux. `pipe2(fds, O_NONBLOCK | O_CLOEXEC)`: 64 KB, in pages that exist as long as the pipe and are charged
to nobody (the limits on descriptors and children bound them; `-ENOMEM` when the pool is down to its reserve).
`read` gives 0 once every writer is closed. `write` without a reader is `-EPIPE`, with `SIGPIPE` only for a program that installed a handler for it. Ends are
counted across `dup` and across processes, and `O_NONBLOCK` belongs to the end, so its holders share it. Writes
of several writers may be interleaved. The shell's pipelines use the same object with 512 bytes.

Waiting for several of these at once is the next section.

**What a start remembers.** Every start needs the home of its user and its app data folder, and each look-up
costs many reads of the disk. `user_by_uid()` keeps its last answers while `/etc/passwd` is unchanged
(`vfs_passwd_generation`), and the loader does not look again for a data folder it has seen while nothing has
been removed or renamed (`vfs_tree_generation`).

### Address space of a process (ARM64)

| Range | Content |
|---|---|
| 2 MB - 1 GB | the low window: a program linked at fixed addresses (`ET_EXEC`, as Linux toolchains make them) and its `brk` heap. Empty in every other process |
| 1 GB - 4 GB | kernel (identity map of RAM; no user access). Devices (physical 0 - 1 GB) and RAM from 4 GB up are in the upper half (`TTBR1`) |
| `0x1_0000_0000` (4 GB) | program: code (R+X), constants (R), data (R+W); heap grows up from its end (`brk`) |
| below `0x1_1000_0000` | end of the program and its `brk` heap (`USER_BRK_END`) |
| `0x1_3800_0000` | font atlas, read-only, the same pages in every process |
| `0x1_3900_0000` | atlases of the interface sizes 90, 125 and 150 %: a shared object, read-only, unpacked at the first read ([ui-scale.md](../graphics/ui-scale.md)) |
| `0x1_3F00_0000` | system page (`struct c3_syspage`), read-only; its font tables have one entry per face of `sdk/include/gfx.h` and interface size ([ui-scale.md](../graphics/ui-scale.md)) |
| below `0x1_3FF0_0000` | stack of the first thread, 1 MB reserved, guard below |
| `0x1_4000_0000` - `0x80_0000_0000` | `mmap` area (up to 512 GB): anonymous memory, thread stacks, window surfaces |

The ranges of a process are a sorted table that grows as needed (at most 16384, `PROC_VMAS`): `mprotect` splits
a range, neighbours with the same rights are joined, and a lookup is a binary search.

**Reserving** is free: `mmap` allocates neither pages nor page tables, `munmap` and `mprotect` step over the
tables that are not there, and only touched pages count in `RSS_KB` and against `mem_max`. `mmap` takes an
address hint, `MAP_FIXED` (replaces what is in the range
of the `mmap` area: never a window surface, and the font atlases, system page and stack lie outside it), `MAP_FIXED_NOREPLACE` and
`MAP_NORESERVE` (which changes nothing). `mremap` makes anonymous memory smaller, or larger where the pages above it
are free; it never moves a range (`-ENOMEM`, and musl's `realloc` copies instead), and an address in no range is
`-EFAULT`, by which musl finds the bottom of the first thread's stack. Writable memory is never executable: asked for both at once, `mmap`
and `mprotect` answer `-EACCES`. `mprotect` with `PROT_NONE` takes a mapped page out of
the program's reach, its contents kept; the kernel does not read or write it for the program either (`-EFAULT`). Making memory executable cleans the data cache and invalidates the instruction caches
for its pages, so code generated at run time works. The `jit`
permission of the sandbox does not limit this yet (**Planned**, [sandbox-design.md](../security/sandbox-design.md#running-generated-code-jit)).
A program may also do it itself, as C libraries and JIT compilers do (`__clear_cache`): user mode is allowed
`DC CVAU`, `IC IVAU`, reading `CTR_EL0` and `DC ZVA` (`SCTLR_EL1.UCI`, `UCT`, `DZE`; `arch/arm64/start.S`).

A range can also map a **shared object** (`struct vma_ops` in `include/proc.h`: `page`, `ref`, `unref`, and for files `cached`, `cow`;
`vma_add_object()`): a page is asked for when first touched, without the memory lock, and mapped only if the
range is still the same afterwards. Such pages count in `RSS_KB` of every process that maps them and in no
`PRIVATE_KB`. Whether a mapping may ever be written is decided when it is made (`MM_NOWRITE`; then `mprotect` to writable is
`-EACCES`). Memory files use this (`memfd_create`, below).

**Mapping a file.** `mmap(..., MAP_PRIVATE, fd, offset)` takes a file of the disk that is open for reading, with a
page-aligned offset and up to 4 GB into the file; `PROT_EXEC` is allowed (not together with `PROT_WRITE`). Writes
stay in the process. With `MAP_SHARED` they go to the file (written back by `msync` and when the mapping goes). How it works and what a change of the file
does: [kernel/memory-and-exec.md](memory-and-exec.md#mapped-files-and-the-page-cache).

Writable memory is never executable (W^X). User pages are never executable for the kernel.

### Programs

* ELF64, static. MeoOS's own programs are `ET_EXEC`, linked with `sdk/user/app.ld` at 4 GB; programs of other
  toolchains run as static-PIE (next section). C apps link `libc3.a` (`user/lib`); Rust apps are
  one binary each (`rust/c3apps/src/bin/<name>.rs`) on the same library.
* **System apps** are ELF files linked into the read-only kernel image (`/system/apps/<name>`,
  `tools/mksysimg.py`). The whole pages of their code and constants are mapped straight from the image: shared by all
  instances, no copy, no RAM. Only these have `is_system`; nothing on the writable disk can obtain it.
* **Installed apps** are `/data/apps/<id>/app.elf`. Any other ELF file can be run by path.
* **App ids** are 1 to 31 characters of `a-z`, `0-9` and `-` (`valid_id()` in `proc/exec.c`), never the name
  of a system app. No dots and nothing else: the id is a folder name, fits `app_id[32]` and is a column of
  `/proc/procs`. The sandbox, the package installer and the SDK use the same rule.
* **Private data** of an app, per user: `<home>/.appdata/<id>` (mode 0700, owned by the user). The loader
  creates it when the program starts and passes it as `C3_APPDATA`. `XDG_CACHE_HOME` is `<that folder>/cache`,
  for programs written for Linux (Mesa's shader cache): the program creates `cache` itself, and it goes when the
  app's data is cleared. A program with no data folder (restricted, or without file access) gets neither.
* Identity (`app_id`, `is_system`) is set by the loader from the place the program was loaded from. The program
  cannot influence it.
* **Manifest.** The loader looks at the program headers, not at section names: in a `PT_NOTE` segment it takes
  the note with name `c3os` and type 1 (1 to 1024 bytes, within the first 1056 bytes of the segment) and keeps
  it in `proc->manifest` for the sandbox. `sdk/user/app.ld` puts the section `.note.c3os` into that segment; a
  section with another name is not found.
* A program takes up to 256 arguments and 64 KB of argument text (`PROC_ARGS_MAX`, `PROC_ARGS_BYTES`); more
  is refused with `-E2BIG` ("argument list too long"), never cut. The shell's own limits are lower today (it
  hands a foreground command at most 11 arguments, `app_run` in `kernel/app.c`), so the shell is what a user
  meets first.
* Start-up stack as on Linux: `argc`, `argv`, `envp` (`PATH`, `USER`, `HOME`, `C3_APPDATA`, `XDG_CACHE_HOME`), auxiliary vector
  (`AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_BASE` (the dynamic linker's address, or 0), `AT_ENTRY`, `AT_UID`, `AT_EUID`, `AT_GID`,
  `AT_EGID`, `AT_PLATFORM` (what `uname` calls the machine), `AT_HWCAP`, `AT_HWCAP2` 0, `AT_CLKTCK`, `AT_SECURE` 0,
  `AT_RANDOM`, `AT_EXECFN`, `AT_MINSIGSTKSZ` (what one signal delivery takes of a stack); no `AT_SYSINFO_EHDR`, as
  there is no vDSO). `AT_HWCAP` names FP, SIMD and the CPU's AES, PMULL, SHA, CRC32 and atomic instructions.
  `AT_PHDR` is 0 when no segment holds the program headers. Starting a program never waits for entropy: on a machine
  whose generator is not seeded yet the 16 bytes of `AT_RANDOM` come from a weak, predictable source and the
  console says so once. **`AT_RANDOM` is not for keys**: it seeds things like a stack protector. Keys, nonces
  and tokens come from `getrandom`, which never falls back.
* A new thread starts with its creator's floating point and vector registers and control words, as on Linux.
  `/proc/self/cmdline` holds the program's argument strings as they lie on its stack, for the process itself only,
  as `/proc/self/maps`. `/proc/meminfo` has `MemAvailable`: the free page pool, the file cache that can be given
  back included, less the reserve of the user's programs.
* **In a pipeline** a program runs in the task of its stage, directly on the pipe (not behind the shell's
  keyboard buffer, as a foreground command does): `read` on fd 0 returns the piped bytes as they arrive and
  0 at the end of the data, with no line editing, echo or Ctrl-C byte; writes are byte for byte; a program
  that writes to a pipe whose reader has gone is ended (exit code 128 + 13, as `SIGPIPE`). Not yet: fd 2
  still goes into the pipe or the `>` file, and there is no `< file` (both come with the shell's work on
  redirections).
* The shell runs programs like commands: a word that is neither a built-in nor a package is looked up as a
  system app, then as an installed app; a word with a `/` is a path. Pipes, `&`, Ctrl-C and exit codes work as
  for built-in apps.

### Programs of other toolchains

Linux programs for ARM64 load and run as far as their system calls are implemented: static-PIE ones (an ordinary
Rust `std` program built for musl: `tools/linux-probe`, run by `tools/proc-test.py`) and dynamically linked ones,
with their dynamic linker and libraries in files on the disk. The loader:

* places a position-independent program (`ET_DYN`) at a random 64 KB step in the first 64 MB of the program area.
  Segments that ask for more alignment (`p_align`, a power of two) make the step that large, and the places are then
  the multiples of it that leave the program inside the program area (256 MB): for 2 MB still spread over it, but
  fewer (at most 128), for 128 MB one or two. The base of a dynamic linker has its alignment too. No memory goes to
  the space between segments
  (the first one while the generator is not seeded), and passes `AT_PHDR` and `AT_ENTRY` with that base. A
  static-PIE relocates itself (`rcrt1.o` of musl) and sets up its thread-local storage from `PT_TLS` (writing
  `TPIDR_EL0`);
* for a program on the disk with `PT_INTERP`, loads the file it names too, at the start of the `mmap` area, and
  starts it first, with `AT_BASE` where it lies. It must be an `ET_DYN` file on a SenFS disk that the user may
  read. It runs with the identity and the rights of the program. A system app cannot name one, with one
  exception that costs it its standing ([security.md](../security/security.md#a-system-program-with-a-linker-from-outside));
* maps the segments of a file on the disk privately from the page cache
  ([kernel/memory-and-exec.md](memory-and-exec.md#mapped-files-and-the-page-cache)), so that a start reads
  only what it touches;
* loads an `ET_EXEC` program that is linked below `USER_BASE` where it says, if it lies in the low window
  (`USER_LOW_BASE` to `USER_LOW_END`, `arch.h`: 2 MB to 1 GB on ARM64, 2 MB to `USER_BASE` + 896 MB on amd64); its
  `brk` heap may grow up to the end of that window;
* refuses, with a line on the console that says why: an `ET_EXEC` program linked anywhere else below `USER_BASE`, and
  a program whose dynamic linker is not there;
* refuses segments that overlap or are not in address order, that would make a page writable and executable,
  that do not fit below the `mmap` area, or (for position-independent files) that ask for an alignment above 64 KB
  which no place in the program area has (more than 256 MB, or not a power of two).

`/proc/self/fd/<n>`, alone or with more names after it, stands for the file or folder that descriptor `<n>` has open
(`readlink` gives its path, `pipe:[n]` or `anon_inode:[n]`; the caller's rights to that path are checked as for any
other), and `execve("/proc/self/exe")` runs the program again. These two links themselves cannot be removed or renamed
(`EPERM`); what lies below `/proc/self/fd/<n>/` can.

`readlink` answers the target of a symbolic link, and the program's path for `/proc/self/exe`; an open of
`/proc/self/exe` opens the program's file for reading, which its sandbox may otherwise refuse (a backtrace reads
its symbols there). Calls follow
links as [links-design.md, section 4](../system/links-design.md#4-system-calls) says; `openat2` can be told to meet no link and to stay below its folder; `C3_realpath` returns the path that
an open would use. No call creates a link. `stat` and its
relatives report the file system's inode number, by which a dynamic linker knows a library it has loaded already.

`mprotect` on the segments of a program that was copied in may only take rights away (`PT_GNU_RELRO`); those of a
mapped one are ranges like any other. In a `TESTS=1` kernel a
system call that does not exist is logged once per program and number
(`[proc] <app id>: system call N is not implemented (ENOSYS)`), which is the first thing to look at when a
program does not run.

Building one: Rust does not make static-PIE programs for `aarch64-unknown-linux-musl` by itself; the flags
that name musl's `rcrt1.o` are in `build_linux_probe()` of `tools/proc-test.py`.

## Calling convention

`svc #0`, number in `x8`, arguments in `x0`-`x5`, result in `x0`, negative = `-errno` (Linux values).

* **Numbers below 0x1000 are Linux's** (the arm64 "generic" table, used on every architecture, with Linux's
  argument and structure layouts). A C library written for Linux maps onto them.
* **0x1000 and up are MeoOS calls**, in blocks of 16 per subsystem. This table is the registry. **A new block is
  reserved by adding a row here before any of its numbers is used**; "reserved" means no code on this branch
  uses the block yet.

  | Block | Owner | Defined in | In use |
  |---|---|---|---|
  | 0x1000-0x103F | process layer: batching, launch, windows, clipboard, notifications, settings, system control | `sdk/include/c3os_syscall.h` | 0x1000-0x100D, 0x1010-0x101F, 0x1020-0x1025, 0x1030-0x1036, 0x1038-0x103E (0x103C: ABI 10 and older) |
  | 0x1040-0x104F | terminal (pty) | `sdk/include/pty_syscall.h` | 0x1040, 0x1041, 0x1042 (the terminal behind a command, `proc/sys_tty.c`); 0x104F only in test kernels (`-DPTY_TEST`) |
  | 0x1050-0x105F | sandbox | `sdk/include/sandbox.h` | 0x1050-0x105A, 0x105F, 0x105E `C3_sbx_confine` (`proc/confine.c`, `sdk/include/confine.h`) |
  | 0x1060-0x106F | packages | `sdk/include/pkg.h` | 0x1060-0x106F |
  | 0x1070-0x107F | network | `net/net_syscalls.c`, `include/firewall.h` | 0x1070 `net_info`, 0x1071 `net_resolve`, 0x1072 `C3_fw_allow`, 0x1073 `C3_fw_close`, 0x1074-0x1076 `C3_fw_get`, `_set`, `_revoke` (System Settings), 0x1077-0x107D `C3_share_*` (`net/share.c`, `sdk/include/share.h`, [sharing.md](../network/sharing.md)) |
  | 0x1080-0x108F | services: alarms 0x1080-0x1087 (`C3_alarm_set` 0x1080, `_cancel` 0x1081, `_list` 0x1082, `_dismiss` 0x1083), service manager 0x1088-0x108F (`C3_svc_switch` 0x1088) | `proc/sys_alarm.c`, `proc/sys_svc.c` | 0x1089-0x108F reserved |
  | 0x1090-0x109F | camera: `C3_cam_list` 0x1090, `C3_cam_open` 0x1091 ([camera-design.md](../apps/camera-design.md)) | `proc/sys_cam.c` | 0x1092-0x109F reserved |
  | 0x10A0-0x10A3 | Trash (`C3_trash` 0x10A0) | - | reserved |
  | 0x10A4-0x10AF | disks and volumes ([disks-design.md](../system/disks-design.md)) | `sdk/include/disk_abi.h` | 0x10A4 `C3_volumes`, 0x10A5 `C3_disks`, 0x10A6 `_disk_parts`, 0x10A7 `_mount`, 0x10A8 `_unmount`, 0x10A9 `_erase`, 0x10AA `_check`, 0x10AB `_job`, 0x10AC `_safety` |
  | 0x10B0-0x10BF | KeyApp | `sdk/include/keyapp.h` | 0x10B0 `C3_keyapp_account`, 0x10B1 `_verify`, 0x10B2 `_vault_dir`, 0x10B6 `_ask`, 0x10B7 `_take`, 0x10B8 `_agent`, 0x10B9 `_ctl` (0x10B4 and 0x10B5 are driver install and remove, 0x10BA and 0x10BB firmware install and remove, `sdk/include/c3os_syscall.h`) |
  | 0x10C0-0x10CF | login and session | `sdk/include/session_syscall.h` | 0x10C0 `C3_session_state`, 0x10C1 `_verify`, 0x10C2 `_admin`, 0x10C3 `_lock`, 0x10C4 `_logout`, 0x10C5 `_password` |
  | 0x10D0-0x10DF | packages, second block | `sdk/include/pkg.h` | 0x10D0 `C3_pkg_needed_by`, 0x10D1 `C3_pkg_codecs` |
  | 0x10E0-0x10EF | what plays (media controls) | `sdk/include/media.h` | 0x10E0 `C3_media_publish`, 0x10E1 `C3_media_wait` |
  | 0x10F0-0x10FF | test builds only (`C3_test_object` 0x10F0, `C3_test_text` 0x10FE) | | |
  | 0x1100-0x110F | drag and drop ([gui.md](../graphics/gui.md#drag-and-drop)) | `sdk/include/c3os_syscall.h`, `proc/sys_dnd.c` | 0x1100-0x1104 |
  | 0x1110-0x111F | handoff | `sdk/include/c3os_syscall.h` | 0x1110, 0x1111 |
  | 0x1120-0x112F | interface size | `sdk/include/c3os_syscall.h` | 0x1120, 0x1121 |
  | 0x1130-0x113F | app icons since ABI 11 | `sdk/include/c3os_syscall.h`, `sdk/include/pkg.h` | 0x1130 `C3_app_list`, 0x1131 `C3_pkg_install`, 0x1132 `_icon`, 0x1133 `_progress` |
  | 0x1140-0x114F | the Open dialog of sandboxed apps ([sandbox-design.md](../security/sandbox-design.md#a-file-the-user-picks)) | `sdk/include/c3os_syscall.h`, `proc/sys_filepick.c` | 0x1140-0x1144 |
  | 0x1150-0x115F | Wi-Fi for System Settings ([wifi.md](../drivers/wifi.md)) | `include/wifi_service.h`, `kernel/wifi.c` | 0x1150-0x1155 |
  | 0x1160-0x116F | Bluetooth | `sdk/include/bt_service.h` | 0x1160 `C3_bt_status`, 0x1161 `C3_bt_request` |
  | 0x1170 and up | free: the next block starts at 0x1170 (the kernel's table ends at 0x11FF, `C3_MAX` in `proc/syscall.c`) | | |

  **ioctl requests** that are MeoOS's own are registered the same way. Linux requests keep their Linux values
  (`TIOCGWINSZ` 0x5413, `TIOCSWINSZ` 0x5414, `FIONREAD` 0x541B, `FIONBIO` 0x5421).

  | Range | Owner | In use |
  |---|---|---|
  | 0xC300-0xC30F | terminal (pty), `sdk/include/pty_syscall.h` | 0xC301 `PTY_IOC_SPAWN`, 0xC302 `PTY_IOC_SPAWN_IN` |
  | 0xC310-0xC31F | camera: modes 0xC310, start 0xC311, stop 0xC312, frame 0xC313, control 0xC314 (not built) | `proc/sys_cam.c` |
  | 0xC320 and up | free | |

  Inside the first block 0x1028-0x102F is kept for local IPC (*planned*).
* A call is added from any file with `SYSCALL(number, permission, handler)`; the handler is
  `long handler(struct proc *p, const uint64_t *args)`. No shared table to edit; a number registered twice stops
  the kernel at boot. It reads
  the six arguments `args[0]` to `args[5]` and nothing behind them; one that needs every register of the caller
  is added with `SYSCALL_FRAME()`, gets the trap frame as `args`, and cannot be made inside `C3_batch`.
* File descriptors are objects with a few operations (`struct fdops`: read, write, ioctl, close and the
  optional nonblock), installed with `proc_fd_install`. Terminals, files and directories are built in; a
  pseudo-terminal or a socket is one more implementation. `dup`, `dup3` and `F_DUPFD` work for every kind:
  duplicates are descriptors with the same object, and the object is closed with its last descriptor
  (`proc_fd_close`).

### Built for low cost

| Technique | Effect |
|---|---|
| System page mapped read-only into every process | uptime, wall-clock time, settings version, screen size: no system call |
| CPU counter readable in user mode | `millis()`, `time_now()`: no system call |
| Window pixels are pages shared with the display server | drawing and showing a frame copies nothing |
| Events are handed over in batches (`C3_win_wait`, up to 32) | one trap per turn of an app's event loop |
| Settings reads cached per settings version (`sdk/user/lib/settings.c`) | a frame that reads ten settings makes no system call |
| `C3_readdir2` returns whole entries with size and mode, 16 at a time | listing a folder: a few traps instead of one `stat` per file |
| `C3_batch` runs up to 64 calls in one trap | for bulk work (many small file operations) |
| Reads and writes go straight between the file and the process's pages | no bounce buffer |
| System apps execute from the image; fonts are one shared copy | an app's private memory is its data, heap and stack only |

Measured in QEMU (emulated, so only relative): a system call round trip is about 2 microseconds; a window app
uses about 1-3 MB (mostly its window surface and back buffer) and 28 KB of page tables.

## Threads

`clone` makes a thread; the C libraries of Linux (`pthread_create` of musl) and Rust's `std` run on it
unchanged. Code: `proc/thread.c`, `proc/futex.c`, the thread functions of `kernel/sched.c`.

**What a thread is.** A kernel task of its own (flag `TF_THREAD`, `parent` and `app` = the first task) that
shares the `struct proc` of the process. Its own are the fields of `struct uthread` (`include/proc.h`): thread
pointer, FP registers, the clear-on-exit word, the robust list, the alternate stack, a 16 KB kernel stack from
the page pool, and what a system call of it is holding (a descriptor, a page). `gettid` is its task id,
`getpid` the first task's. Memory, descriptors, working directory, windows, children and limits are the
process's.

**`clone`** takes the flags of `pthread_create`: `CLONE_VM`, `FS`, `FILES`, `SIGHAND` and `THREAD`, all five,
and optionally `SYSVSEM`, `SETTLS`, `PARENT_SETTID`, `CHILD_CLEARTID`, `DETACHED` (ignored). Every other
combination is `-EINVAL`, apart from those of [`vfork` and `fork`](processes-and-threads.md#fork), which
make a process. `clone3` is `-ENOSYS`, so that a C library falls back. The new
thread gets the caller's general registers and pc, the stack that was given (user memory, else `-EINVAL`) and
a processor state the kernel makes itself (user mode, interrupts on, condition flags clear).
`set_tid_address`, `set_robust_list`, `sched_getaffinity`, `sched_yield` and `sigaltstack` ([Signals](#signals))
are what those libraries ask for besides.

**`futex`**: `WAIT`, `WAKE`, `WAIT_BITSET`, `WAKE_BITSET`, `REQUEUE`, `CMP_REQUEUE`, with `FUTEX_PRIVATE`
and `FUTEX_CLOCK_REALTIME` for the two waits; relative and absolute timeouts, never early. The key is the
address space and the address. A word in a mapped memfd, without `FUTEX_PRIVATE_FLAG`, is keyed by the word
itself instead, so that processes that share the memory wake each other, wherever each has mapped it. A process
that ends does not mark the robust mutexes it held in shared memory. The waiters sit in 64 hash buckets under
the kernel lock; `proc/futex.c` says why no wake-up is lost.

**The end.** `exit` ends one thread: its robust mutexes are marked (`FUTEX_OWNER_DIED`), the clear-on-exit
word is zeroed and woken. If the first thread calls it, it waits in the kernel until the others are gone.
`exit_group`, a fault in any thread, a kill and a signal of the process's own that ends it (`SIGKILL`, or a
default action that ends) end all of them, wherever they are: asleep in any wait, or running on another core. The first task tears the process down, once, after the
reaper has collected every other thread; there is one exit record and one run of the exit hooks, the first
task's. Killing a thread id kills the process. A thread inside a no-kill section (holding a kernel lock)
finishes it first. When another thread calls `exit_group`, the first task is sent out of `user_run()` with the
code, giving up its system call as a kill would, so a kernel task that ran the program goes on.

**Locks**, in the order they are taken:

| Lock | Guards | Notes |
|---|---|---|
| `p->pos_lock` (rmutex) | the position of files during `read`, `write`, `pread`, `pwrite` | |
| `p->mem->lock` (rmutex) | the range table, page tables, `brk`, the window table and its mappings | page faults and `copy_from_user`/`copy_to_user` take it; never held across a file, pipe or socket call |
| the kernel lock | the descriptor table, the thread list, futex buckets | a few instructions each |

A process with one thread takes neither rmutex (`proc_alone()`: only that thread could make another).

**What another thread can change under a system call** is dealt with so:

* a path is copied once, and the copy is checked and used;
* `read` and `write` go straight to the pages of the program, so the pages of the run in progress get a
  reference (`user_pin`): unmapping them does not give them to anybody else before the call is over;
* `proc_fd()` hands out a copy of the descriptor that the thread holds until the end of the call, so that
  `close` in another thread closes the object only afterwards;
* what a thread held when it was ended is given back when it is collected.

**Limits.** At most 128 processes and kernel tasks (`MAX_TASKS`), and further threads up to 1024 task slots in
all (`MAX_SLOTS`), 896 of them, as far as memory reaches. A slot (kernel heap) is allocated when first needed
and then kept for later threads. A process has at most 512 threads (`PROC_THREADS`; 8 when restricted, `PROC_THREADS_RESTRICTED`), and its `mem_max` covers their kernel
stacks too; there is no limit per user. `clone` answers `-EAGAIN` at any of these, or when memory is used up. Each thread costs 16 KB of page pool for its kernel stack, about 1 KB of kernel heap, and what it
touches of its own stack. `/proc/procs` counts the threads; `/proc/tasks` and `ps` list processes, with the run
time of all their threads. A window has a limited number of places for waiting threads (`WIN_MAX_WAITERS`):
one more gets `-ENOENT`. A player can make threads
([sandbox-design.md](../security/sandbox-design.md#threads)); a helper with `C3_SPAWN_NO_PERMS` cannot.

## `/proc/procs`: the list of processes

An installed app that reads it, or `/proc/tasks`, is listed its own processes only
([sandbox-design.md](../security/sandbox-design.md#what-an-app-sees-of-other-processes)).

The interface for Task Manager and for tests (`proc_gen_procs` in `proc/proc.c`). Plain text: one header line,
then one line per running process, fields separated by single spaces:

```
PID SERIAL UID THREADS RUNTIME_MS RSS_KB PRIVATE_KB TABLES_KB SYSCALLS FAULTS WINDOWS SYSTEM ESSENTIAL LABEL APP_ID EXE
7 19 0 1 420 3900 2600 28 5120 331 1 1 0 - taskmgr /system/apps/taskmgr
```

| Field | Meaning |
|---|---|
| `PID` | id of the process (its task: the same number as in `/proc/tasks`, which has its state) |
| `SERIAL` | names exactly this process, not a later one with the same pid |
| `UID` | the user it runs as |
| `THREADS` | threads of the process, the first one included |
| `RUNTIME_MS` | CPU time it has used |
| `RSS_KB` | memory mapped into the process right now, in kB. Counts shared pages too (code of a system app, font atlas, system page, window surfaces), so the sum over all processes is more than the pool in use |
| `PRIVATE_KB` | the part of `RSS_KB` that ends with this process: heap, stack, data, bss and copied program pages, and the pixels of its windows (which the display server maps too). Not counted: pages mapped from the system image, the font atlas and the system page |
| `TABLES_KB` | its page tables, in kB |
| `SYSCALLS` | system calls made so far (the low 32 bits of the counter) |
| `FAULTS` | page faults resolved so far: pages that appeared on first use (low 32 bits) |
| `WINDOWS` | open windows it owns, minimised ones included; menus, popups and tooltips are not windows |
| `SYSTEM` | `1` for a system app (started from the read-only image), else `0` |
| `ESSENTIAL` | `1` when it cannot be ended (`task_kill`) |
| `LABEL` | the name whoever started it gave it (a service instance), or `-` |
| `APP_ID` | identity given by the loader: the name of a system app, the id of an installed app, or `file-<hash>` for a program run by path |
| `EXE` | path the program was loaded from. The last field: it runs to the end of the line and may contain spaces |

No field but `EXE` contains a space, and no field a control character (one in a path is shown as `?`). Kernel
tasks are not listed. A reader finds a column by its name in the header, so columns can be added before `EXE`,
which stays last. Lines are always whole and the list is always complete: the buffer it is generated into is
sized for a full task table with the longest paths (`fs/proc.c`).

## Permission hooks (`include/perm.h`)

The process layer decides nothing itself. It calls:

* `perm_check(p, class)` in `syscall_dispatch()` before every handler whose table entry names a class
  (`PERM_NETWORK`, `PERM_CLIPBOARD`, `PERM_LAUNCH`, `PERM_SETTINGS_WRITE`, `PERM_SYSTEM`, `PERM_SCREEN`,
  `PERM_INPUT`, `PERM_AUDIO`, `PERM_CAMERA`);
* `perm_check_path(p, absolute_path, read/write)` in `user_path()`, the one function every file call uses to
  turn a path argument into an absolute path;
* `perm_proc_start(p)` / `perm_proc_exit(p)` around the life of a process (`p->sandbox` is the sandbox's slot).

`perm_check_launch(p, command_line)` is asked in `C3_launch` after the class check.

**Settings are checked per key.** For a process that is not a system app every settings call asks
`perm_check_setting(p, key, write)`: reading, writing, `C3_setting_changed`, the notification mute switch
(the key `notify.mute.<app>` or, for an installed app, `notify.mute:<id>`), and the enumeration, which leaves out the keys the caller is refused instead of
showing their names. Which keys an app may use (a short list of prefixes for appearance, time, input and
sound) is the sandbox's decision and lives in its `perm_check_setting`, not in the process layer. The check
is made on the kernel's copy of the key before the key is looked up, so a refused call is the same for a key
that exists and one that does not. Writing needs the settings-write permission as well; resetting all settings
is for system apps. The file behind the registry, `/etc/settings.conf`, is root's with mode 0600, so reading it
with `open` is not a way around the per-key check. `proc/perm_default.c`
holds weak versions that allow everything; the sandbox (`kernel/sandbox.c`) defines the real ones. System
apps skip the hooks. A handler never runs for an app that was refused, so an app cannot bypass a check.

## Waiting for several things: `ppoll`, `eventfd2`, the window descriptor

`ppoll(fds, n, timeout, sigmask, size)` (Linux 73) waits until one of the descriptors is ready. A signal mask is in force during the call, and the timeout is not
written back. It is allowed to a process without permissions.

| Descriptor | `POLLIN` | `POLLOUT` | `POLLHUP`, `POLLERR` |
|---|---|---|---|
| file, folder | always | always | - |
| pipe, reading end | data is there | - | `HUP`: no writer is left |
| pipe, writing end | - | room for at least one byte, or no reader is left | `ERR`: no reader is left |
| terminal | characters are there, or nothing will come (end of input, background). A terminal in line mode: `read` still waits for Enter | always | - |
| pty master | output, or the session has ended | the key ring has room | `HUP`: the session or the pty has ended |
| socket | data, a connection to accept, or the end of the stream | room to send | `ERR`: lwIP reports an error. A closed peer is not told apart from data |
| local socket | data, or the end of the data | room in the other end, or nothing can be sent any more | `HUP`: the other end is closed, or both directions are shut |
| `eventfd2` | the counter is not 0 | it can take 1 more | - |
| `C3_win_fd` | a window of the process has an event, or is gone | - | - |
| device file | what its driver's `poll` operation says; without one, always | | |

A closed or unknown descriptor gives `POLLNVAL`; a negative one is skipped. `n` above the limit of descriptors is `-EINVAL`.
`/dev/dsp` and `/dev/mixer` are not device files of the registry yet and report "always" (*Planned*).

`eventfd2(initial, flags)` (Linux 19; `EFD_SEMAPHORE`, `EFD_NONBLOCK`, `EFD_CLOEXEC`) is a 64-bit counter:
`write` adds to it, `read` takes all of it (in semaphore mode 1) and waits while it is 0. Both move exactly
8 bytes, which must not cross a page boundary. The descriptor can be given to a child.

`C3_win_fd()` gives a descriptor for all windows of the process. When it is ready, take events with
`C3_win_wait(id, ..., timeout 0)` from each window until there is none: `win_wait()` of the C library holds
a batch of events that the descriptor no longer shows (`win_events_buffered()`).

In C: `c3_poll()`, `c3_eventfd()`, `win_event_fd()` (`sdk/user/include/c3os.h`). In Rust: `meokit::poll`.

**How it waits** (`include/poll.h`, `kernel/poll.c`, usable by any kernel code). Every task has one slot with
a 64-bit mask of the keys it watches and a semaphore. An object's `fdops.poll` says what it is ready for and
never sleeps; whoever changes that answer calls `poll_notify(key)`, from any task or interrupt handler. Each of
the 64 bits keeps the set of tasks that watch it (one bit per task slot, 8 KB in all), so a notification costs
by the number of tasks that watch its bit, and beginning and ending a wait by the number of bits the task
watches: tasks that wait for something else, or do not wait, cost nothing. There are no list nodes: what a task that
is killed while it waits leaves in the sets is dropped by the next notification of the bit or the next wait in its
slot. The shell command `pollslot` (`TESTS=1`, `proc/poll_test.c`) checks that the next user of such a slot is not
woken by what was left. `poll_notify` raises a count for the key's bit and returns while nobody watches the key. Two
keys can share a bit: a waiter woken for nothing looks again and sleeps for the time that is left. The argument that
no wake-up is lost on two cores is at the top of `kernel/poll.c`.

## Keeping a list to wait on: `epoll`

`epoll_create1` (20), `epoll_ctl` (21) and `epoll_pwait` (22), on the same keys and the same `fdops.poll` as
`ppoll` (`proc/epoll.c`). Events: `EPOLLIN`, `EPOLLOUT`, `EPOLLERR`, `EPOLLHUP`, `EPOLLRDHUP` (local sockets
report it), `EPOLLET`, `EPOLLONESHOT`; `epoll_pwait` takes a signal mask.

* An edge-triggered entry is reported when it is ready and something was announced for it since its last report
  (`poll_edges()`). An edge may be reported that did not happen, as two objects can share a count; none is lost.
* Closing a descriptor (`close`, `dup3`) takes its entry out, also when a duplicate keeps the object open, which
  Linux would go on reporting.
* One call gives at most 32 events; one instance holds at most 1024 entries. Instances are not nested
  (`-EINVAL`), cannot be given to a child, and are not themselves something to wait for with `ppoll`.
* A process without permissions cannot use it.

## Local sockets: `socketpair`, `sendmsg`, `recvmsg`

`socketpair(AF_UNIX, type, 0, fd)` (Linux 199) gives two connected sockets, `SOCK_STREAM`, `SOCK_SEQPACKET` or
`SOCK_DGRAM`, with `SOCK_NONBLOCK` and `SOCK_CLOEXEC` if asked. `socket(AF_UNIX, ...)` with `bind`, `listen`,
`accept` and `connect` works by a path: `bind` makes a socket file (it needs write permission in the folder, as
making a file does; a name in use is `-EADDRINUSE`), `connect` needs write permission on that file, and the
sandbox lets an app reach only names it may read (as for files). A name that nobody listens on any more is
`-ECONNREFUSED`; the file stays until it is removed, as on Linux. No abstract names (`sun_path[0] == 0`). They never leave the machine and
need no permission. `read`, `write`, `sendto`, `recvfrom` (`MSG_DONTWAIT`, `MSG_PEEK`, `MSG_WAITALL`; a send
never raises a signal), `shutdown`, `getsockname`, `getpeername`, `getsockopt` (`SO_TYPE`, `SO_ERROR`,
`SO_SNDBUF`, `SO_RCVBUF`), `ioctl` (`FIONBIO`, `FIONREAD`), `ppoll` (also `POLLRDHUP`) and `fcntl` work on them,
and either end can be given to a child (`C3_spawn`), which is how two processes come to share a pair.

* Each direction holds 64 KB and 256 messages; a full one makes the sender wait, or gives `-EAGAIN`. A
  message is at most 64 KB (`-EMSGSIZE`).
* There is one local socket for each 128 KB of RAM in the system, at least 128 and at most 1024 (`-ENOBUFS`).
  All queues together have a budget of 4 MB of kernel memory. When it is used up, only an empty queue takes
  more, and at most 4 KB (a longer seqpacket message is `-ENOBUFS`): senders still make progress.
* A send to a closed or shut end is `-EPIPE`. A read gives the data that was sent, then 0.
* A stream is one row of bytes: a read takes what is there across sends. On a seqpacket socket a call reads one
  message and the rest of one that does not fit is lost. Use `recvfrom` for it: `read` and `write` hand a buffer
  to the socket one page at a time, so a buffer that crosses a page boundary is two messages (a known limit).
* A process without permissions cannot make sockets; one it is given works like a pipe.

### Sending descriptors: `SCM_RIGHTS`

`sendmsg` and `recvmsg` (211, 212) scatter and gather data on every socket, and on a local socket carry up to 32
descriptors in one message. `SCM_RIGHTS` is the only ancillary data (anything else is `-EINVAL`).

* What can be given to a child can be sent, except the terminal: files, pipe ends, eventfd and local sockets.
  Folders, network sockets and other objects that cannot be given to a child are `-EINVAL`.
* The receiver gets the same object: an open file keeps its position. Receiving an object the process already
  has adds a descriptor, not a second reference.
* A stream read stops after the data a descriptor came with. A message with no data carries nothing on a stream.
* Descriptors that do not fit the control buffer or the descriptor table are closed and `MSG_CTRUNC` is set.
  Those passed over by `read` or `recvfrom` are closed too. `MSG_PEEK` gives none.
* At most 256 descriptors wait in all sockets together (`-ETOOMANYREFS`). Sockets that are only reachable from
  their own queues are collected when a socket is closed.

`proc/sockmsg.c` implements the two calls. A process without permissions cannot make them.

`proc/unix_core.c` holds the queues (no memory, no locks; host test: `tools/unix-test.sh`), `proc/unix.c` the
lock, the waiting and the memory. *Planned:*
names (`bind`, `listen`, `accept`, `connect`), and `C3_peer(fd)`, which gives a service the kernel-supplied
identity of its peer (`pid`, `uid`, `app_id`, `is_system`).

## Memory files: `memfd_create`

`memfd_create(name, flags)` (279; `MFD_CLOEXEC`, `MFD_ALLOW_SEALING`) makes a file that exists only as pages of
the pool (`proc/memfd.c`). `read`, `write`, `lseek`, `pread64`, `pwrite64`, `ftruncate`, `fallocate` (mode 0), `fstat` and
`fcntl(F_ADD_SEALS, F_GET_SEALS)`
work on it, it can be given to a child and sent over a local socket, and the name is not kept.

* A file may be as large as a file offset says (2^63 - 1 bytes). A page is made when it is first written or
  touched, so `ftruncate` to a large size costs nothing. The pages are kept in a tree of pool pages (512 pointers
  each) that grows with what is touched; nothing of it is on the kernel heap. A page far from every other one costs
  its tables too, up to six.
* What bounds a file: no page is made when the pool is down to its reserve (`-ENOSPC` from `write`; a touch through
  a mapping ends the process as out of memory); a file holds at most the creator's `mem_max` pool pages, tables
  included, if it has one; a restricted process makes no page in a file that already holds 256 MB of them. The
  pages are charged to no process, and they stay until the last descriptor and mapping are gone.
  The 256 MB stays because `mem_max` does not bound what a process fills: it counts the pages a process has mapped
  at one time, so pages written with `write`, or touched and then unmapped, are in nobody's count. It does not
  concern an app with permissions, which is not a restricted process: its files have no limit of their own.
  These are limits of one file, not of a process: one process can make many files and take the pool down to
  its reserve. **A total per process is needed before packages that are not trusted may use `memfd_create`**
  (*Planned*).
* `pread64` and `pwrite64` take the place as an argument and leave the file's position, which every holder shares,
  alone. They follow the seals and the rules for restricted processes as `read` and `write` do. A negative offset,
  or an end past 2^63 - 1, is `-EINVAL`.
* `fallocate` (mode 0) only makes the size larger: **no page is taken**, which is cheap and lets a large file cost
  nothing. Unlike on Linux, where it reserves the pages, a later write can still find no memory. An end past
  2^63 - 1 is `-EFBIG`; growing a file sealed with `F_SEAL_GROW` is `-EPERM`.
* `st_blocks` counts the pages that hold bytes of the file (8 blocks of 512 bytes each), not its size and not the
  tables that find them. A shrunk file gives them back.
* A process without permissions cannot make one; one it is given works.

**Sharing memory.** `mmap(..., MAP_SHARED, fd, offset)` maps it, and every process that maps it sees the same
pages. Only `MAP_SHARED` (no private copy), a page-aligned offset, and never `PROT_EXEC`, neither at `mmap` nor by
`mprotect` later; an address hint, `MAP_FIXED` and `MAP_FIXED_NOREPLACE` work as for anonymous memory. The rule
that memory is never writable and executable is about one mapping: the same pages mapped twice are two. A mapping keeps the file alive after its last descriptor is closed; a
touch past the end of the file ends the process. The pages count in `RSS_KB`, not in `PRIVATE_KB`, and against
`mem_max` of every process that maps them.

**A process without permissions** maps a memfd it was given when it started (ordinary files are never mapped).
It cannot make one, cannot change the size of one (`ftruncate`, `fallocate`, or a `write` past the end) or add seals (all
`-EPERM`), and gets no descriptors over a socket. A program cannot restrict itself to a player
(`C3_sbx_restrict`) while it has a second thread or a writable mapping of a memfd (`-EBUSY`), and afterwards cannot make one
writable. Pages a restricted process touches in a memfd after dropping its mapping of them count against no
limit; whoever hands the file over chooses its size.

**Shrinking** a mapped file frees nothing that is mapped: a mapping keeps the pages it has touched (which, unlike
on Linux, then are no longer the file's), and a first touch past the new end ends the process.

**Write seals.** Adding `F_SEAL_WRITE` is `-EBUSY` while the file has any shared mapping, a read-only one too
(stricter than Linux), and while a system call still holds one of its pages, such as a `read` into a mapping
that another thread has removed. A mapping made after a write seal (`F_SEAL_WRITE` or `F_SEAL_FUTURE_WRITE`) can
never be made writable: `mprotect` answers `-EACCES`, for any part of it. A mapping that existed before
`F_SEAL_FUTURE_WRITE` keeps the rights it can have, as on Linux.

**For app writers.** Memory shared with a helper is the helper's to change at any time, also while you read it.
A parent treats it as untrusted: **copy first, then check** the sizes and the contents of the copy. Never check
in place and use afterwards.

## Smaller calls

* `statx` (291): what `fstat` and `newfstatat` tell, in the newer layout; the same limits on paths.
* `fstatfs` (44), and `fchmod` (52) through a descriptor the process itself opened for writing and has not passed
  on (stricter than Linux, which takes any: the path was checked for the opener only; `-EINVAL` on littlefs, which keeps no mode by open file). Of a named pipe any descriptor will do: the path is checked at the call.
* `close_range` (436): closes the descriptors `first` to `last`, or marks them close-on-exec with
  `CLOSE_RANGE_CLOEXEC`. glibc's `posix_spawn()` uses it, and Python's `subprocess` through that.
  `CLOSE_RANGE_UNSHARE` is `-EINVAL`: the threads of a process always share their descriptors.
* `copy_file_range` (285): between two files of the disk, up to what one call does (read the answer and call
  again). Where both places are on 4096-byte blocks the files share the blocks until one is written (SenFS
  clone); otherwise the bytes are copied in the kernel. `flags` must be 0. Overlapping ranges of one file are
  `-EINVAL`, a destination opened with `O_APPEND` `-EBADF`, a file system that cannot (littlefs) `-EOPNOTSUPP`.
  What shared mappings of either file have written is written back first.
* `ioctl(fd, FICLONE, source_fd)`: `fd` becomes a copy of the source that shares all its blocks; `-EINVAL` if
  `fd` is longer than a source that does not end on a block. `FICLONERANGE` is not there.
* `sendfile` (71): from a file or a memfd to any descriptor that can be written, through one kernel buffer.
* `recvmmsg` (243): several messages in one call, `MSG_WAITFORONE` included.
* `sendmmsg` (269): several messages in one call; glibc's resolver sends its questions with it.
* `prctl` (167): `PR_SET_NAME`, `PR_GET_NAME` (kept for the thread; the names in `/proc` do not change),
  `PR_SET_NO_NEW_PRIVS`, `PR_GET_NO_NEW_PRIVS`, `PR_SET_PDEATHSIG`, `PR_SET_DUMPABLE`, `PR_GET_DUMPABLE`,
  `PR_CAPBSET_READ` (accepted or answered as on a system without what they control). Anything else is `-EINVAL`;
  `PR_SET_CHILD_SUBREAPER` is one of those.
* `AF_NETLINK` and every other family without a row in [network.md](../network/network.md) is `-EAFNOSUPPORT`.

## Signals

`rt_sigaction`, `rt_sigprocmask`, `rt_sigreturn`, `sigaltstack`, `rt_sigpending`, `rt_sigsuspend`,
`rt_sigtimedwait`, `kill`, `tkill`, `tgkill` with Linux's numbers and layouts (`proc/signal.c`,
`include/signal.h`; the frame: `arch/arm64/signal.c`, as Linux on arm64 builds it).

* 64 signals, one pending bit each with what is known of the first; no queue of real-time signals. Actions:
  a handler, ignore, or the default, which is "end the process" (`SIGCHLD`, `SIGURG`, `SIGWINCH`, `SIGCONT` and
  the stop signals: nothing). No stopping, no core dumps.
* `SA_SIGINFO`, `SA_ONSTACK`, `SA_NODEFER`, `SA_RESETHAND`, `SA_RESTART`, `SA_RESTORER`; without the last a
  handler returns through a read-only page mapped into the process, never through its stack.
* A handler runs when a thread returns to user mode: from a system call, a fault or an interrupt, so a thread
  that only computes gets it too, at once if it runs on another core (it is interrupted), else when it is next
  switched to.
* Waits that give up with `-EINTR`: `ppoll`, `epoll_pwait`, `eventfd`, pipes, local and network sockets, `futex`,
  `nanosleep`, `wait4` (a child that has ended is given first). Reads of the terminal or a disk are not interrupted.
* Faults give `SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGTRAP` or `SIGFPE` to a program that handles them; others end as
  before. `SIGCHLD` comes when a child can be waited for; `wait4` reports the signal that ended a child (9 also
  for the memory limit, 11 for a fault).
* A signal may be sent to the sender's own process and children, and, with the system permission, to the
  processes of the same user (root: of any user). A process without permissions signals only itself and its
  children; a restricted process only itself. Details: [kernel/signals.md](signals.md).
* Process groups are for signals and the terminal only: [kernel/signals.md](signals.md#process-groups).

## Limits of open descriptors

* A process starts with a **soft limit of 256** descriptors and may raise it to the **hard limit of 1024** with
  `prlimit64(RLIMIT_NOFILE)` (only its own; no other resource can be changed). The table is made of pieces of 32,
  added when first needed, so a small program costs what it did.
* A new process's descriptors (`C3_spawn`) have numbers below 32; they may be any of the parent's.
* **Open files of the whole system** (pipes, sockets and the like are not counted): one for each 128 KB of RAM,
  at least 64 and at most 4096 (128 MB: 1024). The table grows in pieces of 64 and does not shrink (`fs/vfs.c`).

## Timers: `timerfd`

`clock_gettime` (113): `CLOCK_REALTIME`, `CLOCK_REALTIME_COARSE` and `CLOCK_TAI` give the wall time (glibc's
`time()` on ARM64 asks for the coarse one; GnuTLS takes it to check certificates); every other clock counts from boot.

`timerfd_create`, `timerfd_settime`, `timerfd_gettime` (85-87, `proc/timerfd.c`): `CLOCK_REALTIME`,
`CLOCK_MONOTONIC` and `CLOCK_BOOTTIME`, `TFD_NONBLOCK`, `TFD_CLOEXEC`, `TFD_TIMER_ABSTIME`; readable with `read`,
`ppoll` and `epoll`. Resolution is 1 ms. An absolute real-time timer is turned into time from boot when it is set,
so a later change of the wall clock does not move it (`TFD_TIMER_CANCEL_ON_SET` is not there). A timer stays in
its process.

## File locks

`fcntl(F_GETLK, F_SETLK, F_SETLKW)` and `flock` (32), in `fs/locks.c` (`include/flocks.h`).

* **Record locks** cover bytes and belong to a process: it drops all it has on a file when it closes **any**
  descriptor of it, and at its end; a child inherits none. `F_SETLKW` that would close a ring of waiters is
  `-EDEADLK`.
* **`flock`** covers the file and belongs to the open file: duplicates share it, it goes with the last one. A
  `flock` that has to wait to change its kind gives up the old lock first, as on Linux.
* Limits of the deadlock check: it knows one waiting lock per process, so a ring through a second waiting
  thread may not be found (the wait then ends with a signal). `flock` has no such check.
* The two kinds do not see each other. Both are advice. At most 256 locks exist at once (`-ENOLCK`). Only files
  of the disk can be locked, folders cannot. The table is shared: one process can use all of it.

## Paths from a folder descriptor

The `*at` calls and `statx` take a path relative to a folder descriptor. The path is made of where that folder is
now (renames are followed), `..` is resolved, and the result is what the permission and sandbox checks see and
what is used; nothing is renamed or removed between the two. A folder that was removed is `-ENOENT`, also when
another one has its name by now. A permission prompt runs while renames are still allowed; if the folder moved
meanwhile, the new path is checked again (`-EAGAIN` after 8 such moves).

## Watching files: `inotify`

`inotify_init1`, `inotify_add_watch`, `inotify_rm_watch` (26-28), in `fs/fsnotify.c` and `proc/inotify.c`.

* Events: `IN_CREATE`, `IN_DELETE`, `IN_MOVED_FROM`/`TO` (with a cookie), `IN_MODIFY`, `IN_CLOSE_WRITE`,
  `IN_ATTRIB`, `IN_DELETE_SELF`, `IN_MOVE_SELF`, `IN_IGNORED`, `IN_Q_OVERFLOW`; `IN_ISDIR`. Not: `IN_ACCESS`,
  `IN_OPEN`, `IN_CLOSE_NOWRITE`, `IN_ONESHOT`, `IN_EXCL_UNLINK`.
* 8 instances and 64 watches in the system, 4 KB of events each. An event that does not fit is dropped and the
  queue says so; no file operation fails because of a watch. While nobody watches, the file system pays one load.
* **Who may watch:** whoever may read the file or list the folder (its permissions, and the sandbox's read check
  of the path for an installed app), asked when the watch is added. A later change of rights does not end it.
  Devices cannot be watched (`-EINVAL`), and `/proc` reports nothing. An instance is not passed to a child. The
  8 instances are shared: one app can use all of them.

## Linux system calls

`FD_CLOEXEC` is kept for every descriptor (`fcntl(F_GETFD, F_SETFD)`, `O_CLOEXEC`, `SOCK_CLOEXEC`,
`EFD_CLOEXEC`, `EPOLL_CLOEXEC`, `MSG_CMSG_CLOEXEC`); it has no effect yet, as nothing runs a program in place.

`unlinkat` removes a file; with `AT_REMOVEDIR` it removes an empty directory. The other kind is `-EISDIR` or
`-ENOTDIR`, decided under the VFS lock; any other flag is `-EINVAL`. (`vfs_remove()` of a program takes either.)

For a program in the sandbox `linkat` and `renameat`/`renameat2` have limits around its data folder (`EPERM`,
`EXDEV`): [sandbox-design.md](../security/sandbox-design.md#second-names-of-a-file).

Implemented (number): `getcwd` 17, `eventfd2` 19, `epoll_create1` 20, `epoll_ctl` 21, `epoll_pwait` 22, `ppoll` 73, `dup` 23, `dup3` 24, `fcntl` 25, `ioctl` 29, `mknodat` 33 (a named pipe or an empty file; a device or socket: `EPERM`), `mkdirat` 34, `unlinkat` 35,
`setpgid` 154, `getpgid` 155, `setsid` 157 (a new group the caller leads; there are no sessions), `linkat` 37, `renameat` 38, `statfs` 43, `ftruncate` 46, `fallocate` 47, `faccessat` 48, `chdir` 49, `fchdir` 50, `fchmodat` 53 and `fchmodat2` 452 (`AT_SYMLINK_NOFOLLOW` on a link: `EOPNOTSUPP`), `fchownat` 54, `openat` 56,
`close` 57, `pipe2` 59, `getdents64` 61, `lseek` 62, `read` 63, `write` 64, `readv` 65, `writev` 66, `pread64` 67,
`pwrite64` 68, `preadv` 69, `pwritev` 70, `readlinkat` 78, `newfstatat` 79, `fstat` 80, `sync` 81, `utimensat` 88, `fsync` 82, `fdatasync` 83, `exit` 93,
`exit_group` 94, `set_tid_address` 96, `futex` 98, `set_robust_list` 99, `nanosleep` 101, `clock_gettime` 113,
`clock_getres` 114, `clock_nanosleep` 115, `sched_getaffinity` 123, `sched_yield` 124, `kill` 129, `tkill` 130, `tgkill` 131, `sigaltstack` 132,
`rt_sigsuspend` 133, `rt_sigaction` 134, `rt_sigprocmask` 135, `rt_sigpending` 136, `rt_sigtimedwait` 137,
`rt_sigreturn` 139, `setpriority` 140, `getpriority` 141, the `sched_*` calls 118-123, 125, 126, 274, 275 ([scheduler.md](scheduler.md#requests-of-programs)),
`pselect6` 72, `uname` 160, `getrlimit` 163, `umask` 166, `gettimeofday` 169, `getpid` 172, `getppid` 173, `getuid` 174,
`geteuid` 175, `getgid` 176, `getegid` 177, `gettid` 178, `sysinfo` 179, `socket` to `shutdown` 198-210 (`socketpair` 199), `accept4` 242, `recvmmsg` 243, `sendmmsg` 269, `statx` 291, `sendfile` 71, `copy_file_range` 285, `prctl` 167, `fstatfs` 44, `fchmod` 52, `fchown` 55, `sendmsg` 211, `recvmsg` 212, `memfd_create` 279, `brk` 214, `munmap` 215, `mremap` 216, `clone` 220 (threads, `vfork` and `fork`), `execve` 221, `mmap` 222
(anonymous, memfd, private file mappings), `mprotect` 226, `msync` 227, `madvise` 233, `wait4` 260, `prlimit64` 261, `renameat2` 276, `getrandom` 278 (waits until the generator is seeded; with `GRND_NONBLOCK` it returns
`-EAGAIN` instead).

`fallocate(fd, mode, offset, len)` knows mode 0: a file shorter than `offset + len` grows to it with zeros, none
is made shorter and no byte changes. It sets no blocks aside, as every write goes to new blocks, so a later write
can still get `ENOSPC`; a file that grew has a hole. Other modes: `-EOPNOTSUPP`; `len` 0 or less or a negative
`offset`: `-EINVAL`; a descriptor not open for writing: `-EBADF`; past the largest file: `-EFBIG`; a pipe's write
end: `-ESPIPE`; a terminal, device or socket: `-ENODEV`. Restriction levels allow it where they allow `ftruncate`.

Limits of the current calls: no creation of symbolic or hard links; `fcntl(F_SETFL)` and `ioctl(FIONBIO)` switch `O_NONBLOCK` in one place: the flag is shared by all
duplicates of a descriptor, `F_GETFL` reports it, and an object with a `nonblock` operation is told (sockets,
also for `SOCK_NONBLOCK`); files and terminals ignore the flag (ask `ppoll` first); `kill` answers `-EBUSY` for an essential system task and `-EPERM` for another user's
task (`task_kill()` decides); a sleep lasts at least the requested time; `ioctl(fd, TIOCGWINSZ)` on a terminal descriptor gives the size of
the pty the process runs on (Terminal), and 80x24 when there is none (serial console, SSH); a size change is
not announced (no `SIGWINCH`); `TCGETS` and `TCSETS`, `TCSETSW`, `TCSETSF` work on the terminal of a command with
Linux's `struct termios`, of which `ICANON`, `ECHO`, `ISIG`, `ICRNL` and `VMIN` (0 or more) have an effect: without
`ICANON` a `read` returns the keys as they arrive (`-EAGAIN` with `O_NONBLOCK` and none waiting), `VTIME` is ignored, and
the settings end with the command, so the shell never inherits them; `getrusage` reports the CPU time of the calling
thread or process as user time and zero for children, and `wait4` fills its `rusage` with zeros; `mmap` of `/dev/gpu0` is the GPU core's ([gpu-device.md](../graphics/gpu-device.md)); `kill` of an essential system task is refused.

Planned, in this order:

1. **A limit of threads per user**.
2. **Local sockets**: what is planned in the section above.
3. **Kernel in the upper half of the address space**, 48-bit user space: programs of any size at fixed addresses (the
   low window ends at 1 GB today).

## MeoOS calls

| Number | Call | Permission |
|---|---|---|
| 0x1000 | `C3_batch(calls, n)`: each entry has six arguments only, so a batch in a batch, `exit`, `exit_group` and a call that reads the caller's registers (`clone`, `execve`) get `-EINVAL` | per contained call |
| 0x1001 | `C3_launch(command_line)` | launch |
| 0x1002 | `C3_log(text, n)`: one line in the system log, prefixed with the caller's app id; control characters become spaces; an app that is not a system app gets a burst of 32 lines, then 8 per second, and one "N log lines dropped" line afterwards. The call returns 0 for a dropped line too | - |
| 0x1003 | `C3_app_ctl(op, arg)`: background, raw keys | - |
| 0x1004 | `C3_getchar()` | - |
| 0x1005 | `C3_time_format(out, n, seconds, utc)` | - |
| 0x1006 | `C3_readdir(fd, entries, max)`: records with names of 64 bytes, for programs of interface 1 | as the open directory |
| 0x1007 | `C3_set_tls(value)`: the thread pointer of the calling thread | - |
| 0x1008 | `C3_task_kill_serial(pid, serial)`: `kill`, but only the task with that serial (`/proc/tasks`) | system |
| 0x1009 | `C3_spawn(request, size)`: start a program with chosen descriptors; system apps, and an installed app for the helpers of its package ([helpers.md](../packages/helpers.md)) | - |
| 0x100A | `C3_win_fd()`: a descriptor for `ppoll`, readable while a window of the process has an event | own windows only |
| 0x100B | `C3_readdir2(fd, entries, max)`: whole entries with size and mode, names of 255 bytes | as the open directory |
| 0x1010-0x1015 | `C3_win_create`, `_close`, `_present`, `_wait`, `_set_title`, `_set_menus` | own windows only |
| 0x100C | `C3_clip_has()`: 1 there is text to paste, 0 none: only for the app with the focused window | own windows only |
| 0x100D | `C3_drop_gpu()`: no GPU for this process and its children from now on ([gpu-device.md](../graphics/gpu-device.md#giving-up-the-gpu)); 0, `-EBUSY` | none |
| 0x1016, 0x1017, 0x101A | `C3_clip_set`, `C3_clip_get`, `C3_clip_size`: only for the app with the focused window | reading: clipboard, or a [paste](../security/sandbox-design.md#paste-by-the-users-own-action) |
| 0x1018, 0x1019 | `C3_win_surface` (after a resize), `C3_win_ctl(id, op, arg, arg2)`: 1 resizable; 2 what kind of text has the focus; 3 `win_begin_move`; 4 `win_resize(arg, arg2)`; 5 `win_get_rect(arg = out)`, returning bit 0 minimized and bit 1 full screen; 9 `win_raise`; 10 `win_set_min_size(arg, arg2)`; 11 `win_present_rect(arg = x, arg2 = y, w, h)`; 12 `win_minimized`; 13 `win_hold_close(arg = text)`: what keeps the window open ([lifecycle.md](../ui/lifecycle.md)); 14 `win_set_no_capture(arg)`: keep the window out of thumbnails ([gui.md](../graphics/gui.md)); 15 `win_set_cursor(arg)`: the pointer's shape over the window ([pointer.md](../ui/pointer.md)) ; 17 `win_hide_pointer` (full screen only); 25 `win_set_pointer_lock(arg)` ([gui.md](../graphics/gui.md)) | own windows only |
| 0x103D | `C3_win_set_fullscreen(id, on)`: cover the whole screen or give the frame back ([gui.md, "Full screen"](../graphics/gui.md#full-screen)); 0, `-EPERM`, `-EAGAIN`, `-ENOMEM`. The query is bit 1 of what `C3_win_ctl` operation 5 returns | own windows only |
| 0x103E | `C3_win_work_area(struct win_rect *out)`: the screen without the top bar and the dock ([gui.md](../graphics/gui.md)); 0, `-EFAULT` | any process with windows |
| 0x101B | `C3_notify_post(title, n, body, n, kind)`: a notification under the app's name; `kind` is 0 info, 1 success, 2 warning, 3 error, anything else counts as info. The poster is filed as the pair (app id, system flag) the loader set, the id cut to what a notification's name holds (`NOTIFY_APP_MAX`); never under its task name, which the command line chose | notify |
| 0x101C, 0x101D | `C3_clip_set_secret(text, n, ttl_ms)`, `C3_clip_clear_own()`: a secret that the system removes again | focused app (set) |
| 0x101E | `C3_notify_ctl(op, ...)`: history entry (index, out), per-app mute switch: query (name, system), change (name, muted, system) (System Settings) | history and the mute state of another app: system; changing it: settings write. The mute query with no name (NULL or empty) is about the calling app itself, under the identity its notifications are filed with |
| 0x101F | `C3_win_create_ex(opts, surface_out)`: a window from `struct win_opts` ([gui.md](../graphics/gui.md#windows-with-options)) | own windows only; `-EAGAIN` without memory for the window ([gui.md](../graphics/gui.md#how-many-windows)) |
| 0x1020, 0x1021, 0x1025 | `C3_setting_get_int`, `_get_str`, `_changed` | per key (below) |
| 0x1022, 0x1023 | `C3_setting_set_int`, `_set_str` | settings write, and per key |
| 0x1024 | `C3_settings_ctl(op, ...)`: flush; reset to defaults; enumerate the keys the caller may read | flush: settings write; reset: system |
| 0x1030 | `C3_sys_ctl`: clock, users, power. `C3_SYS_POWEROFF` and `C3_SYS_REBOOT` wait a bounded time for the open apps; `C3_SYS_END_REQUEST(restart)` asks them, and the person at the screen if one stays open, and returns at once ([lifecycle.md](../ui/lifecycle.md)) | system; power: root, or the user at an unlocked screen |
| 0x1031 | `C3_update(op, arg)`: state and progress of Software Update; install an image, restart (on the desktop the open apps are asked first and the call returns) | install and restart: system, root |
| 0x1032 | `C3_win_wait_any(ids, n, timeout_ms)`: sleeps until one of up to 1024 windows has an event or is gone and returns its id, 0 on timeout ([gui.md](../graphics/gui.md#waiting-on-several-windows)) | own windows only |
| 0x1033 | `C3_win_take_open(out, max)`: the argument of a `WIN_EV_OPEN`, then the caller's directory | the calling app's own |
| 0x1034 | `C3_win_set_document(id, path)`: the file a window shows | own windows only |
| 0x1130 (0x103C: ABI 10) | `C3_app_list(index, out)`: the `index`th app of "All apps" (`struct win_app`, `sdk/include/win.h`): 1 filled, 0 past the end ([search.md](../ui/search.md)) | system apps only |
| 0x1038 | `C3_tz_table(out, max)`: the time zone table of the system image ([clock.md](../apps/clock.md)): copies at most `max` bytes (nothing when `max` is 0 or less) into the caller's buffer and returns the size of the table; `-EFAULT` for a buffer the caller cannot write. Restricted processes are refused, as for every call not on their list | - |
| 0x10E0, 0x10E1 | `C3_media_publish(info)`, `C3_media_wait(button, timeout_ms)`: the caller's entry in Quick controls and on the lock screen, and the commands sent to it ([media-controls.md](../ui/media-controls.md)) | publish: system apps |
| 0x10B0-0x10B2 | `C3_keyapp_account(name, max)`, `C3_keyapp_verify(password, &wait)`, `C3_keyapp_vault_dir(dir, max, create)`: the caller's account, a rate-limited check of its login password, its vault folder ([keyapp-design.md](../security/keyapp-design.md)) | the KeyApp program only |
| 0x10B6-0x10B7 | `C3_keyapp_ask(win, ask, request)`, `C3_keyapp_take(win, result)`: save or fill one web password; KeyApp asks the user ([keyapp-design.md](../security/keyapp-design.md#65-web-passwords)) | vendor-signed packages, their own window |
| 0x10B8-0x10B9 | `C3_keyapp_agent`, `C3_keyapp_ctl`: KeyApp's side of the question, and the vault lock | the KeyApp program only |
| 0x10BA-0x10BB | `C3_firmware_install(path, name, why, max)`, `C3_firmware_remove(name)`: a file a driver needs ([firmware.md](../drivers/firmware.md)) | install: system apps, not confined; remove: root |
| 0x1100-0x1104 | `C3_win_drag_begin(id, desc)`, `_answer(id, op, word)`, `_take(token, out, max)`, `_open(token, index)`, `_peek(serial, out, max)`: drag and drop ([gui.md](../graphics/gui.md#drag-and-drop)); `-ENOENT` not the caller's window or token, `-EINVAL` or `-EPERM` refused | own windows and tokens; peek: system programs |
| 0x1140-0x1144 | `C3_file_pick(win, pick)` (NULL: take it back), `_take(win, out)`: ask the user for a file and get it read-only; `_answer(fd)`, `_info(out)`, `_attach(win)`: the chooser the system started ([filepick.h](../../sdk/include/filepick.h)); `-EPERM` not the moment or not that program, `-EBUSY` a dialog is up, `-ENOENT` nothing to take | own window; the last three: that chooser only |
| 0x1150-0x1155 | `C3_wifi_status(out)`, `_scan()`, `_list(out, max)` (the number filled), `_join(join)`, `_leave()`, `_forget(ssid, len)`: Wi-Fi ([wifi.md](../drivers/wifi.md), structs in [netapi.h](../../sdk/include/netapi.h)); a password goes in only; `-ENODEV` no adapter, `-EBUSY` scanning, `-ENOENT` not remembered, -100 Wi-Fi off | System Settings only, else `-EPERM` |

An app names only windows it created (`proc->wins`); the kernel maps a window's pixels into its owner and into
nobody else.

## What an architecture provides

Shared: `proc/` (page pool, processes, loader, descriptors, all system calls, hooks) and `user/lib`.
Per architecture:

| Piece | ARM64 file | Contract |
|---|---|---|
| Page tables | `arch/arm64/mmu.c` | `include/mm.h`: `mm_create`, `mm_destroy`, `mm_map`, `mm_unmap`, `mm_lookup`, `mm_protect`, `mm_switch`; user range `USER_BASE`-`USER_TOP` |
| Entry from user mode | `arch/arm64/start.S` (`el0_sync`) | save a full frame on the task's kernel stack, call the handler with interrupts on, restore, return |
| Trap handler | `arch/arm64/trap.c` (`el0_sync_handler`) | system call -> `syscall_dispatch(p, nr, args)`; page fault -> `proc_fault()`; anything else -> report and `proc_exit()` |
| First entry and exit | `user_run`, `user_run_frame` (from saved registers: `vfork`), `user_return`, `arch_user_start`, `arch_proc_leave_frame` | enter user mode with cleared registers; return to the caller of `user_run` when the process ends |
| State at task switch | `switch_user_state`, `arch_thread_init`, `arch_thread_frame`, `arch_thread_inherit`, `arch_proc_enter`, `arch_proc_gone` | address space, thread pointer, FP registers |
| Constants | `arch/arm64/arch.h` | `ARCH_ELF_MACHINE`, `ARCH_UNAME`, `arch_counter_hz()` |
| User side | `sdk/user/include/c3sys.h`, `sdk/user/arch/arm64/crt0.S` | the trap instruction, the counter read, `_start` |

Shared code never touches the trap frame.

## Known limits

* At most 128 processes and kernel tasks (`MAX_TASKS`); threads as in [Threads](#threads).
* PAN is switched on where the CPU has it (not on the Cortex-A57 of the default QEMU machine).
* One process can hold about 256 MB of heap and reserve up to 511 GB with `mmap` (the layout above).
* One page is allocated and freed in constant time (a free list). Several contiguous pages (window surfaces,
  kernel stacks) are found by a search of the page counts, which skips full blocks of 2 MB and lets go of the
  kernel lock after every block.
* The first-level entries of the kernel are copied into a process when it is created; the kernel map must not
  change afterwards (it does not today).
* Kernel-task apps in `apps/` (shell tools, services, the display server) are still part of the kernel.

## Tests

`tools/proc-test.py <build directory> [RAM]` builds the test image (`make TESTS=1`: the test programs and the
kernel's test command `proctest`, `proc/proc_test.c`), boots QEMU (default 128M; `2G` and `3G` check the large
configurations) and runs all of the following automatically. The console log stays in
`<build directory>/proc-test.log`.

`chello test` (files, `fcntl`, `dup`, memory and refused allocations, time, bad pointers, batching, `getrandom`, environment and data
folder), `chello tls` twice (the thread pointer of one does not reach the next), `chello crash`, `chello kernel`, `chello hog`, `chello fill` in several processes at once (nearly
all of the page pool is written and read back, so RAM up to the top is known to work), 20 windows,
`hellogui panic`, six apps at once, the format of `/proc/procs`; `/proc/procs` and `/proc/meminfo` show that
everything is returned. `threadtest` (threads and `futex` at the level of the system calls) and, with the Rust
target installed, `std::thread` in the Linux probe. `vforktest` starts programs the way `posix_spawn` does (file
actions, failures of `execve` seen by the parent, kills of either side, a process with 8 threads). `forktest`
checks `fork`: what each side sees of its memory, the kernel's writes included, what the child inherits, forks of
a process whose threads write, and that all memory comes back; `forktest starts` and `forktest cost` print what
starting a program and a `fork` cost. Then: 1 MB of random bytes through a pipe into a program and out of one (checksums),
a writer whose reader has gone, the argument limits, `proctest` (a process started from the kernel that
exits, faults, is killed, runs into `mem_max` or cannot start, with the exit record of each; start
parameters; waiters that are killed; a task table full of dead tasks; 300 tasks waited for while they end; a
stale serial after slot reuse; kernel allocations of sizes that would wrap; force close of a window whose program is busy or asleep; ending a task by pid and serial; 30 kills of processes while they take their address space down; the record of a task that ran a process and was killed later), `fs::File`, the enumeration of
settings, fresh memory after another process ended, and the mode of `/etc/settings.conf`; `spawntest` (pipes,
`C3_spawn`, `wait4`, children without permissions, and that nothing stays behind) and `spawnprobe` (the same
from Rust, `c3apps::process`).

`user/tests/*.c` (`chello`, `socktest`, `ptytest`, `spawntest`, `ipctest`) are **test programs** for the system call layer and the C
library, not apps: apps are written in Rust ([rust-apps.md](../apps/rust-apps.md)). A normal image does not contain
them. `make TESTS=1` adds them to the system image; `tools/proc-test.py` and `tools/net-test.py` build such an
image themselves in `<build directory>-tests`.
