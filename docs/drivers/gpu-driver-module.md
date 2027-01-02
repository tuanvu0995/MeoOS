# The Intel GPU driver as a module, and modules chosen by hardware

**State:** built and tested in QEMU, which has no Intel GPU. **That the driver works as a module on an Intel GPU is
unproven**: nothing here has run on a real PC. How modules are built and installed is in
[driver-modules.md](driver-modules.md). The driver itself is in [intel-gpu-design.md](../graphics/intel-gpu-design.md) and
[intel-render-design.md](../graphics/intel-render-design.md).

Goal: correct or write a GPU driver without building the kernel, and load only the drivers this machine needs.

## What is where

```mermaid
classDiagram
    direction LR
    class kernel_module { +modules_init() +modules_start(kind, order, all) +modules_fault(pc, sp) }
    class driver { +name +kind +order +start() +devices[] }
    class gpu_core { +gpu_register(gpu_driver) +gpu_module_lost() }
    class display_core { +display_native_register(display_native) }
    class igd_audio { +igd_audio_register(igd_audio_ops) }
    class shell { +commands_register(cmd[], n) }
    class igd_guard { +arm() +disarm() +tick() +gpu_unsafe(bool) }
    class intel_gpu { <<module>> render, display, HDMI sound }
    class gpudesktop
    class hda { <<module>> }
    kernel_module --> driver : matches, loads, starts
    intel_gpu ..|> driver
    intel_gpu --> gpu_core : registers
    intel_gpu --> display_core : registers
    intel_gpu --> igd_audio : registers
    intel_gpu --> shell : registers
    intel_gpu --> igd_guard : arms around GPU work
    gpudesktop --> display_core : flips
    hda --> igd_audio : HDMI link
```

| Stays in the kernel | In the module `intel_gpu` |
|---|---|
| the firmware framebuffer and the boot console | `drivers/intel/` except the two files on the left |
| the GPU core (`proc/gpu*.c`) and the virtio driver behind it | its commands (`igdmode`, `igdperm`, `screenflip`, `hdmiaudio`, ...) |
| `igd_guard.c`, `igd_guard_pc.c`: deadline, held writes, kexec refusal | `render_guard.c`: who may submit, when the guard is armed |

The guard must work when the driver does not. It touches no GPU register, and its callers are the trap handler, the
idle loop, the file system and kexec. The kernel reaches the driver only through the four tables above; without the
driver each says "none" (`-C3_ENODEV`, `-C3_ENOSYS`, no native display). A kernel without the driver has no
`/dev/gpu0`, or virtio-gpu's.

`IGD=1`, `IGD_RENDER=1` and `IGD_AUDIO=1` choose what the module contains, as they chose it for the kernel. The
read-only dump image (`IGD_DUMP=1`) stays linked in: its check looks at the whole kernel.

