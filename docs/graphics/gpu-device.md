# /dev/gpu0: the GPU for programs

`/dev/gpu0` lets a program run Vulkan on the GPU. The first user is meant to be Mesa's Vulkan driver for
virtio-gpu (Venus), unmodified, so the device speaks the part of the Linux DRM `virtgpu` interface that Venus
calls. A native driver for another GPU can plug in under the same core: the Intel one does on an amd64 PC built
with `IGD_RENDER=1` ([intel-render-design.md](intel-render-design.md#on-a-pc)), in place of virtio-gpu.

**State:** the kernel side is built (`proc/gpu.c`, `proc/gpu_virtio.c`) and checked by a program that makes
Venus's calls without Mesa (`user/tests/gputest.c`), and Mesa's Venus driver runs on it
([below](#mesa-venus-on-meoos)). What is marked **Planned** is not written. ARM64 only, as programs are.

The calls were read from `src/virtio/vulkan/vn_renderer_virtgpu.c` and its neighbours in Mesa 26.3.3.

## Decisions

| Question | Choice | Why |
|---|---|---|
| Interface | DRM ioctl numbers, structures and error codes | Mesa needs no new back end |
| libdrm | upstream's, with its device discovery replaced ([libdrm.md](libdrm.md)) | every call Mesa, EGL, GBM and a browser make is there; upstream finds devices through `/sys`, which MeoOS does not have |
| Syncobjs | **not in the first version**; fences are sync files | `GET_CAP(SYNCOBJ_TIMELINE)` returns 0, and Venus then simulates syncobjs in user space over sync files (`vn_renderer_sim_syncobj.c`) |
| Who may open it | a permission of its own, `gpu`; an app that declares it has it without a prompt | the command stream is run by host code that the kernel does not check, so the user can see and switch off who uses it |
| Buffers | host-visible blobs only (`VIRTGPU_BLOB_MEM_HOST3D`) | what Venus uses; no guest memory has to be given to the device |

## Parts

```mermaid
flowchart TD
    app["Vulkan program"] --> venus["libvulkan_virtio.so (Mesa)"]
    venus --> shim["libdrm.so.2"]
    shim -- "open, ioctl, mmap, poll" --> core["GPU core (proc/gpu.c)<br/>handles, buffers, fences, mmap, limits, clean-up"]
    core -- "struct gpu_driver" --> virtio["virtio part (proc/gpu_virtio.c)<br/>the virtgpu ioctls"]
    core -. "later" .-> intel["native driver"]
    virtio --> drv["drivers/vgpu.c, vgpu_queue.c"]
```

The core is above the drivers: a driver registers a table of operations with it and never calls the VFS or a
process function, as the layer rule asks.

## What Venus calls

The structures and numbers are in `sdk/include/gpu_abi.h`.

| Call | Answer |
|---|---|
| `open("/dev/gpu0", O_RDWR \| O_CLOEXEC)` | a new file with its own handles and, after `CONTEXT_INIT`, its own context |
| `DRM_IOCTL_VERSION` | name `virtio_gpu`, major version 0 |
| `DRM_IOCTL_GET_CAP` | asked of the core for what the driver's features offer, else of the driver. virtio: `PRIME` is 3 (import and export), `SYNCOBJ` and `SYNCOBJ_TIMELINE` are 0, others `-EINVAL`. `TIMESTAMP_MONOTONIC` is 1 for all |
| `DRM_IOCTL_MEOOS_DEVICE` | MeoOS's own, for libdrm: the PCI address and ids of the device (`struct gpu_driver.pci`), or that it is a platform device, as virtio-gpu says |
| `VIRTGPU_GETPARAM` | `3D_FEATURES`, `CAPSET_QUERY_FIX`, `RESOURCE_BLOB`, `HOST_VISIBLE`, `CONTEXT_INIT`: 1; `CROSS_DEVICE`: 0; `SUPPORTED_CAPSET_IDs`: Venus; `BLOB_ALIGNMENT` (9): the device's, at least 16 KB |
| `VIRTGPU_GET_CAPS` | the Venus capability set |
| `VIRTGPU_CONTEXT_INIT` | capset 4 (Venus), up to 64 rings, poll mask 0; once per file |
| `VIRTGPU_RESOURCE_CREATE_BLOB` | a buffer and its handle. With `cmd_size`, those commands are sent first |
| `VIRTGPU_RESOURCE_INFO` | the resource id and size of a handle |
| `VIRTGPU_MAP` | the `mmap` offset of a handle |
| `mmap(MAP_SHARED, fd, offset)` | the buffer's pages, cached, never executable; `MAP_FIXED` at a given address works |
| `VIRTGPU_EXECBUFFER` | flags `RING_IDX` and `FENCE_FD_OUT`: submit, and return a sync file. The buffers in `bo_handles` are kept until the fence; in-fences and syncobjs are `-EINVAL` |
| `DRM_IOCTL_GEM_CLOSE` | the handle goes; the buffer goes with its last handle and mapping |
| `poll`, `dup`, `close` on the sync file | `POLLIN` once the fence has signalled |

A call for display modes or for being the display's master is `-EACCES`, as on a render node of Linux; everything else
is `-ENOTTY` (or `-EINVAL` for a flag or value not listed). `VIRTGPU_WAIT` is not called by
Venus. `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` may answer `-ENOTTY`: Venus then does without.

`stat()` gives `/dev/gpu0` the device number of Linux's first render node, 226:128 (`include/devfile.h`); programs
compare it. libdrm reports one device with that node, on the platform bus for virtio-gpu (Venus accepts that bus
without PCI ids) and on PCI for Intel's GPUs.

## Objects and isolation

```mermaid
classDiagram
    class gpu_file {
        owner process
        handles : handle to gpu_bo
        driver private (contexts)
        pending fences (at most 8)
    }
    class gpu_bo {
        refs : handle, mappings, submissions
        size, map_size
    }
    class gpu_fence {
        signalled, ok
        held buffers
        refs : submission, descriptors
    }
    gpu_file "1" --> "*" gpu_bo : handle
    gpu_file "1" --> "*" gpu_fence : submits
    gpu_fence "1" --> "*" gpu_bo : holds
    gpu_bo "1" --> "*" gpu_fence : implicit synchronisation
```

- **A file belongs to the process that opened it.** Another process that gets the descriptor (as a child, or
  over a socket) has every `ioctl` and `mmap` refused (`-EPERM`). Sync files can be passed, with `dup` and
  `SCM_RIGHTS`.
- **One context per open file** for virtio; a handle is an index into the file's own table. A driver keeps all
  it needs per file behind its private pointer, several contexts too.
- **Only own buffers reach the renderer.** A resource is attached to the context of the file that holds it, and
  to no other. The command stream is not parsed by the kernel; which resources it can touch is bounded by what
  is attached, and that relies on the host renderer keeping contexts apart.
- **Every argument is copied and checked**: sizes, counts, `blob_mem`, `blob_flags`, ring index, offsets.
- **Device pages** are mapped with `MM_KEEP` (never returned to the page pool), all at once at `mmap`: no
  fault path. Such memory is never executable at `mmap`. A mapping holds a reference on its buffer.
- **A mapping's pages cannot be taken out.** `madvise(MADV_DONTNEED)` of it answers `-EINVAL`, as Linux does for
  a device's mapping. The mapping holds no reference on each page (a native driver's are pages of the pool), so a
  page dropped and mapped again by a fault would be freed at `munmap` while the buffer and the GPU still use it.
  The same holds for the composer's layer buffer. Both kinds say so by having no `page()` (`include/proc.h`);
  tested by `tests/cases/53_gpu_mappings.py` and `gputest`.
- **A submission holds the buffers it names** until its fence has signalled, also when the handle is closed or
  the process has ended: there is no IOMMU, so memory a device may still write is not given back. Venus names
  none; with virtio the memory is the host's and the host renderer manages it. A native driver depends on this.

## Common core and drivers

The core (`proc/gpu.c`, `proc/gpu_sync.c`, `proc/gpu_resv.c`, `include/gpu.h`) holds what a second driver needs too, and assumes nothing of virtio:

| The core | A driver (`struct gpu_driver`) |
|---|---|
| `VERSION`, `GEM_CLOSE` | its name and version, `GET_CAP` |
| handle tables, reference counts, `mmap` offsets | ioctls of the driver range (0x40 to 0x9f) |
| fences: signalled from an interrupt, waited for with `poll` | what a file needs, at open and close |
| sync files, buffers held by submissions | buffer free; `bo_page(bo, offset)`: the page and how the CPU caches it |
| limits and clean-up | asynchronous submission, signalling a core fence |
| [the job queue](#the-job-queue), for a device that takes one job at a time | giving a job to the device and waiting for it (`struct gpu_job_ops`) |

No virtio resource id, no single queue and no fence that only a host can signal is in the core: a buffer is a
list of pages that the driver gives out, which a native GPU needs for its own page tables. The virtgpu ioctls
are in the driver range; i915 or Xe shaped ones come with such a driver.

### How a mapping is cached

`bo_page()` answers with the page and an `enum gpu_cache`, one kind for all pages of a buffer. The core sets the
page attributes of the program's mapping; the range keeps the kind, so a page changed by `mprotect()` has it too.

| `enum gpu_cache` | x86-64 | ARM64 | For |
|---|---|---|---|
| `GPU_CACHE_WB` | write back | normal, write back | a device that snoops the CPU caches, or memory of the host (virtio-gpu) |
| `GPU_CACHE_WC` | write combining (PAT entry 1) | normal, not cached | buffers the CPU fills and the device reads |
| `GPU_CACHE_UC` | uncached | device (nGnRnE): unaligned access faults | registers and the like |

**When the type is fixed.** A driver either names it when the buffer is added (virtio-gpu: `WB`) or answers
`GPU_CACHE_UNSET` then. An unset type is chosen once: by `gpu_bo_set_cache()` (for an ioctl that names a type,
as i915's `MMAP_OFFSET` does), or as `WB` by the first mapping, whichever comes first, in any process and also
through a descriptor of the buffer. A different type afterwards is `-EINVAL`.

**The kernel's mapping stays write back**, so two things keep the two kinds of access apart:

- A system call refuses a buffer mapped `WC` or `UC` with `-EFAULT`: as data to read or write and as a futex
  word (`page_locked()` in `proc/umem.c`, the one way from a user address to the kernel's).
- When a buffer becomes `WC` or `UC`, before anything can map it that way, and again before its pages are freed,
  the core writes back and drops the cached lines of the whole buffer (`mm_flush_dcache()`: `dc civac` and `dsb`;
  `clflush` and `mfence`). Otherwise a line left from zeroing the pages could later overwrite what the GPU or the
  program wrote. `WB` buffers pay nothing. **QEMU does not model the caches, so this is not tested.**

A driver must still not touch a `WC` or `UC` buffer through the kernel's mapping while it is in use.

## Fences and submission

`EXECBUFFER` copies the command stream, sends it with `vgpu_submit_async()` on the file's context and the given
ring, and returns at once, with a sync file when one was asked for. The interrupt signals the core fence, which
calls `poll_notify()`. A file may have 8 submissions pending; the next one waits, and stops waiting when the
process is killed. A blob with commands (`cmd_size`) waits until the renderer has consumed them before it is
created.

A submission is at most one request page (4064 bytes of commands), else `-EINVAL` with a line in the log. Venus
sends large command data through rings in shared memory, so its direct submissions should be small. `vktest` stays
below it.

## The job queue

For a device that takes one job at a time from the processor (today: [Intel](intel-render-design.md)). The driver's
submit ioctl checks, prepares and queues the job with `gpu_queue_push()` and returns; the program goes on while the
GPU works. virtio-gpu does not use it: its device queues by itself and `EXECBUFFER` already returns at once.

```mermaid
sequenceDiagram
    participant P as program
    participant D as driver ioctl
    participant Q as proc/gpu_queue.c
    participant T as task "gpuq"
    participant G as GPU
    P->>D: EXECBUFFER2
    D->>Q: gpu_queue_push(fence, job)
    Q->>Q: publish the fence: syncobjs name the job
    D-->>P: returns
    T->>Q: dependencies signalled? whose turn?
    T->>G: start()
    T->>G: finish(): wait
    G-->>T: done or given up
    T-->>P: the fence signals
```

| Rule | |
|---|---|
| order | jobs of one open file run in the order they were pushed; a job that waits for a fence holds up its own file only |
| composer | its jobs go first, at most 4 in a row while another program's is ready (`GPU_SCHED_COMPOSER_RUN`) |
| programs | else the program (user and application) that has had the least GPU time, then the job that came first; one that was away gets no credit |
| one job | runs at a time and is not preempted |
| bounded | 8 pending submissions per file (the core's fences), 64 jobs in all; a dependency that has not signalled 10 s after the push fails the job |
| rights | decided in the caller's process before the push. The composer's right is asked again before the job runs: a composer that was given up, or a file that is closed, loses what it queued |
| hangs | 3 given-up jobs of one program within a minute: its pushes (`-EIO`) and queued jobs are refused for a minute |
| start with `wait` | the push returns `start()`'s error; for a job that can fail in a way the program must hear at once |
| close, exit, exec | the core waits up to 5 s for the file's jobs, then fails what is still queued and waits for the running one, before `close()` of the driver |
| lost driver or GPU | no queued job reaches a lost driver; every fence is signalled as failed |

The order is in `proc/gpu_sched.c`, plain bookkeeping without a kernel call; `proc/gpu_queue.c` has the task. Both
are tested on the host (`tests/host/gpu_queue_test.c`). A driver whose `start()` fails or whose `finish()` returns
signals exactly once per job.

**Planned:** an interrupt that reports completion (the Intel driver polls), and more than one job given to the
device at a time.

## Syncobjs and sync files

For drivers with `GPU_FEATURE_SYNCOBJ` (`struct gpu_driver.features`); a native Intel driver needs them, since
Mesa's ANV asks for timeline syncobjs and waits for them on the CPU. **No driver in the tree offers them.**
virtio-gpu does not, so for Venus nothing changes: the caps stay 0, the calls are `-ENOTTY`, and its sync files
have no ioctl. All of it is in `proc/gpu_sync.c`, on the core's fences: a driver only signals fences.

| Call | What it does |
|---|---|
| `GET_CAP` `SYNCOBJ`, `SYNCOBJ_TIMELINE` | 1 |
| `SYNCOBJ_CREATE`, `DESTROY` | `CREATE_SIGNALED` too |
| `SYNCOBJ_SIGNAL`, `RESET` | binary signal; empty again |
| `SYNCOBJ_TIMELINE_SIGNAL`, `QUERY`, `TRANSFER` | point 0 is a binary syncobj |
| `SYNCOBJ_WAIT`, `TIMELINE_WAIT` | all or any; `timeout_nsec` is a time of `CLOCK_MONOTONIC`, `-ETIME` after it; `WAIT_FOR_SUBMIT`, `WAIT_AVAILABLE`. `WAIT_DEADLINE` is accepted and not used |
| `SYNCOBJ_HANDLE_TO_FD`, `FD_TO_HANDLE` | the syncobj itself as a descriptor, to share it; or a sync file out of it and into it |
| `SYNC_IOC_MERGE` on a sync file | a sync file that has signalled when both have |

A syncobj is a list of points in rising order, each with a fence that has not signalled. A signalled point is
taken out, or folded into the point before it, whenever the syncobj is looked at, so the list is never longer
than what is unfinished. A sync file is a set of fences; a merge is a new set, never a set of sets. A point
lower than the last one counts as the last one.

A driver's submission says between `gpu_fence_new()` and the submit what the work waits for
(`gpu_fence_waits_for()`, then `gpu_fence_wait_deps()` where the device cannot wait itself) and what it signals
(`gpu_fence_signals()`, then `gpu_fence_publish()` once the device has the work, or with `false` if it never
will). The Intel driver calls them and leaves the wait for dependencies to [the job queue](#the-job-queue).

**Descriptors and threads.** The object of a descriptor that is not the one of the running call is looked up
and referenced in one step under the kernel lock (`gpu_fd_object()`); the descriptor of the call itself is held
by the system call layer until the call ends. `close()`, `dup3()` or the end of the process on another core
cannot free an object in use.

Every wait sleeps with no lock held, in slices of 100 ms, and ends with `-EINTR` on a signal or a kill. The wait for a
submission's dependencies (`gpu_fence_wait_deps()`) also ends with `-ETIME` after 10 s, so a hung GPU cannot
hold a submitter for ever. Test
builds can give a file the feature (`DRM_IOCTL_TEST_FEATURES`); `gputest` uses that.

## Buffers as descriptors (PRIME)

For drivers with `GPU_FEATURE_PRIME`. The Intel driver and virtio-gpu offer it. A device that has to
be told which context may use a buffer has two hooks (`bo_import()`, `bo_close()` in `struct gpu_driver`): virtio-gpu
attaches the buffer to the importing file's context and detaches it when that file's handle goes. A file
without a context may import too, as on Linux (GBM only looks the handle up); `CONTEXT_INIT` attaches what it holds.
What the host needs for that: [virtio-gpu.md](virtio-gpu.md#buffers-shared-by-programs).

- `PRIME_HANDLE_TO_FD` gives a descriptor of a buffer (`DRM_CLOEXEC`, `DRM_RDWR`). It can be passed to another
  program, and `mmap(MAP_SHARED)` on it maps the buffer at an offset into it; writing needs `DRM_RDWR`.
- `PRIME_FD_TO_HANDLE` gives the file a handle. The same buffer imported again, or imported by the file that made
  it, gives the handle it has there.
- `lseek` on it answers as Linux does: `SEEK_END` with offset 0 is the buffer's size, `SEEK_SET` with 0 is 0, and
  every other seek is `-EINVAL`. Mesa learns the size of an imported buffer this way.
- **Caching:** a buffer's kind is fixed when it gets its first handle. Every mapping in every process uses it; a
  page for which the driver says another is refused.
- **Lifetime:** every handle, mapping, descriptor and submission holds a reference, and the driver's `bo_free()`
  releases the buffer with the last one. No file holds it: closing the file that made it frees that file's place
  among the 8 (see [Clean-up](#clean-up)).
- **Who pays:** a buffer's mapped bytes count against one file that has a handle of it. When that file gives its
  handle up, another one that has a handle pays, over its limit if need be; importing a buffer that no holder
  pays for needs room in the importer's limit (`-ENOMEM`). A buffer with no handle anywhere (only mappings or
  descriptors) stays with the file that last paid. Such a file, once closed, **lingers**: out of the 8 places,
  until the buffer is gone. One process may leave 8 lingering files; then its `open` fails with `-EMFILE`.

Test builds can give a file the feature, which `gputest` uses.

## Buffer fences

Implicit synchronisation: two programs that share a buffer need not pass fences to each other, the buffer carries
them. Mesa's ANV does not list a GPU without it. All of it is in `proc/gpu_resv.c`. **No driver in the tree asks
for it yet**: virtio-gpu names buffers without saying how it uses them, so nothing is put on them and nothing
waits, and Venus behaves as before.

A driver says for each buffer of a submission how it is used (`gpu_fence_hold()`):

| Flags | The submission waits for | Later users wait for it |
|---|---|---|
| none (a read) | the writes that have not signalled | when they write |
| `GPU_HOLD_WRITE` | every fence on the buffer | always |
| with `GPU_HOLD_ASYNC` | nothing | as above |
| `flags` is `NULL` | nothing | never: nothing is put on the buffer |

The waits are dependencies of the fence, as those on syncobjs are: the driver waits for them with
`gpu_fence_wait_deps()` (`-EINTR` on a signal or a kill, `-ETIME` after 10 s) or hands them to its device.

A buffer's descriptor ([PRIME](#buffers-as-descriptors-prime)) gives a program the same fences:

| `ioctl` on it | `flags` | What it does |
|---|---|---|
| `DMA_BUF_IOCTL_SYNC` | `DMA_BUF_SYNC_READ`, `_WRITE` | waits until the processor may read, or write, the buffer in a mapping; with `DMA_BUF_SYNC_END` nothing is left to do |
| `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` | `DMA_BUF_SYNC_READ` | a sync file of the writes: what a reader has to wait for |
| | with `DMA_BUF_SYNC_WRITE` | a sync file of every fence: what a writer has to wait for |
| `DMA_BUF_IOCTL_IMPORT_SYNC_FILE` | `DMA_BUF_SYNC_READ` | the sync file's fences become reads of the buffer |
| | with `DMA_BUF_SYNC_WRITE` | they become writes |

No flag, or another one, is `-EINVAL`, and so is a descriptor to import that is no sync file. An export of a
buffer with nothing pending is a sync file that has signalled. Both work on a descriptor exported without
`DRM_RDWR`, as on Linux.

**What is kept.** A buffer has a list of the fences that have not signalled, one entry for each submission. A
signalled entry is taken out when the submission's buffers are given back, or when the buffer is looked at again.
Nothing else is taken out: a write that did not wait, or gave up waiting, does not hide the fences before it. The
list holds at most 64, which is eight files with all their submissions pending on it; beyond that the call
would answer `-ENOMEM` and change nothing.

**References.** An entry keeps its fence, a pending fence keeps its buffers, and the clean-up task gives the buffers
back after the signal. So a buffer outlives the process that submitted to it for as long as the device works, and
a buffer that goes while an imported fence is pending only drops it.

**No cycles.** A fence gets all its dependencies before anything else can reach it: `gpu_fence_hold()` and
`gpu_fence_fd()` close it, and `gpu_fence_hold()` or `gpu_fence_waits_for()` afterwards is `-EINVAL`. Submissions
on the same buffers are ordered in one step under the core's lock, the same way on every buffer.

## Limits

| What | Limit |
|---|---|
| files open on the device | 32 system-wide, 16 of one process |
| buffers per file | 1024 handles |
| mappable buffer memory per file | 192 MB, or the driver's `max_file_bytes` (read at `open`); virtio-gpu keeps 192 MB, and its window of all is 256 MB |
| submissions pending per file | 8 of the queue's 12 fenced slots |
| command stream | 4064 bytes |
| buffers one submission names | 1024 |
| syncobjs per file | 4096 |
| unfinished points of one syncobj; fences in one sync file | 64 |
| fences one submission waits for; syncobjs it signals | 256 |
| fences not yet signalled on one buffer | 64 |

The numbers are first guesses, to be set against what a real program uses. A buffer that is not mappable has no
limit of its own: its memory is the host's. `hostmem` stays at 256 MB while the kernel reaches PCI memory
below 1 GB only.

## Clean-up

`close` (also at process exit, however it ends) does not wait: it hands the file to the kernel task `gpu`,
which

1. waits for the file's pending submissions, at most 5 s;
2. drops every handle, which frees the buffers nothing else holds;
3. tells the driver (`close()`) and gives the file's place back when nothing is pending. Buffers that are still
   mapped, or held by a descriptor, live on; virtio-gpu keeps their context until the last one is released.

A buffer held by a submission that has not signalled stays, with its context. **A submission that never signals
keeps them, and one of the 32 files, for good.** Resetting the context or the device for that case is
**Planned**; what the host does with a context destroyed under a pending fence has not been looked at.

## Permission

`/dev/gpu0` is registered with the class `PERM_GPU`, the sandbox permission `gpu`
([sandbox-design.md](../security/sandbox-design.md)). The gate checks it at `open`. An app that declares `gpu` has it
without being asked; the user can switch it off in Settings or with `sandbox deny <app> gpu`, which applies to
programs that open the device afterwards. To ask at first use instead, remove the bit from
`SBX_GRANTED_BY_DECLARING` (`sdk/include/sandbox.h`).

Without a GPU that offers Venus, `open` fails with `-ENODEV`.

## Giving up the GPU

`C3_drop_gpu()` (0x100D) takes the GPU away from the calling process for good. It is for a process that must not
reach the device although its app may, such as a browser's web process. There is no permission to ask for and no
way back.

```c
long r = syscall(C3_drop_gpu);      /* 0, or -EBUSY */
```

| Rule | Where |
|---|---|
| `-EBUSY` with more than one thread, or while the process holds a descriptor of the device, of a buffer or of a fence (sync file, syncobj), or a mapping of GPU memory; nothing is given up then. A device descriptor inherited from a parent counts too: a child closes it first | `proc/gpu.c`, `gpu_held` |
| `fork`, `vfork`, `execve` and `C3_spawn` pass it on | `proc/execve.c`, `proc/spawn.c` |
| `open` of `/dev/gpu0` answers `-EACCES`, to system programs too, and nobody is asked for the permission | `proc/syscall.c`, `proc/gpu.c` |
| `mmap` of a buffer descriptor received later answers `-EACCES`, and so do `ioctl` and `mmap` of a device file that the process had sent to itself over a socket | `proc/gpu.c`, `dmabuf_mmap`, `gpu_ioctl`, `gpu_mmap` |

It is a flag of its own in `struct proc` (`no_gpu`), not part of the rights mask of a
[helper](../packages/helpers.md): a masked process is held to the short table of allowed calls, and this one keeps every call
it had. A masked process may make the call too; a process at a restriction level (`sbx_restrict`, `NO_PERMS`)
cannot, and has no way to open the device anyway.

A process that forks can give the GPU up in the child, before `execve`:

```mermaid
flowchart LR
    p["app, with the GPU"] -- fork --> c["child: C3_drop_gpu"]
    c -- execve --> w["web process: no GPU"]
```

What it does **not** do:

* It covers the process and those it makes with the calls above. A program it asks the system to start (by name,
  with the `launch` permission, or a shell on a terminal) is not its child and has the GPU as usual.
* A buffer descriptor that reaches the process later can still be held and passed on (for example to a window);
  only mapping it is refused.
* **Planned:** a flag of `C3_spawn` that gives the GPU up in the child only, and refusing the Vulkan driver's
  folder to such a process (the files are of no use without the device).

## Tests

On a Venus QEMU ([virtio-gpu.md](virtio-gpu.md#running-it)), in an image built with `TESTS=1`:

- `gputest` makes Venus's calls (queries, context, blobs, mappings, a command whose reply the host writes,
  sync files) and tries what must be refused, 200 buffers at once and the limits.
- `gputest leak` ends without giving anything back.
- Its last checks give the GPU up with a descriptor, a fence and a mapping held, one after another. **Not yet run.**
- `nogputest` (`tests/cases/47_no_gpu.py`) needs no GPU: [giving up the GPU](#giving-up-the-gpu), the second
  thread, and that `fork`, `execve` and `C3_spawn` pass it on. Mapping a received buffer is **not tested**.

Run and passing on 4 processors: both, again and again, `gputest` killed at random moments, and as a sandboxed
app with the permission and denied it. With a temporarily changed build that held every fence back for 8 s: a
buffer closed while a submission named it was freed only after the fence, also after its process had ended.

On the shared core, `gputest` also gives itself syncobjs and an unchosen buffer type, which virtio-gpu does not
offer, and uses `PRIME`: buffers passed by descriptor between two files of one process, a write combining mapping that
system calls and futexes refuse, and [buffer fences](#buffer-fences). For those a test call makes submissions that
signal when the program says (`DRM_IOCTL_TEST_FENCE`, `DRM_IOCTL_TEST_SIGNAL`), so the check of the ten second
limit makes `gputest` that much longer.

With other processes, which are `gputest` itself (a system app may start them; a sandboxed install skips these):
24 processes killed before and while they wait for a buffer's fence, and a buffer received by descriptor from a
process that exits, or is killed, with its write pending. A test fence can outlive its process there, as a
device's work does.

Not tested: cache maintenance (QEMU does not model the caches), blobs with a `blob_id` of a Vulkan allocation, non-mappable blobs, rings above 0, a submission
that never signals, a second process using a sync file it was passed, a device's own fence outliving its process.

## Later: buffers shared between processes

A browser draws with OpenGL ES (Mesa's Zink on Venus, built without LLVM) into a surface without a window
system (EGL surfaceless or GBM), and may hand finished buffers to the compositor. The design leaves room:

- A buffer is a counted kernel object apart from its handles. `PRIME_HANDLE_TO_FD` makes a descriptor of it
  (a DMA-BUF) that can be sent with `SCM_RIGHTS` and mapped; `PRIME_FD_TO_HANDLE` gives the receiver a handle,
  attached to the receiver's context. `dup`, `SCM_RIGHTS` and `close` keep the count.
- The compositor is in the kernel and takes a core buffer by reference. It can copy from a mapped linear
  buffer; showing one without a copy (`SET_SCANOUT_BLOB`) is a later step of the screen driver.
- Fences travel as sync files, and on the buffers themselves ([Buffer fences](#buffer-fences)).
- Syncobjs (create, wait, reset, signal, timeline points, sync-file export and import) are a layer over the
  core fence. A native Intel driver needs them (ANV does not start without), Venus does not.

Not checked: whether the host's Vulkan (MoltenVK) offers what Zink and GBM need for shared images, such as
format modifiers.

## Mesa Venus on MeoOS

Venus is a shared library, so only a **glibc program** can use it: a native program (`user/lib`) is static, with
no dynamic loader and too small a C library for Mesa.

```mermaid
flowchart LR
    p["program"] --> l["libvulkan.so.1<br/>Khronos loader"]
    l -- "virtio_icd.json" --> v["libvulkan_virtio.so<br/>Mesa 26.3.2"]
    v --> d["libdrm.so.2<br/>sdk/tools/libdrm"]
    d --> g["/dev/gpu0"]
```

`tools/venus/build.sh` builds, on a Linux host with the ARM64 toolchain and sysroot of `tools/lara-engine.py`,
a folder with the files of a disk: the glibc loader and libraries of the sysroot, the Vulkan loader, Venus
(built with `-Dvulkan-drivers=virtio`, without LLVM; its build downloads `venus-protocol`), `libdrm.so.2`, the
ICD file and two test programs. Venus is 1.8 MB, the whole folder 6 MB. Nothing of it is in the system image.

The ICD file is where the Vulkan loader looks by itself, `/usr/share/vulkan/icd.d`: a program with the `gpu`
permission may read it ([sandbox-design.md](../security/sandbox-design.md#system-libraries)). The package `meo-vulkan`
installs the driver for every app that depends on it ([vulkan-package.md](vulkan-package.md)).

A rebuild needs:

| What | Note |
|---|---|
| a Linux host | the toolchain below is Linux binaries; the script does not run on macOS |
| an ARM64 glibc C and C++ toolchain | with the C++ headers and the GCC runtime: Mesa has C++ files and links with `g++`. `tools/lara-engine.py toolchain` (branch `browser`) made it from Debian packages |
| meson, ninja, Python with mako, yaml and packaging, bison, flex, pkgconf | the same script unpacks them with the toolchain |
| the sysroot | `<sysroot dir>/root/` with `usr/include`, `usr/lib`, `usr/share/pkgconfig` and `lib` (a link to `usr/lib`): the script looks below `root/` |
| the Mesa tarball, 26.3.2 | the address and its SHA-256 are in `build.sh`; the build downloads `venus-protocol` v1.1.3 |

No patch is applied to Mesa. The programs of `tools/venus` alone need only a sysroot and a compiler that can
target `aarch64-linux-gnu`; `composer.c` has been built that way with clang on macOS.

To try it, make a disk and start a Venus QEMU ([virtio-gpu.md](virtio-gpu.md#running-it)) with it:

```sh
make -C senfs tool
senfs/build/senfs mkfs venus.img --create 256M
senfs/build/senfs put -r venus.img <work dir>/tree / --mode 755
# in the guest
/data/apps/vktest/app.elf
```

`vktest` makes an instance, a device and a queue, clears an image on the GPU, copies it into memory it has
mapped, waits for the fence and checks every pixel, 100 times. On an Apple M2 Pro it finds
`Virtio-GPU Venus (Apple M2 Pro)` and passes; also 15 times in a row, 3 at once, and after being interrupted
30 times, with no memory left behind.

Seen there and harmless: glibc asks for `rseq` (system call 293, not there); the loader asks for a settings file
under `/usr/local/share` and is refused; Mesa cannot make its shader cache where the program may not write and
goes on without.

`tri` draws a triangle with a vertex and a fragment shader off screen and checks the pixels (corners, centre,
covered area). Its SPIR-V is `tools/venus/shaders.h`, written by `tools/venus/shaders.sh` with `glslc`.

### In a window

`/data/apps/tri/app.elf window [seconds]` shows the triangle turning in a MeoOS window until the time is up or
the window is closed. **The CPU copies every frame**: the program reads the image back into host-visible, cached
memory, copies it into the window's pixels and presents, with MeoOS's window system calls. No buffer is shared
with the display server. A 320x320 window ran at about 100 frames a second (with a pause of 8 ms after each) on
an Apple M2 Pro.

```mermaid
flowchart LR
    gpu["GPU draws the image"] --> copy["copied to a host-visible buffer<br/>fence"]
    copy --> cpu["CPU: memcpy into the window's pixels"]
    cpu --> present["C3_win_present"]
```

Not tried: Vulkan window-system support (`VK_KHR_surface`, not in this build), timeline semaphores, more than
one queue. Frames are shown without a copy through
[gpu-window-buffers.md](gpu-window-buffers.md). **Planned**: OpenGL through Zink for the
browser, which is a proposal only.

## Open questions

- Without the device there is no Vulkan. Should programs fall back to a CPU renderer by themselves (Mesa picks
  softpipe for OpenGL ES)?
