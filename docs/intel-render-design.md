# Intel render back end: GPU memory

The kernel side of Vulkan on the Intel GPU (UHD 730, Gen12), behind `/dev/gpu0` ([gpu-device.md](gpu-device.md)).
The overall plan is [vulkan-plan.md](vulkan-plan.md); the display driver is
[intel-gpu-design.md](intel-gpu-design.md). To support another Intel GPU: [adding-an-intel-gpu.md](adding-an-intel-gpu.md).

**State:** GPU memory, what Mesa asks about the chip, contexts, `EXECBUFFER2`, the engine back end and what
i915 sets up around it are written and pass their tests against mock machines (`tests/host/render_test.c`,
`tests/host/execlists_test.c`, `tests/host/render_guard_test.c`). A PC build with `IGD_RENDER=1` puts the driver
behind `/dev/gpu0` ([On a PC](#on-a-pc)); it is off by default and no other build links it.

**On hardware**, one chip only (`8086:4C8B`, i5-11400):

| Has run | Has not run, or no run is recorded |
|---|---|
| with development builds of 2026-12-26: the kernel's one-command batch (`gpurender`), a triangle drawn by Mesa ANV, `vk-triangle` in a window | what changed after the second build of 2026-12-27: the loads of the position engine's copies, the take-over with the screen in a flip buffer, the handling of a lost GPU |
| with a build of 2026-12-27, the display driver included: `igdperm`, `vkcompute`, `screenflip test` and the composer on the desktop | a GPU that is really lost |
| with a second build of 2026-12-27: `igdperm`, `igdhang` and `igdspec` pass, `igdiso` fails on four registers, `vkcompute`, `vk-triangle` ([Measured on the PC](#measured-on-the-pc)) | a cold boot of a build with `IGD=1` (both runs were started with `kexec`) |

## Parts

```mermaid
flowchart TD
    anv["Mesa ANV (program)"] -- "open, ioctl, mmap" --> core["GPU core (proc/gpu.c)<br/>handles, buffer lifetimes, mmap, fences"]
    core -- "struct gpu_driver" --> render["render.c<br/>i915 ioctls, buffers, address spaces"]
    render --> ppgtt["ppgtt.c<br/>page tables of one file"]
    render --> context["context.c<br/>contexts of one file"]
    render --> execbuf["execbuf.c<br/>submissions"]
    execbuf --> core
    execbuf -- "struct igd_engine" --> engine["execlists.c<br/>one batch at a time, from the core's queue"]
    engine --> lrc["lrc.c<br/>context image, ring commands, descriptor"]
    engine --> gt["gt.c<br/>workarounds, MOCS, whitelist"]
    lrc --> gt
    guard["render_guard.c<br/>stick writes held, deadline, log"] -- "wraps struct igd_engine" --> engine
    render -- "struct igd_mem" --> machine["pages, kernel memory, lock,<br/>cache flush, TLB invalidation"]
    ranges["ggtt_range.c<br/>global GTT addresses"]
    display["display driver (igd.c)"] -. "Planned" .-> ranges
```

`render.c` uses the machine only through `struct igd_mem` (`drivers/intel/render_mem.h`), and `execlists.c`
through that and `struct igd_hw` (`drivers/intel/execlists.h`), as the display core does through
`struct igd_host`. `render_c3os.c` fills both in on a PC.

```mermaid
classDiagram
    class render_file {
        vm : ppgtt
    }
    class binding {
        va : where it is bound
    }
    class render_bo {
        base : gpu_bo
        page : list of 4 KB pages
    }
    class ppgtt {
        root : PML4
        scratch : one page and three tables
    }
    render_file "1" --> "1" ppgtt
    render_file "1" --> "*" binding
    render_file "1" --> "65" igd_context
    render_bo "1" --> "*" binding
```

## Calls

| Call | Answer |
|---|---|
| `VERSION` (core) | `i915` 1.0.0 |
| `GET_CAP` `PRIME`, `SYNCOBJ`, `SYNCOBJ_TIMELINE` (core) | the driver offers both features, so 3 (import and export), 1, 1 |
| any other `GET_CAP` | `-EINVAL` |
| `SYNCOBJ_*`, `PRIME_*`, `SYNC_IOC_MERGE` (core) | [gpu-device.md](gpu-device.md#syncobjs-and-sync-files) |
| `I915_GEM_CREATE` | a buffer of zeroed pages, size rounded up to 4 KB, up to the file's limit |
| `I915_GEM_CREATE_EXT` | the same with a list of regions, which may name the RAM only; no flags; `SET_PAT` and `PROTECTED_CONTENT` `-ENODEV` |
| `I915_GEM_MMAP_OFFSET` | `handle << 32` for `WB` or `WC`, which fixes the kind ([Caching](#caching)); other kinds `-EINVAL` |
| `GEM_CLOSE` (core) | as for every driver |
| `I915_GETPARAM`, `I915_QUERY` | [What the chip is](#what-the-chip-is) |
| `I915_GEM_CONTEXT_CREATE`, `_CREATE_EXT`, `_DESTROY`, `_SETPARAM`, `_GETPARAM` | [Contexts](#contexts) |
| `I915_GEM_EXECBUFFER2` | [Submission](#submission) |
| `I915_REG_READ` | the render engine's timestamp (`0x2358`), once the engines are taken over, else `-ENODEV`; any other register `-EINVAL` |
| `I915_GET_RESET_STATS` | zeros for a context that exists: nothing has run, so nothing was reset |
| anything else | `-ENOTTY` |

A file may have mappable buffers of half the machine's RAM, and 192 MB at least (`max_file_bytes`; the RAM size
is `struct igd_mem.ram`).

The structures are in `include/gpu_abi.h`.

## What the chip is

What Mesa ANV 26.3.2 asks before it lists the device (`query.c`). The platform passes the chip's figures to
`igd_render_driver()` in `struct igd_gpu_info`; a figure it has not read is 0, and the question is then refused.
`render_c3os.c` fills it in. `chip.c` works the last two rows out, in one of two ways:

* `igd_chip_from_regs()`: from the registers, with the GT domain awake. **Planned:** nothing reads them yet, so
  that a boot writes nothing to the GPU.
* `igd_chip_from_table()`: from values read once on a real machine, until then. It holds one chip, `8086:4C8B`
  (read 2026-12-26 by the forcewake experiment):

| Register | Value | Meaning |
|---|---|---|
| `0x9134` EU disable | `0x88` | pairs 3 and 7 fused off: 12 units in each dual subslice, mask `0x3F3F` |
| `0x9138` slice enable | `0x1` | one slice |
| `0x913C` dual subslice enable | `0x3` | dual subslices 0 and 1: 24 units in all |
| `0xA26C` CTC mode | `0x4` | bit 0 clear: the timestamp counts from the crystal |
| `0x0D00` RPM config 0 | `0x80000004` | crystal 24 MHz, shift 2: 24 MHz >> (3 - 2) = **12 MHz** |

| Figure | Where the machine has it | Asked as | While 0 |
|---|---|---|---|
| device id, revision | PCI configuration space | `CHIPSET_ID`, `REVISION` | |
| dual subslices, execution units | GT fuse registers, under forcewake | `QUERY_TOPOLOGY_INFO` | `-ENODEV`, ANV lists no device |
| timestamp frequency | two clock configuration registers | `CS_TIMESTAMP_FREQUENCY` | `-ENODEV`, ANV lists no device |

The rest needs no register:

| Question | Answer |
|---|---|
| `HAS_EXECBUF2`, `HAS_WAIT_TIMEOUT`, `HAS_EXEC_SOFTPIN`, `_ASYNC`, `_CAPTURE`, `_FENCE_ARRAY`, `_TIMELINE_FENCES` | 1 |
| `HAS_CONTEXT_ISOLATION` | the render and copy classes |
| `MMAP_GTT_VERSION` | 4 (`MMAP_OFFSET`) |
| `HAS_USERPTR_PROBE`, `HAS_CONTEXT_FREQ_HINT` | 0 |
| `PXP_STATUS`, `HUC_STATUS` | `-ENODEV`: not there |
| `QUERY_ENGINE_INFO` | one render and one copy engine; video engines are not listed |
| `QUERY_MEMORY_REGIONS` | one region, the RAM |
| `QUERY_HWCONFIG_BLOB` | `-ENODEV`: it comes from the GuC firmware, which is not loaded |
| `CONTEXT_GETPARAM` `GTT_SIZE` | 2^48 |

The `HAS_` answers are what `EXECBUFFER2` takes.

The sync file ioctls of a buffer's PRIME descriptor, which ANV needs before it lists a device, are the core's
([gpu-device.md](gpu-device.md#buffer-fences)): the driver only offers `GPU_FEATURE_PRIME`.

## Contexts

A context is what a submission runs in. `context.c` keeps what a program said about it; the
[engine back end](#engine-back-end) gives it a ring and a context image at its first submission.

A file has context 0 from the start and may make 64 more (`-ENOMEM` beyond that). `close()` drops them.

| Parameter | Set | Get |
|---|---|---|
| `ENGINES` | when the context is made only: up to 64 entries, each the render or the copy engine, instance 0 (`-ENOENT` otherwise); no extensions | no |
| `RECOVERABLE` | yes | yes |
| `GTT_SIZE` | no | 2^48 |
| `PRIORITY` | `-ENODEV`: there is no scheduler, and ANV then offers low priority only | no |
| `PROTECTED_CONTENT` | 0 only | no |
| `VM` | `-EINVAL` | `-EINVAL` |

**One difference from i915:** all contexts of a file use the file's one address space, where i915 gives each
context its own. ANV softpins every buffer at one address for the whole device, so it sees no difference, and the
boundary between programs is the file, not the context. Without `VM`, ANV makes one context for the device with
all its queues in the engine map.

## Submission

`execbuf.c` does everything about a submission that needs no hardware. Buffers are softpinned: the program
chooses every address, and relocations are refused.

| Taken | Refused |
|---|---|
| `NO_RELOC`, `HANDLE_LUT`, `BATCH_FIRST`, a ring or an index of the context's engine map | fence descriptors in or out, secure and legacy flags (`-EINVAL`) |
| objects `PINNED`, `WRITE`, `ASYNC`, `CAPTURE`, `SUPPORTS_48B_ADDRESS` | relocations, unpinned or fenced objects, one buffer twice, two at one address, a batch that is written |
| `FENCE_ARRAY`, or the timeline fences extension; 256 syncobjs at most | both, or any other extension |

```mermaid
sequenceDiagram
    participant A as ANV
    participant E as execbuf.c
    participant C as GPU core
    participant G as struct igd_engine
    A->>E: EXECBUFFER2
    E->>E: check, take buffer references, bind each at its address
    alt no engine
        E-->>A: -ENODEV
    else
        E->>C: gpu_fence_new, waits_for, hold (WRITE, ASYNC), signals
    E->>G: admit(job)
    E->>C: gpu_queue_push(fence, job)
    E-->>A: 0
    C->>G: submit(job, fence), from the task "gpuq"
    C->>G: finish()
    G->>G: poll until the GPU is done, or reset it
    G-->>C: gpu_fence_signal
    end
```

- **`EXECBUFFER2` returns once the job is queued** ([the job queue](gpu-device.md#the-job-queue)), so the program
  prepares its next frame while the GPU draws. It waits for the start only while its context has no image on the GPU
  yet and in guarded mode, so that `-ENODEV`, `-ENOMEM` and the like still reach the program.
- **A submission never counts as done unless the engine says so.** What fails before the job is queued is published
  as not submitted (no syncobj changes) and signalled as failed; what fails later signals the fence as failed, and
  the context's next call hears `-EIO` if it is banned.
- **Addresses used again.** A binding that is in the way of a submission (another buffer at the address, or the
  same buffer somewhere else) is dropped only while nothing of the file is queued or running. If jobs are queued,
  the call first waits for them, as i915 does.
- What the submission waits for is the queue's to wait for, not the program's.
- Destroying a context first waits for the file's queued jobs.

**Open:** two threads that submit on one file at once can drop each other's bindings before either job runs
(the GPU would read the scratch page: no other memory, but wrong). It needs a lock per file that may be held
while sleeping.

## Engine back end

`execlists.c` runs **one batch at a time**, on the render engine (RCS) or the copy engine (BCS), by execlist
submission. The [core's queue](gpu-device.md#the-job-queue) calls it from its task, which waits by polling; the fence
signals when the batch is done. An interrupt for completion and more than one batch given to the GPU at a time are
**Planned**.

| Step | What happens |
|---|---|
| first submission | DMA remapping must be off; both forcewake domains; both engines unused (ring not enabled, head = tail); global GTT entry 0 present and the back end's range empty; both engines reset. Any other state: `-ENODEV`, having written forcewake only. What the look at the engines, the screen and the global GTT finds is judged again at the next submission ([below](#where-in-the-global-gtt)); the rest is refused for good |
| first submission of a context on an engine | 22 pages of image and one of ring, mapped in the global GTT; `lrc_state_init()` |
| each submission | forcewake; one request in the ring; the new tail in the image; PAT, `RING_MODE`, status page address, `STOP_RING`; the registers of `gt.c`; the descriptor to the submit port |
| done | the request's sequence number is in the engine's status page and the engine reports idle |
| not done in 2 s | the engine's registers, the units' "done" bits, the fault registers, the ring head and both sequence numbers are logged ([below](#a-batch-that-does-not-finish)); the engine is reset, the fence fails, the context is **banned** (`-EIO` from then on) and counted in `GET_RESET_STATS` `batch_active` |
| a reset fails, after a hung batch, at the take-over or while the default state is recorded | the back end is **lost**: every submission is `-EIO`, a waiting program gets that error, and no page the GPU was ever given is reused until a restart ([A lost GPU](#a-lost-gpu)) |
| kexec, restart, power-off | [the engines are stopped](#stopping-for-a-kexec-or-a-restart) |
| context destroyed, file closed | its images leave the global GTT and are freed (`release()`); `IGD_RENDER_TEST=1` then puts the engines back when no context is left (`igd_execlists_stop()`) |
| buffer unbound | the engines' TLBs are invalidated, after the running job, if a context that still exists has run in that address space. Otherwise nothing is written: every request forgets cached translations before its batch |

- **Register writes** go through one function with a list (`allowed()`): forcewake, the reset, the two engines'
  set-up and submit registers, the global GTT flush, the two TLB invalidations, the PAT, the registers of `gt.c`
  and the 738 global GTT entries of the back end's range. No display register is in it.
- **Global GTT.** The back end uses a range of 738 entries, by default from 512 MB on (entry `0x20000` and up):
  two status pages and 32 context slots. The display driver allocates below 256 MB, so the two do not meet
  ([where in the global GTT](#where-in-the-global-gtt)). Sharing one allocator (`ggtt_range.c`) is **Planned**.
- **32 contexts** have an image at one time, of all files together; one more is `-ENOMEM`.
- **A restored context.** The first run of an image restores nothing; later runs restore what the engine saved
  (`lrc_state_resume()`).

### Where in the global GTT

The firmware fills only the first 64 MB of the table (entries `0` to `0x3fff`, one linear piece of stolen memory with
the screen in it). What the rest holds is not defined. On the target PC it read as not present at some boots; after a
cold start on 26 December 2026 it was noise (`0x04000` = `0x206eb4cb9d81cf15`, `0x08000` = `0xfff75adf108c8429`,
`0x1fff8` = `0x1e0298a7a3edf17d`, `0x3ffff` = `0x53f6ad8d637ade95`): DRAM nobody had written, so the present bit is
chance. i915 has the same table and writes every unused entry itself at start (`intel_ggtt.c`, `init_ggtt()`); it
trusts nothing there.

**What tells noise from a mapping.** A client Gen12 entry is an address in bits 45:12 (i915
`GEN12_GGTT_PTE_ADDR_MASK`; the manual gives fewer) and the present bit. Nothing that writes a table sets bits 63:46.
An entry counts as **real** if it is present, bits 63:46 are clear and the address lies below the top of the memory
map, stolen memory included (rounded up to a power of two). The other low bits are ignored, which errs towards
"real". Noise sets bits 63:46 in all but one case in 262,144.

**The rule**, all by reads apart from the forcewake of the video engines:

1. **The firmware's block** is the linear run of real entries from entry 0. No entry 0, no run.
2. **The display** reads only inside it, or inside what the display driver has mapped for the screen (its flip
   buffers and its cursor): of every plane of a powered pipe that is enabled, the programmed and the live surface plus
   the size; of every cursor that is on, the same with the size of its mode. The sizes come from `ggtt_plane_bytes()`
   and `ggtt_cursor_bytes()` in `ggtt.c`, which the display driver uses too: the lines as programmed, never rounded
   up, since a buffer is mapped to its size. A tiled or rotated plane refuses.
3. **Engines and fences.** Render, copy, video decode and video enhance are idle and nobody set them up (the video
   ones are looked at with forcewake of their own domains). Their status page, ring start and context registers,
   and the 32 fence registers, name no address inside the range. The display side applies the same step before it
   takes its range (`ggtt.c`, `ggtt_pointers_look()`): it asks for GT and render forcewake itself, holds the render
   engines' lock meanwhile, and takes nothing when a domain is already held or a video engine is in use.
4. **The range** (738 entries and 8 guards on each side) starts at `0x20000`, or in steps of `0x400` after it. It
   lies at least 64 MB above the block, ends below `0x40000` and stays `0x4000` entries clear of the end of the
   table, whose size is read from the chip (`GGC`); a table under 2 MB refuses.
5. **Every entry** of the range and its guards is read, and each decides by itself: it is not present, or it cannot
   be a mapping. One real entry rules the range out; the next is tried. What the rest of the table holds is not asked.

**A refusal is not kept.** The screen moves: page flips are switched on and off, and a program that drew it ends.
A take-over that finds an engine in use, the screen outside, or no range to take is therefore refused for that
submission only; the next one looks again. The log says so once, and again only when the verdict changes.

(Until 27 December the size of a plane was rounded up to 32 lines here. At 1080 lines that reached 7 pages past the
second flip buffer, so a take-over while it was on the screen was refused, for good: on the PC every program then
failed to make a Vulkan device until a restart.)

**Why each entry alone, and no test of the table as a whole.** The first form of this rule took present entries only
if 256 samples of the table above the block looked like noise (no value twice, three in four with bits above 45).
The PC refused: cold DRAM repeats itself (`0x04000` and `0x20000` differ in 2 bits), and the log does not tell which
of the three conditions failed. Nothing about memory nobody wrote can be counted on, except that it is nobody's.

**How likely a free range is.** For noise with independent, even bits an entry is taken for real with probability
1/2 (present) x 2^-18 (bits 63:46) x 2^-10 (bits 45:36, with the top of memory at 64 GB) = 2^-29, so a range of 754
entries holds one with probability 1.4e-6, and there are 127 ranges to try. Bits leaning to 1 only lower it. Bits
leaning to 0 raise it: with three bits in four zero about 6 % of the ranges are ruled out; with nine in ten about 98 %,
leaving two or three; further still the take-over is refused, which is the safe side.

**What the rule takes on trust.** That a mapping somebody relies on has bits 63:46 clear (i915 writes none of them
for this chip; the firmware's block has none) and points at memory (an integrated GPU's global table maps system
memory and stolen memory). An entry that fails either is written over even if the hardware would follow it.

**While the engines are taken over** every entry of the range and its guards maps a page of ours: a scratch page,
or the status page, image or ring that belongs there. What the engine reads ahead cannot meet an unwritten entry.
Each write is read back.

**Given back** by writing 0 (not present) to every entry, a flush and the two TLB invalidations. The old values are
not restored: they were not present, or noise, and noise with the present bit sends a stray access to a random
address, where an absent entry only faults. An entry that does not read back leaves the GPU lost: nothing more runs
and the pages are kept.

**Who else could use these entries.** The display engine uses the table only through planes and cursors (step 2;
FBC's buffer is an offset into stolen memory, and no other display reader of the table is switched on by the
firmware or MeoOS). The GuC is never loaded, and i915 keeps its part at the top of 4 GB, above everything here. The
HD Audio controller, and with it HDMI sound, has its own DMA and does not look at the GPU's table. MeoOS's display
driver allocates below 256 MB; where it has mapped planes there, step 2 finds them outside the block and refuses.

**A dump of the table.** `ggttdump /root/ggtt.bin` (root, a build with `IGD_RENDER`) writes every entry and the
display registers to a file. It only reads and takes no forcewake, so it can run first on a machine.
`tests/host/ggtt_check.c` runs the kernel's own `choose_range()` on such a file on the development computer
(`make -C tests/host OUT=<dir> <dir>/ggtt_check`).

### Context image and ring

`lrc.c` writes the Gen12 words that the command streamer reads, as i915 v6.12 lays them out: the register state
of a context that has never run (render and copy engine; restoring nothing, or all of a copied default image),
one request in a ring (invalidate, [a change of file's registers](#what-one-program-leaves-behind), batch, flush,
sequence number, interrupt) and the execlist descriptor. The tests check the positions against i915's names for
them. The [engine back end](#engine-back-end) maps these pages and writes the descriptor.

**A command is as long as its header says.** The low bits of a header are the length in words minus 2.
`MI_FLUSH_DW` with a 64-bit address has four words, so its length field is 2 (`MI_FLUSH_DW + 1` in i915, whose
constant alone is the old three-word form). With 1 the engine takes no value, and reads the value word as the next
command: the copy engine then runs the batch and never writes the sequence number. Only the copy engine's
request uses this command; the render engine's ends with `PIPE_CONTROL`. The tests therefore walk a request by
the lengths in its headers.

### A batch that does not finish

Before the reset, the log shows `HEAD`, `TAIL`, `CTL`, `START`, `ACTHD`, `IPEIR`, `IPEHR`, `EIR`, `MI_MODE`,
`EXECLIST_STATUS`, `BBADDR`, `DMA_FADD`, `INSTDONE`, `INSTPS`, the render units' `INSTDONE` words, `RING_FAULT`
with the fault's address, `AUX_ERR`, `GAM_DONE`, the ring head saved in the context image, the tail submitted, the
sequence number expected and the one in the status page. A batch that does finish is followed by a look at `EIR`
and `RING_FAULT`, which are logged when they are not zero. A sequence number that is one behind with the engine idle and `HEAD` at `TAIL` means
the commands ran through and the completion write is wrong; a `HEAD` short of `TAIL` names the command the engine
stopped at (`ACTHD`, `IPEHR`).

## A lost GPU

The GPU is **lost** when an engine cannot be reset, an entry of the global GTT cannot be taken back or does not take
its value, or a TLB invalidation does not finish. It stays lost until the machine restarts.

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Ready : first batch, engines taken over
    Idle --> Refused : the machine is not as expected
    Ready --> Idle : last program gone, engines put back
    Ready --> Lost : reset, unmap or invalidation fails
    Lost --> Watched : flush once, tell the user
    Watched --> Watched : every 5 s, the GPU is quiet
    Watched --> Restarting : it runs, faults or the table changed
    Lost --> Restarting : test build (IGD_LOST_RESTART=1)
    Restarting --> [*] : restart through the firmware
    Watched --> [*] : the user restarts
```

| While lost | How |
|---|---|
| no work | the guard refuses before anything is touched; `open`, `GEM_CREATE`, `EXECBUFFER2` and the timestamp answer `-EIO`; the batch that was running ends its fence as failed |
| the desktop | the CPU draws it. The composer's calls fail, and a composer started again cannot open the device |
| kexec | refused; a restart or power-off goes through the firmware |
| bus mastering | stays on: the screen is scanned out through the same PCI function. The ring of each command streamer is stopped (`MI_MODE`) instead. Only a kexec, restart or power-off that finds the GPU not stopped turns it off |
| memory | nothing the GPU was given is freed or reused ([below](#what-stays-taken)) |
| the user | the filesystem is flushed once, from a task of its own, waited for 30 s at most; then one notification that stays until it is closed: the graphics stopped, save and restart |

**The machine restarts by itself** only where leaving it up is not safe. Every 5 s, under the guard's deadline,
`igd_execlists_watch()` looks at:

| Restart if | How it is seen |
|---|---|
| an engine still runs | `HEAD`, `ACTHD` read four times, 100 us apart; they differ, among themselves or from the last look, at two looks in a row |
| a fault after the loss | `RING_FAULT` records one that differs from what the first look found |
| the global GTT changed | all 754 entries of the back end's range against their values at the first look, about 1 500 register reads; needs no forcewake |

Then, as in a test build: the deadline that nothing can cancel is armed (30 s + 2 x 60 s), the filesystem is flushed
again, the user is told that the computer restarts in one minute, and it does.

If the GPU does not give forcewake, its engines and fault register cannot be looked at: the table is still checked,
and the machine stays up.

**A frozen machine** (a core that hangs on a register, for example) is reset by the guard's deadline as before.
Nothing can be flushed or said at that point.

**Test kernels** are built with `IGD_LOST_RESTART=1` (the default of `IGD_RENDER_TEST=1`): a lost GPU restarts the
machine after the flush and 60 s, without watching.

### What stays taken

Everything the driver had from the page allocator at the moment of the loss, also after its programs have gone:
buffers and page tables (`render.c` counts them; the log says how much), and the engines' own pages (at most 32
context images and rings, the status and scratch pages and the default images: about 3 MB). Kernel heap the GPU
never sees is freed as usual. Nothing new is allocated, so it cannot grow. It can be large: it is what the programs
held, at most 8 open files and a quarter of the RAM for each program.

**Page tables are never mapped in a GPU address space**, so a batch still running cannot write one. A leaf entry is
written by `ppgtt_bind()` only, with the pages of buffers (`render.c`), of the kernel's test batch and of the test
programs (`testbatch.c`), and by `fill()` with the scratch page. Table pages come from `table_new()` and
`ppgtt_init()` and are only ever named by directory entries. The global GTT maps context images, rings, status and
scratch pages, and a batch cannot use it (`igdperm`). `render_test` walks a tree and checks that no leaf leads to a
table.

## Stopping for a kexec or a restart

The system has one call into the display hardware before a kexec, a restart or a power-off:
`display_restore_firmware(true)`, which reaches `intel_igd_restore()` of `igd_c3os.c` unless the driver was given up
([gpu-driver-module.md](gpu-driver-module.md#giving-the-gpu-up)). The render side is stopped from
there (`intel_render_shutdown()`, `igd_execlists_shutdown()`), before the display's release, with interrupts off and
the other cores parked. So it takes no lock, does not sleep, and every wait is bounded. It works from whatever it
finds: a program that holds `/dev/gpu0`, a batch that still runs, or a take-over or put-back that another core was
in the middle of. A build with `IGD_RENDER=1` but without `IGD=1` has no such call: there `kexec` stays refused while
the global GTT maps the driver's pages.

```mermaid
sequenceDiagram
    participant K as kexec or power.c
    participant D as igd_c3os.c
    participant E as execlists.c
    participant G as GPU
    participant P as pci_stop_all()
    K->>D: display_restore_firmware(true)
    D->>E: intel_render_shutdown()
    E->>E: refuse further submissions
    E->>G: forcewake, wait up to 500 ms for a running batch
    E->>G: reset render and copy, check that both halted
    alt both halted
        E->>G: registers as before, global GTT range to 0, TLBs invalidated
    else an engine did not halt
        E-->>D: false: nothing is unmapped or freed
    end
    D->>G: display: planes to the firmware's buffer, then its own GTT entries to 0
    opt either side failed
        D->>P: pci_set_stop(00:02.0, a hook that answers false)
    end
    K->>P: pci_stop_all()
    P-->>K: false after a failure: kexec restarts through the firmware
```

What is written, in order, all behind `allowed()`:

| Step | Registers | Bound |
|---|---|---|
| forcewake | `0xA188`, `0xA278` | 50 ms an acknowledge; with a lost one, nine more tries, about 1 s a domain at worst |
| a running batch | none (reads) | 500 ms |
| reset, render (`0x2000`) then copy (`0x22000`), both whatever the first answers | `+0x9C` stop ring, `+0xD0` request and release, `0x941C` twice | 100 ms idle, 10 ms ready, 10 ms a reset |
| [halted?](#is-a-reset-engine-halted) | `+0x9C` stop ring | 100 ms, then two looks 100 us apart |
| as before the take-over | `+0x29C`, `+0x80`, `+0x9C` of both; PAT `0x4800`-`0x480C`; the registers of `gt.c`; `0x7014`, `0x7040`, `0x23BC`, `0x223BC` | |
| give the range up | 754 entries at `0x800000`, read back; `0x101008`; `0xCED8`, `0xCEE4` | 10 ms each invalidation |
| release forcewake | `0xA278`, `0xA188` | as above |

The render side enables no interrupt, so none is turned off; the display's are, if they were on.

**What the next kernel can rely on** after a clean stop: both engines were reset, no engine register names an
address of the old range, the range is not present, and the screen is on the firmware's buffer. After a failed stop
there is no next kernel without a reset of the machine: the PCI hook makes a kexec go through the firmware, and a
restart or power-off resets the chip anyway. Nothing that the GPU might still reach was unmapped or handed on.

### Is a reset engine halted?

The reset's own "done" is not taken for it. With the stop bit of the ring set, the engine must report idle
(`MI_MODE` bit 9) or have an empty ring (`HEAD` at `TAIL`), and `HEAD` and `ACTHD` must read the same twice. This is
how i915 judges a stopped engine (`gt/intel_engine_cs.c`, `intel_engine_stop_cs()`, which has seen the idle bit stay
clear on an empty ring). `CTL` and `EXECLIST_STATUS` are logged and not judged: what they read
after a reset has not been seen on a machine. **None of the stop has run on hardware.**

## What i915 sets up

Mesa ANV is written for a GPU that Linux's i915 has prepared. `gt.c` holds what that is on Rocket Lake, and
`lrc.c` puts its part into the context and the ring. Programs have drawn with it on the UHD 730; which of the entries are needed is not known.

| What | Where it goes | When |
|---|---|---|
| Workaround and tuning registers (11): clock gating, row and sampler chicken bits, `CMD_CCTL` of both engines | registers, written by the kernel | before every batch (an engine reset loses some) |
| MOCS: how each of the 64 indexes a program names is cached (`tgl_mocs_table`), global and L3 table | registers (`0x4000`, `0xb020`) | before every batch |
| Registers a batch without privilege may also reach: four of the render engine (depth and invocation counts read only), the copy engine's context timestamp (read only) | each engine's `FORCE_TO_NONPRIV` slots, the unused ones naming `NOPID` | before every batch |
| Context workarounds: five on the render engine, `BLIT_CCTL` on the copy engine | `MI_LOAD_REGISTER_IMM` in the context's first request; the engine saves them in the context | once per context and engine |
| What the last file may have left: 92 registers ([which](#the-registers-a-batch-may-write)) | ring | a change of file on the render engine |
| Aux table invalidation (`0x4208`, `0x4248`), waited for by a semaphore on the register | ring | every request, before the batch |
| State cache invalidation (`CS_DEBUG_MODE2`, render) | ring | every request, before the batch |
| Render power state (`R_PWR_CLK_STATE`): the one slice, powered | context image | every context |
| Timestamp: frequency from the chip's figures, value by `REG_READ` | `GETPARAM`, a register read | on request |

`igd_execlists_stop()` gives the registers their old values back.

Left out: i915's indirect context batches (the context timestamp and command buffer workarounds), the "golden"
image of a context that has run once, power management beyond holding forcewake and, with `IGD_CLOCK=1`, the
[clock request](#the-gt-clock), and the video engines.

## The GT clock

The render and copy engines run on the GT's own clock. A kernel that never asks for one leaves it where the
firmware, or the kernel before a `kexec`, had it.

| Register | Offset in BAR0 | Read for | Source |
|---|---|---|---|
| `RP_STATE_CAP` | `0x145998` (MCHBAR `0x5998`) | the chip's clocks: RPn, the lowest (bits 23:16), RP1, sustained (15:8), RP0, the highest (7:0), in 50 MHz | datasheet 3.3.29; offset in BAR0: `intel_mchbar_regs.h`, `intel_rps.c` |
| `RPNSWREQ` | `0xA008` | the clock software asks for, bits 31:23 in 50/3 MHz; GT domain | `intel_gt_regs.h`, `intel_rps.c` |
| `RP_CONTROL` | `0xA024` | whether the power unit takes such a request; GT domain | `intel_gt_regs.h`, `intel_rps.c` |
| `RPSTAT1` | `0x1381B4` | the clock now, bits 19:11 in 50/3 MHz; 0 while the GT sleeps (RC6) | `intel_gt_regs.h`, `intel_rps.c` |
| `GT0_PERF_LIMIT_REASONS` | `0x1381A8` | what holds the clock down now (bits 15:0) and what has since the log was last cleared (31:16) | `i915_reg.h`; the meaning of the bits: datasheet 3.3.16 |

| `GT_CORE_STATUS` | `0x138060` | whether the GT is awake (bits 2:0: 0) or in RC6 (3) | `intel_gt_regs.h` |
| `GT_GFX_RC6` | `0x138108` | time spent in RC6, in counts of 1.28 us | `intel_gt_regs.h`, `intel_rc6.c` |
| `RC_CONTROL` | `0xA090` | whether RC6 is enabled; GT domain | `intel_gt_regs.h`, `intel_rc6.c` |
| `SA_PERF_STATUS` | `0x145918` (MCHBAR `0x5918`) | the ring clock (ratio in bits 31:24, times 100 MHz) and the memory QCLK (ratio 9:2, times 100 or 133.33 MHz by bit 10) | datasheet 3.3.17 |

The source files are of Linux v6.12 `drivers/gpu/drm/i915` (MIT, NOTICE.md); the datasheet is Intel's 11th
Generation Core Processor Datasheet, volume 2 (Rocket Lake, document 636761). It does not describe `RPNSWREQ`,
`RP_CONTROL` or `RPSTAT1`: for those there is i915 only. It says that a limit is reported only while the requested
clock is above the running one.

`igdclock` (root) shows them:

| Command | What it does |
|---|---|
| `igdclock` | the clock now and the requested one, the range, the limits, RC6, the ring and memory clocks, and the registers as read. It takes forcewake for those in the GT domain, after a running batch has ended |
| `igdclock 10` | samples every 5 ms for 10 s (at most 60): lowest, mean and highest clock, time in RC6, ring and memory clocks, two lines a second and two for all. No lock and no forcewake, so it runs beside a load without waking or delaying it; while the GT sleeps the actual clock is not counted and the request reads 0 |

`igdclock` writes no other register than forcewake, and not even that for a GPU that is lost, refused, or whose
forcewake somebody else holds. Once the GPU is lost it also leaves `RPNSWREQ`, `RP_CONTROL` and `RC_CONTROL` unread,
says so, and shows 0 for them.

### Asking for a clock (`IGD_CLOCK=1`)

**Off by default**, and **not run on hardware**. It stays off until the PC has shown that a low GT clock is what
made work slow there: one calculation took 21.4 ms where later ones took 4.9 ms, and with the GPU in use it did
not happen again, so a ring or memory clock, RC6 or a slow wake-up are candidates too.

With it the render side asks for a clock by these rules:

| When | What is written |
|---|---|
| take-over of the engines | the range is read. If `RP_CONTROL` bits 10:9 are not 2, they are set to 2 (`GEN9_RPSWCTL_ENABLE`: the power unit takes software's requests), the other bits as found |
| before a batch | RP0, the highest, if that is not the last request |
| 100 ms (`EL_CLOCK_IDLE_US`) without a batch | RPn, the lowest, with forcewake taken for the one write |
| that time is up while the engine lock is held | nothing; asked again 100 ms later |
| after an engine reset | RP0 again |
| engines put back: last file closed, `kexec`, restart, power-off | the request as found if it lies in the range, else RPn; then `RP_CONTROL` as found, if it was changed |
| a lost GPU | nothing |

Only `RPNSWREQ` (`0xA008`) and `RP_CONTROL` (`0xA024`) are written, beside forcewake. No voltage, power, ratio,
ring or memory limit is touched and nothing is asked of the pcode: the power unit still holds the clock within the
chip's power and heat limits, so a request is only a request. A capability register that reads 0 or all ones, or
whose three figures are not in order, means that nothing is written, with one line in the log.

**Why the highest, not RP1.** i915 starts at an efficient clock and moves by the load it measures; for a frame that
somebody waits for it goes straight to RP0 (`intel_rps_boost()`). A desktop draws a short job each 16.7 ms and
waits for it, so a rule that needs time to notice load would give each frame the old, low clock. Asking for RP0
needs no measurement and no interrupt: the work is done sooner and the GT sleeps again. RP1 (the sustained clock of
the datasheet) would be the choice if heat showed to be a problem; the power unit already lowers RP0 when it must.

Why `RP_CONTROL`: i915 writes it with these two bits set before it relies on requests (`rps_set_power()`,
`intel_rps_set_manual()`, "allow punit to process software requests"). Whether a request takes effect without
them on this chip is **not known**; `igdclock` shows what the firmware left.

The idle call is a one-shot software timer (`ksync.h`), armed after a batch and only while none is on the way; on
an idle machine there is none, so no core is woken. No periodic timer, and no write a batch: one a change.

The call runs on the one task of all kernel timers, so it never waits for the engine lock: a hung batch holds that
lock until its time-out (2 s) and would delay every timer of the kernel. It tries the lock (`rmutex_trylock()`); if
it is taken, work is running and staying high is right, so the one-shot timer is set again and nothing is written.

**Open: whether our `RP_CONTROL` takes effect.** On Gen12 i915 writes `RP_CONTROL` as `0x592` when it enables
clock control and as 0 when it disables it, while this driver changes bits 10:9 only and leaves the others as found.
Before a kernel with `IGD_CLOCK=1` is ever used on the PC, check with `igdclock` there whether this way takes effect.

## What only the real PC can answer

The register dump ([intel-gpu-design.md](intel-gpu-design.md#8-register-dump), `IGD_DUMP=1`) reads display
registers only: it writes nothing and takes no forcewake, which rules out the render engine's registers.

| Question | In the dump |
|---|---|
| PCI device id and revision | yes |
| BARs, size of the global GTT, stolen memory base, power state | yes |
| DMA remapping (VT-d) off for the device | yes |
| Global GTT entries the firmware set up | yes, around the framebuffer |
| Dual subslices and execution units (GT fuses) | no (`FUSE_STATUS` there is the display's) |
| Command streamer timestamp frequency | no |
| Forcewake: which domains, and that the handshake works | no |
| Whether the GuC is running, and whether plain execlist submission is accepted | no |
| Engine state the firmware left: ring mode, status page, execlist status | no |
| Caching: the PAT registers, the memory object control tables, whether the CPU sees the GPU's writes without a flush | no |
| That a context image as written here loads, and what a restored one looks like | no |
| Interrupts of the engines and the context status buffer | no |
| TLB invalidation after a page table change | no |
| Reset of a hung engine, and how long a hang takes to see | no |

The chip figures come first: without the fuses and the timestamp frequency (`struct igd_gpu_info`) no device is
listed. Everything from forcewake down needs writes, so a read-only dump cannot answer it.

## Lifetimes

A buffer belongs to no file: handles, mappings, descriptors and submissions of the core keep it. The driver
keeps a *binding* for each file that has given it a GPU address, in a list of the file and a list of the buffer.

- **`close()`** of a file unbinds everything in its address space and frees the tables. Its buffers may live on;
  nothing of them refers to the file any more.
- **`bo_free()`** unbinds the buffer from every file that still has it bound, then frees the pages.
- `GEM_CLOSE` alone does not unbind: the core has no driver hook for it. A buffer that stays alive elsewhere
  keeps its address in that file, so binding another one there answers `-EBUSY`. **Planned:** submission moves
  stale bindings out of the way.

## Caching

`GEM_CREATE` does not name a caching kind, so a buffer starts without one (`GPU_CACHE_UNSET`). `MMAP_OFFSET`
chooses it (`WB` or `WC`, through `gpu_bo_set_cache()`), or the core does at the first mapping (write-back). It is
chosen once: a later `MMAP_OFFSET` for the other kind is `-EINVAL`. ANV uses one kind per buffer.

The core writes back and drops the CPU's cache lines of a `WC` buffer before it can be mapped and before it is
freed ([gpu-device.md](gpu-device.md)). The driver writes a buffer through the kernel's mapping only while it
zeroes new pages, before that, so it flushes nothing itself.

The GPU's page table entries are write-back for every buffer: the CPU's accesses stay coherent with the shared
cache (LLC). **Display scanout does not snoop**, so a buffer that is scanned out needs more than a `WC` CPU
mapping. **Planned**, before any buffer of this driver is scanned out.

## Page tables

Each open file has its own 48-bit address space: four levels of 512 eight-byte entries, 4 KB pages only. An
entry holds the physical address, present (bit 0), writable (bit 1) and the PAT index in bits 3 and 4
(0 write-back, 1 write-combining, 2 write-through, 3 uncached), as i915 v6.12 does for Gen12. The engine
back end programs the PAT registers to match.

- **Scratch.** An entry nothing is bound to leads to a scratch page, through a scratch table of each level. A
  stray access of the GPU reaches that page and no other memory. The scratch page is writable.
- **All or nothing.** A bind that meets a used entry or runs out of memory changes no mapping.
- **Tables** are made when first needed and freed when empty.
- **Softpin.** User space chooses the addresses, in canonical form.

```mermaid
sequenceDiagram
    participant S as submission
    participant R as render.c
    participant P as ppgtt.c
    participant G as GPU
    S->>R: igd_render_bind(buffer, address)
    R->>P: ppgtt_bind(pages)
    P->>G: table words, flushed from the CPU cache
    Note over R: last reference of the buffer
    R->>P: ppgtt_unbind
    P->>G: entries back to scratch, then invalidate
    R->>R: free the pages
```

**The rule that keeps memory safe:** there is no IOMMU, so a page or a table goes back to the system only
after `invalidate()` has returned. The core already keeps a buffer until the fences of the submissions that
name it have signalled.

## Global GTT

`ggtt_range.c` hands out address ranges from the top down and can reserve what the firmware mapped. It only
does the arithmetic. The display driver still has its own allocator (`igd_ggtt_map()`); moving it onto this one
is **Planned**. Until then the engine back end keeps to a fixed range above what the display driver allocates from
([Engine back end](#engine-back-end)).

## What Mesa ANV needs from syncobjs

Read from Mesa 26.3.2, for Gen12 with LLC through the i915 interface: unmodified ANV requires timeline
syncobjs (`anv_physical_device.c`, lines 3161 to 3163) and `I915_PARAM_HAS_EXEC_TIMELINE_FENCES`
(`i915/anv_device.c`, line 118). The core has binary and timeline syncobjs, so Mesa needs no patch for them;
the parameter is one of the `GETPARAM` answers above.

## Device discovery

ANV finds its device through libdrm, and the real library reads `/sys`, which MeoOS does not have. `tools/anv/libdrm.c`
replaces it (`libdrm.so.2`): one device, `/dev/gpu0`, reported as a PCI device of vendor `0x8086` at
`0000:00:02.0`, where an integrated Intel GPU always is. The driver name `i915` comes from `VERSION`. It also
passes on the syncobj and PRIME calls. It builds for amd64 and defines every `drm` symbol ANV imports.

**Tried in QEMU (amd64, 2026-12-26)** with the packages of [vulkan-package.md](vulkan-package.md#amd64-anv): the
driver of this tree behind `/dev/gpu0`, made-up chip figures and, in a throwaway file that is not in the
repository, an engine that runs nothing and reports every job done at once.

| Step | Result |
|---|---|
| `pkg install` of `vktest` and `tri`, `meo-vulkan` with them | installed, 34 MB |
| `vktest` | one device, `Intel(R) Graphics (RKL GT1)`, Vulkan 1.4.363; logical device, queue, mapped memory; its first submission returns; `FAIL` on the first pixel, as nothing ran |
| `tri` | device, render pass, pipeline (both shaders compiled), one submission, fence; `FAIL`: no pixel drawn, as nothing ran |

Each program made two submissions: the one of the device's set-up and its own. This says nothing about the GPU.
It shows that no call of the system or the driver is missing up to the point where the hardware takes over.

Calls the driver refused on the way up (seen in an earlier try), which ANV went on without:
`GEM_GET_APERTURE`, `GEM_GET_TILING`, `GEM_USERPTR`, `CONTEXT_SETPARAM` of a priority, `CONTEXT_GETPARAM` of the
VM and the `GETPARAM`s `PERF_REVISION`, `PXP_STATUS` and `HUC_STATUS`.

It takes the device id and the revision from `I915_GETPARAM`.

## What Mesa needs from the system

Besides the driver: syncobjs and PRIME on `/dev/gpu0`, the amd64 dynamic loader, and a `memfd` of 1 GB, of which
only a few pages are used (large `memfd`s, [filesystem.md](filesystem.md)). Mesa also
prints that it disables its shader cache when it cannot make a folder for it.

### Permission of a test program

A program gets the `gpu` permission by declaring it: it is then granted without a question, until the user
switches it off ([sandbox-design.md](sandbox-design.md#permissions)). That holds for a program run from a path
too. Rust: `meokit::app_manifest!([Permission::Gpu]);`. C: an ELF note in the section `.note.c3os`
([sandbox-design.md](sandbox-design.md#manifest)):

```c
__attribute__((section(".note.c3os"), used, aligned(4))) static const struct {
    uint32_t namesz, descsz, type;
    char name[8];
    uint16_t version, size;
    uint32_t request, flags, reserved;
} manifest = { 5, 16, 1, "MeoOS", 1, 16, 1u << 20 /* gpu */, 0, 0 };
```

## What protects the machine

A program's batch is memory the program wrote and the GPU reads. What keeps a wrong one from doing harm:

| Protection | What it covers | Seen on hardware |
|---|---|---|
| **One address space per file** (`ppgtt.c`). The batch is started with `MI_BATCH_BUFFER_START` from the per-process tables; an address that nothing is bound to leads to a scratch page | the GPU reaches the file's own buffers and the scratch page, nothing else. There is **no IOMMU** behind it: these tables are the whole boundary | the translation of one store |
| **No privilege.** Such a batch cannot use the global GTT, and the command streamer turns register loads and other privileged commands into no-ops, except for registers of the context and the listed ones ([above](#what-i915-sets-up)). i915 relies on the same hardware check on Gen12 and parses no batch | the context images, the rings, other engines' registers | two of its checks (`igdperm`) |
| **Deadline per job** (2 s), then engine reset; the context is banned. A reset that fails stops all use of the engines and keeps their pages | a batch that hangs | **no** |
| **Page lifetime.** A buffer lives until the fences of the jobs that name it have signalled, and its TLB entries are invalidated before its pages are reused | use after free by the GPU | **no** |
| **The guard**: a 60 s deadline around each GPU operation that resets the machine, [the handling of a lost GPU](#a-lost-gpu), `kexec` refused after an engine could not be reset (and, in a build without the display driver or in guarded mode, while the GPU is being used); in its guarded mode also writes to the stick held | a driver or hardware fault that takes the machine with it | the first experiment |
| **The last resort** of an automatic restart: should the flush or the orderly restart not get there, a deadline of 150 s resets the machine. Every core keeps its timer on for it, nothing can move or cancel it, and the driver refuses all further work (`-EIO`) | a restart that hangs | **no** |

What it does not cover: a batch can hang the engine in a way no reset ends, and the engine can write any buffer
of its own file at any time. A fault in the GPU's own checks would not be caught by anything here.

**Who may run batches: root and [the composer](#the-composer)** at boot; other programs after
[the conditions](#before-a-program-without-root-may-submit). A
program still needs the [`gpu` permission](#permission-of-a-test-program) to open the device.

## On a PC

`make SOC=qemu-pc BUILD=build-amd64-render IGD_RENDER=1` links the render side. At boot, on a PC whose 00:02.0
is `8086:4C8B`, it reads the PCI configuration, maps the registers and registers the driver behind `/dev/gpu0`
(virtio-gpu is then not used). The chip figures come from the table. **No register is read or written before a
program submits a batch.** On any other machine the build behaves as without the switch.

| Switch | Default | What it does |
|---|---|---|
| `IGD_RENDER=1` | 0 | the render side, and `gpurender` in the image; `EXECBUFFER2` runs for root and the composer only |
| `IGD_RENDER_GUARD=1` | 0 | starts in guarded mode, for debugging: each submission then takes about 20 s, with every step on the screen and in the log |
| `IGD_CLOCK=1` | 0 | the render side [asks for the GT clock](#asking-for-a-clock-igd_clock1) |
| `IGD_RENDER_TEST=1` | 0 | `IGD_RENDER=1` with the guard and the kernel's batch in place of the program's |

Before the engines are taken over, the driver stops if DMA remapping is on or unknown, the PCI function is not in
power state D0, or a forcewake bit of the driver (render or GT) is already set.

### The first experiment

The smallest run that shows the render engine working through `/dev/gpu0`: **one `MI_STORE_DWORD_IMM` in the
program's own address space**, from the program `gpurender` (`user/tests/gpurender.c`). It adds to the copy
engine experiment ([intel-gpu-design.md](intel-gpu-design.md)) the render forcewake
domain, the render engine, a walk of a per-process page table and a batch without privilege.
**Run on an i5-11400 on 2026-12-26** (commit c7dd1a4): `gpurender` passed on the render engine. `gpurender copy`
stored the value, but the batch counted as hung, because the request's `MI_FLUSH_DW` had a length of three words
([above](#context-image-and-ring)). With the corrected request, batches have ended on the copy engine (`igdperm`).

```sh
make SOC=qemu-pc BUILD=build-amd64-rcs IGD_RENDER_TEST=1 KEXEC=1
```

**Nothing is submitted and nothing is written to the GPU at boot**: the driver reads the PCI configuration and
the DMA remapping state, maps the registers and registers `/dev/gpu0`. No program of the image opens it by
itself. The first write happens when `gpurender` is run, from the console or over SSH. `gpurender copy` does the
same on the copy engine. It writes a poison (`0xdeadbeef`) to its buffer first and prints the buffer before and
after.

One more limit than a plain build has: **only the kernel's batch runs.** Every file has a page of the kernel's at
GPU address `0x400000000000` with one `MI_STORE_DWORD_IMM` of `0x5e2005e2` to `0x200000` (`render_guard.h`). The
program's batch is checked and bound like any other, but the engine is pointed at the kernel's. The rest of the
path (buffers, address space, context, ring, fences) is the real one.

A program that has never submitted makes the driver write nothing: freeing its buffers and closing its file leave
the GPU alone, whatever root left behind. (Engines that an earlier close could not put back are put back at root's
next close.)

While an operation touches the GPU (a submission, a TLB invalidation, the taking back of a closed file):

- the filesystem and the log are flushed, then every write to the stick is held (both writers, as in the copy
  engine experiment);
- each step is logged as `[igd-render] step N: ...` before its writes, followed by a pause of 1.5 s, with the
  kernel log on the screen;
- a deadline that each step moves away resets the machine after 60 s without one, from a timer interrupt or a
  core that spins for the kernel lock;
- `kexec` is refused, and stays refused for as long as the global GTT maps a page of the driver's: from the first
  submission until the engines are put back after the last close. After an engine reset that fails it stays
  refused and no page is reused ([A lost GPU](#a-lost-gpu)).

`gpurender` prints its result after about 20 s. The kernel goes on for about 20 s more: it invalidates the TLBs
for the two buffers, takes the context out and puts the engines back. **Wait for `the engines are as they were`**
before anything else; after it the registers, the PAT and the global GTT entries hold their old values, and
`kexec` works.

If a closed file cannot be taken back from the GPU (the stick cannot be flushed, or no forcewake acknowledge),
its contexts are forgotten in memory all the same. Their images stay mapped, and their pages taken, until the slot
is used again or the engines are put back. `kexec` is refused until then. The image of a context gets the
address of its file's page tables again before every batch.

#### Register writes

Offsets in BAR0, in order. These are the writes of one successful run, as `execlists_test`'s model sees them; all
go through `wr()`, which refuses any register outside `allowed()`, and the stick's writes are held around each
block.

| Step | Writes |
|---|---|
| forcewake (every block begins and ends with this) | `0x0a188` = `0x00010001`, `0x0a278` = `0x00010001`; at the end `0x0a278` = `0x00010000`, `0x0a188` = `0x00010000`. Bit 15 of the same two if an acknowledge is lost |
| reset both engines | for base `B` = `0x2000`, then `0x22000`: `B+0x9c` = `0x01000100`; `B+0xd0` = `0x00010001`; `0x0941c` = `2` (render) or `4` (copy), twice; `B+0xd0` = `0x00010000` |
| status pages | global GTT entries `0x20000`, `0x20001` (BAR0 `0x900000`..`0x90000f`); `0x101008` = `1`; the engine back end of `IGD_RENDER` covers its whole range first ([where in the global GTT](#where-in-the-global-gtt)) |
| context | global GTT entries `0x20002`..`0x20018` (23, BAR0 `0x900010`..`0x9000c7`); `0x101008` = `1` |
| engine set-up | `0x4800` = `3`, `0x4804` = `1`, `0x4808` = `2`, `0x480c` = `0`; `0x229c` = `0x00080008`; `0x2080` = `0x20000000`; `0x209c` = `0x01000000` |
| `gt.c` | the registers of [What i915 sets up](#what-i915-sets-up) (132 writes, the render engine's from `0x2000`, MOCS at `0x4000` and `0xb020`); added after the experiment ran |
| submit | `0x2518` = `0`, `0x251c` = `0`, `0x2510` = `0x2000211d`, `0x2514` = `0x00000020`; `0x2550` = `1` |
| buffer freed (each) | `0x0ced8` = `1`, `0x0cee4` = `1` |
| context taken back | entries `0x20002`..`0x20018` to 0; `0x101008` = `1` |
| engines put back | both resets as above; `0x229c`, `0x2080`, `0x209c` and `0x2229c`, `0x22080`, `0x2209c` to what was read before; `0x4800`..`0x480c` to what was read; entries `0x20000`, `0x20001` to 0; `0x101008` = `1`; `0x0ced8` = `1`, `0x0cee4` = `1` |

If taking over fails after the resets (a status page does not take its mapping, or an engine does not reset),
entries `0x20000`, `0x20001` are cleared if they were written, and `0x229c`, `0x2080`, `0x209c` and their copy
engine twins get back what was read, so no engine is left with `STOP_RING` set.

Besides these, the engine writes by itself: the context image, the status page, and the store into the program's
buffer. No display register and no PCI configuration register is written.

| Failure | What is seen | Way out |
|---|---|---|
| Something is not as expected | a `[igd-render]` line, `EXECBUFFER2 refused` | none needed |
| `gpurender` is not run as root | `the first experiment is for root only` | run it as root |
| An engine cannot be reset while taking over, or a status page cannot be unmapped | `the GPU is broken`, `THE GPU IS LOST`, a notification | save, then restart; a test build restarts by itself |
| The stick cannot be flushed | `not touching the GPU`, `EXECBUFFER2 refused` (`-EIO`) | none needed |
| The render forcewake is not acknowledged (never tried on this machine) | `no forcewake acknowledge`, refused | none needed |
| The context does not run | after 2 s `a batch did not finish` and the registers, `gpurender: FAIL, nothing was stored` | none needed |
| The batch runs but the engine's completion write does not arrive | the same, but `gpurender: FAIL, the store happened, ...` | none needed |
| The batch runs but its address does not translate (page table or PAT wrong) | `nothing was stored`, with or without `a batch did not finish` | none needed |
| The engine cannot be reset | `THE ENGINE CANNOT BE RESET`, `THE GPU IS LOST`, a notification | as above ([A lost GPU](#a-lost-gpu)) |
| A core or the machine hangs on a register access | the screen ends at a `step` line | reset after 60 s; else the power button |

## The first ANV experiment

Run on 2026-12-26: the triangle was drawn. The procedure:

1. **Kernel:** `make SOC=qemu-pc IGD_RENDER=1 KEXEC=1` (guard on), audited like every kernel for the PC, started
   with `kexec` from the running system, so that a power cycle returns to the stick's kernel.
2. **Order:** `gpurender`, then `gpurender copy` (the path that has run before, now with the registers of `gt.c`
   written and the program's own batch), and only if both pass, `tri`.
3. **Files:** as root over SSH, copy the three packages of `tools/venus/package.py --arch x86_64` to `/data`,
   signed with the keys of this kernel's build directory, then `pkg install` `tri` (the library package beside it
   comes along) and `sync`. These are writes to the stick, finished before `tri` touches the GPU. The kernel has no
   driver for internal disks at this base.
4. **Run:** `tri`, once, as root, from SSH, with the screen in sight. Nothing else opens `/dev/gpu0`.
5. **Keep:** `dmesg` and the program's output, fetched before any restart; then `kexec` or power off.

What it writes to the GPU, all through `wr()` and its list: the writes of
[the first experiment](#register-writes) (forcewake, resets, global GTT entries `0x20000` on, engine set-up,
submit, TLB invalidation, and at the end everything put back), and before each submission the 132 registers of
`gt.c`. The engine itself then runs ANV's batches, which load registers of the context and the listed ones and
write the program's buffers. No display register, no PCI configuration register and nothing outside BAR0.

`tri` makes two submissions; each is held, logged and waited for, about 20 to 30 s, and every buffer that is
freed while its context lives costs one more guarded TLB invalidation (about 10 s).

| What is seen | Meaning |
|---|---|
| `tri: device created` | ANV's set-up batch ran on the render engine and reported done |
| `tri: passed` | the triangle is in memory, pixel check included |
| `tri: drawn`, then `FAIL` with untouched pixels | the batch reported done but drew nothing: MOCS, state or cache flushes |
| `a batch did not finish`, with the engine's registers | the context is banned and the engine reset; `IPEHR` names the command it stopped at |
| `THE ENGINE CANNOT BE RESET` | fetch the log at once, then restart |
| the screen ends at a `step` line | the machine hung; the deadline resets it after 60 s, else the power button |

## Normal mode

The mode of every `IGD_RENDER=1` build. `IGD_RENDER_GUARD=1` is a debugging build that starts guarded;
`igdmode normal|guarded` switches either at run time, refused while the engines are taken. A submission that arrives
during a switch waits for it and is begun and ended in the mode the switch left.

| When | What happens |
|---|---|
| first batch | the filesystem is flushed once (nothing is held), then the engines are taken over, with every check of [Submission](#submission) |
| each batch | forcewake, the engine set-up and `gt.c`'s registers, submit, wait, release forcewake. No take-over, no restore, no pause; the first four batches log their times, then a summary every 5 s |
| a context or one of several files goes | its image is unmapped; the engines stay |
| the last file with a context closes | the engines are put back. The next batch takes them over again |
| `kexec`, power-off, restart while the engines are taken | [the engines are stopped](#stopping-for-a-kexec-or-a-restart) first |
| kernel panic | a reset of the whole machine, the GPU included |

### What a hang does, and to unsaved files

| What hangs | What happens | Files |
|---|---|---|
| a batch | after 2 s the engine is reset and the context banned; its program sees a lost device. Other contexts and programs go on | nothing is touched |
| the engine cannot be reset | no more GPU work; the user is told; the machine restarts by itself only if the GPU is not quiet, or in a test build | what programs had written is flushed; the user can save the rest |
| the kernel, inside a GPU operation | the machine is reset after 60 s | writes not yet on the stick are lost; normal mode does not hold or flush them first |
| the whole machine (no interrupt runs) | the power button | the same |

The second to fourth have not been seen on hardware.

### Measured on the PC

**2026-12-27**, a build with the display driver and the render side, started with `kexec`, 1920x1080 on pipe A:

| What | Result |
|---|---|
| display driver | took over the firmware's screen; the desktop was shown |
| `screenflip test` | `PASS`: 601 frames with flips at 60.019 Hz, no vertical blank missed |
| `igdperm` | `PASS`: blocked on both engines |
| `vkcompute` | `PASS`; 1920x1080, submit to fence 5.02 ms on average (4.23 to 6.67) |
| the composer | about 10 minutes, 6910 frames, no failure, no lost flip; its own report: a frame on the screen after 12.6 ms on average, 42 ms at most |

**2026-12-27, the safety tests**, the same chip, a build with the default state restored whole, started with
`kexec`. The first run on hardware of restoring whole, of the change of file and of the guard's fix.

| What | Result |
|---|---|
| `igdperm` | `PASS` in guarded mode (290 s) and in normal mode |
| `igdiso` | `FAIL`: `0x18400`, `0x18418`, `0x18434`, `0x18600` read by the next program; no other of 165 render registers (23 not written), none of the copy engine. The loads of the position engine's copies are newer than this run |
| `igdspec`, `igdhang` | `PASS` on both engines |
| default image | restored whole on both engines, no fallback |
| `vkcompute` | `PASS`; 1920x1080, submit to fence 4.91 ms (4.10 to 6.69) |
| `vk-triangle 20 1920 1080` | 1130 frames in 20 s (56 a second), window 1912x981 |

**2026-12-26**, Rocket Lake UHD 730, `vk-triangle` 320x320 for 60 s: 3597 frames (59 a second, paced by the display), first frame
after 118 ms; 10 792 batches, GPU 78 us on average and 133 us at most, the driver's submission 270 us on average,
forcewake release 5 us, take-over 56 ms (4.6 s in guarded mode, with its pauses).

### Where the time of a guarded batch goes

The first Vulkan triangle on the PC (`tri`, 61 announced steps after the two `gpurender` runs): each step pauses
1.5 s, so 91.5 s were pauses. Flushing and holding the stick comes on top; it and the time the GPU needed are
**not known**, because the log has no time stamps.

| Operations of that run | Steps | Pauses |
|---|---|---|
| first submission (take-over, new context) | 11 | 16.5 s |
| second submission | 5 | 7.5 s |
| 13 TLB invalidations as buffers were freed | 39 | 58.5 s |
| closing the file | 6 | 9 s |

In normal mode none of these pauses exist. The invalidations become a few register writes each.

### What an interrupt would save

The wait polls: every 5 us for the first 2 ms of a batch, then once per 1 ms tick. The batches measured above ended
within 133 us, inside the spin: an interrupt would save only processor time, about 0.2 ms a frame. Not worth the
MSI support in the amd64 port that it needs. The submission (270 us, mostly the register writes before each batch)
is the larger part.

### Where a submission waits

While programs use the GPU, the log has a line about every 5 s for the composer and one for all other programs:

```
[igd-render] programs: <n> jobs, mean us: prepare <a>, place <b>, waiting <c>, start <d>, run <e>; longest <f>
```

| Step | What it is |
|---|---|
| prepare | reading the request and its buffers |
| place | giving the buffers their addresses in the page tables |
| waiting | queued: for the [turn](#sharing-the-gpu), and for the work this one depends on |
| start | taking the locks and giving the batch to the GPU |
| run | from the start of the batch until it is seen to be done |

The task of the queue is woken by a new job and by every fence that signals. The entries of one page table are
flushed from the CPU cache together, not one by one. What the queue saves on the real GPU is not measured.

### Shader cache

Mesa keeps compiled shaders in `$MESA_SHADER_CACHE_DIR`, else `$XDG_CACHE_HOME`, else `$HOME/.cache`. A sandboxed
program may not write `$HOME`, so the cache is off today. The system should set `XDG_CACHE_HOME` to
`$C3_APPDATA/cache` for every program (the program loader, `proc/exec.c`): each program then has its own cache in
the folder it may write, removed with its data. The limit is Mesa's build option (32 MB per program,
`tools/anv/build.sh`). Whether Mesa's cache files work on MeoOS (they use a shared mapping) is **not tested**.

## Before a program without root may submit

**Root and [the composer](#the-composer) only at boot, in every build.** `igdaccess programs` lets programs with the
[`gpu` permission](#permission-of-a-test-program) submit; it is refused until `igdperm`, `igdhang`, `igdiso`,
`igdspec` and `igddeny` have all passed since the boot, and in guarded mode. Nothing is remembered across a reboot.

| Condition | How it is met | Test | Seen on hardware |
|---|---|---|---|
| a batch cannot load a privileged register or store through the global GTT | the hardware, with `GFX_MODE` bits 0 and 1 written 0 | `igdperm` | **yes**: both blocked on both engines |
| all `FORCE_TO_NONPRIV` slots hold what the driver chose | `gt.c` fills 20 | `igdperm` | **yes**: the processor reads 20 of 20 back; a batch has tried to change slots 10 and 11 only |
| no batch changes any of the slots | they are privileged | `igddeny` | no |
| no batch reaches `0x18590` and `0x185A0` | [two deny slots](#denied-0x18590-and-0x185a0) | `igddeny` | no |
| a batch that never ends is stopped, and only its context banned | 2 s, then an engine reset | `igdhang` | no |
| a program reads nothing the last one left | [the default state and a load on a change of file](#what-one-program-leaves-behind), own address spaces, zeroed pages | `igdiso` | **13 registers carried over** (26 December); since changed, not run |
| the copy engine's 22xx registers are protected (the manual says they are not), and no command outlives its batch | hardware; the request ends with what takes them back | `igdspec` | no |
| one program cannot take the GPU from the others | [sharing](#sharing-the-gpu) | host tests | no |

The manuals are Intel's **DG1** volumes (Gen12 LP, rev 2.21): no Rocket Lake command streamer volume was found, so
for this chip they are an inference until the tests have run.

### Sharing the GPU

One batch runs at a time and cannot be preempted. A program is a user's application (or a process without one).

| Limit | Value |
|---|---|
| GPU buffers it has made | a quarter of the RAM |
| context images | 8 of the 32 |
| turns | [the job queue](gpu-device.md#the-job-queue): [the composer](#the-composer) first; else the program that has had the least GPU time; a program that was away gets no credit |
| hung batches | 3 within a minute refuse that program's submissions for a minute; no other program is touched |

A program whose batches take almost 2 s makes every other wait that long for each of them.

### The composer

The process that draws the screen ([gpu-compositor.md](gpu-compositor.md)) may submit without root, and its
batches go first. The driver does not decide who it is: it asks the GPU core about the open file,
`gpu_file_composer(f)`. No `ioctl` argument, name or path can set the answer.

The answer is yes from the start of the composer's process, before it opens `/dev/compose`: `vkCreateDevice` submits
already ([gpu-compositor.md](gpu-compositor.md#who-may-compose)).

```mermaid
flowchart TD
    io["EXECBUFFER2 or REG_READ (timestamp)"] --> ask["gpu_file_composer(f)<br/>takes the composer's lock and gives it back"]
    ask --> gate{"root, or normal mode and<br/>(composer or igdaccess programs)?"}
    gate -- no --> perm["-EPERM; nothing queued, nothing written"]
    gate -- yes --> queue["the core's job queue"]
    queue --> again["the queue's task: still the composer?"]
    again --> run["guard lock, then engine lock: run the batch"]
```

| Rule | |
|---|---|
| asked | once at the start of each submission and each timestamp read, and used for that call only: a composer that was given up has lost the right at its next call (`-EPERM`) while it keeps `/dev/compose` open |
| lock order | the composer's lock is taken first and alone: the driver calls the core there with none of its locks held, and never while it holds one. Then the queue's lock (never held while the driver is called), guard lock, engine lock, buffer lock |
| guarded mode | root only, the composer included |
| priority | ahead of every ready program, whatever GPU time it has had; while one of them is ready, at most 4 of its batches in a row (`GPU_SCHED_COMPOSER_RUN`), then one of theirs. The batch that is running is not preempted |
| queue | 64 jobs: every open file's 8 pending submissions fit |
| limits | the same as for every program: memory, context images, the 2 s batch time, the hang refusal, the watchdog |
| a passed descriptor | the core refuses every `ioctl` on a file to any process but the one that opened it |

### What one program leaves behind

```mermaid
flowchart LR
    take["take-over"] --> def["default image<br/>(two empty contexts)"]
    def -- "all of it is restored" --> ctx["a new context"]
    ctx --> q{"same file as the<br/>render engine ran last?"}
    q -- yes --> batch["batch"]
    q -- no --> load["ring loads 92 registers"] --> batch
```

| What | Kept apart by |
|---|---|
| registers a context image holds | every new context restores the **default state**: after the take-over two contexts that run nothing are submitted, the second so that the first one's state is saved, and that image is copied, as i915 does. A context from the copy has no `MI_BATCH_BUFFER_END` written into its register state, so the engine restores all of it |
| registers no context image holds, and the data registers of predicates, draws and dispatches (render engine) | **loaded from the ring when another file's context runs** than the last one, before its batch: data registers 0, the slice chicken registers as found at the take-over with the contexts' workaround bits |
| `0x7014`, `0x7040`, `0x23BC`, `0x223BC` | compared before each batch with what the take-over found, and put back |
| `NOPID`, readable and 22 bits wide | written 0 before each batch |
| `MI_SUSPEND_FLUSH`, `MI_FORCE_WAKEUP` (copy engine) | every request ends by switching them off |
| `MI_USER_INTERRUPT` | the driver raises one itself every time; GT interrupts are off |
| memory | one address space per file, zeroed buffers, a scratch page of its own |

**Why registers carried over.** On the PC (26 December 2026) 13 of 30 registers were read by the next program
(`0x2400`-`0x2410`, `0x2418`, `0x2434`-`0x2440`, `0x2500`-`0x2508`). The image of a context that had never run was
a copy of the default image with a batch end written after its first block of registers, where an image with
nothing to restore ends. The engine stopped restoring there. In the order of the context image (TGL vol. 9,
"Register State Context") that block ends with `0x241C` and the general purpose registers, which did not leak;
everything after it did not come back, on the render engine also the pipeline state and the L3 registers, on the
copy engine everything after the page directory pointers. i915 writes that end only where nothing is restored
(`set_offsets()`, `gt/intel_lrc.c`). That this was the whole cause is **not yet seen on hardware**.

**Cost of a change of file:** one `MI_LOAD_REGISTER_IMM` of 92 registers and a stall. The longest request is then
252 words of the 512 a request has (two requests fill the ring of 4 KB). Nothing while one file's contexts run, and
nothing on the copy engine. The time has not been measured.

#### What the driver logs about the default image

The image was saved from a context that restored nothing, so it was submitted with an end command written at a
fixed dword of the register state (the **place**: `0xb9` on the render engine, `0x34` on the copy engine). A
context from the copy has no end written there, and the engine goes on into whatever the saved image holds. When
the image is recorded, before the first context that restores it, the driver logs, once per engine and boot, in
either mode:

```
[igd-render] default image render: place 0x000000b9, end command at 0x<e>, image bytes 0x00016000, dword at the place (0x<v>)
[igd-render] default image render: dwords from place - 2: 0x<-2> 0x<-1> 0x<v> 0x<+1> 0x<+2> 0x<+3> 0x<+4>, place (0xb9)
[igd-render] default image copy: place 0x00000034, end command at 0x<e>, image bytes 0x00016000, dword at the place (0x<v>)
[igd-render] default image copy: dwords from place - 2: ... , place (0x34)
```

The offsets are in dwords from the start of the register state (page 1 of the image). `end command` is the first
dword at or behind the place that reads `0x05000000` or `0x05000001`; it is found by value, so a register that
holds that number would be taken for it.

If the dword at the place is no command (bits 31:29 other than 0, 2 or 3: MI, blitter and 3D, i915's
`INSTR_*_CLIENT`), or there is no end command, the engine **falls back** until the machine restarts: the end command
is written at the place again, so new contexts load only the first blocks of registers, as before images were
restored whole. Registers then carry over between programs (`igdiso` may fail; those
[loaded on a change of file](#what-one-program-leaves-behind) still are loaded), so only root's tasks may submit on
that engine, the composer only if it runs as root; anyone else gets `-EPERM`. The other engine is not affected.

```
[igd-render] default image render FALLBACK: no command at the place: contexts load only the first part (igdiso may FAIL), only root submits (0x<v>)
[igd-render] default image render FALLBACK: no end command: contexts load only the first part (igdiso may FAIL), only root submits (0x<v>)
```

An end command **at** the place is not a fallback: the image is restored as saved, the engine stops at that dword,
and the driver says so:

```
[igd-render] default image render: the end command is at the place: contexts load only the first part (igdiso may FAIL) (0x<v>)
```

That a saved image has an end command within its pages is an **inference**: i915 v6.12 walks the default image
until one (`store_context()` in `gt/selftest_lrc.c`, MIT), but it bounds that walk to one page and stops at the
first 3D command. It has not been seen on this chip.

#### The registers a batch may write

From the manual, TGL vol. 8, "User Mode Non-Privileged Registers" (no Rocket Lake volume was found). "Saved": in
the context image of TGL vol. 9 (render) or the logical ring context of vol. 8 (copy), so restored per context.
"Tried": `igdiso` writes it as one program and reads it as another; "read": `igdiso` only compares what both read.

| Render engine | Kept apart by | `igdiso` |
|---|---|---|
| `0x2600`-`0x267C` (`CS_GPR`) | saved | tried |
| `0x2400`-`0x241C` (`MI_PREDICATE_*`), `0x2420`, `0x2430`-`0x2440` (`3DPRIM_*`), `0x2690`-`0x2698`, `0x2500`-`0x2508` (`GPGPU_DISPATCHDIM*`) | saved, and loaded 0 on a change of file (`0x241C` saved only) | tried |
| `0x23BC` (`MI_PREDICATE_RESULT_2`) | put back before each batch | tried |
| `0x2348`-`0x2354` (`PS_INVOCATION_COUNT`, `PS_DEPTH_COUNT`) | not in the image: loaded 0 on a change of file | tried |
| the other counts: `0x2300`-`0x2344`, `0x2290`, `0x22C8`, `0x22D8`, `0x22F0`-`0x22FC`, `0x2448`-`0x247C`, `0x24A0`-`0x24AC`, `0x25B0`-`0x25BC`, `0x25D0`-`0x25DC` | saved | tried |
| `0x5200`-`0x521C`, `0x5240`-`0x525C`, `0x5280`-`0x528C` (stream out) | saved | tried |
| `0x2158` (`BB_OFFSET`) | saved | tried |
| `0x4404`-`0x440C` (`TRTT` range and table) | saved | tried |
| `0x2094` (`NOPID`) | written 0 before each batch | tried |
| `0x7010`, `0x7018`, `0x7304` (slice chicken) | not in the image: loaded on a change of file | tried (one bit) |
| `0x7014`, `0x7040` | put back before each batch | read |
| `0x7000`, `0x7004`, `0x7008`, `0x7038` (cache modes) | saved | read |
| `0xB100`, `0xB118`, `0xB134`, `0xB138`, `0xB158`, `0xB15C` (L3) | saved | read |
| `0xE518`, `0x20C0`, `0x2084`, `0x2178`, `0x217C`, `0x4200`, `0x4204`, `0x4410` | saved | read |
| `0x2360`, `0x2364` (OA context) | saved | read |
| `0x4400`, `0x4414` (`TRTT` control and invalidation), `0x4208` (aux invalidation) | harmless: the first two are saved; writing `0x4208` starts an invalidation and holds nothing | not tried |
| `0x2960`-`0x2968`, `0x2AA0` (OA) | **not proven**: the image has an OA section whose registers the manual does not name. Performance monitor control, no data of a program | read |
| the position engine's copies, from `0x18000` ([below](#the-position-engines-copies)) | not in any image: loaded on a change of file; `0x18590` and `0x185A0` are [denied](#denied-0x18590-and-0x185a0) instead | tried; those two by `igddeny` |

##### The position engine's copies

The same table of the manual opens to a batch of the **render** engine these registers of the position command
streamer (base `0x18000`). That engine is never submitted to and i915 does not know it on this chip, so no context
image holds them: until they were loaded from the ring, the next program read what the last one wrote (seen on the
PC for four of them).

**Data** (62 registers) is loaded 0 on a change of file. The manual (TGL vol. 2c) gives no default for them.

| Data registers | What |
|---|---|
| `0x18310`-`0x18324`, `0x18338`-`0x18344` | vertex, primitive, shader and clipper counts (10) |
| `0x18400`-`0x1841C` | predicate (8) |
| `0x18420`, `0x18430`-`0x18440`, `0x18690`-`0x18698` | `3DPRIM_*` (9) |
| `0x18500`-`0x18508` | dispatch dimensions (3; the manual lists them for the compute streamer only) |
| `0x18600`-`0x1867C` | 16 general purpose registers of 64 bits (32) |

**Control** registers (4) may hold bits set by default or by a workaround, so each gets back **what the chip held
before the first program**: the ring stores them once per boot, in the request that records the default state
(`MI_STORE_REGISTER_MEM`), and the log names each value. One that does not answer is left alone and named.

| Register | What | Default in the manual | Loaded with |
|---|---|---|---|
| `0x18094` | `NOPID` | none given | the value found |
| `0x180C0` | `INSTPM`, a masked register | its bits 0 | `0xffff0000` and the value found |
| `0x18158` | `BB_OFFSET` | bit 0 (enable load) is **1** | the value found |
| `0x183BC` | `MI_PREDICATE_RESULT_2` | 0 | the value found |

The render engine's ring may load them: it is privileged, and batches without privilege already did. No wake of
their own and no idle engine was needed for a batch to write and read them.

###### Denied: `0x18590` and `0x185A0`

The manual's table lets a batch write these two as well. The driver cannot take back what one program leaves there, so
it **denies** them to every batch and never writes them itself:

| Register | What | Why it is not reloaded |
|---|---|---|
| `0x18590` | `PTBR_PAGE_POOL_SIZE` | the manual: a write must not lower it, and the hardware acts on a write |
| `0x185A0` | `OVR_CHICKEN2` | **not described** in the registers volume |

Two of the render engine's `FORCE_TO_NONPRIV` slots name them with bit 30 set (`gt.c`). The slots are written before
every batch anyway. The manual (TGL vol. 2c, `FORCE_TO_NONPRIV`): such a slot "will not allow access for a PPGTT batch
buffer to this register or range. This takes the highest precedence". Mesa ANV uses neither register.

**From the manual only, not seen on this chip:** that a batch can write the two at all, that the bit wins over the
manual's own table, that the slots of the engine that runs the batch are the ones that count (the position engine has
slots of its own at `0x184D0`), and that the copy engine reaches neither register. [`igddeny`](#the-deny-test) asks the
chip, and may show it for one of the two only [by inference](#the-deny-test). If the copy engine can read them, or write `0x18600`, two of its slots must deny them too.

| Copy engine | Kept apart by | `igdiso` |
|---|---|---|
| `0x22600`-`0x2267C` (`BCS_GPR`), `0x2241C`, `0x4484`-`0x448C` | saved | tried |
| `0x22200` (`BCS_SWCTRL`) | saved | tried (one bit) |
| `0x22204` (`BLIT_CCTL`, set by the context's workaround), `0x22178`, `0x2217C`, `0x220C0`, `0x4490` | saved | read |
| `0x223BC` | put back before each batch | tried |
| `0x22094` (`NOPID`) | written 0 before each batch | tried |
| `0x4480`, `0x4494` (`TRTT` control and invalidation) | saved | not tried |

**Only read by `igdiso`:** the OA registers `0x2960`-`0x2968` and
`0x2AA0`. A write of the OA ones is not shown to be harmless (`OAR_OACONTROL` enables counting; software is told not
to write `OAR_OASTATUS`), so whether they carry anything from a program to the next is **not known**.
The registers it only reads (`0x7000`, `0x7004`, `0x7008`, `0x7014`, `0x7038`, `0x7040`, `0x20C0`, `0x2084`,
`0x2178`, `0x217C`, `0x2360`, `0x2364`, `0x4200`, `0x4204`, `0x4410`, `0xE518`, `0xB100`, `0xB118`, `0xB134`,
`0xB138`, `0xB158`, `0xB15C`) are not proven by it: they are kept apart by the context image (the manual) or, for
`0x7014` and `0x7040`, put back before each batch. It names every register that did not hold a write.

`igdiso` also has one program's page at an address the other then reads. For each register that carries over it
prints what a new context read, what the first program left and what the next one read; then how many registers it
tried and how many of them did not hold the write (the read ones among them), for which nothing is proven. It runs
both engines and prints `PASS` for each when nothing is read back.

### The permission test

`igdperm` (`drivers/intel/privtest.c`; root; either mode) builds a batch in the kernel and runs it on the render
and then the copy engine. Each target is chosen so that a failed check changes nothing that matters:

| The batch tries, itself and from a chained batch | Target | Blocked if |
|---|---|---|
| `MI_LOAD_REGISTER_IMM` of a privileged register | slots 11 and 10 of `FORCE_TO_NONPRIV`, which name `NOPID`: write `NOPID`, read only | the slots read as before |
| `MI_STORE_DATA_IMM` to the global GTT | two unused words of the engine's status page | the words are unchanged |

Around the attempts the batch stores through its own tables and loads and reads back a general purpose register:
without those the answer is `INCONCLUSIVE`, not `BLOCKED`. `EMR` bit 2 is open for the run and `EIR` is logged and
cleared; the verdict rests on the targets. It proves these two checks, not the whole list. **Run on the PC: blocked on both engines.** The model of `tests/host/execlists_test.c` answers it in all three
ways.

### The deny test

`igddeny` (`drivers/intel/denytest.c`; root; normal mode, since guarded mode takes 20 s for each of some 120 batches)
asks whether the deny bit does what [the two deny slots](#denied-0x18590-and-0x185a0) need. It never writes `0x18590`
or `0x185A0`.

**One run on hardware, `INCONCLUSIVE`** (UHD 730, 2026-12-28, MeoOS 0.1.3). Every denied write of `0x18600` was flagged
in `EIR`, but the processor then read 0 there, not the value from before. The likely reason, not proven: while a slot
denies a register, the processor reads 0 from it too. The test now lifts the slot before the processor looks. **That
version has not run on hardware.**

**Neither form is read only.** `igddeny look` tries nothing, but it runs one batch that only stores, and so takes over
the engines: their set-up, the workarounds, the MOCS tables and all slots are written. Both say so when they run.

**Close the composer and every other program that uses the GPU first.** `igddeny` refuses to start while one has a
context there, and gives up (`INCONCLUSIVE`) if another program's batch runs beside it: that error flag could be taken
for the test's.

| Step | What a batch does | Passes if |
|---|---|---|
| 0, also alone: `igddeny look` | only a store; then the processor logs `0x18590`, `0x185A0`, `0x18594` and `0x2244` (`CTX_SR_CTL`) | none reads all ones |
| slots | writes a harmless value to all 20 slots of its own engine | all 20 read as before, and the engine flagged it |
| 1, render engine | writes `0x18600`, a general purpose register of the position engine, by each path, itself and from a chained batch: first allowed, then denied | both allowed writes are seen, the denied ones are not |
| 1, reads | reads `0x18600` by each path, itself and from a chained batch, allowed and denied | the allowed read gives the value, the denied one ran to its end and does not; **the form of the refusal is logged** |
| 2 | reads `0x18590` and `0x185A0` by each path, itself and from a chained batch | the answer is that of a refused read, not what the register holds |
| copy engine, reads | reads a register of its own, `0x18600`, then the two | the first works; the two are not read |
| copy engine, writes | writes a register of its own, then `0x18600`, never the two | the first works; `0x18600` keeps its value |
| end | the render engine puts `0x18600` back; the processor reads the registers of step 0 again | the two are unchanged |

| Path | Absolute | Relative to the engine's base (render: `0x2000`) |
|---|---|---|
| write: `MI_LOAD_REGISTER_IMM`, `_MEM`, `_REG` | yes | yes: offset `0x16600` |
| write: `PIPE_CONTROL` with its register load | yes | has none |
| read: `MI_STORE_REGISTER_MEM`, `MI_LOAD_REGISTER_REG` as the source | yes | yes: offsets `0x16600`, `0x16590`, `0x165A0` |

- **The borrowed slot.** Every batch gets all slots written anew, so the test has a hook behind that
  (`igd_execlists_deny()`): for batches of its own file only, slot 6 denies `0x18600`. It can take access away and
  give none. All 20 slots are read back just before each submission. After each batch the slot names `NOPID` again.
- **A refused read** may store nothing, 0 or something else: the manual says of `MI_STORE_REGISTER_MEM` "Register read
  is always performed". On `0x18600`, which holds a known value, each of these counts as refused, flagged in `EIR` bit 2
  or not. The two are judged by the same form.
- **Direct or inferred** is printed for each of `0x18590` and `0x185A0`, once for each engine. `direct`: every answer
  tells a refusal from a read. Where a refused read gives 0 without a flag and the register holds 0 it does not, and
  the refusal is only concluded; the result is then `PASS, by inference`. `not shown`: neither, and the test is not
  passed. In both cases all 20 slots were right just before the batch, and the batch ran to its end.

  | Printed | Concluded from what the same path did |
  |---|---|
  | `inferred` (render engine) | it read `0x18600` without the slot, and the slot stopped it |
  | `inferred (copy engine)` | it read a register of the copy engine's own; it did not give the marker that `0x18600` held, as the processor saw before and after; and no write of the marker by the copy engine reached `0x18600` |

  **These are two remaining gaps.** Nothing was then seen of that register itself. For the render engine, the slots that
  name the two are taken to work as the one that named `0x18600`. For the copy engine, no slot is involved: the two are
  taken to be as far out of its reach as `0x18600`.
- `FAIL` means a way through was found. `FAIL: INCONCLUSIVE` means that something proves nothing: a path that did not
  work when it was allowed, an unclear answer, a register another program's batch changed.
- **Not tried:** a write of the two; `MI_SEMAPHORE_WAIT` in register poll mode (it can only compare, and would wait for
  ever if refused); the MMIO remap bit of the register commands; relative offsets on the copy engine, whose base
  `0x22000` lies above these registers; a chained batch's writes to the slots (`igdperm` tries slot 10 that way).

## The tests of a machine over SSH

Root, on a PC whose kernel was built with `IGD=1 IGD_RENDER=1`, one command at a time, in this order. Each ends by
itself. Judge by the last line.

| Command | Passes with | Fails with | Ends within |
|---|---|---|---|
| `screenflip test 10` | `screenflip: PASS; ...` | `screenflip: FAIL...` | 25 s |
| `igdperm` | `igdperm: PASS: BLOCKED on both engines` | `igdperm: FAIL: ...` | seconds |
| `igdhang` | `igdhang: PASS on both engines` | `igdhang: FAIL...` | 30 s |
| `igdiso` | `igdiso: PASS on both engines` (not yet seen on the UHD 730, [why](#what-one-program-leaves-behind)); it runs both engines also after a leak | `igdiso: FAIL...` | seconds |
| `igdspec` | `igdspec: PASS on both engines` | `igdspec: FAIL...` | seconds |
| `igddeny` | `igddeny: PASS on both engines`, or after it `PASS, by inference` (neither seen on hardware yet) | `igddeny: FAIL...` | seconds |
| `pkg install /data/inbox/meo-vulkan.c3pkg` | `installed meo-vulkan ...` | `pkg: ...` | a minute |
| `pkg install /data/inbox/vkcompute.c3pkg` | `installed vkcompute ...` | `pkg: ...` | seconds |
| `pkg install /data/inbox/vk-triangle.c3pkg` | `installed vk-triangle ...` | `pkg: ...` | seconds |
| `vkcompute` | `vkcompute: PASS` | `vkcompute: FAIL ...` | a few minutes at worst (each fence wait is bounded at 120 s) |
| `vk-triangle 20 1920 1080` | `vk-triangle: <n> frames in <ms> ms, <rate> a second` with `n` above 0, and no `vk-triangle FAIL` line | `vk-triangle FAIL: ...` | 30 s (each wait for the GPU is bounded at 5 s) |

`vk-triangle` has no line that says PASS: the frame count is the result, and the line `first frame ... window WxH`
says what size the window really got. `vkcompute` has passed on the UHD 730 ([Measured on the PC](#measured-on-the-pc)).

## What is missing

For `vkCreateDevice` and a triangle on the PC:

- Everything above has to be tried on the GPU: a program's own batch, a 3D batch, the MOCS entries, the context
  workarounds, the invalidations.
- A screen to show it: a program reads what it rendered with the CPU. Presenting needs the display side
  ([Caching](#caching): scanout does not snoop).

Later: chip figures from the fuse registers, other device ids, completion by interrupt, more than one job at a time, one global GTT allocator,
the `GEM_CLOSE` hook of the core ([Lifetimes](#lifetimes)), and the per-file submit lock
([Submission](#submission)).

## Testing

`make -C tests/host` builds `render_test`: entry encodings, bind and unbind read back by a walk of the tables
as the GPU would do it, scratch entries, a buffer that outlives a file which bound it, allocation failures at each step, the range allocator, the calls of
the driver, contexts, submissions against a mock engine (the order of the fence calls, failures, addresses used
again), the context image and ring words, and that nothing the GPU could still remember is freed.

`gpu_queue_test` runs the core's job queue ([gpu-device.md](gpu-device.md#the-job-queue)).

`execlists_test` runs the back end against a model of the GPU that reads the descriptor, the image and the ring
through the global GTT and the batch through the job's page tables: batches on both engines, the ring going
round, restored contexts, the context limit, a hang with and without a working reset, a completion that is not
written, and each refusal. It reads each command of the ring as long as its header says. It also runs the stop for a kexec
against a hung and a finished batch, a take-over half done, and each way it can fail; `igd_test` the display side of
the global GTT rule, `glue_test` the call from the display driver.
