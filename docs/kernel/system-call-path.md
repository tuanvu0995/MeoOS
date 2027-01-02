# How the kernel fits together, and the path of a system call

Read this first if you are new to the kernel. It shows the parts, then follows one call from an app into the
kernel and back. It describes ARM64. What differs on amd64 is in
[arch-porting.md](../development/arch-porting.md#user-processes).

**Covers:** `user/lib` and `user/arch` (the calling side), `arch/arm64/start.S` and `trap.c` (entry and return),
`proc/syscall.c` (dispatch), `proc/umem.c` (user memory). Change this page together with those files.

## The parts

```mermaid
flowchart TB
    subgraph el0["EL0: one address space per process"]
        app["App<br/>rust/c3apps, sdk/rust/meokit"]
        libc["libc3<br/>user/lib"]
    end
    subgraph el1["EL1: one kernel image, one address space"]
        entry["Entry and return<br/>arch/arm64"]
        sys["System calls<br/>proc"]
        ktask["Shell and services<br/>(kernel tasks)<br/>shell, kernel"]
        perm["Sandbox and restrictions<br/>kernel/sandbox.c, proc/restrict.c"]
        vfs["VFS and SenFS<br/>fs, senfs"]
        core["Scheduler, heap, waiting<br/>kernel"]
        gui["Display server<br/>gui"]
        net["Network<br/>net"]
        drv["Drivers<br/>drivers"]
        soc["Interrupts and timer<br/>soc/qemu-virt"]
    end
    app --> libc
    libc -- "svc" --> entry
    entry --> sys
    sys --> perm
    sys --> vfs
    sys --> core
    sys --> gui
    sys --> net
    ktask -- "plain C calls" --> vfs
    ktask --> core
    vfs --> drv
    gui --> drv
    net --> drv
    soc -- "IRQ" --> drv
    soc -- "tick" --> core
```

The arrows are the main calls, not every dependency. Three facts explain most of the design:

- **Only user processes make system calls.** The shell, the built-in services, the display server and the
  drivers are kernel code and call each other as ordinary C functions.
- **A process is a kernel task with its own page tables** (`task->proc`). A system call runs on that task's
  kernel stack with interrupts on, so it may sleep, be preempted and resume on another core, like any kernel
  code.
- **The kernel is mapped in every address space**, so entering it does not switch page tables.

Where each part is described: [architecture.md](../architecture.md) (layers and boot),
[kernel.md](overview.md) (tasks, scheduler, memory), [syscall-design.md](syscall-design.md) (the
interface: numbers, processes, permissions, signals).

## One system call: opening a file

An app reads a file with `meokit::fs::read`. The first system call that opens it is `openat`:

```mermaid
sequenceDiagram
    participant A as App (EL0)
    participant L as libc3 (user/lib)
    participant E as start.S + trap.c
    participant D as proc/syscall.c
    participant P as kernel/sandbox.c
    participant V as fs/vfs.c
    participant F as fs/senfs_drv.c

    A->>L: vfs_open(path, VO_READ)
    L->>E: svc, x8 = SYS_openat, x0..x3 = arguments
    Note over E: el0_sync saves the registers,<br/>turns interrupts on
    E->>D: el0_sync_handler, syscall_dispatch
    D->>D: find the handler, check restrictions
    D->>D: sys_openat copies the path (strncpy_from_user)<br/>and makes it absolute (vfs_resolve)
    D->>P: perm_check_path (not for system apps)
    P-->>D: allow, or -EACCES
    D->>V: vfs_stat, vfs_open
    V->>V: file system lock, owner and mode check
    V->>F: fsd_open
    F-->>V: open file
    V-->>D: kernel file number
    D->>D: proc_fd_install gives the process a descriptor
    D-->>E: descriptor, or -errno
    Note over E: result into x0, deliver a pending signal
    E-->>L: eret to EL0
    L-->>A: descriptor, or a negative error
```

### Step by step

1. **The stub.** `vfs_open` (`sdk/user/lib/fs.c`) turns MeoOS flags into Linux flags and calls `c3_syscall`
   (`sdk/user/arch/arm64/c3sys_arch.h`): number in `x8`, up to six arguments in `x0`-`x5`, then `svc #0`.
2. **The trap.** The CPU jumps to the "lower EL" vector in `arch/arm64/start.S`. `el0_sync` saves all
   registers as a frame on the task's kernel stack, reads why it trapped, enables interrupts and calls
   `el0_sync_handler` (`arch/arm64/trap.c`). The kernel lock is **not** taken here.
3. **Dispatch.** For `svc`, `el0_sync_handler` calls `syscall_dispatch` (`proc/syscall.c`). Each handler
   registers itself with `SYSCALL(number, permission, handler)`, which puts an entry in the `.syscalls` linker
   section. `syscall_init` builds the two lookup tables from it (Linux numbers, and MeoOS numbers from `0x1000`).
4. **Gates, in this order:** unknown number gives `-ENOSYS`, a restricted process that may not make this call
   gets `-EPERM` (`proc/restrict.c`), and a call whose entry names a permission class is checked with
   `perm_check` (system apps are not). `openat` names no class: it is checked by path in the next step.
5. **The path.** `sys_openat` never reads the app's pointer. It copies the string into a kernel buffer with
   `strncpy_from_user`, resolves it, and asks `perm_check_path` for apps that are not system apps. That call
   may put a question to the user, so it can take a long time. A relative path of an `*at` call starts at an
   open folder (`user_paths`): the path is resolved and checked, then renames are held off until the call
   returns and the path is made once more. It has to be the one that was checked. A call that writes its answer to
   user memory releases that hold first ([vfs-and-senfs.md](vfs-and-senfs.md)).
6. **The work.** `vfs_open` takes the file system lock, checks Unix owner and mode, and calls the file system
   driver (`fsd_open`). If the disk has to be read, the task sleeps until the device answers (`drivers/vblk.c`).
7. **The descriptor.** `proc_fd_install` puts the open file into the process's table. Later calls such as
   `read` use that number and its `struct fdops`.
8. **The return.** The result goes into the saved `x0`. If a signal is pending, `signal_deliver`
   (`proc/signal.c`) changes the frame so that the handler runs first. `el0_sync` restores the registers and
   executes `eret`.

A file call returns an error as a negative errno value. There is no separate `errno` variable.

## When the call has to wait

A system call may stop in the middle. This is a `read` on an empty pipe:

```mermaid
sequenceDiagram
    participant R as Reader task
    participant P as kernel/pipe.c
    participant S as kernel/sched.c
    participant W as Writer task

    R->>P: read, rw(), pipe_read
    P->>S: sem_wait_timeout(data, 50 ms)
    Note over S: reader is T_BLOCKED,<br/>the core runs something else
    W->>P: write, rw(), pipe_write
    P->>S: sem_post(data)
    Note over S: reader is T_READY,<br/>sched_pick runs it again
    S-->>P: sem_wait_timeout returns
    P-->>R: bytes copied, system call returns
```

- The kernel stack of the reader holds the whole state of the call while it sleeps. There is no second code
  path to "resume a system call".
- `pipe_read` waits in slices of 50 ms and looks again, so that a signal is noticed (`-EINTR`).
- To wait, the task calls `task_yield`, which is an `svc` from EL1. That takes the other path: `trap_entry`,
  `trap_handler` (kernel lock, core's interrupt stack), then `sched_pick`.

## Other ways into the kernel

| What happens | Entry | Handled by |
|---|---|---|
| Page fault from an app (memory on first use) | `el0_sync` | `proc_fault` (`proc/umem.c`): map a page and return, or end the process |
| Other fault from an app | `el0_sync` | the program's signal handler, else the process ends |
| Device or timer interrupt | `trap_entry` | `platform_irq` (`soc/qemu-virt/platform.c`): wakes tasks, counts time slices |
| `svc` from kernel code | `trap_entry` | yield to the scheduler, nothing else |

Some things need no system call at all: the time and a few system facts come from a read-only page and the CPU
counter. [syscall-design.md, "Built for low cost"](syscall-design.md#built-for-low-cost).

## Rules for a new system call

Where the number comes from and how to add the wrapper:
[coding-style.md section 5](../development/coding-style.md#5-how-to-add-things). The calling convention and the number
registry: [syscall-design.md](syscall-design.md#calling-convention).
