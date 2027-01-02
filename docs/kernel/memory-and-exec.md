# Memory, and loading a program

Where memory comes from, what a process sees, what happens on a page fault, and how an ELF file becomes a running
program. It describes ARM64; what differs on amd64 is in
[arch-porting.md](../development/arch-porting.md#user-processes).

**Covers:** `kernel/heap.c`, `proc/page.c`, `arch/arm64/mmu.c` (and `mmu_init` in `start.S`), `proc/umem.c`,
the memory calls in `proc/syscall.c`, `proc/memfd.c`, `proc/filemap.c`, `fs/pagecache.c`, `proc/exec.c`, `tools/mksysimg.py`. Change this page
together with those files.

## Physical memory

```mermaid
flowchart LR
    img["Kernel image<br/>code, read-only data, system apps,<br/>fonts, data, bss"]
    heap["Kernel heap<br/>16 MB, kmalloc<br/>kernel/heap.c"]
    pool["Page pool<br/>all RAM above, 4 KB pages<br/>proc/page.c"]
    img --- heap --- pool
```

`soc/qemu-virt/link.ld` links the image at `0x40200000`. `platform_ram` takes the size of RAM from the device
tree; what lies above the 4 GB address is reached through the upper half
([arch-porting.md](../development/arch-porting.md)). What follows the image is split: `KERNEL_HEAP_BYTES` for the heap
(`platform_ram()`), the rest for the pool (`platform_ram_pool()`). A machine too small for both has no pool, and
then no process can start. On amd64 the heap is 64 to 128 MB and the pool is all other RAM, in as many ranges as
the firmware's map has, however large ([arch-porting.md](../development/arch-porting.md)).

**Heap.** `kmalloc_owner` walks one list of blocks and takes the first free one that is large enough, joining
free neighbours on the way. A block has a header with size, owner and a magic number. Interrupts are off for the
whole call. `kmalloc` records the calling task as owner (for a thread, its app). `heap_free_owner` releases
everything of a task when it is reaped (`kernel/sched.c`). `OWNER_KERNEL` blocks live until `kfree`.

**Page pool.** Every page has a reference count. `page_alloc(n)` returns `n` contiguous zeroed pages, `page_ref`
adds a user, `page_free` removes one.
`page_low_wait` is for the task that writes dirty file pages out (write-back): it sleeps until an allocation leaves
less than the programs' reserve plus the dirty limit free, or its time is over. The flush task (`fs/vfs.c`) waits with it between two rounds.

The pool is up to 62 ranges of RAM (more: the largest are taken, and the log says how much is left out). Each
range starts with its own bookkeeping: 2 bytes and 2 bits per page, a count of free pages per block of 2 MB, and a
pointer per page for the page cache (written only for pages it holds).
Holes between ranges cost nothing. A page's number is its range and its place in the range, so there is no limit
on the total short of the 32-bit page and KB counts (4 TB of KB); a range above 256 GB is split.

| RAM | Bookkeeping | cleared at boot |
|---|---|---|
| 2 GB | about 5 MB | 1 MB |
| 8 GB | 21 MB | 5 MB |
| 32 GB | 84 MB | 18 MB |
| 128 GB | 336 MB | 72 MB |

Boot writes to the bookkeeping only, never to the pages. One page is taken from a list of freed pages (the links
are in the pages and are checked, damage stops the kernel) or from the never-used end of a range, the highest
range first. No driver needs low pages (a device gets 64-bit addresses, or heap memory below 4 GB), so memory
above 4 GB is used as soon as there is any. Several contiguous pages, used for window surfaces, thread stacks and
some buffers, are found by searching the counts, from where the last such run ended: a full block is skipped, a
free one is counted at once, and the kernel lock is dropped after every block, so a long search keeps no other
core waiting. What was found is checked again under the lock before it is taken. Process memory, page tables,
thread stacks, pipe buffers, memfd pages and cached file pages come from here.

A cache may mark a page it holds (`page_set_cache`). While the cache is its only user the page counts as free,
in `PagesFree` too, and when the pool runs short `page_alloc` asks the cache for it back
(`page_set_reclaim`). So memory in use by the cache of mapped files is never missing to anybody else.

## Address spaces

RAM below 4 GB is identity mapped from 1 GB (`mmu_init`). Devices (the first GB of physical addresses) and RAM from
4 GB up are in the upper half (`TTBR1`), the same in every address space; the first GB of addresses belongs to
each process (its low window, [syscall-design.md](syscall-design.md#programs-of-other-toolchains)). Code and read-only data are read-only,
everything else is never executable (`PXN`) ([immutable.md](../system/immutable.md)). PAN is on where
the CPU has it.

Each process has its own first-level table (`mm_create` in `arch/arm64/mmu.c`). Its first four entries are
copies of the kernel's, without user access, so a system call switches no tables. User pages are above 4 GB, in
three levels of 4 KB pages, tagged with the address space's ASID, never executable for the kernel, and never both
writable and executable. `mm_map`, `mm_unmap` and `mm_protect_range` change them and flush the TLB of all cores.
`mm_switch` loads `TTBR0_EL1`. `mm_destroy` frees the tables and drops every page not marked `MM_KEEP`.

Where the program, heap, stack, fonts, system page and `mmap` area are:
[syscall-design.md](syscall-design.md#address-space-of-a-process-arm64).

## A process's memory

What goes with an address space is one struct, `struct pmem` (`include/proc.h`), that a process points at
(`p->mem`): the page tables and their counters, the lock, the ranges, the heap's end and the limit `mem_max`. It
has a reference count (`pmem_new`, `pmem_get`, `pmem_put` in `proc/umem.c`): the last process that lets go of
it destroys it. Today every process has its own; two on one (a `vfork` child) and a second one filled beside the
first (`execve`) are what it is split off for (**Planned**). `proc_mem_set` moves a process to another one.
`/proc/procs` counts the pages once, in the line of the process it was made for.

Each `pmem` has an ASID of its own from a map of 255 (`asid_take` in `arch/arm64/mmu.c`), given back after the
TLB of all cores is flushed. With at most `MAX_TASKS` processes and two address spaces each they do not run out;
if they did, `pmem_new` would fail as for no memory. This is what holds `MAX_TASKS` to 128
(a static assert in `arch/arm64/mmu.c`).

## Scripts

A file that starts with `#!` and has the execute bit is a program: the loader (`open_script()` in `proc/exec.c`)
loads the interpreter named on that line, resolved as any path is, with the arguments `interpreter [argument]
script-path` followed by the caller's from the second on. The argument is the rest of the line as one word. The
line may be at most 255 bytes (`SHEBANG_MAX`, `-ENOEXEC`). One level only: the interpreter must be an ELF
program. A script under `/data`, and an interpreter under `/system` or `/data`, are refused.

`/bin` holds no files (it lists the shell's commands), so a line that names `/bin/<name>`, such as `#!/bin/sh`,
runs `/usr/bin/<name>` when that file exists (`devmark_bin_interpreter()`): `sh` and `bash` of the
[developer tools](../packages/developer-tools.md) are found by the path scripts are written with. Running `/bin/sh` itself,
without a script, does not do this.

## Ranges

A `pmem` keeps a sorted array of `struct vma` (`include/proc.h`), at most `PROC_VMAS`. A range says what may be
touched, not what is mapped.

| Kind | Used for | Pages appear |
|---|---|---|
| `VMA_ANON` | first stack, `brk` heap, anonymous `mmap` | on first touch, zeroed |
| `VMA_SHARED` with `ops` | a shared object (memfd) | on first touch, asked from the object |
| `VMA_SHARED` with `ops->cow` | a private mapping of a file | on first touch, from the page cache; a copy on the first write |
| `VMA_SHARED` without `ops` | window surface (`proc/sys_c3.c`) | all at once |

The system page, the fonts and the segments of a copied program have **no range**: the loader maps them directly
(a mapped program's segments do have ranges).

`vma_add`, `vma_remove` and `vma_protect` (`proc/umem.c`) split ranges and join equal anonymous neighbours.
`sys_mmap`, `sys_munmap`, `sys_mprotect` and `sys_brk` (`proc/syscall.c`) are thin layers over them. `brk` only
moves the end of the heap range. `mmap` reserves and allocates nothing. It takes anonymous memory, a memfd
(shared) or a file of the disk (private, [below](#mapped-files-and-the-page-cache)).

`madvise` with `MADV_DONTNEED` unmaps the pages of the range and keeps the range (`vma_discard`): the next touch
finds zeros in anonymous memory, and the file's or the object's page elsewhere. `MADV_FREE` does the same, for
anonymous memory only. The hints (`NORMAL`, `RANDOM`, `SEQUENTIAL`, `WILLNEED`, the huge page and dump ones) change
nothing and other values are `-EINVAL`. The segments of a program that was copied in are left alone.

`mprotect` with no rights (`PROT_NONE`) stops the first touch of a page, and a page that is already there stays
where it is, with its contents, but without user access in its entry: neither the program nor the kernel on its
behalf (`copy_from_user`) can read it until the rights come back. On the program's own segments it can only take rights away
(`protect_image`).

### The list of ranges

`openat()` of `/proc/self/maps` (or of `/proc/<own pid>/maps`) gives a descriptor on the caller's ranges, one line
each as on Linux (`proc/maps.c`): addresses, `rwxp`, offset, device, inode and name. It is not a file of `fs/proc.c`:
the text is made while it is read, a few lines at a time under the memory lock, so no buffer holds all of it. A
range added or removed between two reads may be missed.

* The first thread's stack is `[stack]` (C libraries ask it for its bounds), the `brk` heap `[heap]`, a cached file
  its path as first mapped (a newline in it written as `\012`) and its inode number; the device is `00:00`, as
  `stat()` gives it. A sandboxed program reads the whole path only of its own program, of the system and
  libraries, of installed programs and of app data folders; of any other file the last name, as it may hold a
  descriptor of a file whose path it was not told ([drag and drop](../security/sandbox-design.md#files-that-are-dragged)).
* Only ranges are listed. What the loader maps page by page is not: the code of a program of the system image,
  the system page, the fonts and the signal trampoline.
* Another process's map cannot be read, not by the same user either: a process with one thread changes its ranges
  without the lock. `stat()` of the name finds nothing.

## Page fault

```mermaid
sequenceDiagram
    participant A as App (EL0)
    participant T as arch/arm64/trap.c
    participant U as proc/umem.c
    participant O as vma_ops (memfd)
    participant M as arch/arm64/mmu.c

    A->>T: touches an address with no page
    T->>U: proc_fault(addr, write, exec)
    U->>U: vma_find, check rights and limits
    alt anonymous range
        U->>U: page_alloc (fault_in)
    else shared object or file
        U->>O: page(obj, offset), without the memory lock
        O-->>U: page with a reference
        U->>U: look the range up again
    else write to a read-only page of a private file mapping
        U->>U: copy the page (make_writable)
    end
    U->>M: mm_map
    U-->>T: true
    T-->>A: the instruction runs again
```

A missing page and missing rights go to `proc_fault`; an unaligned access does not. If it returns false,
`proc_fault_fatal` logs a memory limit if that was the reason, and `user_crash` delivers the fault to the
program's handler or ends the process ([signals.md](signals.md#faults)). A fault is refused when:

- no range allows the access,
- the process is at its `mem_max` (all mapped pages count, the program's own included),
- for anonymous memory, the pool is down to `PROC_RESERVE_KB` (4 MB). A memfd applies the same reserve itself.

With write-back on, a fault that found the pool at the reserve first has dirty file pages written out, without the
memory lock, and tries once more (`write_out_dirty`, `proc/umem.c`); only then is the process ended. Not for a
task that is being ended, nor for a fault made while the memory lock is held.

Nothing is swapped. Memory is copied on write in two places: private file mappings, and everything private after a
[`fork`](#fork-and-copy-on-write).

## fork and copy-on-write

`pmem_fork` (`proc/umem.c`) makes the child's `struct pmem`: the same ranges, and through `mm_fork` the same
pages. A process that never forks pays nothing.

| Page | In the child | Write |
|---|---|---|
| private, writable | the same page, one more reference; read-only and marked `MM_COW` in **both** | the writer copies it; the last user just gets the right back (`cow_break`) |
| private, read-only | the same page, one more reference | only after `mprotect`, which marks it `MM_COW` while it has another user |
| of a shared object (file, memfd) | the same page | stays shared; a private file range copies as before |
| not the pool's (`MM_KEEP`: stack guard, system page, fonts) | the same mapping | never |
| pinned by a system call that is reading into it (`user_pin`) | a copy at once | the call's data arrives in the parent |
| a window's pixels | not mapped | |

* **The mark** is a software bit of the page-table entry. No protection change gives write access to a private page
  that has more than one reference; the write faults and copies. The kernel's own writes (`copy_to_user`, a
  `read()`) go through the same path, so they copy too.
* **Other cores.** The parent's right to write is taken in one pass with one TLB shootdown, before the child can
  run and before `fork` returns.
* **Locking.** `pmem_fork` holds the parent's memory lock. The reference count of a page is the only thing two
  processes share: each decides under its own lock, and a count that drops meanwhile only means one copy that was
  not needed.
* **Out of memory.** `fork` itself fails with `-ENOMEM` and frees what it took; the parent's marked pages become
  writable again at their next write. Memory is **not** reserved for later copies: a write that finds no page
  left ends the writing process, as a first touch does.
* **Accounting.** A shared page counts in the mapped pages of both processes, so both see it in `/proc/procs` and
  against `mem_max`. A child has the same `mem_max` as its parent, of its own.

## User pointers

The kernel never dereferences a user address. `user_page` (`proc/umem.c`) looks up the page, faults it in if
needed, and returns the kernel's own address of it. `copy_from_user`, `copy_to_user`, `clear_user` and
`strncpy_from_user` work page by page on top of it, and a bad address gives `-EFAULT`.

In a process with threads, `proc_mm_lock` keeps another thread from unmapping the page during a copy. A call
that sleeps while it uses a page takes a reference with `user_pin` and gives it back with `user_unpin`.

## Shared objects and memfd

An object that can be mapped supplies `struct vma_ops`: `page`, `ref` and `unref` (a file also `cached` and
`cow`), and is mapped with `vma_add_object`. There are two in the kernel (apart from the test build): files
(`proc/filemap.c`) and memfd (`proc/memfd.c`): pages of
the pool, found through a tree of tables (pool pages too) that grows with what is touched, so a file may be as
large as a file offset says; a page is made when first written or touched. The file and each mapping hold
references, so the memory lives as long as anyone uses it. `MM_NOWRITE` in a range means `mprotect` may never
make it writable (a write-sealed memfd). Limits, seals and rules for sharing:
[syscall-design.md](syscall-design.md#memory-files-memfd_create).

## Mapped files and the page cache

The page cache (`fs/pagecache.c`) holds pages of files that were mapped or read. Nothing is loaded ahead of use.

It can also hold written data back for a while: [write-back](vfs-and-senfs.md#write-back-the-caches-side).

- **`read()`** of a file on the disk is served from the cache and leaves what it read there (`pagecache_serve`),
  so reading it again asks the disk for nothing. A read at the start of a file or one that goes on where the last
  ended reads ahead; a scattered one reads only its own pages. If the cache cannot serve it (no memory, a disk
  error, a driver that cannot map, like littlefs, or a file position of 4 GB and more), the driver reads as before.
- **Writes go through to the file system** as before; they update or drop the cached pages, so a written page is
  read from the disk again the next time unless the file is mapped shared.
- **Size.** The cache has none of its own and no fixed limit: it takes what the page pool has to spare. Its pages
  count as free (`Cached` in `/proc/meminfo` says how many there are) and the pool takes them back before an
  allocation fails.
- **Giving back.** The pool knows of every cached page where the cache keeps the pointer to it. A hand goes round
  all pages, a block of 2 MB per hold of the lock, and has the cache give up those that nobody else holds; a page
  used since the last visit is passed over once. For a run of neighbouring pages only the pages of one such run go.
  Nothing walks the cache's own structures, and nothing sleeps or reads the disk.
- **Bookkeeping.** A leaf holds the pointers of 256 KB of a file and lives in a pool page (seven to a page); it
  goes with its last page. Those pool pages count as free and as `Cached`, like the pages they point to. A file's entry, its driver handle and its table of leaves are on the kernel heap, which
  does not grow: one file that nobody maps is kept per 8 KB of heap (2048 with 16 MB), the longest unused going
  first. Their tables of leaves (8 bytes per 256 KB up to the furthest page read) may take a sixteenth of the heap
  together. So very many files are bounded by the heap, not by free memory. These entries are not given back when
  memory is short.
- **Not covered:** the SenFS node cache (1/64 of RAM, at most 32 MB, kept until unmount) is separate, and the
  cache only has the RAM the page pool has: all of it on a PC, below 4 GB on ARM64.

`mmap` of a file descriptor (`proc/filemap.c`), with `MAP_PRIVATE` or `MAP_SHARED`, adds a range over the file's pages in the page
cache (`fs/pagecache.c`). The descriptor may be closed right away, and the file removed or renamed over: the
range keeps the cached file, which has a handle of its own at the file system driver.

```mermaid
flowchart LR
    a["process A<br/>private range"] -- "read-only" --> pg["cached page"]
    b["process B<br/>private range"] -- "read-only" --> pg
    b -- "after a write" --> own["B's own copy"]
    pg --- cache["fs/pagecache.c<br/>file = inode number<br/>two levels, 64 pages a leaf"]
    cache -- "fsd_pread, 64 to 128 KB" --> drv["driver handle<br/>fs/senfs_drv.c"]
```

- **A read fault** maps the cache's page, without the right to write, and with it the other cached pages of the
  same 16 (`map_around`). A missing page is read with its missing neighbours, up to 64 KB at once.
- **Read-ahead.** A fault at the page after the last read of the same file reads twice as much as that one did,
  from the faulting page forward, up to 128 KB (`fill` in `fs/pagecache.c`). Any other fault starts over at 64 KB,
  so scattered reads cost what they did without it. Nothing is read ahead while less than 16 MB of the page pool
  is free. The driver gets one request at a time, of at most 128 KB, under the file system lock. To measure: `maptest bench` (`user/tests/maptest.c`).
- **A write fault** gives the process a private copy (`make_writable` in `proc/umem.c`); so does the kernel
  before it writes there for the process (`copy_to_user`, `read()`). A copy counts in `PRIVATE_KB` and does not
  follow the file any more. `mprotect` never gives a cached page the right to write.
- **Code.** The instruction caches are brought up to date once, when a page is read (`mm_sync_pages`), and
  mapping it again costs nothing for that (`MM_CLEAN`). Executable mappings are never writable.
- **Past the end** of the file the last page is zero; a touch of a whole page past it ends the process.
- **Shared.** The range maps the cache's pages, so all shared mappings of a file see each other. While a file has
  one, `write` copies the new bytes into the cached pages (`update`), `read` takes the cached pages over what the
  disk gave (`pagecache_read`), and truncation clears the cached pages from the new end on and keeps them, so that
  the mapping sees what is written there later (a touch there reads zeros; on Linux it faults). Untouched private
  pages follow too, as on Linux. A read-only one can never be made writable. A shared mapping is counted on the file
  under the file system's lock before its range can have a page (`pagecache_open`, `filemap_mmap`), as `write` and
  truncation drop the pages of a file that nobody maps shared.
- **Write-back.** A page of a writable shared mapping is mapped read-only until it is written, so the right to
  write marks what changed, for each process by itself. `write_back` in `proc/umem.c` takes the right away (on
  every core, before anything is copied) and writes runs of up to 16 neighbouring pages in one write, never past
  the end of the file: at `msync`; before the pages or their rights go (`munmap`, `mprotect`, `madvise`,
  `execve`, the end of the process); and, for every process's mappings, at `fsync`/`fdatasync` of the file, at
  `sync` and before the machine is switched off (`proc_writeback_all`). That one walks the list of memories that
  ever had such a mapping, not the tasks, and waits for those whose last user is writing them back as it ends, so
  `kill` followed by `poweroff` or `sync` loses nothing. From the moment the machine goes down a program
  that writes into a file through memory sleeps. Time writes nothing back. A power cut keeps only what
  `msync(MS_SYNC)`, `fsync`, `sync` or a later commit of the file system has made durable, in no order between
  pages.
  `tools/map-write-test.py` checks a reboot, a power off, a power cut after `msync(MS_SYNC)` and a full disk.
- **While a file is mapped writable** its cached pages may be newer than the disk, so nothing reads them again
  over: not a failed or short `write`, a failed truncation or a SenFS rollback. Such pages are dropped or read
  again once the last writable mapping is gone. What a mapping put behind the end
  of the file reads as zeros once the file grows over it.
- **Errors.** `msync`, `fsync` give the file system's error (`ENOSPC`, `EIO`): writing inside a file needs new
  blocks on a copy-on-write disk, and nothing is reserved when a page is written, so a full disk loses data as on
  other copy-on-write systems. The pages stay marked and are tried again while their mapping lasts. Each mapping
  and each open file is told an error once, another process's included; it is logged, and the cached file is kept
  until somebody has been told (at most 64 such files that nobody maps; the oldest is then forgotten, with a log
  line). No `inotify` event is sent for writes through memory.
- **Who may.** A descriptor open for writing and not for appending only; a mapping of it that was made read-only
  can be made writable later. `/etc/passwd` cannot be mapped so, and a process that restricts itself may hold no
  mapping that can be written. A process with a restriction level (compute, player) maps no file at all.
- **Changes of the file** otherwise: `write`, `ftruncate` and `O_TRUNC` drop the changed pages from the cache. A
  mapping that has such a page keeps the old contents; the next fault reads the new ones.
- **Text file busy.** A file that is mapped executable (a running program, its libraries) cannot be opened for
  writing or truncated (`ETXTBSY`): replace it by renaming a new file over it, as the package installer does,
  which leaves the old one whole for those who run it. A descriptor that was open for writing before the mapping
  keeps writing.
- **Life of a page.** Pages stay after the last mapping is gone, so that the next start finds its libraries in
  memory. A file without a name is let go at once when nobody maps it (or within 5 seconds of the last unmap),
  as are the files unmapped the longest once more than 512 are idle. A page that nobody maps counts as free
  and goes back to the pool when it is needed.
- **Memory.** A page is only read, and only mapped, while more than `PROC_RESERVE_KB` of the pool is free (one that
  nobody maps counts as free, so mapping it takes from the reserve too); a process that needs one then is ended as
  for any memory. Mapped pages cannot be taken back. Page tables of the cache are on the
  kernel heap, at most 4 MB of them.
- **When the disk may differ.** After a short or failed write the whole range is read again, after a failed
  truncation the whole file, and when SenFS goes back to its last commit (a sticky error) every cached page. Pages
  of a file mapped shared are read again where they are, others dropped.
- **Locks.** Reading, adding pages and the list of files are under the VFS lock, so a page is read once however
  many processes fault on it. A lookup and the taking back of pages only mask interrupts.
- **Limits.** Files of the disk only, up to 4 GB into a file, and only with SenFS: littlefs has nothing that
  names a file for longer than it is open, so `mmap` of its files is `-ENODEV`.

## Who may run what it generated

No memory is writable and executable at once, with one exception. The rules are in `include/proc.h`
(`code_refused`, `code_may_generate`, `code_trusted_file`) and are asked by `mmap`, `mprotect` and the loader.

| Process | Anonymous memory executable | File mapping executable | Writable and executable |
|---|---|---|---|
| Not of a package (system apps, a user's own programs) | yes, once it is not writable | yes, once it is not writable | never |
| Of an installed package (program under `/data/apps`) | no | only installed code (below), never a view that was writable | never |
| The same with the jit permission | yes | as above | anonymous private memory only |

The jit permission is the sandbox's answer at the start of the program (`perm_jit_allowed`, asked at spawn and at
`execve`; a `vfork` child gets none before its `execve`), and restricting a process takes it away. The dynamic
linker a package's program names must itself be installed code, and not of the codec folder. `memfd` mappings are
never executable.

*Installed code* is a file that root owns, nobody else may write, and that was under `/data/apps`, `/data/codecs`,
`/lib`, `/lib64` or `/usr/lib` when it was opened (`vfs_code_path`, `vfs_code_file`): an app can run as root, and what
it writes is then root's, but it cannot write into those folders when sandboxed. The [codec
folder](../security/sandbox-design.md#the-codec-folder) is closed to every installed app but the one program named for it. A
rename after the open does not change the answer. A process that restricts itself is refused (`EBUSY`) while it has
memory that is writable and executable.

`SCTLR.WXN` is off; the kernel's own mappings other than its code are `PXN`, and user pages are
never executable for the kernel.

## Loading a program

`proc_exec_start` (`proc/exec.c`) turns the calling task into a process; who calls it is in
[processes-and-threads.md](processes-and-threads.md#starting-a-process).

```mermaid
flowchart TD
    res["proc_resolve<br/>system app, installed app or path"]
    mm["struct proc, mm_create"]
    id["set_identity<br/>app_id, is_system from the path"]
    plan["scan_image, place_program<br/>check headers, choose the base"]
    seg["load_segments: map_segment or load_segment<br/>load_interp for PT_INTERP"]
    extra["stack range, system page, fonts"]
    stack["build_stack<br/>argv, envp, auxv"]
    run["arch_proc_enter, user_run"]
    res --> mm --> id --> plan --> seg --> extra --> stack --> run
```

- **Accepted:** ELF64, `ET_EXEC` at 4 GB or above, or `ET_DYN` at a random base, with at most 16 program
  headers; a program on the disk may name a dynamic linker (and, under
  [conditions](../security/security.md#a-system-program-with-a-linker-from-outside), a system program). What is refused:
  [syscall-design.md](syscall-design.md#programs-of-other-toolchains).
- **Mapped segments** (`map_segment`). A file the page cache can map is not read in: a segment becomes a private
  range over the file, and an anonymous one for what the file does not hold (`bss`); where `bss` starts inside the
  file's last page, the rest of that page is cleared in a copy. `load_interp` puts the dynamic linker in the
  `mmap` area the same way.
- **Copied segments** (`load_segment`): the system image, a file of a disk driver that cannot map, and a program
  in which two segments meet in one page. They are loaded completely, `bss` included.
- **System image.** `tools/mksysimg.py` links the system apps into the kernel image, each on a page boundary
  (table `sysapps`). For them, a whole read-only page of a segment without `bss` is mapped from the image itself
  with `MM_KEEP`: no copy, never freed. Every other page is a private copy from the pool.
  A system started from an A/B slot gives the image's memory up instead and maps them from the page cache,
  read from the slot when used ([demand-loaded-system.md](../system/demand-loaded-system.md)).
- **Stack.** 1 MB is reserved below `USER_STACK_TOP`; pages appear when touched. `build_stack` writes the
  strings, the vectors and the auxiliary vector with `copy_to_user`.
- **Failure or end.** `proc_destroy` (`proc/proc.c`) releases everything; `pmem_put` runs `mm_destroy` before it gives back the
  objects of the ranges.

The rules for app ids, data folders, the manifest, arguments and the start-up stack:
[syscall-design.md](syscall-design.md#programs).

**Planned** ([syscall-design.md](syscall-design.md#known-limits)): the kernel in the
upper half with 48-bit user space, and with it programs at fixed addresses that reach past 1 GB.
