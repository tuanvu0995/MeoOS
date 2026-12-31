# The scheduler on several cores

One scheduler serves every core: it decides which task each core runs, and wakes a core that has nothing to do.
Threads of processes are tasks too. ARM64 uses up to 8 cores, amd64 up to 32
([smp.md](../smp.md#how-many-cores)).

**Covers:** `kernel/sched.c` (states, picking, tick, sleep, semaphores), `kernel/smp.c` and `include/smp.h`
(per-core data, kernel lock, interrupts between cores), `struct task` in `include/kernel.h`, `trap_handler` in
`arch/arm64/trap.c`. Change this page together with those files.

The lock rules and the start of the cores are in [smp.md](../smp.md). The task table and ending tasks are in
[kernel.md](../kernel.md#tasks).

## Task states

`task->state` is one of these. Only code that holds the kernel lock changes what the scheduler looks at.

```mermaid
stateDiagram-v2
    [*] --> T_FREE
    T_FREE --> T_NEW: task_create, task_thread_create
    T_NEW --> T_READY: make_ready
    T_READY --> T_RUNNING: sched_pick
    T_RUNNING --> T_READY: preempted or task_yield
    T_RUNNING --> T_SLEEPING: task_sleep
    T_RUNNING --> T_BLOCKED: sem_wait_timeout
    T_SLEEPING --> T_READY: sched_tick
    T_BLOCKED --> T_READY: sem_post or sched_tick (time out)
    T_RUNNING --> T_ZOMBIE: task_exit, fault
    T_ZOMBIE --> T_FREE: task_reap
    T_ZOMBIE --> T_ENDED: task_reap, waitable child
    T_ENDED --> T_FREE: task_child_wait, task_children_drop
```

`task_kill` can make a task `T_ZOMBIE` from `T_READY`, `T_RUNNING`, `T_SLEEPING` or `T_BLOCKED`. A thread
whose process ended while it was being made goes from `T_NEW` to `T_ZOMBIE` (`task_thread_start`).
`T_ENDED` is explained in [processes-and-threads.md](processes-and-threads.md#reaping-and-waiting).

## The lists

The cost of a scheduling decision does not grow with the number of sleeping tasks, so the scheduler does not
search the task table for them. It keeps lists (`struct dlink` links inside `struct task`):

| List | Holds | Used by |
|---|---|---|
| `ready[rank]`, 16 lists | `T_READY` tasks, `rank = 2 * level + woke`, `level = 2 * prio + focus`, oldest first; `prio` is at most `PRIO_MAX` (3): `task_create` refuses more (a `TESTS=1` kernel stops) | `sched_pick` |
| `waiting[hash]`, 64 lists | tasks blocked on a semaphore, by a hash of its address | `sem_post` |
| `timed` | tasks with a `wake_us` (a time of `platform_time_us`), the earliest one kept in `next_wake` | `sched_tick` and `boot_core_idle` on core 0 |

A task that is ended while it is in a list stays there until the list is next walked. The walk sees its state
and drops it.

## Picking a task

`sched_pick` runs on the core that needs it, at the end of a trap, when that core's `need_resched` is set.
An interrupt, or the `svc` of `task_yield` (`arch_yield`), leads there.

1. It adds the run time to the task and to the core (`busy_us` or `idle_us`).
2. It kills a task whose stack pattern was overwritten, and carries out a kill that had to wait.
3. A task that was `T_RUNNING` becomes `T_READY` and goes to the end of its list.
4. It takes the first task of the highest rank. So the higher priority wins. Within one priority, a thread of
   the process that has the focus goes first, then a task that has just woken (`woke`), then the one that
   waited longest.
5. With nothing ready, the core runs its own idle task (priority 0, never in a list).
6. If ready tasks remain, it wakes an idle core to take one.

**Focus.** The display server calls `sched_focus` with the task of the window that has the keyboard (or full
screen); the threads of its process get `focus` while they have normal priority (2). Compared by `level`, they
also take a core from other normal tasks when they wake (`make_ready`, `sem_post`), so a game or the window being
dragged does not wait for a processor hog's 10 ms slice. A thread that uses up a whole slice without waiting
(`spent`) loses `focus` until it next waits: a focused program that computes for ever would otherwise keep every
other normal task, the shell included, off a core. Nothing else changes, and a program cannot ask for it. The
display server itself runs at `PRIO_MAX` (3), as the other system services.

The new task gets `TIME_SLICE` (10) ticks. A task is `T_READY` only while no core runs it, so two cores cannot
pick the same one. There is no affinity: a task runs on whichever core picks it.

## The tick

`sched_tick` is called by the timer interrupt of a core. A core that runs a task gets it `TICK_HZ` (1000) times a
second. An idle core gets none, so that an idle machine is woken only when there is something to do.

- **Time is read, not counted.** `ticks` is the number of milliseconds since the scheduler started, worked out from
  the hardware counter each time it is read (`sched_ticks`). It is right on every core, also after a long sleep,
  and it wraps after 49 days.
- **Core 0 wakes the sleepers** in `timed` that are due. A blocked task woken this way gets `timed_out`.
- **Deadlines are microseconds**, not ticks. While core 0 runs a task and a sleeper is due before its next tick, it
  asks for an interrupt at that time instead (`boot_core_busy`, `platform_timer_sleep`); the next interrupt starts
  the tick again. A `timer_add` on another core that is earlier than core 0 would look sends it an interrupt.
- **Time slices** end at a tick number (`slice_end`), so they do not depend on how many interrupts arrived.
- **An idle core other than 0** turns its tick off (`platform_cpu_tick` in `sched_pick`) and waits.
- **Idle core 0** turns its tick off too and asks for one interrupt when the earliest sleeper is due
  (`boot_core_idle`, `platform_timer_sleep`), or for none. A wait longer than `SLEEP_MAX_US` (one hour) is split;
  a platform may also wake early, and then the core asks again.
- A task that keeps a core for 3 s while ready tasks wait is reported on the console. Nothing is done to it.

```mermaid
flowchart TB
    idle["sched_pick on core 0 picks its idle task"] --> ask["boot_core_idle:<br/>one interrupt at the earliest wake_us"]
    ask --> wait["arch_idle"]
    wait -- timer --> tick["sched_tick: wake what is due,<br/>ask again if still idle"]
    wait -- "device or other core" --> pick["sched_pick: a task, or idle again"]
    other["a task on another core starts an<br/>earlier sleep (timer_add)"] -- IPI --> pick
    pick -- task --> periodic["periodic tick until core 0 idles again"]
```

### What an idle core must not miss

- **Work from another core** comes with an interrupt (`smp_kick`), which stays pending until it is taken. A request
  that the idle task made itself sets `need_resched`, which `sched_idle` looks at before it waits.
- **An earlier sleeper** than core 0 waits for: `timer_add` on another core sends core 0 an interrupt.
- **A task only core 0 may run** (`task_to_boot_core`): `make_ready` on another core sends core 0 an interrupt.
- **The waits of an idle task** (`sem_wait_timeout` as task 0) look again at every tick, which goes on meanwhile.
- **The system page** that programs read without a system call is written by every timer interrupt and when a core
  starts or stops idling.
- **The GPU guard** (`include/igd_guard.h`) is looked at from timer interrupts: while it is armed, no core turns
  its tick off. Nobody tells the cores that it was disarmed: the next tick of an idle core turns the tick off
  (`sched_tick`).
- **`arch_idle`** must end at any interrupt and must not stop the core's timer: on x86, `MWAIT` deeper than C1 is
  only safe on a processor with ARAT.

### What still wakes an idle machine

Everything that waits for a time is a sleeper and has its own deadline; nothing is polled from the tick. These are
the periods that set how often an idle machine wakes; each belongs to its owner:

| Owner | Wakes | Why |
|---|---|---|
| `wdtd` (`kernel/watchdog.c`), `reaper` (`kernel/sched.c`) | every second | watchdog feed; sockets of ended tasks |
| network waiters (`net/sys_arch.c`, `WAIT_SLICE`) | every second each | a missed wake-up is found |
| `syslogd` (`apps/syslogd.c`) | every second | new log lines |
| `gui` (`gui/compositor.c`) | about every second | the clock and what else changes by itself |
| `fsflush` (`fs/vfs.c`) | every 5 s | dirty data reaches the disk |
| `usb` (`drivers/usb/usb.c`) | every 8 to 100 ms | a controller without a working interrupt |
| `e1000e` (`drivers/e1000e.c`) | every 1 to 1000 ms | frames that no interrupt announced |

### Precision

A sleeper is woken by an interrupt at its own time, never before it: late by the time the interrupt and the switch
take. `nanosleep`, `clock_nanosleep` (also with `TIMER_ABSTIME`), `futex`, `ppoll` and `epoll_pwait` pass their
deadline on unrounded (`task_sleep_until`, `sem_wait_until`, `poll_sleep_until`); the millisecond calls of the
kernel are turned into a deadline. The periodic software timers of `kernel/ksync.c` keep their schedule: a late run
does not move the next ones. Under
QEMU with HVF on macOS a waiting virtual processor is a host `select()` with a time-out, and macOS delivers long
time-outs late (measured on the host: about 0.5 ms for 1 ms, 2 ms for 8 ms, 5 ms for 1 s). Timers of an idle MeoOS
are late by that much there; a periodic tick used to hide it. It is not a property of the kernel or of a real
machine.

## Counting what wakes the cores

Always on, so that a change can be compared before and after (`kernel/irqstat.c`, `include/irqstat.h`). Each
core counts in its own row, with interrupts masked: no lock, no atomic operation, no division.

- **Interrupts**, by core and line number, and of those the ones that **found the core idle**. The platform
  calls `irqstat_count` from its interrupt handler and names the lines (`platform_irq_name`): the timer, the
  interrupt between cores (`ipi`; on amd64 also `ipi-tlb`), the serial port, the virtio slots (ARM64) or the
  devices that share a PCI line (amd64).
- **Tasks**: `wakeups` in `struct task` counts how often the task became ready after a wait, `idle_wakes` how
  often an idle core took it.
- **Idle time** per core is what `smp_cpu_times` already keeps.

| Where | Content |
|---|---|
| `/proc/interrupts` | as on Linux: a column per online core, a row per line that has counted |
| `/proc/stat` | Linux's `cpu`, `cpuN` and `intr` lines; only the `user` (time in any task) and `idle` columns are filled, in 1/100 s |
| `/proc/wakeups` | the same table with the interrupts that found the core idle, then `PID WAKEUPS FROM_IDLE RUNTIME_MS NAME` per task (an app sees its own) |
| `wakeups [seconds]` | shell command: the rates per second over that time, 5 s by default (`shell/cmd_wakeups.c`) |

`tools/idle-measure.py` boots a build in QEMU, lets the signed-in desktop settle, runs `wakeups 30` and adds
the processor time that QEMU used on the host.

## Measuring smoothness

What a frame that comes late is made of: how long a ready task waited for a core, how long the kernel lock was held,
and what ran when. `kernel/schedstat.c`, `include/schedstat.h`.

- **Wait for a core** (always on). `make_ready` notes the time in `ready_us`; `sched_pick` adds the wait of the task
  it picks to a histogram of its core: a row per rank of the ready lists, buckets of powers of two microseconds.
  One reading of the counter and one increment per switch, no lock and no atomic operation.
- **Lock holds** (only in a build with `LOCKSTAT=1`). How long the kernel lock was held, as a histogram, and for the
  16 places that held it longest the count of holds of 16 µs and more, of 50 µs and more, and the longest.
- **Trace** (only with `TRACE=1`). A ring of the last 16384 events with their time in µs and the core: switches,
  wake-ups, compose begin and end, presents, frame answers and input events.

| Where | Content |
|---|---|
| `/proc/schedlat` | a line per class: count, p50, p99 and longest wait in µs, then the buckets |
| `/proc/lockstat` | the hold histogram and the places (addresses; the host tools turn them into lines) |
| `/proc/trace` | `task <id> <name>` lines, then `<us> <cpu> <kind> <a> <b>` per event |

`tools/smooth-bench.py <build dir>` (a `TESTS=1` build) boots QEMU and prints idle QEMU processor time and heap, how
late short sleeps end, and the frame times of `gameload` (`user/tests/gameload.c`: a full-screen window that works
4 ms per frame and waits for each frame answer) alone and with a processor hog on every core, with the
`/proc/schedlat` difference of each run. With a `LOCKSTAT=1` build it adds the longest lock holds, with `TRACE=1`
and `--trace FILE` it writes the trace as Chrome trace JSON (`tools/trace-chrome.py`; open it in Perfetto).
Numbers from QEMU on HVF show what a change does, not what a real machine does: final figures come from the PC.

## The kernel lock

There is one lock, and a core holds it exactly while its interrupts are masked. `arch_irq_save` takes it,
`arch_irq_restore` gives it back, and `trap_handler` takes it for interrupts taken while they were on. The full
table is in [smp.md](../smp.md#the-locking-model).

This is why blocking is simple. `task_sleep` and `sem_wait_timeout` mask interrupts, set their state and call
`task_yield`. The lock stays held until `sched_pick` has switched to another task, so a `sem_post` on another
core cannot slip in between and be lost.

```mermaid
sequenceDiagram
    participant T as Task on core 0
    participant S as kernel/sched.c
    participant N as Next task on core 0
    T->>S: sem_wait_timeout
    Note over S: lock taken, state T_BLOCKED,<br/>task added to waiting
    S->>S: task_yield, trap_handler, sched_pick
    S->>N: switch, the lock goes with the core
    Note over N: its saved state has interrupts on,<br/>so trap_handler releases the lock
```

A task that sleeps never keeps the lock. System calls run with interrupts on and without it, so they can be
preempted like any task ([system-call-path.md](system-call-path.md)).

## Waking an idle core

`make_ready` is the one way a task becomes ready after a wait or a creation. It looks for a core:

```mermaid
flowchart TB
    start["make_ready(t)<br/>t becomes T_READY"] --> idle{"Is this core idle?"}
    idle -- yes --> here["set need_resched here"]
    idle -- no --> other{"kick_idle_cpu:<br/>is another core idle?"}
    other -- yes --> kick["smp_kick that core<br/>(the one t last ran on first)"]
    other -- no --> self["set need_resched here"]
    self --> low{"Does a core run something<br/>below t and below this task?"}
    low -- yes --> kicklow["smp_kick it too"]
    low -- no --> done["done"]
```

`smp_kick` sets `resched` on the other core and sends it the interrupt between cores (`platform_ipi`, SGI 0 on
ARM64). The end of that interrupt runs `sched_pick` there. `kicked` stops a second interrupt while one is on
the way.

Three more places use it:

- `sched_pick` wakes an idle core when it leaves ready tasks behind.
- A kill of a task that runs on another core kicks that core (`kick_zombies`), and `task_kill` waits until the
  task is off it ([smp.md](../smp.md#ending-tasks)).
- A signal for a thread that is running kicks its core ([signals.md](signals.md#sending)).

## Sleeping and semaphores

- `task_sleep(ms)` puts the task in `timed`. `task_yield` only gives up the core.
- `sem_post` wakes one waiter: the highest priority, and among equals the one that has not run for longest.
  The count goes up by one and whoever asks first takes it: often the poster itself, when the waiter went to an
  idle core. `sem_pass` instead gives it to the woken task, so that a lock is handed over in turn (`fs_lock`,
  [vfs-and-senfs.md](vfs-and-senfs.md#locks)).
  Every waiter of a semaphore used with `sem_pass` must be in a `task_nokill_enter` section, or a kill could take
  the unit along.
- A task below the normal priority (2, so a `cpu = low` service) gets a core only when nothing else wants one. So
  that it does not keep a lock from the others meanwhile, `fs_lock` is waited for and held between
  `task_prio_raise` and `task_prio_restore`: the task runs as a normal one until it has given the lock back. The
  `names` lock of the VFS, which is taken before it, does the same. Plain semaphores (`pos_lock`, ...) do not
  do it.
- **An rmutex lends its waiter's level** (priority inheritance, `kernel/ksync.c`): before a task waits for an
  rmutex that a live task holds, `task_lend` raises the holder to the waiter's `level` (`lent`); a ready holder
  moves to the list of that rank at once. The loan lasts until the holder has given back every rmutex it holds
  (`rmutexes`), and is renewed at each 100 ms retry of the wait, so a lock that changed hands meanwhile is lent
  to its new holder too. It is one step, not a chain: a holder that waits for another rmutex lends its own (raised)
  level onward. The compositor's `lock` is the main case: program threads take it in `win_*` calls, and the
  display server waits for it at `PRIO_MAX`. Measured by `smptest` part 5 (docs/smp.md).
- If no idle core takes the waiter, and its priority is at least that of the poster, a poster with interrupts
  on yields at once. In an interrupt handler or a critical section the switch happens later.
- Priority gives no exclusion: a low priority task runs on another core while a higher one runs here.

## Requests of programs

`proc/sched_calls.c` has Linux's calls with which a thread says how it wants to be scheduled: `sched_setattr`,
`sched_setscheduler`, `sched_setparam`, `sched_setaffinity`, `setpriority` and their `get` counterparts. **The
request is checked, kept and reported back; the scheduler does not act on it.** Its priorities are strict and it
has no weights, so a thread put below the others would get no share of a busy core at all, also while it holds a
lock the others wait for. Every program thread keeps priority 2.

| Asked | Answer |
|---|---|
| `SCHED_OTHER`, `SCHED_BATCH`, `SCHED_IDLE`; a nice value (kept in -20 to 19); `RESET_ON_FORK` | taken |
| `SCHED_FIFO`, `SCHED_RR`, `SCHED_DEADLINE` | `-EPERM` |
| utilization clamps (`sched_setattr`) | `-EOPNOTSUPP` |
| affinity | taken if the mask has an online core, and reported; a thread still runs on any core |

A program names only its own threads; any other id is `-ESRCH`, so that it cannot find out which tasks there
are. Affinity does not pin a thread. A negative nice value is accepted from anybody, as it changes nothing:
once the scheduler uses nice, it has to require root. A new thread and a `vfork`
child start with their maker's values, or the defaults after `RESET_ON_FORK`; `execve` keeps them.

## Limits

One lock for all cores, one set of lists, no affinity and no balancing beyond "an idle core takes a ready
task". See [smp.md](../smp.md#limits-and-known-issues).
