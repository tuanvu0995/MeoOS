# Several CPU cores (SMP)

MeoOS uses up to `MAX_CPUS` cores: 8 on ARM64, 32 on the PC ([How many cores](#how-many-cores)). The make targets
start QEMU with two
(`QEMU_SMP`, [arm64-qemu.md](../platforms/arm64-qemu.md)); one core still works. This page is the model, the rules that
follow from it, how the cores are started on ARM64, the figures the kernel reports per core, how user
processes work with several cores, and what an architecture must provide. The scheduler alone, with diagrams:
[kernel/scheduler.md](scheduler.md).

Code: `include/smp.h`, `kernel/smp.c`, `kernel/sched.c`, `arch/arm64/start.S`, `arch/arm64/trap.c`,
`soc/qemu-virt/gic.c`, `soc/qemu-virt/platform.c`. Test: `kernel/smptest.c`.

## The locking model

There is **one kernel spinlock, and a core holds it exactly while its interrupts are masked.**

| Event | What happens to the lock |
|---|---|
| `arch_irq_save()` when interrupts were on | mask, then take the lock |
| `arch_irq_save()` when they were already masked | nothing (the core holds it) |
| `arch_irq_restore(f)` where `f` has interrupts on | release, then unmask |
| trap entry from code that had interrupts on (an interrupt, a fault, `svc`) | take it |
| trap entry from code that had them masked (a task that yields inside a critical section) | nothing |
| trap exit to a task whose saved state has interrupts on | release |
| trap exit to a task whose saved state has them masked | nothing: that task continues as the holder |
| `arch_irq_enable()` (end of boot on each core) | release, then unmask |

What this gives, without touching the callers:

- Every `arch_irq_save` ... `arch_irq_restore` section, every interrupt handler and the whole scheduler are
  mutually exclusive across cores, as they were on one core.
- The pattern "mask interrupts, mark myself blocked, yield" (`sem_wait`, `task_sleep`) is still atomic: the
  lock passes from the blocking task to the next one at the switch, on the same core. A task that sleeps
  never keeps the lock.
- Interrupt handlers may call `sem_post` as before.

The lock is a plain test-and-set lock, not a fair one: MeoOS runs in virtual machines, where the host can
stop a virtual core at any moment, and a fair (ticket) lock then makes every core wait for one that is not
running. A core that waits for the lock spins with interrupts masked, so **sections must be short**.
Known long ones are listed under [Limits](#limits-and-known-issues).

### Rules for kernel code

1. Data shared with an interrupt handler, and scheduler state: `arch_irq_save` / `arch_irq_restore`, a few
   instructions. Outside `arch/` never use the raw `arch_irq_mask` / `arch_irq_unmask` / `arch_irq_on`.
2. Data shared between tasks: a `sem_t` or a `struct rmutex`. Code with interrupts on now really runs at
   the same time as code on another core; "it is only a few lines" protects nothing.
3. Never sleep, wait for a semaphore or take an rmutex with interrupts masked, and never take an rmutex in
   an interrupt handler. (`sem_wait` under `arch_irq_save` does work, because the lock is handed over, but
   the caller's critical section is no longer one piece.)
   `task_create` may be called with interrupts masked (`kernel/app.c`, `kernel/pty.c`: "the new task
   must not run before it is recorded"). It then never sleeps: when the task table is full it does not
   collect dead tasks itself (that closes files and may wait for a lock) but, if there are any, wakes the
   reaper, and returns -1, which the caller must handle like any other failure. Such a caller calls
   `task_make_room()` before it masks them; a caller with interrupts on gets that wait inside `task_create`.
   With interrupts masked by the caller, the lock is also held for the heap allocation and the fill of the
   new stack (8 KB: a few microseconds).
4. An rmutex may be held across `task_sleep` or another wait.
5. `this_cpu()` and `need_resched` are per core and only meaningful with interrupts masked.
   `current_task` and `irq_nesting` ("is this an interrupt handler?") are correct anywhere.
6. A ring buffer with one writer and one reader and no lock needs `smp_mb()` between the data and the
   index on both sides (`include/smp.h`); see the input ring in `kernel/app.c`.
7. Priority gives no exclusion: a lower-priority task runs on another core while a higher one runs here.

## Per-core data and the current task

`struct cpu cpus[MAX_CPUS]` (`include/smp.h`): the running task, the core's idle task, `resched` and
`in_irq` (reached as `need_resched` and `irq_nesting`), its interrupt stack, busy and idle time, the tick
of the last task change, and the address space loaded on it (for the process model).

`struct task` has `cpu` (second field): the core it runs on or last ran on.

`current_task` is a macro for `arch_current_task()`. On ARM64 the running task's pointer lives in
`TPIDR_EL1`, so reading it is one instruction and cannot be torn by a move to another core between "which
core am I on" and "what does that core run". `this_cpu()` is `current_task->cpu`. The trap entry code gets
the task from `TPIDR_EL1`, stores the stack pointer in `task->sp` (offset 0) and loads the interrupt stack
from `task->cpu->irq_stack_top` (offsets 8 and 0); `sched_pick` writes `TPIDR_EL1` when it switches.

## Scheduler

One set of ready lists, shared by all cores: one list per rank, `rank = 2 * priority + just woken`, the task
that waited longest first. Tasks blocked on a semaphore and tasks with a time-out are in lists of their own, so
a decision does not search the task table ([kernel/scheduler.md](scheduler.md#the-lists)).

- **Idle tasks.** Each core has its own idle task, priority 0, id 0. `tasks[0]` is the one of core 0 (the
  boot stack, `kmain`); the others are outside the task table (`kernel/smp.c`) and are shown as `idle1`,
  `idle2`, ... An idle task is in no list and is never run by another core: with no ready task, a core runs
  its own.
- **Picking.** `sched_pick` runs at the end of a trap on the core that needs it, under the lock, and takes
  the first task of the highest rank ([kernel.md](overview.md#scheduler)). A task is `T_READY` only while no
  core runs it, so two cores cannot pick the same one. There is no affinity: a task runs on whichever core
  picks it.
- **Waking another core.** When a task becomes ready (`sem_post`, a sleep ending, `task_create`): if this
  core is idle it takes the task; else an idle core (if possible the one the task last ran on) is sent the
  inter-processor interrupt (`smp_kick`);
  else this core decides at its next trap, and a core running something less important than the
  new task (and than what this core runs) is kicked too. `sched_pick` also kicks an idle core when it
  leaves ready tasks behind (the task it just preempted).
- **Time.** `ticks` is read from the hardware counter on every core. Core 0 wakes sleepers and timed-out
  waiters. An idle core turns its tick off and waits for an interrupt; idle core 0 asks for one when the next
  sleeper is due ([kernel/scheduler.md](scheduler.md#the-tick)).
- **Accounting.** Run time is added at every switch on the core that switches: to the task (`runtime`) and
  to the core's `busy_us` or `idle_us`.
- **The 3 s diagnostic** is per core and now only counts while ready tasks wait: a busy task alone on a
  core is normal.

### Ending tasks

- `task_kill` of a task that runs on another core marks it `T_ZOMBIE` and kicks that core; the task is
  switched out within the time of an interrupt. `task_kill` returns only when no core runs the task or its
  children any more, so the caller may free what they used.
- `task_kill` may be called with interrupts masked (inside `arch_irq_save`). It then does not wait: the
  caller holds the kernel lock, which the other core needs to switch away, so waiting would never end.
  The task is marked and its core is sent the interrupt; it stops as soon as the caller unmasks. Until
  then it may still be executing code that runs with interrupts on (it cannot enter an `arch_irq_save`
  section). A caller that goes on to free something the task uses waits for `task_alive()` to turn
  false after unmasking; the reaper never frees the task's own stack and memory before it is off every
  core.
- A killed task that is still running must not enter a critical section (it could take a semaphore and
  never give it back, or put itself to sleep and come back to life): `arch_irq_save` from task code checks
  for it (`kernel_lock_task`) and the task stops there.
- A task that holds a kernel lock is not ended inside it ([kernel.md](overview.md), "A task is never torn
  down while it holds a kernel lock"): rmutex, the VFS lock, `vfs_open` / `vfs_close` / `vfs_opendir` as a
  whole, and here also the lwIP core lock, count themselves with `task_nokill_enter` /
  `task_nokill_leave`. A kill that arrives inside sets `TF_KILLED` and takes effect at the last leave or at
  the task's next scheduling decision. The count is changed with interrupts masked, so a kill from another
  core reads it under the kernel lock. `task_kill` does not wait for such a task.
- `task_alive` is true until no core runs the task.
- **The reaper.** `end_children()`, through which kills, exits and faults go, posts a semaphore; the kernel
  task `reaper` (priority 3, essential, 8 KB stack) waits on it and calls `task_reap()` with interrupts on.
  So dead tasks are collected at once also when no core is ever idle. While another core is still switching
  away from a dead task it retries every 1 ms (every 100 ms after 1000 tries). It also wakes once a second to
  have sockets closed that ended tasks left open (`net_close_retry`). A task creator that finds the table
  full collects too (`task_make_room()`): it calls `task_reap()`, and when the reaper is at it already it
  waits for a free slot, 1 s at most. Idle tasks are not meant to collect: one that is preempted half way by
  busy tasks would keep everybody else out.
- A collector is in a no-kill section from before it claims the job until after it has given it up, so the
  job is never left claimed by a task that was ended.
- **Order inside `task_reap`**, one caller at a time, for each dead task: it must be off every core (one
  that a core still runs is left for the next round: its stack is in use). A further thread of a process only
  gives back its thread data and its slot. Any other task waits until its threads are gone; then
  `task_proc_reap()` → `proc_destroy()` (the process's descriptors and address space), `vfs_close_owner`,
  `net_close_owner`, the stack, the heap blocks; then the exit hooks (`task_exit_hook`), with interrupts on,
  while the slot is still `T_ZOMBIE` (id, serial and record valid); then one masked section (`exit_finish`)
  that fills every waiter of `task_wait`, posts it there and marks the slot free, or `T_ENDED` for a child
  that `wait4()` can still collect. The slot and the task id are not reused before that. Last, `init_wake()`
  tells init to look at its services.
- rmutex: `owner` and `owner_serial` are written and compared with interrupts masked, so a waiter on another
  core cannot see the new owner with the old serial and take the lock over from a live task.

## Starting the cores (ARM64, QEMU virt)

1. `platform_init` reads the device tree: the `/cpus/cpu@N` nodes (count and MPIDR), and `/psci` `method`
   (`hvc` or `smc`).
2. `smp_init` (end of `kmain`, boot core, interrupts still masked) prepares an idle task, an idle stack and
   an interrupt stack (8 KB each) per extra core and calls `platform_cpu_start`: PSCI `CPU_ON` with
   `arch_secondary_entry` and the idle task as the argument.
3. `arch_secondary_entry` (`start.S`): mask, drop from EL2 if needed, `cpu_setup` (`CPACR_EL1`, `VBAR_EL1`,
   `CNTKCTL_EL1`), then the MMU
   with the boot core's tables (`MAIR`, `TCR`, `TTBR0`, `tlbi vmalle1`, `SCTLR`), and only then
   `TPIDR_EL1` = idle task, stack from `task->sp`, `smp_secondary_main`. Nothing the boot core wrote to RAM
   is read before the caches are on.
4. `smp_secondary_main` reports "started", takes the kernel lock (it gets it when the boot core turns its
   interrupts on), runs `platform_cpu_init` (GIC CPU interface; on GICv3 its redistributor at
   `GICR_BASE + cpu * GICR_STRIDE`; SGI 0 and the timer PPI 27 enabled, the timer itself off), goes online,
   turns interrupts on and idles.

Device interrupts (UART, virtio) all go to core 0. SGI 0 is the only inter-processor interrupt: it means
"reschedule" (`need_resched` is already set by the sender) and "run the pending `smp_call_others`
function". GICv2 sends it through `GICD_SGIR`, GICv3 through `ICC_SGI1R_EL1`.

The redistributor base and stride are constants of the machine (`soc.h`), like the other device addresses.

## Figures for monitors

| File | Content |
|---|---|
| `/proc/cpus` | first line `cpus N`, then one line per online core: `cpuI busy_us idle_us`. Microseconds since boot spent in tasks and in the idle task of core I, including the stretch in progress. The load of a core over an interval is the gain of `busy_us` divided by the gain of both. |
| `/proc/uptime` | unchanged format, `uptime idle` in seconds with two decimals. `idle` is the idle time **averaged over the online cores**, so `100 - 100 * idle gain / uptime gain` is the load of the whole machine in 0-100% for any number of cores. |
| `/proc/tasks` | one row per task in the first `MAX_TASKS` slots (further threads of processes are not listed; their run time counts in their process's `RUNTIME_MS`, on all cores). After them come the idle tasks of cores 1 and up, named `idle1`, `idle2`, ..., priority 0, essential, numbered `MAX_TASKS`, `MAX_TASKS + 1`, ... (128, 129, 130). Thread slots use the same numbers; the shell's `kill` refuses 128 and up. |
| `/proc/stat`, `/proc/interrupts`, `/proc/wakeups` | per core: time and interrupts, and what woke it ([kernel/scheduler.md](scheduler.md#counting-what-wakes-the-cores)) |
| `/proc/cpuinfo` | one block per online core: `processor` (its number), `model name` (the CPU's name, `arch_cpu_name()`: from `MIDR_EL1` on ARM64, from `CPUID` on amd64), `arch`, `platform` (the machine), and `cpu MHz` where it is known |

`ps` and `top` show the same rows with their usual columns; `top` shows percent of one core per task. The bar's CPU
figure uses the averaged idle time. In C: `smp_cpu_times(cpu, &busy, &idle)`, `smp_idle_us()`, `smp_ncpus`.

## Interface

`include/smp.h` (portable):

| Name | Use |
|---|---|
| `MAX_CPUS`, `cpus[]`, `smp_ncpus`, `this_cpu()` | per-core data |
| `current_task`, `need_resched`, `irq_nesting` | the old globals, now per core |
| `kernel_lock`, `kernel_lock_task`, `kernel_unlock` | the lock; only `hal.h` and the trap code call them |
| `smp_mb()` | barrier for lock-free rings |
| `smp_init`, `smp_secondary_main`, `smp_ipi` | start-up and the interrupt between cores |
| `smp_kick(cpu)` | make a core reschedule |
| `smp_call_others(fn, arg)` | run `fn` on every other online core in its interrupt handler and wait; call with interrupts on |
| `smp_stop_others()` | for the end of a shutdown or restart: the other cores run only their idle task from then on, and the tasks they ran continue on the calling core (so a lock they hold is released and the caller can flush afterwards). Call with interrupts on. `system_shutdown()` calls it |
| `smp_halt_others()` | for a kernel fault: every other core stops dead at its next attempt to take the kernel lock. `fault_kernel()` calls it before the reset or the halt. Tested by `09_reliability` (`kpanic`) on 2 cores |
| `smp_cpu_times`, `smp_idle_us` | figures |
| `smp_mm_set(mm)`, `smp_mm_live_elsewhere(mm)`, `smp_tlb_shootdown(mm, flush, arg)` | which core has which address space loaded. ARM64 calls `smp_mm_set` in `mm_switch`; the other two have no caller (ARM64 flushes TLBs by broadcast) |

What an architecture and a machine provide is in [porting.md](../development/porting.md#several-cores).

## Testing

`smptest [seconds]` (an app, `kernel/smptest.c`) prints `smptest: PASS` or `FAIL`:

`smptest` needs 8 free task slots, from 3 cores on 3 more than twice the cores, and uses
fewer workers when the table is nearly full.

1. **Parallel**: as many busy threads as cores count while each watches its neighbour's counter between
   two looks a few hundred instructions apart. On one core the neighbour is seen moving in a few
   hundredths of a percent of the looks; on real cores in a large share. Pass: at least 2%. (The share
   depends on how much of the time the host really runs all virtual cores together.)
2. **Stress** for the given time on all cores at once: semaphore ping-pong, a counter under an rmutex
   (recursive, sometimes held across a sleep), a counter under `arch_irq_save`, heap blocks with a pattern,
   sleeps, file writes and reads, `smp_call_others`, and three threads that are killed at random moments
   while doing all of this and started again. At the end every counter must add up, the rmutex must be
   free and the file system must answer.
3. **Reaping under load** (also when an earlier part failed): one busy thread per core (no idle task runs) while threads are created and end
   at once, 40 rounds of 4. After each round no dead thread may be left after 500 ms.
4. **A full task table**: the table is filled with sleeping threads; `task_create` called with interrupts
   masked must return -1 at once, with interrupts still masked and without giving up the core; after the
   threads have ended the slots must be back within 5 s and the same call must work.
5. **A lock held among hogs**: a normal thread takes an rmutex, computes 2 ms with it and sleeps 1 ms, over and
   over, among two busy threads per core; a priority 3 thread takes the same rmutex 40 times. Pass: no wait
   longer than 10 ms (with priority inheritance the holder runs at once; without it, it waits for the hogs'
   time slices). Prints the mean and worst wait.

Results are in [Checked](#checked).

## Checked

The first full round ran on commit `b585d55` of this branch (base `464a110`), before it was moved onto the merged
base; QEMU 11.2.0 on an Apple Silicon Mac with 10 cores, TCG with GICv2, several QEMUs side by side on a busy
host (load average 10 to 60). "Smoke" below is what was repeated after the move.

| Check | 1 core | 2 cores | 4 cores |
|---|---|---|---|
| Clean build ARM64 | no error, no warning | | |
| Clean build amd64 (compiled only, not run) | no compiler warning | | |
| `smptest 10`, all four parts | PASS | PASS | PASS |
| `smptest` "parallel" share | 0.0% | 88% | 54% |
| `chello smp`, 2 / 3 / 4 at once, 8 s: wrong FP registers, wrong pages | 0, 0 | 0, 0 | 0, 0 |
| `proctest exitkill` (30 kills of a big process while it ends): rounds, pages lost | 1, none | 3, none | 2, none |
| `proctest full`, three times | pass | pass | pass |
| `poweroff` through `smp_stop_others()` | pass | pass | pass |
| `tools/proc-test.py` | 48 of 48 | 48 of 48 | 48 of 48 |
| `tools/gui-headless-test.py`, without and with `--display` | 11, 11 of 11 | 11, 11 of 11 | 11, 11 of 11 |
| `tools/sandbox-qemu-test.py` | 157 of 158, see below | 158 of 158 | 158 of 158 |
| `tools/net-test.py` | 14 of 14 | 14 of 14 | 14 of 14 |
| `tools/ssh-test.py` | 70 of 70 | 70 of 70 | 70 of 70 |
| `tools/update-test.py` | stopped before its end | 20 of 20 | stopped before its end |

Smoke, after the move onto the merged base (`b63d5b9`): that base did not compile by itself yet, so the kernel was
built in a temporary copy with stand-ins for one call in the top bar's quick controls and a few theme names in
`permd`. ARM64 clean, no warning; amd64 compiles (two linker notes). Boot to the desktop, `smptest 10`, `ps` and
`poweroff` pass on 1, 2 and 4 cores. Nothing else was run on that base.

Failures seen:

- `sandbox-qemu-test.py` on one core, once: "the user's setting survived the reboot". The test cuts the power
  2 s after `settings set`. That build did not have the clock fix, so the disk could have been switched off
  (next section), but its console was searched for that message and for a failed write of the settings file, and
  had neither. So the save had most likely not finished: on a loaded host it was measured to take 1 to 6 s to
  reach the file, and no setting was lost in 20 of 20 power cuts after that. **Not proven** for that one run, whose
  log is gone.
- `update-test.py` case h2 on one core, once, on an older base: "no answer from the disk within 15 s". See
  the next section.

Earlier measurements (older base, HVF, 1 and 2 virtual cores): the idle desktop costs the host the same (2.3%
and 2.1% of a core), and two computing jobs together got 0.96 and 1.46 times the work of one, on a host
without free cores.

### The round on the merged tree

System code of the merged main branch (`d0d5b52`), 24 December 2026; the same Mac, TCG with GICv2 unless noted, one
QEMU at a time beside those of other work (load average 5 to 90). From this round on, tests run on
2 cores only: no machine MeoOS is meant for has one core, and 4 cores passed here.

| Check | 4 cores | 2 cores |
|---|---|---|
| Boot, desktop, `ps`, `poweroff` (smoke) | 11 of 11 | 11 of 11 |
| `smptest 10`, all four parts | PASS | PASS |
| `chello smp`, 4 (3 on 2 cores) at once: FP registers, pages | 0, 0 wrong | 0, 0 wrong |
| `proctest exitkill`, twice: pages lost; `proctest full`, three times | none; pass | none; pass |
| `proc-test.py`, `gui-headless-test.py` (without and with `--display`) | 69; 11, 11; all pass | GUI 11, 11 of 11; `proc-test.py` in the merge's own tests |
| `net-test.py` | 24 of 24 | 24 of 24 |
| `net-race-test.py`, `ssh-test.py`, `update-test.py` | 18, 97, 26; all pass | `ssh`, `update` in the merge's own tests |
| `sandbox-qemu-test.py` | 167 of 171: the four of the permission question failed because the test did not sign in | the permission question alone, test corrected: 12 of 12 |
| `pty-test.py` | stopped after 45 checks, none failed | in the merge's own tests |
| `svc-test.py` | not run | 45 of 46 twice, see below; 47 of 47 with the fix |
| `alarm-test.py` | not run | 15 of 15 |
| `07_stability`, `09_reliability`, `10_power`, `12_sched` | not run | 4, 6, 7, 3; all pass |
| `08_protect` | not run | 13 of 13, one skipped, after five outdated checks were corrected |
| `tests/soak.py 5`, HVF with GICv3 | not run | pass: 55 rounds, 5 planned restarts and no other, heap +0 bytes |

`08_protect` was older than the system: `syslogd` is an essential service now, `/proc/tasks` ends with `SERIAL`, and
Task Manager marks the sorted column in its header. One check took `idle1`, listed as task 64, for an ordinary task.
The skipped test needs an image with `SANDBOX_DEMO=1`; the last part of `sandbox-qemu-test.py` covers the same.

`svc-test.py` found one defect that several cores bring out, now fixed (`kernel/init.c`): init kept how a program
ended by task number. While it was still starting other services, another core collected the dead program and gave its
number to the next one, whose end replaced the record. The first service then showed `ended` instead of its exit
status, and `restart = on-failure` started a program again that had ended well. The case `exit-each` starts six such
programs at once, again and again: 20 of 90 records were wrong before the fix, none after it. With the
fix, `08_protect`, `09_reliability` and `10_power` were run again and pass (13, 6, 7); the other suites in the table
ran before it, and it touches only that record.

The other failure, once: `demand-httpd` found httpd running before the test's request. **Not proven**, but the likely
cause is the test: it tries the port while httpd is off, that attempt hangs for 5 s, and QEMU's user network may send
it again just when httpd starts to wait. It passed in the runs after that.

### The core limit

26 December 2026, `tests/cases/40_core_limit.py` and `tools/proc-test.py`, QEMU 11.2.0 on a Mac with 10 cores:

| Check | PC, `-smp 34`, TCG | ARM64, `-smp 9`, HVF, GICv3 | ARM64, 4 cores, HVF, GICv3 |
|---|---|---|---|
| online, the log line | 32, "34 found, 32 used" | 8, "9 found, 8 used" | 4, no line |
| `/proc/cpuinfo`, `/proc/cpus` | complete | not run | complete |
| `smptest`, "parallel" | 0.2-4.5%, at least 2% in 1 of 11 runs, see below | not run | ok |
| `smptest`, stress, reaping, full table | pass, 11 of 11 runs | not run | pass |
| Task Manager with every core, with and without details; `poweroff` | pass | not run | pass |
| `tools/proc-test.py` | not run | not run | 119 of 119 |

Also on the PC (TCG): `tools/kexec-test.py` with 12 and with 32 cores, all of them online after each of two kexecs in a
row, and `tools/pc-boot-test.py` with 4 cores: no failure.

`smptest` on a machine with more cores than its host measures the host too: with emulated x86 cores its "parallel" share
(the lowest of all pairs, 0.4 s) fell from 60-88% on 4 cores to 19-74% on 8, 7-9% on 16 and 0-5% on 32, around the 2% it
asks for; measuring for 3.2 s did not change that (1.8%). So a failure of that check alone, with more cores than the
host has, says nothing about the kernel. `tests/cases/40_core_limit.py` therefore only reports the figure, with the
reason, when the machine has more cores than the host; with no more than the host the 2% stay a condition, and every
other part of `smptest` must pass on any machine. When QEMU emulates the cores one after the other
(`-accel tcg,thread=single`) the share is 0.0% also on 4 cores: ask for `thread=multi`.

### The disk that "did not answer within 15 s"

At the time of this failure the driver polled for the answer and compared `platform_time_us() - start` with
15 s in unsigned numbers. The counter behind the clock can be read lower than a moment before under QEMU
without hardware acceleration; one step back inside that wait wrapped the difference, and the limit expired at
once. Today `timer_now_us()` never goes backwards, and `drivers/vblk.c` sleeps until the device's interrupt and
counts the waits it really made (10 s, a flush 30 s) instead of elapsed time, then resets the device and tries
once more ([drivers.md](../drivers/overview.md#the-drivers)). Tried on this branch, with the polling driver, with a hook
that sets the counter 2 ms back for every second read:

- without the clamp in `timer_now_us()` the disk is switched off within 0.2 s, with exactly that message (1 and
  2 cores);
- with the clamp the same test passes on 1, 2 and 4 cores.

Steps also happen by themselves. `/proc/clock` after 400 file writes and reads and `smptest 15`: 19 steps, 64 us
at most (1 core), 3 steps, 78 us (2 cores), none (4 cores); none under HVF (1 and 2 cores). The log of the
original h2 failure was overwritten by the run after it, so the cause is reproduced but **not proven for that
one run**.

The clock keeps its highest value in one word that all cores share, raised by compare-and-swap: no lock, no
masked interrupts, usable in interrupt handlers and under the kernel lock. Cost, with one and with several
tasks doing nothing but reading the clock: under TCG 1.0 to 4.5 million reads a second alone, 1.4 to 4.5
million together; under HVF 5 to 18 million alone, 8 to 15 million together. So the shared word limits the
total (on 2 cores under TCG two tasks together got less than one alone), but at a million reads a second or
more, which the kernel never comes near. The host was busy, so the figures scatter. `guiperf` was not run.

## Stopping the other cores

Two calls, for two different situations (`include/smp.h`, `kernel/smp.c`).

`smp_stop_others()`, for a shutdown or restart on purpose:

- Must be called with interrupts on, from a task. It waits for the other cores, and they need the kernel
  lock to switch away; a caller with interrupts masked would wait for ever.
- What it does: the other cores are marked offline and sent the interrupt between cores; from then on
  `sched_pick` gives each of them only its idle task, and the task it was running becomes ready and is
  picked up by the calling core. It returns when no other core runs a task. Core 0 keeps the tick, the
  time and the device interrupts if it is one of the stopped cores.
- Nothing is frozen. A task that held an rmutex or the VFS lock on a stopped core goes on running, on the
  calling core, and releases it as usual. So the caller can take any lock afterwards without a deadlock.
- For the same reason it stops no task and no write: everything keeps running, on one core. What must not
  happen after it has to be prevented otherwise.
- Two callers at once: the first one wins, the second sleeps for good (its task lives on on the first
  caller's core). `system_shutdown()` lets only one caller through anyway.
- Not from a fault or with the kernel lock held: that is `smp_halt_others()`.

`smp_halt_others()`, for a kernel fault: callable with the kernel lock held and interrupts masked, from
the trap handler; does not wait. It sets a flag that makes `kernel_lock()` park a core for good instead
of waiting, and interrupts the other cores so that they come to it. A core parked this way keeps whatever
its task held, so nothing may be flushed afterwards; `fault_kernel()` calls it and then resets or halts.

Order in `system_shutdown()` (`kernel/power.c`): flush and sync with every core running (`settings_flush`,
`syslog_flush`, `vfs_shutdown`), then `block_shutdown()` (no new write reaches the disk, also not from the
updater, which goes around the file system; the one in progress finishes and the device's cache is flushed),
then `smp_stop_others()`, then the reset or power-off. Stopping the cores first would also work, since nothing
is frozen, but it would buy nothing: the stop does not keep tasks from writing, the two shutdown calls do. The
stop is there so that the reset is issued while one core runs.

## Not measured or not run yet

- Speed. File writes and the desktop (`tools/guiperf.py`) were never measured with several cores on a quiet host, and
  no such round is planned. One early run of 400 small writes and reads took 49 s (1 core), 52 s (2) and 142 s (4), but
  the host's load doubled in between, so it says nothing about the cores.
- `pty_spawn` with a full task table (an error, the pty stays usable, no pid recorded).
- `net-race-test.py` on 2 cores (it passed on 4), and the test runner's cases other than 07 to 10 and 12.

**Not run on several cores**, and not planned: the suites of the Rust apps. They were tested with the apps' own work:
`tests/cases/05_apps.py`, `tools/update-gui-test.py` (the Updates page), `tools/ssh-term-test.py` (ssh in the Terminal
app) and `tools/c3pkg/qemu_test.py` (Software, and with it the installer). The clock test `17_clock` passed on 1, 2 and
4 cores, but is not in this tree.

## Limits and known issues

- No affinity and no load balancing beyond "an idle core takes a ready task". A task that wakes up is
  taken by the core that handles the wake-up if that core is idle (the shortest wait), else by the idle
  core it last ran on, else by any idle core. So a single busy task that sleeps now and then (a `cat`
  waiting for the disk or the terminal) moves between cores from time to time, and a pair of tasks that
  wake each other constantly may move at every exchange. This is accepted: there are no per-core queues
  to keep it from happening, and no ready task ever waits while a core is idle.
- One task collects the dead ones, so whatever it waits for delays all of them, and a task creator that finds the
  table full gives up after 1 s. It waits for the file system lock (closing a dead task's files, which writes to
  the disk), and briefly for lwIP's core lock and for another core to let go of a task. Closing a TCP socket does
  not wait for the other side: lwIP is built without `SO_LINGER`, and its `tcp_close()` leaves unsent data and a
  FIN it has no memory for to its timers.
- Long holds of the kernel lock stall the other cores for their duration: `kprintf` (polled UART), the
  first-fit heap walk in `kmalloc` / `heap_stats` / `heap_free_owner`, `vrng_request` (polled, up to
  200 ms on a timeout), and `page_alloc` of several contiguous pages (a linear search; one page takes
  constant time).
- The watchdog supervisor `wdtd` proves that *some* core still schedules low-priority tasks. One core stuck
  in a high-priority loop no longer starves it; the 3 s diagnostic reports that case when tasks wait.
- Console output of several tasks and of `kprintf` mixes in pieces of up to 64 characters (one write of
  the console tty); a line written in several pieces can have another line in its middle.
- Known and not fixed (they exist on one core too; several cores make them more likely): static buffers shared by
  commands (`find`, `du`, `ls -l` owner cache, `ip4addr_ntoa`); a file descriptor opened by a thread of a kernel
  app (`thread_start`) is closed when that thread is reaped although its app may still use it (threads of
  processes are not affected); `net/firewall.c` walks lwIP's connection list
  without the core lock (an undercount).
- A fault inside an interrupt handler or in an idle task still resets the machine. The other cores are
  halted first (`smp_halt_others`); on QEMU the reset itself (PSCI) takes all cores down.

## How many cores

| | ARM64 | PC |
|---|---|---|
| `MAX_CPUS` | 8 (`include/smp.h`) | 32 (`soc/qemu-pc/soc.mk`) |
| Why | the most a GICv2 can address (`gic.c` asserts it) | a mask of cores (`cpumask_t`) is one 32-bit word |

Hyper-threads count as cores, so 32 is 16 cores with two threads each. A machine with more runs on the first ones,
and one line in the log says how many were found, how many are used and why the others are not:

    [smp] 34 processors found, 32 used: 2 over the limit of 32, 0 with an APIC ID above 254 and no x2APIC

On ARM64 the line ends after the limit. No line: every core is used. An APIC ID above 254 can be reached only in x2APIC
mode; the kernel uses that mode when the firmware has switched it on, and does not switch by itself.

Every core a kernel could have costs memory, present or not: about 20 KB on the PC (two stacks of
8 KB, a fault stack of 4 KB, descriptors, the idle task) and 16 KB on ARM64. The sum is 647 KB for 32 on the PC and 116 KB
for 8 on ARM64 (the per-core symbols of `c3os.elf`).

The one kernel lock and the one run queue are the same for any number of cores. With many of them the limits are that
lock (every trap from code with interrupts on, the scheduler, the heap and the page pool take it), the shared run queue,
and TLB shootdown, which waits for every core that has the address space loaded while the caller holds the lock. How
speed grows with the number of cores has not been measured.

## Processes on several cores

User processes (`proc/`, `arch/arm64/mmu.c`, `el0_sync` in `start.S`) run on every core. The table is what
makes that correct on `main`.

| Part | With several cores |
|---|---|
| `arch.h` and `hal.h` | `arch_irq_mask/unmask/on` are the raw `DAIF` operations; `arch_irq_save/restore/enable` in `hal.h` add the lock |
| `trap_entry` (`start.S`) | the task comes from `TPIDR_EL1`, the stack from `task->cpu->irq_stack_top`; the frame has an `SP_EL0` slot. An interrupt from EL0 uses the same code and takes the lock by the same test (the saved `SPSR` of EL0 has I clear) |
| `el0_sync` (`start.S`) | saves the frame on the task's own kernel stack (16 KB, `PROC_KSTACK`), enables interrupts, calls `el0_sync_handler`, masks and returns. Between the exception and the enable, and between the mask and `eret`, the core has interrupts masked without holding the lock, but touches only the task's own stack and registers. The handler runs with interrupts on and no lock, so it may block and be resumed by another core. An interrupt inside it goes through `trap_entry` and takes the lock; a reschedule request is acted on there |
| `user_run`, `user_return`, `arch_user_start` | entry to user mode masks with a raw `daifset` before `eret` (same argument). `user_return` does not change the mask: it is called with interrupts on |
| `trap_handler`: `switch_user_state(prev, next)` after `sched_pick` | runs masked, under the lock, on the core that switches: thread pointer (`TPIDR_EL0`), FP registers, `mm_switch`, which calls `smp_mm_set` |
| FP/SIMD registers | switched eagerly: those of the thread that leaves the core are saved and those of the one that gets it restored at once (`fp_save` / `fp_restore` in `start.S`), so nothing is left behind on a core. `CPACR_EL1.FPEN` is "no trap" on every core; the kernel builds with `-mgeneral-regs-only` |
| TLB flushes (`mmu.c`) | broadcast forms: write the entry, `dsb ishst`, `tlbi vale1is` / `aside1is`, `dsb ish`, `isb`; a new valid entry is followed by `dsb ishst`, `isb`. After `mm_unmap`, `mm_protect` and `mm_destroy` no core can use the old translation. A process leaves entries with its ASID in the TLB of every core it ran on |
| ASID | one per address space (`struct pmem`), 1 to 255 from a map in `mmu.c`, shared by the threads that run in it; kernel tasks and idle tasks run on the kernel table `l1_table`, ASID 0 (`mm_switch(NULL)`) |
| `mmu_init`, `mmu_enable` | the boot core builds the tables; every core enables the MMU with the same `TCR` and `l1_table` |
| `proc_destroy` from `task_reap` (any task, any core) | `task_reap` waits until no core runs the task, and a core that switches away from a process loads another table, so no core has the address space loaded when it is destroyed |
| `proc/page.c` | `page_alloc` takes one page from a free list in constant time; several contiguous pages are searched linearly with the lock held |
| `sched.c` | essential tasks (`TF_ESSENTIAL`) and postponed kills are the same code on every core. Idle tasks have priority 0 and are outside `tasks[]` |

Threads and futexes: [syscall-design.md](syscall-design.md#threads). ARM64 needs no TLB shootdown by interrupt
(`smp_tlb_shootdown`).

## Hooks an architecture provides

The ARM64 column has been run. The x86_64 column is the `amd64` port (`arch/x86_64`, `soc/qemu-pc`), run in
QEMU with up to 32 cores and on one real PC with 12 threads ([amd64](#amd64)).
Names in the first column are the interface in `arch.h` /
`hal.h`.

| Hook | ARM64 (built) | x86_64 |
|---|---|---|
| `arch_irq_mask`, `arch_irq_unmask`, `arch_irq_on`, `arch_irq_flags_on`, `arch_irq_enabled` | `arch/arm64/arch.h`: `DAIF`, I bit | `arch/x86_64/arch.h`, `RFLAGS.IF` (0x200); `hal.h` adds the lock |
| `arch_current_task`, `arch_set_current_task` | task pointer in `TPIDR_EL1`; one `mrs` | `%gs:0`, the first word of the core's `struct x86_cpu` (`x86_cpus[]`); `swapgs` on the way in from and out to ring 3 |
| the core of a task | `current_task->cpu` (`this_cpu()`), set by `sched_pick` | the same code; never keep a per-core pointer across a point where interrupts are on |
| per-core interrupt stack | `trap_entry` in `start.S`: `task->cpu->irq_stack_top` | `trap_common` loads `%gs:24`; a TSS and a table of descriptors per core (`rsp0`, IST 1 for faults); the `syscall` entry takes its stack from `%gs:8` |
| lock on trap entry and exit | `trap_handler` in `trap.c`: `kernel_lock()` if the saved `SPSR` has I clear, `kernel_unlock()` at the end if the frame being resumed has I clear | the same two tests on the saved `RFLAGS.IF` in `arch/x86_64/trap.c`; `VEC_TLB` and `VEC_PARK` are served before the lock |
| `arch_cpu_relax` | `yield` | `pause` |
| `arch_secondary_entry` | `start.S`: EL drop, `CPACR`, `VBAR`, `mmu_enable` (shared tables), `TPIDR_EL1`, stack, `smp_secondary_main` | `ap_trampoline` and `ap_start64` (`start.S`), then `x86_ap_main()` (`arch.c`) |
| `platform_cpu_count`, `platform_cpu_start` | `soc/qemu-virt/platform.c`: device tree, PSCI `CPU_ON` | `soc/qemu-pc/smp.c`: the ACPI MADT; INIT then SIPI |
| `platform_cpu_init` | `gic_cpu_init()` in `gic.c` | `lapic_secondary_init()` in `lapic.c` |
| `platform_cpu_tick` | `timer_enable()`: the core's virtual timer | the core's local APIC timer (`lapic_secondary_tick()`) |
| `platform_timer_sleep` | `timer_oneshot()`: an absolute compare value | `lapic_oneshot()`; without a local APIC the PIT keeps ticking |
| `platform_ipi`, `smp_ipi` | `gic_send_ipi()`: SGI 0; `platform_irq` calls `smp_ipi()` | the local APIC's ICR, vector `VEC_IPI`; `platform_irq` calls `smp_ipi()` |
| device interrupts to core 0 | GIC: SPIs target core 0 | the 8259 delivers to the boot core only, and MSI is addressed to its local APIC. **Planned:** an I/O APIC must route to core 0 as well |
| TLB shootdown | broadcast `tlbi ...is` (see the table above) | its own vector and request ([below](#tlb-shootdown)) |
| FP/SIMD state of user threads | not used in the kernel (`-mgeneral-regs-only`) | `XSAVE` or `FXSAVE` at the switch, on the core that switches (`user.c`) |

Model facts the process code on any architecture can rely on, as the code on this branch has them:

- The address-space switch runs inside `sched_pick` or right after it on the trap path: interrupts are
  masked and the kernel lock is held. It must neither take nor release the lock.
- Entry through `trap_entry` from a context with interrupts on (an interrupt, a fault in kernel code, `svc` from a
  kernel task) takes the lock before anything else in C; the return to a context with interrupts on releases it as the
  last thing in C (`trap_handler`). Between the two the handler runs with interrupts masked and the lock held.
- A system call or user fault body may block, so it does not run like an interrupt handler: it runs on
  the task's own kernel stack with interrupts on and without the lock (ARM64: `el0_sync`, which never
  takes the lock; see the table above). Only the entry and exit stubs run masked, and they touch
  nothing shared. An architecture whose entry stub does take the lock first releases it with
  `arch_irq_enable()` before the body and takes it again with `arch_irq_save()` after it.
- Code that can block must run on a stack that belongs to the task, not on the per-core interrupt stack:
  a blocked task is resumed by whichever core picks it, and each core reuses its interrupt stack from the
  top at every trap.
- `smp_call_others` waits for completion and is called with interrupts on. Two cores may call it at the
  same time: one goes first, the other keeps its interrupts on while it waits for its turn and while it
  waits for completion, so it runs the first caller's function when asked. The function runs in the
  target's interrupt handler with the lock held.

## amd64

A PC started by UEFI: `soc/qemu-pc/smp.c` takes the processors from the ACPI MADT (enabled entries, checksums
verified), and `smp_init()` starts them as on ARM64, at most `MAX_CPUS` (32) in all. Run in QEMU
([The core limit](#the-core-limit)). On one real PC (i5-11400) all 12 threads started (2026-12-26); no other machine
has been tried.

- **The start page.** A free page of conventional memory below 1 MB, which neither the heap nor the page pool
  use. `ap_trampoline` (`arch/x86_64/start.S`) is copied there; while a core starts, the page is mapped at its
  own address read-only and executable, and writable only through the direct map, without execute.
- **INIT and SIPI** go to one APIC ID at a time, never to all, with bounded waits. A core that does not arrive is
  sent INIT again and left out; a line in the log says so.
- **Per core**: a table of descriptors and a TSS (`x86_ap_main()`), a stack for traps and one for faults, the
  `struct x86_cpu` behind `GS`, `CR0`, `CR4`, `EFER` and the PAT as on the first core, the `syscall` and FPU
  setup, and its own local APIC with its timer. MTRRs are not written; a different default type is only logged, by the boot core: a core being started
  must not wait for the kernel lock, which the boot core holds until the start is over. A byte in the start page
  records how far a core has got, and is printed for one that does not arrive.
- **Interrupts.** Devices stay on the first core. Between cores there is one vector, `VEC_IPI`, for `smp_ipi()`.

### TLB shootdown

`tlb_shootdown()` (`mmu_user.c`) is called with interrupts on or off and with locks held, so it cannot use
`smp_call_others()`: the other core would have to take the kernel lock, which the caller may hold. It has a path
of its own (`arch/x86_64/tlb.c`): a request (a range of at most 32 pages, else everything that is not global), a
counter per core, and the vector `VEC_TLB`, whose handler takes no lock.

**Why every core asked answers.** The caller holds the one kernel lock while it waits. Any other core is then in
one of these states:

| The other core | How it gets the request |
|---|---|
| in a program, interrupts on | takes `VEC_TLB` |
| in a kernel task with interrupts on, or halted in its idle loop | takes `VEC_TLB` |
| has interrupts off and waits for the kernel lock (including the entry of any trap) | `kernel_lock()` calls `arch_spin_poll()` on every turn |
| has interrupts off without wanting the lock | only a few instructions long (`smp_in_irq()`, the entry stubs): it goes on and takes the vector |

So **the kernel lock's spin is the only wait with interrupts off that another core can sit in; a new one has to
call `arch_spin_poll()`** too. A core that does not answer within five seconds is a panic (`kpanic_arm()` first, so that it is one also in a system call): going on would leave freed
memory mapped.

**One round per call.** `mm_unmap()` first takes every page of the range out of use (the entry keeps the page),
makes one round, and only then frees them; `mm_protect_range()` changes all entries and then makes one round.
The local flush and the round are one section with interrupts off, so the task cannot change cores in between.
Above 32 pages the flush is a load of `CR3`, which is enough for user pages; none of them is global, and no global
(kernel) page is ever unmapped or restricted once other cores run.
`mm_destroy()` needs none: no core has the address space loaded. The kernel's own mappings are only added while
other cores run, never removed or restricted.

### Code written by one core and run by another

`mm_sync_code()` and `mm_sync_pages()` make one round of the same kind: the other cores take an interrupt, and
its return is a serialising instruction, which a return by `sysret` is not. A core that switches to the address
space later loads `CR3`, which serialises too.

### `vfork`

The hand-over needs nothing of its own here: an address space is loaded at every switch to one of its threads
and left at every switch to a task without it (kernel and idle tasks load the kernel's tables), and
`smp_mm_set()` records it under the kernel lock. No core keeps one loaded lazily, so `mm_destroy()`'s rule holds.
Checked by reading only.

### Drivers on several cores

Read for this port; nothing was run.

| Shared data | What protects it |
|---|---|
| USB: controllers, rings, device table, mass storage, hub state | the USB lock (`usb_lock()`, an rmutex): the usb task and every block read and write take it |
| USB: keyboard count; `hub_event`, `root.shut` | atomic; single `volatile` flags |
| USB: xHCI interrupt handler | runs under the kernel lock, only acknowledges and wakes the usb task; the event ring is read by tasks |
| log file on the stick (`usb_log.c`) | the USB lock; the boot log area it reads is written under the kernel lock and made to be read without one |
| e1000e: transmit ring (`tx_next`) | `send` is never called for two frames at once (`netdev.h`): lwIP's core lock |
| e1000e: receive ring, link state | the driver's task alone |
| e1000e: `irq_seen`, `link_tune_pending` | single flags, no lock |
| e1000e: diagnostic counters and frame log | **no lock**: sending and receiving may count at once; diagnostics only |
| virtio-blk (QEMU) | its rmutex |
| PCI configuration ports, shared INTx table, boot console, kernel log | `arch_irq_save()` |
| PCI command register (`pci.c`) | **no lock**: one driver per function |

### Stopping for good

`poweroff`, `reboot` and `kexec` move the shutdown task to the boot core (`task_to_boot_core()`), take the others
out of work (`smp_stop_others()`), then `platform_cpus_park()`: each confirms from a handler that takes no lock,
halts with interrupts off and is sent INIT; the boot core never is. `kexec` also asks every core for an answer
(`platform_cpus_answer()`) right after the confirmation, while the system can still go on, and refuses there. A
core that stops answering after that: a kexec does not jump but restarts through the firmware (the disks are
closed by then); power-off and restart go on and log it. A panic only halts the others (`smp_halt_others()`)
before its reset.
