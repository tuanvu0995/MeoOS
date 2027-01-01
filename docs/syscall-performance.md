# Performance of the Linux system calls

How the cost of the calls that Linux programs make is measured on MeoOS, what counts as too slow, and where the
code suggests the time may go. **No figures have been taken yet.** Line numbers are those of branch `main`
at commit `95bc1c0`.

## Running it

```sh
tools/syscall-bench.py --linux-image <ubuntu-arm64-cloud-image.img>    # both systems, 1 and 2 cores
tools/syscall-bench.py --only meoos --quick futex                       # one system, one family
```

`tools/syscall-bench/` is one static-PIE ARM64 program with no code of MeoOS in it; the same file runs on both
systems and prints one line per case. `--list` names the cases. A case whose setup is refused prints
`status=unsupported` with the error number.

## Method

* **Yardstick:** Linux (Ubuntu 24.04 cloud image) in a machine of the same shape on the same host: QEMU with HVF,
  `virt` with GICv3, the same cores and RAM. MeoOS is measured under HVF too, not under the emulation (TCG) the
  tests use.
* **Time:** the virtual counter `CNTVCT_EL0`, read by the program itself. Its step is about 42 ns on Apple
  silicon, so short calls are timed in batches. `CLOCK_MONOTONIC` of MeoOS has a step of 1 us and is a system call;
  Linux programs normally read it through the vDSO, which MeoOS does not have. The `clock_gettime` case makes the
  system call on both.
* **Samples:** a tenth as warm-up, then up to 500 (50 with `--quick`; wake-up cases ten times as many), at most
  3 s a case. Reported: median, p99 and best. For batched cases p99 is that of the batch means.
* **A wake-up** (`*_wake*`) is half a round trip between two threads that wake each other: from the signal of one
  to the other running. A case whose sleeping threads cannot be made reports `status=unsupported`.
* **Order:** the crowded cases run from few threads to many, and each case ends its threads before the next.

## What is measured, most important first

The order follows what the programs MeoOS wants to run do most: the WebKit browser engine, Node and Python. It is a
judgement from how they are built (event loops on futex and `poll`/`epoll`, processes that talk over sockets and
shared memory, a JavaScript engine that changes page rights, imports that look up and read many files), **not from a
trace** of them; system call traces of the three would replace it.

| Order | Cases | Unit | Scaling looked at |
|---|---|---|---|
| 0 | `getpid`, `clock_gettime`, `sched_yield` | ns/call | the price of entering the kernel |
| 1 | `futex_wake_none`, `futex_wait_changed`, `futex_pingpong`, `nanosleep_100us` | ns | 1 and 2 cores |
| 2 | `unix_roundtrip_64`, `unix_seqpacket_roundtrip_64`, `unix_pingpong_64`, `unix_pass_fd`, `unix_stream_mb_s` | ns, MB/s | 1 and 2 cores |
| 3 | `eventfd_write_read`, `ppoll_ready_1`/`_24`, `epoll_wait_ready_1`/`_24` | ns/call | 1 and 24 descriptors; `*_256_threads` |
| 3 | `eventfd_wake`, `ppoll_wake`, `epoll_wake` | ns/wake | 10, 100 and 500 threads asleep on a futex; 500 asleep in `ppoll`, and 10 and 100 for `eventfd_wake` |
| 4 | `page_fault`, `mmap_*`, `mprotect_*`, `reserve_*` | ns | 1000 mappings; 1 GB and 16 GB ranges; a second thread on another core |
| 5 | `memfd_map_1m` | ns | |
| 6 | `pipe_pingpong`, `pipe_mb_s` | ns, MB/s | |
| 7 | `open_close`, `stat`, `fstat`, `pread_4k`, `pwrite_4k`, `write_fsync_4k`, `file_read_mb_s` | ns, MB/s | |
| 8 | `thread_create_join`, `fork_exit_wait`, `fork_exec_wait` | ns | |

The process cases use Linux's calls, which MeoOS has (`fork`, `vfork`, `execve`), and its own programs start with
`C3_spawn`. `mmap_file_64k` is refused too: there are no file mappings. The file cases write into the program's
own data folder (`C3_APPDATA`) where the system names one, else into `/tmp` (`--dir` chooses another).

## Too slow

A case is too slow when any of these holds:

* its median is more than **2 times** that of Linux, or its p99 more than 5 times;
* its cost grows with something it should not depend on: `*_threads` and `*_pollers` against the same case alone,
  `mmap_munmap_1000_maps` against `mmap_munmap_64k`, a reservation against its size.

Too slow cases are taken in the order of the table above, weighted by the ratio. Each fix is one commit that
states the figures before and after.

## Known from the code

Confirmed by reading, the cost of each not yet measured.

* **AF_UNIX** (confirmed by the owner of the socket code): see cause 3 below.
* **Waiting:** `kernel/poll.c` keeps the tasks that watch each of its 64 bits, so beginning, ending and notifying a
  wait cost by the number of waiters. Until that change each of them walked every task slot with the kernel lock
  held; the `*_wake*` and `*_256_threads` cases compare the two.
