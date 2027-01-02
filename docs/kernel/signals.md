# Signals

Linux signals for user processes: how one is sent, where it waits, and how its handler runs. It describes
ARM64; what differs on amd64 is in [arch-porting.md](../development/arch-porting.md#user-processes).

**Covers:** `proc/signal.c` (sending, masks, delivery, the calls), `proc/pgrp.c` (process groups), `include/signal.h`,
`arch/arm64/signal.c` (the frame on the user stack), `el0_sync_handler` and `trap_handler` in
`arch/arm64/trap.c`. Change this page together with those files.

The list of calls and flags is in [syscall-design.md](syscall-design.md#signals). Processes and threads are
in [processes-and-threads.md](processes-and-threads.md).

## Where a signal comes from

| Source | Function |
|---|---|
| `kill`, `tkill`, `tgkill` from a process | `send_to`, then `kill_self` or `kill_other` |
| A child can be waited for: `SIGCHLD` | `signal_child_exit`, from `exit_finish` |
| Ctrl-C in a terminal whose foreground is another group than the program's: `SIGINT` | `kernel/app.c`, `signal_foreground` |
| `write` or a send to a pipe or socket gave `-EPIPE`: `SIGPIPE` | `signal_broken_pipe`, only for a program with a handler, never with `MSG_NOSIGNAL` |
| A fault in user mode | `signal_fault` |

The kernel sends no other signal. Ctrl-C does not send `SIGINT` to the program the shell runs while that
program's own group has the terminal: the shell ends the task (`task_kill_serial`, `kernel/app.c`). The shell's
`kill` command and Task Manager end tasks the same way, so no handler runs.

## Process groups

`proc/pgrp.c`, `include/pgrp.h`. A group is a number that processes share; it is the pid of its first leader and is
not given to another process while a task has it.

| | |
|---|---|
| A new process | the group of the process that made it (`fork`, `vfork`, `C3_spawn`); the program the shell runs leads a new one, and so does an app that is launched |
| `C3_spawn`, field `group` | 0 the caller's, `C3_SPAWN_NEW_GROUP` one the child leads, or the group of a descendant to join, also of one that has ended and was not waited for |
| `setpgid(pid, group)` | the caller or a child; into a new group or one of a descendant (`EPERM`) |
| `getpgid(pid)` (`getpgrp`) | of the caller or a descendant (`ESRCH` for others, except to a system app) |
| `kill(0)`, `kill(-group)` | the members that are the caller or descend from it (a system app: all) |
| `ioctl` `TIOCSPGRP`, `TIOCGPGRP` | the foreground group of the terminal. It is set to a group of the caller's own, and only while the foreground is one of its own too or has nobody left below the terminal's program |

**Ctrl-C** (serial console, Terminal, SSH; not while the program reads keys raw): with another group in the
foreground every process of it gets `SIGINT` and the program the shell runs goes on. With nobody left in that group,
the program's own group gets the signal: a program that forgot to take the terminal back can be stopped, and one that
is about to take it back (a shell, when Ctrl-C comes twice) has to ignore or handle `SIGINT`, as on Linux. With the
program's own group in the foreground, the program and its children are ended as before. Only descendants of that
program are reached: the number of a group that has ended may be another program's.

An app that is launched (`C3_launch`) and a job of the shell with `&` lead a group of their own. The slot of a number
that is still in use counts as taken in every reserve (`slots_free`, `kernel/sched.c`).

Known limits:

- With several cores a member that joins, or is forked, while a signal goes round the group (`to_group`) can be
  missed, and `pgrp_set_foreground` reads the foreground before it masks interrupts.
- Ctrl-C does nothing to a foreground group of another user than the shell's.
- `TIOCSPGRP` and `TIOCGPGRP` act on the terminal of the calling task, whichever descriptor is given.

## Where it waits

| Field | Meaning |
|---|---|
| `uthread->sig.pending` | signals sent to this thread |
| `proc_sig->pending` | signals sent to the process |
| `uthread->sig.mask` | blocked signals, one mask per thread |
| `proc_sig->act[]` | the handlers, shared by the threads |
| `uthread->sig.interrupt` | something is pending and not blocked: waits give up |
| `TF_SIGNAL` in `task->flags` | look at signals on the way out of the kernel |

There is one pending bit per signal (64), with data about the first sender only. `struct proc_sig` is made on
first use (`state_of`, by `rt_sigaction` or `rt_sigprocmask`). Until then every signal has its default action
and nothing is blocked.

## Sending

`send` decides what it can at once. An ignored signal that is not blocked is dropped. A signal whose default
action ends the process, and that is not blocked, is not stored: the caller ends the process. Otherwise the
pending bit is set and a thread is told.

```mermaid
flowchart TB
    send["send(p, to, sig)"] --> blocked{"Blocked by the thread<br/>(or by every thread)?"}
    blocked -- yes --> keep["set pending<br/>wake a sigtimedwait that wants it"]
    blocked -- no --> act{"Handler?"}
    act -- "SIG_IGN, or ignored by default" --> drop["drop"]
    act -- "SIG_DFL" --> finish["caller ends the process"]
    act -- "a function" --> mark["set pending, interrupt, TF_SIGNAL<br/>wake(thread)"]
```

`wake` gets the thread out of what it does: it kicks the core the thread runs on ([scheduler.md](scheduler.md)),
wakes a `ppoll`-style wait (`poll_wake`), `wait4` and a futex wait. Waits on pipes and network sockets check
`signal_pending` in short slices. A wait that sees it returns `-EINTR`. Reads of the terminal, of a pseudo-terminal
or of a disk, waits of `/dev/dsp` and `C3_win_wait`/`C3_win_wait_any` are not interrupted: the handler runs after
the call returns.

Who may send to whom: a process always signals itself. A restricted process signals nothing else. Its own
children need no permission. Any other process needs the system permission (system apps have it), and
`kill_other` then refuses an essential task (`-EBUSY`) and another user's task unless the caller is root
(`-EPERM`). `SIGKILL` needs no delivery: the process is ended (`proc_group_exit` or `task_kill_serial`).

## Delivery on return to user mode

A handler runs when a thread goes back to user mode. There are two ways there.

```mermaid
sequenceDiagram
    participant K as Kernel
    participant T as trap.c, arm64/signal.c
    participant D as proc/signal.c
    participant U as Handler (EL0)

    alt after a system call
        K->>T: el0_sync_handler sees TF_SIGNAL
        T->>D: signal_deliver
    else after an interrupt
        K->>T: trap_handler sees TF_SIGNAL
        T->>T: signal_interrupt saves the registers
        T->>D: delivery runs on the thread's kernel stack
    end
    D->>D: take the lowest pending signal
    D->>T: arch_signal_frame on the user stack
    T->>U: eret to the handler
    U->>T: rt_sigreturn
    T->>D: sys_rt_sigreturn
    D-->>K: registers and mask restored
```

An interrupt handler runs with the kernel lock held and cannot write to the user stack. So `signal_interrupt`
only points the saved frame at `delivery`, which runs in the kernel with interrupts on and then leaves with
`signal_resume`. This is how a thread that only computes gets its signals.

`signal_deliver` runs one handler per return. Then:

- **Mask:** the handler runs with `sa_mask` and, without `SA_NODEFER`, its own signal blocked.
- **Stack:** `SA_ONSTACK` uses the `sigaltstack` area.
- **Restart:** a call that returned `-EINTR` is made again if the handler has `SA_RESTART`, or if no handler
  ran (`restartable`). Never made again: `pselect6` (and x86-64 `select`), `ppoll` (and `poll`), `epoll_pwait`,
  `nanosleep`, `clock_nanosleep`, `sigsuspend`, `sigtimedwait`, `FUTEX_WAIT` with a timeout and socket calls on a
  socket with `SO_RCVTIMEO` or `SO_SNDTIMEO`. `FUTEX_WAIT_BITSET` with a time limit is (its limit is a point in time).
- **Temporary mask:** `sigsuspend`, `ppoll` and `epoll_pwait` with a mask put the old mask back after delivery.
- If the frame does not fit on the stack, the process ends with `SIGSEGV`.

## The frame and `rt_sigreturn`

`arch_signal_frame` writes, on the user stack, a `siginfo` and a `ucontext` laid out as Linux on arm64 does,
with the FP registers. The handler gets `sig`, `siginfo` and `ucontext` in `x0` to `x2`. Its return address is
the program's `sa_restorer`, or a read-only trampoline page (`trampoline_of`) that makes system call 139.

`rt_sigreturn` (`arch_signal_return`) reads the frame back. The program may have changed it, so the kernel takes
only `x0`-`x30`, `sp`, `pc`, the condition flags, the FP registers and the mask. It never takes the processor
mode or the interrupt bit. A bad frame ends the process with `SIGSEGV`.

## Faults

`el0_sync_handler` first tries to repair a page fault (`proc_fault`: memory appears on first use). If it cannot,
or for any other exception, `user_crash` calls `signal_fault`:

| Fault | Signal |
|---|---|
| bad address, missing right | `SIGSEGV` |
| alignment (data, pc, sp) | `SIGBUS` |
| `brk` instruction | `SIGTRAP` |
| trapped FP exception | `SIGFPE` |
| anything else | `SIGILL` |

The handler runs only if there is one, the signal is not blocked, and the fault was not caused by a memory
limit. Otherwise the kernel prints the registers and the process ends with code 139 and reason `EXIT_FAULT`, or
`EXIT_LIMIT` when the memory limit was why (`proc_fault_fatal` records it first).
A fault in kernel code is not a signal ([kernel.md](overview.md#traps-and-context-switch-arm64)).

## Not there

No stopping or continuing (the stop signals do nothing, so no Ctrl-Z, `fg` or `bg`), no sessions, no core dumps,
no queue of real-time signals. A `SIGINT` handler runs, but the terminal drops no typed input.
