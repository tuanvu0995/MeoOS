# Processes and threads

How a process and its threads are made, how they end, and how the parent learns about it. It describes ARM64.
What differs on amd64 is in [arch-porting.md](../development/arch-porting.md#user-processes).

**Covers:** `proc/proc.c` (release), `proc/exec.c` (`proc_exec`, `proc_spawn`), `proc/spawn.c` (`C3_spawn`,
`wait4`), `proc/thread.c` (`clone`, exit), `proc/execve.c` (`fork`, `vfork`, `execve`), `include/proc.h`, and the task functions of `kernel/sched.c`
(exit, reaping, children). Change this page together with those files.

The interface of the calls (flags, rules, limits) is in [syscall-design.md](syscall-design.md). Task states
and picking are in [scheduler.md](scheduler.md). Address spaces and the ELF loader get their own page
(**Planned**).

## Three structures

```mermaid
flowchart LR
    subgraph first["First task: its id is the pid"]
        t1["struct task"]
    end
    subgraph more["Further thread, flag TF_THREAD"]
        t2["struct task"]
    end
    p["struct proc<br/>memory, fds, windows, signals"]
    u1["struct uthread<br/>(proc->first)"]
    u2["struct uthread"]
    t1 -- "task->proc" --> p
    t2 -- "task->proc" --> p
    t1 -- "task->thread" --> u1
    t2 -- "task->thread" --> u2
    p --> u1
    u1 -- "next" --> u2
```

| Structure | Is | Holds |
|---|---|---|
| `struct task` (`include/kernel.h`) | what the scheduler runs | state, priority, stack, uid, cwd, exit record, parent |
| `struct proc` (`include/proc.h`) | the process, shared | page tables, fds, windows, identity, signal handlers |
| `struct uthread` (`include/proc.h`) | one thread's own data | thread pointer, FP registers, signal mask, robust list |

The first task **is** the process. Children and the exit record belong to it (`task_home`), and it releases the
process after every other thread is gone. First tasks use the first 128 slots (`MAX_TASKS`, with kernel tasks).
Further threads use slots from 64 to 1023 (`MAX_SLOTS`).

## Starting a process

A process is a kernel task. A program starts another one with `C3_spawn`, as `posix_spawn` does on Linux, with
[`vfork` and `execve`](#vfork-and-execve), or makes a copy of itself with [`fork`](#fork).

| Function | What it does | Callers |
|---|---|---|
| `proc_exec` | the **calling** task runs the program and gets its exit code | `exec_main` (shell), sandbox prompt |
| `proc_spawn` | a **new** task (priority 2) runs it | `C3_spawn`, `kernel/svc_proc.c` |

```mermaid
sequenceDiagram
    participant A as Parent (EL0)
    participant S as proc/spawn.c
    participant E as proc/exec.c
    participant K as kernel/sched.c
    participant C as New task

    A->>S: C3_spawn
    S->>S: copy the request, take the listed descriptors
    S->>E: proc_spawn
    E->>K: task_create, task_child_adopt
    E-->>A: pid
    K->>C: spawn_task
    C->>E: proc_exec_start
    E->>E: make struct proc, load the program, build the stack
    E->>C: arch_proc_enter, user_run
    Note over C: runs in EL0 until the process ends
```

`proc_spawn` copies everything the new task needs into one heap block, and creates the task with interrupts
masked, so the task cannot run before it is recorded. If the program cannot be loaded, the task ends with the
reason `EXIT_NOSTART`, and `wait4` shows exit status 127.

`proc_exec_start` puts `struct proc` into the task early, inside a no-kill section: from then on
`proc_destroy` can clean up, whatever happens. `user_run` (`arch/arm64/start.S`) saves the kernel context in
`p->kctx` and enters user mode. `user_return` comes back to it.

## vfork and execve

`proc/execve.c`. A C library's `posix_spawn` and `vfork` run on these two calls.

**`clone` with `CLONE_VM | CLONE_VFORK | SIGCHLD`** (no other combination) makes a child process with its own pid,
a copy of the descriptors, working directory, user, signal handlers and mask, and the registers of the caller. It
runs on the **parent's memory** (one more reference on its `struct pmem`), and only the thread that called sleeps,
until the child calls `execve` or ends. The sleep ends early only if that thread is killed. A child in borrowed
memory cannot make threads or call `vfork` again. A folder descriptor is copied. One whose object cannot have a second holder (a
timer, an `epoll` set, some sockets) is not. `clone3` is not there (`-ENOSYS`), so glibc falls back to `clone`.

**`execve(path, argv, envp)`** runs another program in the same process.

```mermaid
sequenceDiagram
    participant T as Calling thread
    participant F as First thread
    participant L as Loader (proc/exec.c)

    T->>T: copy path, argv, envp; check who may start it
    T->>L: exec_load into a struct proc that no task runs
    Note over T: any failure returns here, nothing has changed
    T->>F: p->next_image; leave user_run
    F->>F: end the other threads
    F->>F: close descriptors (CLOEXEC) and windows, switch memory and identity
    F->>F: wake the vfork parent, user_run at the new entry
```

* Who may start what is the rule of `C3_spawn`, one function for both (`proc_may_start`): a system app starts any
  program, an app a helper of its own package. A file also needs the x bit; a helper is a program by its place.
  Set-user-id bits are ignored.
* The pid, the children, the working directory, the signal mask, ignored signals and the descriptors without
  `FD_CLOEXEC` stay. Handled signals go back to the default; windows are closed.
* **Known limit:** a program run from a file (a shell from another system, for one) is neither a system app nor
  an app, so it cannot start others: both calls of the rule answer `-EPERM`.
* The robust mutexes of the threads that end are marked as left by a dead owner, as when a thread exits.
* At most 256 arguments (64 KB) and 128 environment strings (32 KB): more is `-E2BIG`.
* A process with a level (`C3_SPAWN_NO_PERMS`) or with a rights mask gets `-EPERM` from both calls.

## fork

`proc/execve.c` (`proc_fork`). It is what shells (pipes, `$(...)`, subshells), `make` and cargo need, and what
`fork()` of glibc asks for: `clone` with `SIGCHLD` and optionally `CLONE_CHILD_SETTID` and `CLONE_CHILD_CLEARTID`,
or call 57 on x86-64. `CHILD_SETTID` writes the child's id into the child's memory before it runs; `CHILD_CLEARTID`
acts when the child ends, and is dropped by `execve`. A stack of 0 means the caller's stack pointer.

| The child gets | As |
|---|---|
| memory | a copy made on write: [memory-and-exec.md](memory-and-exec.md#fork-and-copy-on-write) |
| threads | only the one that called |
| descriptors | a copy of the table on the same open objects, `FD_CLOEXEC` kept. As for `vfork`, folders included; an object that cannot have a second holder (a timer, an `epoll` set, some sockets) is **not** there |
| signals | the handlers, the calling thread's mask and alternate stack. No pending signal |
| registers | the caller's, with 0 as the result; FP and vector state and the thread pointer |
| the rest | working directory, user, scheduling, descriptor limit, `mem_max` |
| rights | the parent's: identity, manifest, rights mask, what it may make executable. Never more |
| windows | none. Their pixel memory is not mapped in the child, so a child that draws into an old window faults |

A process with a restriction level or started without the right to start programs gets `-EPERM`. A `vfork`
child gets `-EINVAL` before its `execve`. The limit of children is the same as for every way of starting one
(`-EAGAIN`), and a system that is down to its memory reserve answers `-ENOMEM`; a `fork` that fails leaves the
caller as it was. An installed app's forks count against the app as a whole
([syscall-design.md](syscall-design.md), "Waiting").

**Limits:** pages that are pinned when the process forks (the target of a `read` another thread is doing, say) are
copied at once, without a look at the memory reserve. A `read` of one thread, an `mprotect` and a `fork` of others on
the same pages can race; only the calling process sees the effect.

**Not there:** `pthread_atfork` is the C library's; `robust_list` is not copied (the library registers it
again); two processes that share an open file share its position, but no kernel lock orders their writes.

## Making a thread

`clone` (`sys_clone`, `proc/thread.c`) accepts only the flags of `pthread_create`
([syscall-design.md](syscall-design.md#threads)).

1. It checks the limits, allocates a `struct uthread`, the FP state and a 16 KB kernel stack (page pool).
2. `arch_thread_frame` copies the caller's registers. The new thread gets `x0 = 0` and the given stack, at any alignment, as on Linux (musl's x86-64 `clone` passes 16n+8; ARM64 faults on a misaligned SP only when it is used).
3. `task_thread_create` takes a slot: `TF_THREAD`, `parent` and `app` set to the first task.
4. `task_thread_start` makes it ready. It starts in `thread_main`, which calls `arch_user_start`.

The number of threads is looked at again in the step that takes the slot (3), so the limit per process is exact.
A player may make threads too ([sandbox-design.md](../security/sandbox-design.md#threads)).

## Ending

| How | Path |
|---|---|
| `exit` by one thread | `proc_thread_exit` |
| `exit_group` | `proc_group_exit` |
| A fault nobody handles | `user_crash`, `proc_exit` ([signals.md](signals.md#faults)) |
| A signal whose action is to end | `end_by`, or `task_kill_serial` from another process ([signals.md](signals.md)) |
| `task_kill` | marks the task `T_ZOMBIE`, its children and threads follow |

**One thread exits.** `say_goodbye` marks its robust mutexes, clears the `clear_tid` word and wakes it (this is
what `pthread_join` waits for). A further thread then calls `task_exit`. The first thread waits in the kernel
until the others are gone, and the process ends with its code.

**The whole process exits.** From the first thread, `proc_exit` calls `user_return`, so `proc_exec_start`
continues and calls `proc_destroy`. From another thread, `proc_group_exit` records the code on the first task,
ends the other threads, and `task_process_exit` sends the first task out of `user_run`.

A task that holds a kernel lock is not ended inside it: the end waits until it leaves
([kernel.md](overview.md#a-task-is-never-torn-down-while-it-holds-a-kernel-lock)).

**`proc_destroy`** releases, in this order: the other threads (when the task itself runs it, it ends them and
waits), what the threads held, the address space from the cores, the children (`task_children_drop`), sandbox
and signal state, descriptors, page tables and `struct proc`. An ended process calls it itself; a killed one is
released by the reaper.

A process from `proc_exec` returns to its caller, and the task goes on (`task_exit_reopen`). A task from
`proc_spawn` then ends.

## Reaping and waiting

A dead task is a `T_ZOMBIE` until the kernel task `reaper` collects it (`task_reap`). `end_children` wakes the
reaper each time a zombie appears.

```mermaid
sequenceDiagram
    participant C as Child
    participant S as kernel/sched.c
    participant R as reaper
    participant P as Parent

    C->>S: task_exit
    S->>S: state T_ZOMBIE
    S->>R: sem_post(reap_wake)
    R->>R: task_reap, proc_destroy if needed, files, stack, heap
    R->>S: exit hooks, exit_finish
    S->>P: state T_ENDED, wake every thread in wait4, SIGCHLD
    P->>S: wait4, task_child_wait
    S-->>P: exit record, slot T_FREE
```

- A thread is collected by `task_thread_reap`: nothing else belongs to it. A first task is left until its
  threads have been collected.
- Only a **waitable child** (started with `C3_spawn`) of a living parent stays as `T_ENDED`. Everything but the
  slot, serial and exit record is released. Other tasks go straight to `T_FREE`.
- When a process ends, its children are ended and their records dropped.
- `wait4` reports own children only, by pid or any. Each thread that waits sleeps on its own task's
  `child_ended` (marked `TF_WAIT4`; a child's end posts all of them), supports `WNOHANG`, and returns `-EINTR` for a signal.
- The status follows Linux (`wait_status`): a normal exit gives `code << 8`, a fault 11, a kill the signal
  number (9 for `task_kill`), a memory limit 9.
- Kernel code learns of an end with `task_wait` or `task_exit_hook`
  ([kernel.md](overview.md#tasks)).

A task is named by id **and** `serial`: a slot is used again, a serial is not.
