# Pseudo-terminals (pty)

A pty lets a program be the terminal of a shell session. The Terminal app uses one; before it, the shell
was reachable only on the serial console and over SSH. Code: `include/pty.h`, `kernel/pty.c` (the pty),
`kernel/pty_sys.c` (the file-descriptor and syscall face for processes), `sdk/user/lib/pty.c` (the same calls
for apps). Tests: `tools/pty-test.py`, see [Testing](#testing).

## Model

```
 Terminal app  ── pty_write (keys) ──►  in ring (256 B)   ──►  slave end = struct tty  ──►  shell, commands
 (master end)  ◄── pty_read (output) ──  out ring (4 KB)  ◄──  getc / avail / write
```

* The **slave end is an ordinary `struct tty`** (`include/kernel.h`), the same interface the serial console
  and the SSH server give the shell. Nothing in the shell or in the commands changed.
* The **master end** is a handle with read, write, window size, spawn and close.
* There is no line discipline: the shell does its own echo and line editing, as it does on the serial
  port. The one translation is on output, `\n` becomes `\r\n`, so the terminal program can treat LF as a
  plain line feed.
* Flow control: a session that prints faster than the terminal reads blocks when the 4 KB ring is full.
  Keys never block the terminal: `pty_write` takes what fits and returns the count.
* At most `PTY_MAX` (4) ptys are open at once. The descriptors are static (about 300 bytes each); the two
  rings are allocated on open and freed on close.

## Kernel interface (`include/pty.h`)

| Call | Meaning |
|---|---|
| `int pty_open(void)` | new pty owned by the calling app; handle >= 0, or -1 |
| `int pty_spawn(int h, const char *line)` | start the session on the slave end as a new task: an interactive login shell when `line` is NULL or empty, else that command line. Runs as the caller's user. Returns the PID or -1. One session per pty |
| `int pty_spawn_in(int h, const char *dir)` | the same interactive login shell, starting in the folder `dir` instead of home, after `/etc/profile`. The folder is data: it is never part of a command line. It is entered with the rights of the user (the shell's own `cd`); NULL, a missing or closed folder or a name of `VPATH_MAX` bytes or more start the shell in home |
| `int pty_read(int h, void *buf, int n, uint32_t timeout_ms)` | output of the session: bytes read, 0 on timeout (`timeout_ms` 0 = do not wait), -1 when the session has ended and everything was read |
| `int pty_write(int h, const void *buf, int n)` | keys for the session; returns the bytes accepted, never blocks |
| `int pty_set_winsize(int h, int cols, int rows)`, `int pty_get_winsize(int h, int *cols, int *rows)` | size of the character grid |
| `void pty_close(int h)` | hang up and free |
| `struct tty *pty_slave(int h)` | the slave end |
| `bool tty_winsize(struct tty *t, int *cols, int *rows)` | for full-screen programs: the size of the terminal behind `t`; false if `t` is not a pty |

A handle carries a generation number, so a handle kept after `pty_close` does not reach a later pty in the
same slot.

## Lifetime and hangup

* `pty_close` is a hangup: the rings are freed and every task whose terminal is the slave end is ended
  (the session's shell, with it the commands it waits for, and jobs it started with `&`). GUI apps
  started from the session are not affected: they detach from their terminal when they open a window.
* If the owner ends without closing (killed, crashed), the session notices within 250 ms: reads from the
  slave end return -1, the shell logs out, and the session task releases the pty. A pty whose owner died
  before it started a session is collected by the next `pty_open`.
* If the session ends first (`exit`, or its task was killed), `pty_read` returns -1 after the remaining
  output was read; the pty stays until the owner closes it.
* A slot is not reused while a task of its last session is alive. Normally none is, the moment the hangup
  returns. Where the scheduler can postpone a kill (a task inside a section that must not be interrupted),
  such a task still holds the slave `struct tty` for a moment; a new session in the same slot would have
  its keys read and its screen written by it. `pty_open` therefore skips such a slot, waits up to 100 ms
  for the tasks to end when no other slot is free, and wipes the old command line, which the hangup leaves
  alone while a task may still be reading it. A session that ends by itself wipes its command line.
* All ring and state access happens with interrupts off for a few instructions, so a task still holding
  the slave `struct tty` after a hangup finds it closed (writes are dropped, reads return -1) instead of
  touching freed memory.

## More than one task or core at a time

Everything that reads or changes a slot, its rings or the note of its session does so with interrupts
masked (on a multi-core kernel that is the one kernel lock), and never trusts a check that was made before:

* A handle is looked up again inside the critical section that uses it (`by_handle(h) == p`): the pty may
  have been closed and the slot opened again since the caller looked. This holds for read, write, both
  window size calls (the two numbers are read and written as a pair) and for starting a session.
* Starting a session is one piece: no session yet, copy the command line, create the task, note it. The
  task is created inside the section on purpose: on another core it could otherwise run before it is noted.
  `task_create()` does not collect ended tasks while interrupts are masked, so `pty_spawn()` calls
  `task_reap()` before the section; without that, a full task table of ended tasks refuses the session.
  When no task can be made, the pty is as it was, the line is wiped and the caller gets an error
  (`-EAGAIN` from the ioctl) and may ask again.
* Ending tasks with `task_kill()` happens inside the section that looked at them. Should that ever have to
  move out (a `task_kill()` that waits for another core), the form is: collect id and serial inside, then
  outside `if (task_alive(id, serial)) task_kill(id)`; the tree has no kill that checks the serial itself.
* `release()` is told which pty the caller means (its generation), and looks at each task and ends it in
  one piece, the session's first task by its serial number.
* The end of a session marks `eof` and wipes its command line only if, in the same piece, the pty is still
  its own. A task that was ended on another core runs a few more instructions; it must not write to a slot
  without asking whose it is.
* The rings are taken out of the slot under the lock and wiped and freed afterwards: nobody can reach them
  any more, because ring bytes are only ever copied under the lock.
* User memory is never touched inside a critical section (`kernel/pty_sys.c` copies outside the pty calls).

`ptytest churn`, run three at a time by `tools/pty-test.py` (with `PTY_TEST_SMP=<n>` on n cores), opens,
resizes, runs a command, reads and closes over and over and checks that no pty shows anything of another.

## For processes

Each app is a process of its own and reaches the pty only through system calls. `kernel/pty_sys.c` makes
the master end a file descriptor; numbers are in `sdk/include/pty_syscall.h`.

| Call | Number | Meaning |
|---|---|---|
| `SYS_PTY_OPEN()` | 0x1040 | new pty; returns the master fd, or `-ENOMEM` (none free), `-EMFILE`. Needs the `PERM_SYSTEM` permission |
| `SYS_PTY_READ(fd, void *buf, n, timeout_ms)` | 0x1041 | output of the session: bytes read; 0 = the session ended; `-EAGAIN` = nothing within the timeout (0 = do not wait); `-EBADF` = not a pty |
| `read(fd, buf, n)` | Linux 63 | the same, waiting for ever; 0 = the session ended |
| `write(fd, buf, n)` | Linux 64 | keys; never waits: returns what fit into the key buffer, `-EAGAIN` when nothing did |
| `ioctl(fd, TIOCGWINSZ / TIOCSWINSZ, struct winsize *)` | Linux 29; 0x5413, 0x5414 | size of the grid, Linux layout |
| `ioctl(fd, PTY_IOC_SPAWN, const char *line)` | Linux 29; 0xC301 | start the session (`line` NULL or empty: interactive shell); returns the pid, `-EAGAIN` if one runs already. Needs the `PERM_SYSTEM` permission |
| `ioctl(fd, PTY_IOC_SPAWN_IN, const char *dir)` | Linux 29; 0xC302 | `pty_spawn_in`: an interactive shell in that folder. Same permission and results. The path is checked as an open for reading is (the caller's sandbox rules, links followed; a relative path counts from the caller's working directory); a folder that is refused starts the shell in home, a bad pointer is `-EFAULT` |
| `close(fd)` | Linux 57 | hang up; also happens when the process ends |

The private range of the pty is 0x1040 to 0x104F; two numbers are used, and 0x104F exists in test kernels
only (see [Testing](#testing)). Spawn is an ioctl because an fd's
operations receive the pty directly. `sdk/user/lib/pty.c` wraps these calls in the master-end functions of
`include/pty.h`, so the Terminal's code is the same as when apps were linked into the kernel.

* **Permission.** A shell runs outside the sandbox with the user's full rights, so opening a pty and
  starting a session on one are `PERM_SYSTEM` calls: system apps (the Terminal) pass, a sandboxed app gets
  `-EACCES`. `SYS_PTY_OPEN` is checked by the system call table. `PTY_IOC_SPAWN` and `PTY_IOC_SPAWN_IN` check the calling process
  itself in `kernel/pty_sys.c`, because ioctl is open to everybody and a master fd may have been inherited
  or handed over by a process that was allowed to open it. A refused spawn reads nothing from the caller and
  leaves the pty as it was. Reading, writing and the window size need only the fd.
* **User memory** is reached only through `copy_to_user`, `copy_from_user` and `strncpy_from_user`
  (`SYS_PTY_READ` copies through a 1 KB kernel buffer), or arrives as kernel addresses from the process
  layer's own read/write path. A bad pointer gives `-EFAULT` and changes nothing: `SYS_PTY_READ` looks at
  the destination before it takes bytes out of the pty, so no output is lost. A buffer that is good only at
  its start is filled as far as it is good (`read`, `write` and `SYS_PTY_READ` then return the short
  count), and a length of any size is safe: a call returns what is there.
* **Nothing typed or shown is left behind in kernel memory.** The temporary copies are wiped with
  `crypto_wipe()` (a clear the compiler cannot remove): the 1 KB buffer of `SYS_PTY_READ` (the bytes that
  were used) and the command line of a spawn before their functions return, and both rings and the stored
  command line when the pty is hung up, before the rings are freed. `read` and `write` copy straight
  between the ring and the pages of the process, and `sdk/user/lib/pty.c` keeps no copy. The Terminal's own
  buffers are memory of its process, returned when it ends.
* **Blocking `read`** looks at the pty at least once a second, so it returns 0 within a second after the
  session's task was killed, and a process that is killed while it sits in `read` is cleaned up like any
  other: its descriptors are closed, which hangs up the session.
* **`write` never waits** on purpose: a terminal that waited for the session to take keys while the session
  waits for the terminal to read its output would hang both.

## Waiting for two things

A terminal program must wait for window events and for session output at the same time. `ppoll()` does that
([syscall-design.md](../kernel/syscall-design.md), "Waiting for several things"): the window descriptor of `C3_win_fd`
and the master descriptor of the pty in one call.

`pty_poll()` (`kernel/pty.c`, the `poll` operation of the master in `kernel/pty_sys.c`): readable = the out
ring is not empty, or the session has ended; writable = the key ring has room. The pty's address is the key,
notified here:

| Where | Event |
|---|---|
| `slave_write`, when the out ring goes from empty to not empty | readable |
| `session_task`, when the session has ended (`eof`) | hangup, also readable: `read` gives 0 |
| an exit hook of the pty, when the session's task is killed | hangup |
| `release`, when the pty is hung up | hangup |
| `slave_getc`, after a key was taken out of a full key ring | writable |
| `pty_write` | readable for a program that polls the slave end as its terminal |

**Planned:** the Terminal (`rust/c3apps/src/apps/terminal.rs`) still waits with a timeout and then looks at
the pty. It becomes one `Poll::wait` over the window and the pty, without a timeout, asking for "writable"
only while pasted keys are pending; the 5 ms wait for the echo goes away with it.

## Testing

`tools/pty-test.py` boots the kernel in QEMU without a window and checks all of the above from the outside:
the system calls with `ptytest` (`user/tests/ptytest.c`: window size, bad pointers, non-blocking write,
blocking read, end of session, the start folder of a shell, 40 open/close cycles, the limit of 4), a reader that is killed and a session
that is killed, three copies of `ptytest churn` at once, and the Terminal itself with injected keys and mouse
events and screenshots (colors in both themes, selection, copy, paste of 4200 bytes, maximize and restore, tabs,
`terminal <folder>`),
then that memory is back.

The kernel under test is built with the test programs, and a second one adds `-DPTY_TEST`:

```sh
make BUILD=build-arm64 TESTS=1
make BUILD=build-arm64/ptytest TESTS=1 OPT="-O2 -DPTY_TEST"
tools/pty-test.py
```

Only the app with the focused window may use the clipboard, so `ptytest clipset` and `ptytest clipget` open a
small window of their own for the call; closing it gives the focus back to the Terminal.

The second kernel adds `kernel/pty_test.c` (empty otherwise) for two things a program cannot do by itself:

* **A caller without the permission.** Every program in the system image is a system app, which the sandbox
  does not restrict. The test call (`SYS_PTY_TEST`, 0x104F) lets `ptytest deny` stop being one after it
  opened a pty.
* **The pty's size as the session's shell sees it**, to compare with what `ioctl(0, TIOCGWINSZ)` answers in a
  program that the shell started.

## Open points

* **No signals.** Ctrl-C is the byte 0x03, which the shell acts on while it waits for a command, as on the
  serial console. A window size change is not announced to the session (no SIGWINCH): programs see the new
  size the next time they ask.
* **`vi` does not call `tty_winsize` yet**; it asks the terminal with `ESC [ 6 n`, which the Terminal app
  answers. The shell and its commands belong to the `commands` branch.