* Futex waits and task switches do **not** walk the task table any more (commit `575d7d0`: ready, waiting and
  timed tasks are in lists). Creating a thread and collecting dead tasks still do (`kernel/sched.c:367`, `:974`),
  which `thread_create_join` includes.

## Causes of the largest gaps

Read from the code of `main` at `95bc1c0`; nothing below was profiled. The sizes of the gaps come from one
quick run on a loaded host, so they only rank the work and are **not results**. Owners: the thread that changes the
files (processes and memory, sockets, SenFS, drivers, or this work).

### 1. File read and write (reads and writes about 100 times Linux, without `fsync`)

`pread_4k` reads the same block of a 4 KB file again and again, `pwrite_4k` overwrites it, neither calls `fsync`;
`write_fsync_4k` does, and is about 5 times Linux (both then wait for the disk). `file_read_mb_s` reads 4 MB in
64 KB calls. Linux serves all but the `fsync` case from its page cache.

| Cause | Where | Confidence | Expected gain | Size | Owner |
|---|---|---|---|---|---|
| **No cache of file data anywhere.** The VFS and the driver pass every call through; SenFS keeps only tree nodes. Every read of a block is a request to the disk, with the caller asleep until the interrupt | `senfs/src/file.c:105`, `fs/senfs_drv.c:489`, `senfs/src/cache.c` | high | reads: from a disk round trip to a copy, 10 times and more | large | memory (shared page cache) with SenFS |
| Every write is one synchronous disk request to a newly allocated block, plus the updates of four trees (mapping, reference, checksum, inode). Linux only dirties a page | `senfs/src/file.c:231` | high | writes: similar, but only with write-back | large | SenFS |
| CRC32C on every block read and written. Done: the processor's instructions on ARM64 and x86-64, tables (eight bytes a step) elsewhere | `senfs/src/crc32c.c` | measured on the host: 4 to 5 times the tables | none left here | done | SenFS |
| One disk request at a time, under one lock, and the file system lock is held while it waits: threads reading files queue | `drivers/vblk.c:111`, `fs/vfs.c:31` | high | only with several readers | medium | drivers, VFS |