With `IGD=1` there is a second module, `intel_gen8`, for Broadwell (`162B`): the same display files with the Gen8
generation table (`igd_gen8.c`) in place of the Gen12 one, no render and no HDMI sound. Its device list holds only
Gen8 ids and `intel_gpu`'s only Gen12 ids, so one machine loads one of them
([Generations](../graphics/intel-gpu-design.md#generations)). It is made only with `MODULES=1`.

## Order at boot

1. Boot picture (and a disk password, once there is one) on the firmware framebuffer; the disk is mounted.
2. `modules_init()`: match, check and load.
3. The GPU layer starts the drivers of kind `DRIVER_GPU` until one takes a device; if none does, virtio-gpu is
   registered. The Intel driver only reads here and registers its tables.
4. Sound: `hda` finds the HDMI table, or none, and goes on with the other outputs.
5. The services. The display server asks for a native display when it starts, `gpudesktop` after it.

The layer starts the driver before any program runs, so no program sees `/dev/gpu0` appear or change its driver.

## The device list

A driver lists its devices once, in its own source, and `DRIVER()` names the list:

    static const struct driver_device devices[] = { DEVICE_PCI(0x8086, 0x10D3), DEVICE_PCI(0x8086, 0x0D4F) };
    DRIVER(e1000e, DRIVER_NET, 20, start, devices);

An entry has a bus (PCI, USB, virtio), the fields that count, vendor, device, class, subclass and protocol; it has no
pointer, so the loader reads it from the file before anything is relocated. The list stays in the module's read-only
data, which the vendor's signature covers, and the header has its offset and length. There is no second copy: where a
driver needs its ids itself (`e1000e`, `hda`, the display part), it reads the same array.

`KMOD_FORMAT` becomes 2. `kernel/kmod_check.c` refuses a list that is empty, longer than 64 entries, not inside the
read-only data, misaligned, or has an entry with an unknown bus, unknown field bits, nothing to compare, or a value in a
field that does not count.

**The list is a filter, never a permission.** `intel_gpu` lists exact ids, not "Intel display". Its own checks stay:
`igd_match()` for the display, the chip table (`chip.c`) for the render part, the exact chip and slot for HDMI sound.
Adding an id to the list does not make any of them accept a chip.

### Choosing

- PCI and virtio devices are compared once, in `modules_init()`. A module with no matching device is not loaded; the log
  and `module` say so.
- USB devices are known only after the USB layer has started, and more can come later. In this version a module with
  a USB entry is **always loaded**. Loading one when a device is plugged in needs loading at run time.
- Two modules for one device: an entry with vendor and device goes before one by class, then the lower order, then the
  system image's before an additional one, then the name. A module that loses any of its devices is not loaded, since
  its start function would look for that device too. If the winner then does not start, the other is not tried in this
  run.
- An installed module takes the place of the image's of the same name, if it is newer, and is matched with its own
  list. If it does not match, it is not used and the image's is matched instead.

### A driver the system image does not have

A driver for new hardware has a name the image does not know. It belongs in this branch: the loader's records change
from "index in the image" to a list of candidates anyway, and doing it later would change the same code twice.

| | Module with a name of the image | Additional module |
|---|---|---|
| Found | `/data/system/drivers/<name>.kmod` | every other `*.kmod` there, by name, at most 8 |
| Checked | signature, interface, form | the same |
| Version | above the image's, and not below the highest one accepted before | not below the highest one accepted before |
| Faulty, or two starts that did not last | the image's is used | not loaded; the device has no driver |
| Removed | `module remove`: the image's again | `module remove`: none |

A file whose name is not that of the module in it is refused, and so is the name of a driver linked into the kernel.
**No silent downgrade.** `module install` writes the highest version it ever accepted for a name to `<name>.version`,
after the module itself, and `module remove` leaves that file. An older module is refused when it is installed and when
it would be loaded; the same version is allowed. This is one small file and one comparison for every name. It stops an
old, faulty driver from coming back by mistake or through a script. It does not stop root, who can delete the file, and
a lost or damaged file counts as no record, which the log says. If a new version is bad, the way back is a newer one,
or the image's module where there is one.

`module install` asks nothing, also for a GPU driver: scripts and later Software use it. It prints one line, for every
driver: it is used at the next start, and `module remove <name>` goes back.

**Modules of the older format.** 0.1.4 may leave a module of format 1 on the disk. It is passed over with the reason
"made for an older module format", and the image's is used.

### Devices without a driver

`/proc/hardware` has a line for each PCI, virtio and USB device, for a later notice and for Software:

    pci 00:02.0 8086:4c8a 03.00.00 - none
    pci 00:1f.6 8086:0d4f 02.00.00 e1000e started

Bus, address, vendor:device, class.subclass.protocol, driver (`-`: none, `kernel`: a part of the kernel that is no
driver of this table), and state: `started`, `loaded`, `failed`, `skipped`, `none`. For virtio the device is the
virtio id. There are no serial numbers, names or strings from a device in it. The notice and the Software part are not
part of this work.

A list of devices helps to recognise a machine, so the kernel refuses to open the file (`-EACCES`) for a confined
process (`proc_confined()`: installed apps, their helpers and background tasks) and for one that restricted itself.
System programs, the shell and programs a user runs by path can read it. A later Software is a system program.

## When something goes wrong

| Case | What happens |
|---|---|
| module missing or refused, or no Intel GPU | no native display, no Intel `/dev/gpu0`: the CPU draws on the firmware framebuffer |
| fault or hang in the start function | as above; the next start uses the image's module, or none |
| fault later, in a program's call or in a driver task | the GPU is given up for this run (below) |
| fault with the guard armed (GPU work under way) | the guard's deadline stays: within 60 s the machine **restarts**, and nothing is flushed first. In guarded mode the files were flushed before the work and writes were held; in normal mode the last writes can be lost |
| fault while the display server takes the screen over | that runs in the display server's own task, without the 15 s limit of a start: the display server ends |
| fault in an interrupt handler, or a driver that overwrites the kernel's memory | the kernel stops; a module is not a protection against that |
| the GPU hangs and cannot be reset | as before: nothing more is given to it, and the user is asked to restart |

A driver is code in the kernel. A module makes it replaceable, not isolated.

### Giving the GPU up

`gpu_module_lost()`, called when the module that registered the GPU faults, or hangs in its start function. The display,
HDMI sound and the commands have the same call for their tables:

1. New opens and all calls fail with `-C3_ENODEV` or `-C3_EIO`. The GPU core does not call the driver again, also not to
   clean up.
2. Every fence that has not signalled signals as failed. That is the one thing every waiter waits for, so programs,
   the composer and a closing file go on. A fence signals once: a driver task that signals it later changes nothing, and
   the core keeps the driver's reference, so that task has no freed fence in its hands.
3. No page the driver took is given back (next table).
4. `igd_guard_gpu_lost()`: kexec, which would not reset the GPU, is refused until the restart. A driver task that ends
   its work later cannot take this back, as it can with `igd_guard_gpu_unsafe()`. A kernel without the guard looks at
   the marks of points 1 and 5 instead. A loss after the last question, while kexec ends the programs, makes it a
   restart through the firmware. That restart is never refused.
5. A GPU desktop is ended as for a lost GPU, and the CPU draws. If the driver's display was on the screen, the screen
   may stay as it is until a restart, because the way back to the firmware framebuffer is in the faulty driver.

**What can still write to memory.** There is no IOMMU, and the kernel cannot stop the GPU without the driver, so every
page the driver ever gave the GPU counts as writable by it until the restart:

| Who may write | Where | What keeps it safe |
|---|---|---|
| a batch that runs or is queued | the pages of the buffers in its address space | the core never calls the driver's `bo_free`; the buffers stay |
| the engine, when it switches or reports | context images, status page, ring | the driver's pages come from `gpu_page_alloc()`; `gpu_page_free()` keeps them once the driver is lost |
| the GPU's own walk, with old table entries | page tables, and what they point to | as above, so an old entry points to a page nobody else gets |
| a program, through its mapping | the pages of its buffer | the pages stay the buffer's; the mapping stays valid until the program ends |
| the display | only reads its framebuffer | that memory is never given back, as before |
| tasks of the driver that still run | anything, as kernel code | cannot be stopped; they ask `gpu_driver_is_lost()` or `display_native_is_lost()` and then do nothing. One goes on: if the GPU was lost **before** the driver, `igdlost` still tells the engines to stop |

**When the owner exits**, its mappings go and its references drop. Its buffers go to the core's list of dead buffers,
which are then not destroyed. The process ends as usual; the memory stays taken and is counted.

**Locks of the faulted task.** The driver's and the core's locks are `rmutex`: a waiter takes a lock over within about
100 ms once its owner has died (`kernel/ksync.c`). So neither the composer nor a process exit waits for ever. What the
lock protected may be half changed. The core therefore marks the driver lost before it lets anybody on, and the driver
asks `gpu_driver_is_lost()` after it has its lock and before it writes to the GPU.

**Between the fault and the giving up.** The trap handler itself does both, with interrupts off: it marks the driver
lost and then signals the fences. No task runs in between on the faulting core, and nobody is woken before the mark is set.

## Security

- Only root can install a module, and only one signed by the vendor for this kernel. Nothing here changes that.
- The register deny list, the batch checks and the address spaces are the driver's code and move with it, unchanged. A
  signed module could weaken them, as a signed kernel could: a GPU module needs the same review as a kernel.
- The guard stays in the kernel's read-only code. The module may arm and disarm it, as the driver could before; it
  cannot shorten a last resort.
- A module is code of the kernel: the exports are no wall against a hostile one, the signature is. Narrow functions
  still keep a faulty driver from doing harm by mistake, and show a reviewer what a driver can ask for.
- `GPU_EXPORTS` exists only in kernels built for a GPU module. In such a kernel **every** module can import them, not
  only the GPU's (`docs/security/security.md`).

| Exported | Instead of | Why the driver needs it |
|---|---|---|
| `gpu_page_alloc()`, `gpu_page_free()` | `page_alloc()`, `page_free()` | buffers, page tables, contexts; a page is kept once the driver is lost |
| `gpu_from_user()`, `gpu_to_user()` | `copy_from_user()`, `copy_to_user()` | lists an ioctl points to; only for the calling process, inside its GPU call |
| `pci_map_firmware_bar()` | `arch_map_io()` | registers; only a memory range of a PCI device, as the firmware set it. `pci_map_bar()` writes the configuration to find the size, which must not happen under a running display |
| `pci_at()`, `pci_cfg_r32()` | | find the GPU at 00:02.0 and read its configuration; the caller cannot write with them |
| `gpu_bo_*`, `gpu_fence_*`, `gpu_register()`, `gpu_driver_is_lost()` | | the driver interface of the GPU core |
| `display_native_register()`, `display_native_is_lost()`, `igd_audio_register()`, `commands_register()` | | the kernel does not link to the driver any more |
| `display_copy_rects()`, `screen_alloc()`, `platform_boot_fb()`, `mm_flush_dcache()` | | the display part: copy a frame, its buffers, the firmware's picture to take over, writes the GPU must see |
| `platform_ram_top()`, `page_stats()` | | refuse an address in RAM where the GPU's own memory is expected; report memory in a command |
| `rmutex_*`, `sem_take()`, `task_kill_pending()` | | the driver's lock, its tasks, a wait that a killed program leaves |
| `printf()`, `atoi()`, `memcmp()` | | output and arguments of its commands; plain helper |
| `igd_guard_*` | | the deadline around GPU work |

The physical address of a page comes from `virt_to_phys()`, an inline function on `x86_kernel_phys`, which is exported
before this work. The list is `GPU_EXPORTS` and `GPU_GUARD_EXPORTS` in `kernel/module_exports.c`.

The interface now includes `proc.h`, because the driver knows `struct proc`. So a change of that structure makes
installed modules unusable in **every** kernel with modules, not only in one with a GPU module.

## Limits

With every switch on the module has 171 KB. The limits stay at 512 KB for a module and 1 MB for all, so two
copies of it (an installed one that does not start, then the image's) fit beside the others. `MODULES_MAX` (16) counts
both. A module is still never unloaded, and none is loaded while the system runs.

## Conflicts with feat/gpu-access-at-boot

That branch (27a184e1) can be merged before or after; expected conflicts:

| File | What to do |
|---|---|
| `drivers/intel/render_c3os.c` | both sides; its commands (`APP_DEFINE`) are collected without further work, its end of `intel_render_init()` stays and returns `gpu_register()` |
| `soc/qemu-pc/soc.mk` | `access.c`, `access_c3os.c` go into `INTEL_GPU_SRCS` |
| `kernel/gpudesktop.c` | the weak `intel_gpu_access_boot()` becomes an operation of `struct gpu_driver` |
| `include/gpu.h`, `proc/gpu.c` | its `may_open` beside the new checks for a lost driver |
| `docs/graphics/gpu-device.md`, Intel docs | text only |

## Tests

- Host: matching (exact, class, order, two for one device, none), malformed lists, a format 1 file, the version record,
  and a lost driver in the display interface and in the render guard.
- Builds: amd64 with and without `MODULES=`, each with `IGD=1 IGD_RENDER=1 IGD_AUDIO=1`; ARM64.
- QEMU, modules: absent, refused, format 1 on the disk, faulty in the start function, faulty later, and `intel_gpu`
  present without an Intel GPU; a device present, absent and unknown; an additional module installed, faulty, removed,
  and an older one refused after that.
- QEMU, late fault (`tools/gpu-lost-test.py`): a fake GPU driver, built only for tests, faults with fences open, buffers
  mapped and its lock held, then with the core's locks held. Checked: every waiter returns, the program ends, the CPU
  goes on drawing, kexec is refused, and no page the device still writes to is handed out again. Not covered: a
  composer that itself draws with the lost GPU.
- QEMU, windows that show GPU buffers (`tools/gpu-window-test.py`, [gpu-window-buffers.md](../graphics/gpu-window-buffers.md#tests)):
  a fake driver with dma-buf and fences, loaded as a module.
- QEMU, order: virtio-gpu works as before, and the boot picture does not wait for the GPU start. This system has no
  disk password yet; its place would be before `vfs_mount_root()`, and the GPU starts after that.
- QEMU, order of the GPU desktop (`tools/gpudesktop-order-test.py`): with a fake driver whose screen takes 5 s to
  open, `gpudesktop` waits for it instead of ending with "no Intel GPU was taken".
- QEMU, `/proc/hardware`: readable from the shell, refused to an installed app and to a restricted process.
- **Only on the PC:** that the driver finds the GPU as a module, runs batches, takes the screen, plays HDMI sound, and
  what a fault with GPU work under way really does.

## Open questions

- `gpudesktop` could offer a way back to the firmware framebuffer that does not need the driver. That needs the
  original plane registers in the kernel and is not in this work.
