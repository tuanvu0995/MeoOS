# Kernel: tasks, scheduler, memory, init

What `kernel/` and `arch/arm64/` do today. Public declarations are in `include/kernel.h`, `include/ksync.h`,
`include/hal.h` and `include/shell.h`. For the big picture see [architecture.md](../architecture.md).

## Detail pages

This page is the overview. Each topic gets its own page under `docs/kernel/`, with diagrams.

| Page | Topic |
|---|---|
| [kernel/system-call-path.md](system-call-path.md) | the parts of the kernel, and one system call from an app and back |
| [kernel/boot.md](boot.md) | from the loader to the desktop |
| [kernel/interrupts-and-drivers.md](interrupts-and-drivers.md) | interrupts, the timer, how a driver waits and is woken |
| [kernel/scheduler.md](scheduler.md) | task states, ready lists, the tick, several cores |
| [kernel/processes-and-threads.md](processes-and-threads.md) | start, threads, exit, reaping, waiting for children |
| [kernel/signals.md](signals.md) | sending and delivering signals, faults |
| [kernel/futex-and-waiting.md](futex-and-waiting.md) | semaphores, mutexes, futex, poll and epoll |
| [kernel/pipes-and-sockets.md](pipes-and-sockets.md) | pipes, local sockets, network sockets |
| [kernel/vfs-and-senfs.md](vfs-and-senfs.md) | the VFS, the file system driver, the disk |
| [kernel/compositor-and-windows.md](compositor-and-windows.md) | window calls, shared pixels, events, frames |
| [kernel/sandbox-checks.md](sandbox-checks.md) | where a call is refused or a question is asked |
| [kernel/memory-and-exec.md](memory-and-exec.md) | heap, pages, page tables, page faults, loading a program |

## Tasks