A user buffer that crosses a page (the benchmark's does) is also gathered through freshly allocated pages
(`proc/syscall.c:254`): a small part of the whole.

**What the file path needs from the shared page cache** (one design, made with file mappings; this is a list of
needs, not a second design):

* a hit is served from memory with no disk request and no checksum; a block is verified when it is filled;
* pages are found by file and offset, and are the same pages that a file mapping shows;
* truncate, unlink, clone and a failed write drop or update the pages concerned;
* first step, **write-through**: a write updates the cached page and goes to the disk as today. Reads gain, and
  nothing about durability changes;
* write-back only as a later step, with SenFS: every dirty data page must be on the disk **before** the commit that
  would reference it, so that a later operation still never survives without the earlier ones, `fsync` and `sync`
  included. This needs a hook in SenFS before its commit, and a bound on dirty data.

### 2. Open and close (`open_close` 3 to 20 times Linux; it varied between runs)

| Cause | Where | Confidence | Expected gain | Size | Owner |
|---|---|---|---|---|---|
| The path is walked three times from the root (`vfs_stat` in the system call, `fsd_stat` in the VFS, `lookup_attr` in the driver), each step a tree lookup | `proc/syscall.c:157`, `fs/vfs.c:352`, `fs/senfs_drv.c:341`, `:489` | high | up to 2 to 3 times | medium (a name lookup that returns what it found) | VFS, with the SenFS driver |
| A handle per open comes from the first-fit heap | `fs/senfs_drv.c:413`, `kernel/heap.c:38` | medium | part of the rest | small (a fixed table) | SenFS driver |
| The run-to-run spread is **not explained** by reading; a commit of the flush task holding the lock is one guess | `fs/vfs.c` | low | | | measure first |

A directory name cache would help the lookups of `stat` as well (Python imports); it belongs with the VFS.

### 3. AF_UNIX transfer (`unix_stream_mb_s` about 12 times Linux; round trips are close)

| Cause | Where | Confidence | Expected gain | Size | Owner |
|---|---|---|---|---|---|
| `read()` of a socket returns after the first page of the caller's buffer, and `write()` sends one message per page: a socket has no `more` operation as pipes have, so 64 KB costs 16 and more calls on each side | `proc/syscall.c:254`, `net/net_syscalls.c:98` | high | several times | small to medium | sockets |
| The receive copy is a byte loop with the socket lock held (the built object has `ldrb`/`strb`, no `memcpy`) | `proc/unix_core.c:92` | high | several times on the copy | one line | sockets |
| One allocation from the first-fit heap per message; `sendmsg`/`recvmsg` copy the data 4 times | `proc/unix.c:144`, `proc/sockmsg.c` | high | less than the above | medium | sockets |
| Messages of at most 16 KB and 64 KB queued: the two sides switch often | `proc/unix.c:36`, `proc/unix_core.h` | medium | some | small | sockets |

### 4. `mprotect` from writable to executable (about 10 times Linux; other rights changes are not slow)

| Cause | Where | Confidence | Expected gain | Size | Owner |
|---|---|---|---|---|---|
| For **each page** made executable: the data cache is cleaned and then **all** instruction caches of all cores are invalidated (`ic ialluis`), with barriers: 16 times for 64 KB | `arch/arm64/mmu.c:99`, `:160` | high | most of the gap: one invalidation per range | small | processes |
| Each page also has its own TLB invalidation and two barriers | `arch/arm64/mmu.c` (`tlb_flush_page()`) | medium | some | small | processes |

Linux does not repeat this on every change: a JavaScript engine cleans the caches itself for the code it writes.
`mmu_enable` (`arch/arm64/start.S:123`) does not set `SCTLR_EL1.UCI`/`UCT`/`DZE`, so from the code these
instructions would trap in a program. **Not verified**, and more than a matter of speed: the processes owner should
check it. Any cheaper rule must keep that code written at run time is never run stale.

### 5. A 100 us sleep takes 1.5 ms

| Cause | Where | Confidence | Expected gain | Size | Owner |
|---|---|---|---|---|---|
| The clock that wakes sleepers is a **periodic** 1 kHz tick. The time is rounded up to 1 ms, the first tick comes within 1 ms and is too early for "at least 1 ms", so the task sleeps one tick more: 1 to 2 ms, 1.5 on average | `proc/syscall.c:913`, `:903`, `kernel/sched.c:583`, `soc/qemu-virt/gic.c:131` | high | to the order of 100 us or less | medium: deadlines in microseconds and the timer of core 0 set for the earliest one | processes (scheduler) |

The timeouts of `futex`, `ppoll` and `epoll_pwait` are rounded to milliseconds the same way (`proc/futex.c:107`).

## Decided with the owners

* **Instruction cache (cause 4):** the process thread checks whether a program may clean the caches itself, enables
  it with a test if it may not, and takes the change to one invalidation per range in `mprotect`.
* **File data (cause 1):** there will be **one** page cache, in two stages. Stage one: mapped files fill it, and
  `read` and `write` stay consistent with it. Stage two: ordinary `read` and `write` fill it too, and clean pages are
  taken back under memory pressure. The 4 KB read and write figures of this document are the "before" of stage two.
  Dirty data must reach SenFS before `fsync`, `sync` and the commit every 5 s.
* **Precise sleeps (cause 5):** done, see [kernel/scheduler.md](kernel/scheduler.md#precision). The design below is
  what was built, without the slack: no two deadlines have been seen close enough to need it.

## Precise short sleeps

**Done** (the design as it was planned).

* A sleeper's deadline is kept in microseconds of the counter, not in ticks. `nanosleep`, `futex`, `ppoll` and
  `epoll_pwait` pass it on unrounded; the millisecond calls of the kernel stay and are turned into a deadline.
* Core 0 sets its timer (`CNTV_CVAL_EL0`) to the earlier of the next tick and the earliest deadline, and sets it
  again after each interrupt. Time slices and `ticks` work as today. (Since this was written an idle core 0 has no
  periodic tick: [kernel/scheduler.md](kernel/scheduler.md#the-tick).)
* A core that adds a deadline earlier than the one set sends core 0 an interrupt, which sets the timer anew.
* Deadlines that lie within a small slack (50 us, as Linux has by default) are served by one interrupt. A sleeper
  is never woken before its own deadline.
* The list of timed sleepers is walked when a deadline is due, as today. With many short sleeps at once that walk
  grows with their number: keep the list ordered by deadline if the figures show it.
* Check with `nanosleep_100us` and with timeouts of each of the calls: never early, and late by no more than the
  slack and one wake-up.

## Suspects from reading the code

**Unmeasured guesses**, to be confirmed or struck out by the figures.

| Suspect | Where | Cases it would show in |
|---|---|---|
| A process with threads pays an rmutex for every page copied to or from it; taking and releasing it takes the one kernel lock several times | `include/proc.h:142`, `kernel/ksync.c:98` | every call with a pointer, in the threaded cases |
| One kernel lock for scheduler, heap, page pool, futex, pipes: two cores wait for each other | `include/smp.h`, `kernel/smp.c:15` | ping-pong and stream cases with 2 cores |
| `memcpy` falls back to bytes when source and destination differ in alignment; `memset` stores 4 bytes at a time | `sdk/lib/string.c:21`, `:8` | `*_mb_s`, `page_fault` |
| One `tlbi` broadcast and two barriers per page unmapped or changed, instead of one for the range | `arch/arm64/mmu.c` (`tlb_flush_page()`) | `mprotect_*`, `mmap_touch_munmap_64k` |
| `sem_post()` yields at once to a waiter of equal priority: with a lock this can force two switches per use | `kernel/sched.c:1116` | ping-pong cases |
| Waking an idle core is an interrupt to a core in `wfi`, which leaves the virtual machine | `kernel/sched.c:124` | ping-pong cases with 2 cores |
| Pipe data is copied with the kernel lock held | `kernel/pipe.c:88` | `pipe_mb_s`, other core's latency |
| Programs are read and copied whole at start: no demand paging, no shared text | `proc/exec.c:157` | start of large programs (not measured by this tool) |