A task is an entry in the fixed table `tasks[MAX_TASKS]` (128 entries, `include/kernel.h`; no more, for the ARM64 ASIDs): kernel tasks and
processes. The further threads of processes have slots of their own, with ids from 128 up to `MAX_SLOTS`
(1024; [syscall-design.md](syscall-design.md#threads)): a slot is allocated from the kernel heap when first
needed and kept for later threads, so a system without threads pays nothing. `task_at(id)` finds any task;
loops over processes stop at `MAX_TASKS`. Task 0 is the idle
task of core 0 (the boot stack, `kmain` after start-up); every other core has its own idle task outside the
table ([smp.md](smp.md)). Kernel tasks share the kernel's address space. A user process
is a task with `task->proc` set: it has its own address space and enters the kernel through system calls
([syscall-design.md](syscall-design.md)).

| Field | Meaning |
|---|---|
| `sp` | saved stack pointer; must stay the first field (the trap code reads offset 0) |
| `cpu` | the core it runs on or last ran on; must stay the second field (the trap code finds the interrupt stack through it) |
| `state` | `T_FREE`, `T_NEW`, `T_READY`, `T_RUNNING`, `T_SLEEPING`, `T_BLOCKED`, `T_ZOMBIE` |
| `prio` | 0 = idle only; 1 to 3 for everything else, higher runs first |
| `stack`, `stack_size` | heap block owned by the kernel; filled with a pattern to measure use and detect overflow |
| `tty`, `cwd`, `uid`, `gid` | inherited from the creating task |
| `serial` | unique per `task_create`; with `id` it names one exact task (`task_alive`) |
| `parent` | the task this one dies with: threads with their app, a foreground app with its shell |
| `app` | for a thread: the task that owns its heap memory |

`task_create(name, fn, arg, stack_size, prio, tty)` returns the task id or -1. A task ends by returning from
`fn`, by `task_exit`, by `task_kill(id)` or by a fault. It becomes `T_ZOMBIE`, its children follow, and the
kernel task `reaper`, woken at that moment, reclaims it in `task_reap` once no core runs it: for a process its
descriptors and address space (`task_proc_reap`), open files closed (`vfs_close_owner`), stack freed, heap
blocks owned by the task freed (`heap_free_owner`), and only then the slot. A `task_create` that finds the
table full waits for that for up to a second (`task_make_room`); called with interrupts masked it cannot
wait and returns -1, so such callers call `task_make_room()` first ([smp.md](smp.md#ending-tasks)).

`task_kill` of a task that runs on another core interrupts that core, and returns when no core runs the task
or its children any more (not for a task inside a no-kill section, below, and not for a caller with interrupts
masked). Details: [smp.md](smp.md#ending-tasks).

**Children.** A process started with `C3_spawn` is a *waitable child* of the task that started it
(`task_child_adopt`). When it has been collected and its parent is alive, its slot does not become free: it is
`T_ENDED`, with memory, files and stack released and only serial and exit record left, until
`task_child_wait()` takes the record or the parent's process ends (`task_children_drop`, which also ends the
children still running). An ended child is not alive for `task_alive`, `task_kill`, `/proc/tasks` or `ps`.

### A task is never torn down while it holds a kernel lock

A task ended in the middle of a filesystem call would keep the filesystem lock for ever and leave littlefs half
way through an update. So each task counts the kernel locks it holds (`nokill`, changed with interrupts masked).
A kill that arrives while the count is not zero only sets `TF_KILLED`; the task ends when it releases its last
lock (`task_nokill_leave`) or at the next scheduling decision after that (`sched_pick`). `task_kill` still
returns 0, and the task shows in `ps` until then.

Every `rmutex` and the VFS lock count themselves. `vfs_open`, `vfs_close` and `vfs_opendir` are covered from
start to end, because between the littlefs call and the update of the descriptor table the two disagree: the
clean-up of a task that ended right there would close a file twice, or close one that was never opened, and
damage littlefs's list of open files. Code that holds another kind of lock across a point where it
can be descheduled calls `task_nokill_enter()` / `task_nokill_leave()` around it. A task that *faults* while it
holds an `rmutex` is ended at once; the next `rmutex_lock` takes the lock over.

A call that can **block** inside such a section must not wait for ever, or a killed task would never end. It
waits in slices and asks `task_kill_pending()` after each: when a kill is waiting it undoes what is half
started, returns `-EINTR` and reaches `task_nokill_leave()`, where the task ends (for a process: the whole
process, the system call never returns to it). Waits outside a section need nothing: there a kill is immediate.

**How a task ended.** Every task has an exit record (`struct task_exit`: code, reason, address).
`task_exit_note()` is the only writer: it sets the three together with interrupts masked, and the first record
wins, so a task that is killed while it ends never shows a mix of the two. A task that ran a process and goes on
(`proc_exec()`) calls `task_exit_reopen()`: the record of the process stays until something else ends the task.

`task_reap()`, the one place where dead tasks are collected, works in this order:

1. it releases the process, open files, stack and heap blocks of the dead task;
2. it runs the functions registered with `task_exit_hook()` (at most `TASK_EXIT_HOOKS`), with interrupts on
   while the slot is still taken (`T_ZOMBIE`); they run in the collecting task and must not sleep;
3. in one step with interrupts masked it gives the record to every task waiting in
   `task_wait(id, serial, &how, timeout_ms)` (at most `TASK_WAITERS` at once), wakes them and frees the slot.
   No waiter can register between the wake-up and the release, so none is missed.

A task is named by its id (the slot) and its serial number, which change hands together when a slot is taken.
Collection happens in the task `reaper` as soon as a task has ended, and in a task creator that finds the table
full. The idle tasks do not collect: they have the lowest priority, so one that is preempted half way would
keep everybody else from collecting for as long as other tasks have work.

An idle task never sleeps on a semaphore: should it have to wait for one, it waits for the next interrupt with
interrupts on and looks again.

### Essential tasks

`task_kill(id)` is the one place that decides whether a task may be ended, whoever asks (the `kill` command,
`service stop`, Task Manager, any app). It returns 0 or:

| Result | Meaning |
|---|---|
| `KILL_NO_TASK` (-1) | no such task |
| `KILL_PROTECTED` (-2) | an essential system task: nobody may end it, root included |
| `KILL_DENIED` (-3) | the task belongs to another user and the caller is not root, or the caller is a sandboxed app and the task is not its own |

`task_kill_strerror(err)` gives the text the commands print.

`task_kill_serial(id, serial)` is for a caller that kept the id and serial of a task it started (`proc_spawn()`):
the serial is compared and the task ended in one step with interrupts masked. It returns `KILL_NO_TASK` when the
slot holds another task by now, and otherwise follows exactly the rules and results of `task_kill()`.

A task is essential when it carries the flag `TF_ESSENTIAL`. The names that may carry it are one list,
`essential_names` in `kernel/sched.c`: `init`, `wdtd`, `timer`, `tcpip`, `vnet`, `gui`, `scanout`, `reaper`,
`fsflush`. The kernel code that creates such a task marks it (`task_mark_essential`; the display server is marked
by `init`, as a service declared essential), so an app that merely carries one of these names is not protected.
Idle tasks (priority 0) always have it. Nothing compares task numbers. `init` is task 1: tasks that the layers
below start come after it.

| Call | Use |
|---|---|
| `task_essential(id)` | is that task protected? |
| `task_set_essential(id, on)` | set or clear the flag on any task; only for a root task that is not sandboxed (the service supervisor, for a service declared essential). Returns 0 or a `KILL_*` code; an idle task cannot be unprotected. |
| `task_mark_essential(id)` | the kernel code that creates a system task of the list calls it; the name alone protects nothing |

`/proc/tasks` shows the flag in its eighth column, `ESSENTIAL` (0 or 1), followed by `SERIAL`, which names
exactly one task (`task_kill_serial`), and `UID`, the user the task runs as: the number `task_kill` compares with
the caller's. The first seven columns are unchanged; new columns are only ever added at
the end, so a reader takes a column by its number or header name, never as "the last one". `service stop` and `service restart` refuse an essential service
with a message instead of stopping it.

## Scheduler

`kernel/sched.c`, `kernel/smp.c`. Preemptive, on up to `MAX_CPUS` (8 on ARM64, 32 on the PC) cores with one shared run queue; how
the cores share it, wake each other and are started is in [smp.md](smp.md).

- While a core runs a task, its timer interrupt calls `sched_tick` 1000 times per second (`TICK_HZ`), which ends
  the task's time slice after `TIME_SLICE` (10) ticks; on core 0 it also wakes sleepers and timed-out waiters.
  An idle core has no tick; idle core 0 asks for one interrupt when the next sleeper is due. `ticks` is read from
  the hardware counter. Details: [kernel/scheduler.md](scheduler.md#the-tick).
- `sched_pick` runs at the end of a trap when the core's `need_resched` is set. The ready task with the
  highest priority wins. Among equals, a task that has just woken from a wait goes first; otherwise the one
  that has waited longest. With nothing ready the core runs its own idle task.
- What the scheduler has to find is in lists, so that its cost does not grow with the number of sleeping tasks
  or of thread slots ever used: a ready list per priority and state of waking, the tasks blocked on semaphores
  by a hash of the semaphore, and the tasks with a time to wake at, with the earliest kept so that a tick looks
  at them only when one is due.
- A task that becomes ready is taken by an idle core at once (it is sent an interrupt).
- A task whose stack pattern is overwritten at a switch is killed with a `stack overflow` message.
- A task that keeps a core for 3 s while ready tasks wait is reported on the console (diagnostic only).

Locking: one kernel spinlock, held by a core exactly while its interrupts are masked. `arch_irq_save` takes
it, `arch_irq_restore` releases it, the trap code takes it for interrupt handlers and the scheduler. Code
that runs with interrupts on runs in parallel with other cores. Rules: [smp.md](smp.md#rules-for-kernel-code).

Waiting:

| Call | Use |
|---|---|
| `task_sleep(ms)`, `task_sleep_until(us)`, `task_yield()` | sleep (until a `platform_time_us()`), give up the CPU |
| `sem_init`, `sem_wait`, `sem_wait_timeout`, `sem_wait_until`, `sem_post` | counting semaphore; `sem_post` is safe in an interrupt handler. A task that posts with interrupts on gives way at once to a waiter of the same or higher priority, unless an idle core takes the waiter |
| `rmutex_init/lock/unlock`, `RMUTEX_INIT` (`ksync.h`) | recursive mutex for data shared between tasks; may be held across a sleep. It must be initialized before the first lock: `static struct rmutex lock = RMUTEX_INIT;` makes it usable from boot; an all-zero one never unlocks. `rmutex_lock_timeout` gives up after a while, for code that must go on when the holder is stuck (a shutdown); `rmutex_trylock` never waits, for a task that others wait on (the timer task) |
| `arch_irq_save` / `arch_irq_restore` | short critical sections shared with interrupt handlers and other cores (the kernel lock) |

`ksync.h` also declares message queues (`kq_*`) and software timers (`ktimer_*`). Nothing in the tree uses them
any more (they served the removed ESP32 Wi-Fi driver); see [code-audit.md](../project/code-audit.md).

## Traps and context switch (ARM64)

`arch/arm64/start.S`, `trap.c`, `arch.h`.

- Kernel tasks run in EL1 on `SP_EL1` and use the "current EL, SP_ELx" vectors. User processes run in EL0 and
  arrive through the "lower EL, AArch64" vectors ([kernel/system-call-path.md](system-call-path.md)).
- The running task's pointer is in `TPIDR_EL1` (`current_task` reads it).
- `trap_entry` pushes a 272-byte frame (x0-x30, `ELR_EL1`, `SPSR_EL1`) on the task stack, stores `sp` in
  `current_task->sp`, switches to the core's interrupt stack and calls `trap_handler(type, frame)`, which
  takes the kernel lock if the interrupted code had interrupts on.
- IRQ: `platform_irq` asks the GIC what fired and dispatches (timer tick, UART, virtio devices, PCI, the
  interrupt from another core): [kernel/interrupts-and-drivers.md](interrupts-and-drivers.md).
- `svc` from the kernel: sets `need_resched` (this is how `arch_yield` works). `svc` from a process is a system
  call and goes to `el0_sync_handler`.
- Any other synchronous exception: registers are printed, `crash_save` stores a crash record, `task_fault`
  kills the task. If the fault happened in the idle task or inside an interrupt handler the kernel itself is
  broken and the machine resets ([reliability.md](../system/reliability.md)).
- On return the lock is released if the task being resumed has interrupts on, and the frame of
  `current_task` (possibly another task) is restored.

FP/SIMD is not used by the kernel (`-mgeneral-regs-only`); Rust code is built for the soft-float target for the
same reason. The registers of user threads are saved and restored at every switch (docs/kernel/smp.md), so a user
library may use them: `sdk/user/lib/gfx_simd.c` draws with NEON, SSE2 or AVX2.

## Memory

- **Layout** (`soc/qemu-virt/link.ld`): RAM starts at `0x40000000`; the image is linked at `0x40200000`.
  `.text` and `.rodata` fill whole 2 MB blocks up to `_rx_end`; then `.data`, `.noinit` (survives a reset),
  `.bss`, then the heap from `_heap_start`: `KERNEL_HEAP_BYTES` (16 MB) long, with the page pool of processes
  above it up to the end of RAM, which the device tree names (`soc/qemu-virt/platform.c`). On a PC the pool is
  all usable RAM beyond the heap's share ([arch-porting.md](../development/arch-porting.md)).
- **MMU** (`start.S`): the kernel's own map is an identity map with 1 GB and 2 MB blocks, built at boot (RAM above 4 GB: 1 GB blocks in the upper half). Code
  and read-only data are read-only; everything else is non-executable ([immutable.md](../system/immutable.md)). Each
  process adds its own page tables and takes pages from the pool (`arch/arm64/mmu.c`, `proc/page.c`):
  [kernel/memory-and-exec.md](memory-and-exec.md).
- **Heap** (`kernel/heap.c`): first-fit over lists of blocks with a 16-byte header (size, owner, magic), one
  list per range of RAM. A platform with RAM in several pieces (amd64) adds them with `platform_ram_more()`;
  they are searched in that order, and `kmalloc_low()` keeps to memory below 4 GB.
  Free neighbours are merged during allocation. Interrupts are off for the duration of a call, so the heap
  is safe on several cores and a long walk holds the kernel lock.
  - `kmalloc(n)`: owned by the calling task, or by its app for a thread.
  - `kmalloc_owner(n, OWNER_KERNEL)`: lives until `kfree`.
  - `malloc`/`calloc`/`realloc`/`free` as functions exist for third-party code and give kernel-owned memory;
    inside apps that include `c3os.h` the same names are macros for `kmalloc` and friends.
  - `heap_stats` feeds `free` and `/proc/meminfo`. `mem_used_kb()` (`fs/proc.c`: heap and pool pages in use,
    without the file cache) is `MemUsed` there, which Task Manager shows, and the top bar's memory figure.
- **Screen-sized buffers** (`kernel/screenmem.c`, `screen_alloc()`): the display server's scene, the backing of
  the virtio-gpu screen or the ramfb framebuffer, and the boot screen's buffer are contiguous pages of the pool,
  not heap blocks, so the screen size is limited by the installed RAM and not by the heap. Each is width x height x 4 bytes: 1.9 MB at 800x600, 7.9 MB at 1920x1080.
  A window thumbnail takes such a buffer too, for the moment it copies the window. After boot two of them exist
  (the boot screen's is given back when the login screen is up). This is why `page_init()` runs in `kmain` right
  after `heap_init()`.

## Start-up and services

`kernel/main.c` and `kernel/init.c`; the sequence is in [architecture.md](../architecture.md#boot-flow).

init is the service manager. What a user sees (the `service` command, the service file, restart delays,
`/proc/services`) is in [services.md](../system/services.md); this is how it is built.

| File | Content |
|---|---|
| `kernel/init.c` | the table `svc_table[32]`, loading, start order, the state machine, requests, the init task |
| `kernel/svc_file.c` | the built-in definitions (`svc_builtins[]`) and the `key = value` parser, which fills a fixed struct and uses no heap |
| `kernel/svc_cmd.c` | the `service` command and the `/proc/services` generator: read-only views that run in the caller's task |
| `kernel/svc.h`, `include/service.h` | internals shared by those three files; the three functions the rest of the kernel may call |

- **Sources**, in this order: built-in definitions, `SERVICE()` apps without one, `/etc/services.d/*.svc`,
  `once`/`respawn` lines of `/etc/inittab`, the background tasks of installed packages (`pkg_tasks`), legacy
  packages. The first definition of a name wins.
  `sysinit` lines of inittab run at boot, one after another, before any service.
- **Order**: the `after` lists are sorted once per load (`resolve_order`); a missing name or a cycle marks the
  services involved unusable.
- **One writer.** Only the init task changes the table. Other tasks call `svc_request(op, name, &err)`, which
  takes the one request slot, wakes init and waits for the answer. init frees the slot itself if the asking
  task died. While a request is open init ends no task, so that a service which asks for its own stop can
  return from the request before it is ended.
- **No polling.** init sleeps on a semaphore. It is woken by `init_wake()`: from `task_reap` in
  `kernel/sched.c` whenever a dead task has been reclaimed (that is how the end of a service is noticed), and
  by a request. A timeout is set only while a restart delay is running. Because the end of a task is noticed
  when it is reclaimed, which the `reaper` task does, init hears of it from there.
- **One instance.** init starts a service only when its previous task is *gone*: its slot in the task table
  is free or holds another serial (`gone()`; a task that has ended but is not collected, or whose kill waits
  for it to leave a kernel lock, is not gone). A stop therefore passes through `stopping`; collecting the task
  wakes init, and while a stop is pending init also looks every 100 ms. After `SVC_STOP_MAX_MS` (5 s) the
  service is `failed` instead. Tasks are named by pid and serial together, read in one critical section
  (`shell_spawn_serial`, `end_task`).
- **Restart**: `ended()` in `init.c`. Delay 0 after a run of 60 s or more, otherwise 1 s doubling to 60 s;
  ten quick ends in a row give `failed`, except for essential services. The exit code of a kernel task is not
  available, so every end that was not asked for counts as a failure.
- **Listening sockets**: nothing closes the lwIP sockets of a killed task. `sshd` and `httpd` therefore keep
  a `struct net_listener` and close the socket of a dead earlier run before they listen again
  (`net_listener_reclaim`, [network.md](../network/network.md)).
- `svc_name_reserved(name)` tells an installer whether a name belongs to a system service.
- **App tasks** are services of the signed-in user (`def.session`) whose start also asks `sbx_query`. The
  sandbox's change notice only sets a flag and wakes init; the installer's hooks (`svc_pkg_stopping`,
  `_installed`, `_removed`) are requests. Who needs tasks gone (the installer, the log out) waits for that after
  its request, because init ends no task while a request is open.
- **Requests from other code**: `init_request_begin()`, `init_request_run(fn)`, `init_request_end()`
  (`include/service.h`) run `fn` in the init task while the caller owns the request slot. The `service`
  command and the alarm table ([alarms.md](../system/alarms.md)) use them.
- **Alarms**: every pass of init calls `alarm_poll()`, which fires what is due and returns how long init may
  sleep; that is the only deadline besides restart delays.

Costs: 32 table entries of 248 bytes (about 8 KB of `.bss`), one 8 KB stack, no timer tick of its own.

## Commands and apps

- A **built-in command** is a row in a `struct cmd` table and runs inside the shell's task.
- An **app** is a `struct cmd` placed in the `.apps` linker section by `APP()`, `APP_STACK()` or `SERVICE()`
  (`include/c3os.h`). `app_run` (`kernel/app.c`) starts it as a new task; the shell waits, forwards keys and
  ends it on Ctrl-C. Default stack 8 KB.

## Other kernel services

| Service | File | Doc |
|---|---|---|
| Kernel log ring, `dmesg` | `kernel/klog.c` | [reliability.md](../system/reliability.md) |
| Persistent log `/var/log/messages` | `kernel/syslog.c`, `apps/syslogd.c` | [reliability.md](../system/reliability.md) |
| Crash record, reset reason | `kernel/crashrec.c` | [reliability.md](../system/reliability.md) |
| Watchdog supervisor (`wdtd`) | `kernel/watchdog.c` | [reliability.md](../system/reliability.md); no hardware watchdog on QEMU virt, the platform hooks are empty |
| Accounts and passwords | `kernel/users.c` | [security.md](../security/security.md) |
| Settings registry, `settingsd` | `kernel/settings.c` | [settings.md](../system/settings.md) |
| Wall clock, time zone | `kernel/clock.c` | [time.md](../system/time.md) |
| Waiting for one of several objects (`poll_watch`, `poll_notify`) | `kernel/poll.c` | [syscall-design.md](syscall-design.md) |
| Pseudo-terminals for the Terminal app | `kernel/pty.c` (`pty_sys.c`: the master end as a descriptor) | [pty-design.md](../system/pty-design.md) |
| A/B updates | `kernel/update.c`, `lib/ab.c` | [updates.md](../system/updates.md) |
| App installer, trusted package keys | `kernel/pkg.c`, `sdk/kernel/pkg_format.c`, `kernel/pkg_sys.c`, `kernel/pkg_keys.c` | [packages.md](../packages/packages.md) |

## Limits

128 tasks and processes plus up to 896 threads; 3 priorities; 8 cores on ARM64 and 32 on the PC (`MAX_CPUS`), no affinity; one kernel lock; no memory protection between kernel
tasks; heap block sizes are 32-bit;
`ticks` is a 32-bit millisecond counter (wraps after 49 days; comparisons are written to survive the wrap).
The kernel heap is 16 MB where the page pool of processes exists (the rest of RAM is the pool), otherwise all
RAM after the image.
