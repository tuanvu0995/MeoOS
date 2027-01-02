# One code base, two architectures: where hardware-specific code lives

MeoOS supports **ARM64** and **amd64 (x86_64)**. Everything that depends on the CPU or the machine sits in two
directories per target; the rest of the tree is shared and contains no architecture `#ifdef`.

    arch/<arch>/     the CPU: boot, exceptions, context switch, page tables, system call entry
    soc/<soc>/       the machine: interrupt controller, timer, console, device discovery, linker script, QEMU command
    drivers/         device drivers that work on any machine (virtio blk/net/rng/input, ramfb, PCI core)
    drivers/bus/     how a driver reaches its device; a machine picks what it has (SOC_SRCS in soc.mk)
    kernel/ fs/ net/ shell/ lib/ gui/ apps/ rust/    shared, portable

| Target | `SOC=` | `arch/` | `soc/` | Bus drivers |
|---|---|---|---|---|
| ARM64, QEMU `virt` | `qemu-virt` (default) | `arm64` | `qemu-virt` | `virtio_mmio.c`, `virtio_pci.c` |
| amd64, QEMU `q35` PC | `qemu-pc` | `x86_64` | `qemu-pc` | `virtio_pci.c` |

`make SOC=<soc> BUILD=<dir>` selects the target; `soc/<soc>/soc.mk` names its architecture. A real board or PC
is a new `soc/` directory, not a new architecture.

## The interface (`include/hal.h`)

Shared code calls only what is declared in `include/hal.h` and `arch/<arch>/arch.h`. The table is the whole
contract; the last two columns say where each side implements it.

| Area | Interface | ARM64 | amd64 |
|---|---|---|---|
| Boot | entry point: stack, clear `.bss`, first page tables, call `kmain()` | `start.S` (`-kernel` ELF, EL2 to EL1), identity mapped | `start.S` (Multiboot: 32-bit protected mode to long mode; then the common 64-bit entry `start64`), `early.c`; higher-half kernel |
| Interrupt flag | `arch_irq_save/restore/enable/enabled`, `irq_state_t` | DAIF | RFLAGS.IF |
| Idle, yield | `arch_idle()`, `arch_yield()` | `wfi`, `svc #0` | `hlt`, `int $0x80` |
| Context switch | every trap saves a full frame on the task's stack, stores the stack pointer in `current_task->sp` (offset 0), runs the handler on the interrupt stack, calls `sched_pick()` when `need_resched`, restores from `current_task->sp` | `trap_entry` in `start.S`, 34-word frame | `trap_common` in `start.S`, 22-word frame |
| New task | `arch_stack_init()` builds the first frame | `arch.c` | `arch.c` |
| Faults | print registers, `crash_save()`, `task_fault()`; `arch_trap_name()`, `arch_print_interrupted()` | `trap.c` (ESR/FAR) | `trap.c` (vector, error code, CR2) |
| Kernel memory protection | image read-only, data never executable | `mmu_init` in `start.S` (2 MB blocks, WXN): code and constants share the read-only, executable blocks | `mmu.c` (4 KB pages for the image: code R+X, constants R, data RW; NX, CR0.WP, lower half unmapped) |
| Kernel pointer to physical address and back | `virt_to_phys()`, `phys_to_virt()` (`hal.h`; amd64 has its own in `arch.h`); every address given to a device goes through the first | identity from 1 GB to 4 GB (image, heap); devices and RAM from 4 GB up at `KERNEL_HIGH_BASE` + physical (`TTBR1`, `arch.h`) | image at `KERNEL_VMA`, RAM in the direct map at `DMAP_BASE` (`layout.h`) |
| CPU name | `arch_cpu_name()`, called on each core; shown in `/proc/cpuinfo` and on the About page | `MIDR_EL1` and a small table | `CPUID` brand string, else the maker |
| CPU entropy | `arch_entropy()`; `hw_entropy()` in `drivers/vrng.c` XORs it with virtio-rng and is what both platforms return from `platform_entropy()` | RNDR | RDSEED, else RDRAND |
| Interrupt controller | `platform_irq()` called by the arch trap code | GICv2 (`gic.c`) | 8259 PIC (`pic.c`) |
| Tick and clock | `platform_timer_start()`, `platform_time_us()`, `platform_delay_us()` | generic timer | PIT tick, TSC clock |
| Console | `platform_console_putc()`, `console_tty` | PL011 (`uart.c`) | 16550 COM1 (`uart.c`) |
| Power | `platform_reboot()`, `platform_poweroff()` | PSCI | reset port 0xCF9, ACPI PM1a port of QEMU |
| Device discovery | `virtio_find()` (`drivers/virtio.h`), `pci_find()` (`include/pci.h`) | scan the virtio-mmio slots; PCI hook is a stub | PCI through ports 0xCF8/0xCFC |
| Device memory | `arch_map_io()` | first gigabyte, at `KERNEL_HIGH_BASE` + physical | any address below 64 TB, into the direct map; uncached or write-combining through the PAT |
| fw_cfg (ramfb) | `fwcfg_select/read8/dma` inlines in `soc.h` | memory mapped | I/O ports 0x510-0x51B |
| Memory layout | linker script (`_heap_start`, `_rx_end`), `platform_ram()` | RAM at 1 GB, size from the device tree (up to 511 GB) | image anywhere below 4 GB; heap = every usable range of the boot loader's memory map |
| Rust apps | `RUST_TARGET` in `arch.mk` | `aarch64-unknown-none-softfloat` | `x86_64-unknown-none` |
| Rust apps with vector registers | `USER_HF_RUST_TARGET` in `arch.mk` | `aarch64-unknown-none` | `x86_64-unknown-linux-musl` ([https-design.md](../network/https-design.md#the-amd64-target)); of `CRATE_APPS` in `user/user.mk` only `USER_CRATE_APPS`: wget, awk, software |

Rules that keep the split honest:

* No `#ifdef __aarch64__` / `__x86_64__` outside `arch/`. If shared code needs something from the CPU, it gets
  a function in `hal.h` with one implementation per architecture.
* A driver in `drivers/` never touches a fixed address or a port. Addresses come from the bus driver
  (`struct virtio_dev`) or from inlines in `soc.h`.
* Both kernels are built without floating point or vector registers (`-mgeneral-regs-only`, Rust soft-float
  targets), so the task context holds integer registers only.

## Higher-half kernel and direct map (amd64)

amd64 does not run identity mapped. This section is the whole design.

**Layout** (`arch/x86_64/layout.h`):

| Virtual range | Content |
|---|---|
| lower half, `0` to `0x00007fffffffffff` | nothing of the kernel. A NULL pointer faults. It belongs to user processes |
| `DMAP_BASE` = `0xffff800000000000` + physical address | the direct map: usable RAM, and device memory on request |
| `KERNEL_VMA` = `0xffffffff80000000` + offset in the image | the kernel image, linked here (top 2 GB, `-mcmodel=kernel`) |

The image may be loaded at any 2 MB aligned physical address below 4 GB; `x86_kernel_phys` records where.
Nothing in the image depends on the load address except the page tables.

**How boot gets there** (`start.S`, `early.c`, `mmu.c`):

1. Every loader ends in `start64`: long mode, interrupts off, `.bss` cleared, the image and the loader's
   data identity mapped by the caller's tables (firmware tables under UEFI, a throw-away 1 GB map built by
   the 32-bit Multiboot entry). It gets the physical address of the loader's data.
2. `start64` and `early_paging()` are position independent (rip-relative only; `early.c` is compiled with
   `-fpie` and the build fails if the object contains an absolute relocation). `early_paging()` fills
   static tables: the image at `KERNEL_VMA`, the first 4 GB of physical memory at `DMAP_BASE`, and the
   same 4 GB at 0 so the instruction after the switch still exists.
3. `start64` loads the tables and jumps to its own link address. From here the kernel is ordinary code.
4. `mmu_init()` gives the tables their final shape from the memory map: the image in 4 KB pages (code
   read-only and executable, constants read-only, data read/write; only code executable), the direct map
   only where there is usable RAM and without the image, the identity map at 0 removed.

**The three functions** (`hal.h`; amd64 replaces the first two with its own in `arch.h`):

| Function | Meaning | Rule |
|---|---|---|
| `virt_to_phys(ptr)` | physical address of kernel memory: heap, static data, stacks | every address handed to a device (DMA buffer, ring, descriptor) goes through it. `dma_alloc()` already returns the physical address |
| `phys_to_virt(phys)` | pointer to physical RAM the kernel has mapped | only for RAM from the usable ranges; not for device memory |
| `arch_map_io(phys, size, cache)` | make device memory or a firmware table reachable, return the pointer | for BARs (`pci_map_bar()` calls it), ACPI tables, framebuffers. Any address the page tables can express; `IO_UNCACHED` or `IO_WRITE_COMBINE` |

On ARM64 the first two are two cases (`arch.h`): from 1 GB to 4 GB a pointer is the physical address; devices below
that and RAM from 4 GB
up, where programs' addresses are in the lower half, is reached in the upper half at `KERNEL_HIGH_BASE` +
physical, in 1 GB blocks that `arch_map_high_ram()` enters once the device tree has told the size. The last
block may reach past the end of RAM, as the identity map's do; nothing touches it. `arch_map_io()` covers the
first gigabyte.

**What shared code may assume:** a pointer is valid kernel memory and nothing else. It may not cast a
pointer to an integer and give it to a device, cast a physical address to a pointer, assume that the heap
follows the image (`platform_ram()` returns the heap's range; the image may be elsewhere), or assume that
anything is mapped below `DMAP_BASE`. The heap is one range of the direct map, so a heap block is
physically contiguous.

**Memory the kernel uses:** all usable RAM of the loader's map is kernel heap. `platform_ram()` returns the
largest usable range below 4 GB that does not hold the image; `platform_ram_more()` returns every other range,
those above 4 GB after mapping them with `arch_map_io()`. The allocator searches ranges in that order, so memory
a 32-bit device can reach is used first, and `kmalloc_low()` (behind `dma_alloc(..., DMA_BELOW_4G)`) never goes
above 4 GB. A driver for a 64-bit device may be handed a buffer above 4 GB once the lower memory is full.

On amd64 the pieces come from one table of the firmware's map (`ramrange.c`, at most 256 ranges after joining
neighbours; a full table gives up reserved ranges first, then the smallest usable one, and the log says how much
is left out). All sizes are 64 bits. A piece is mapped into the direct map when the pieces are first listed: with
1 GB pages where the CPU has them and a whole aligned gigabyte is usable, else 2 MB; if there is no memory for a
page table, the rest of that piece is left out and logged.

With user processes the split is different: the heap keeps a share at the start of the first range (on amd64 a
32nd of the usable RAM, 64 to 128 MB in whole megabytes; `KERNEL_HEAP_BYTES` on ARM64)
and `platform_ram_more()` returns nothing; `platform_ram_pool()` lists all the rest for the page pool, the ranges
below 4 GB first.

**Rule for drivers:** a pool page may lie anywhere, above 4 GB too. A device that is handed one (by
`virt_to_phys()`) must take 64-bit addresses; a 32-bit device uses memory from `dma_alloc(..., DMA_BELOW_4G)`,
which comes from the heap, and copies. The pool has no way to ask for low pages: no driver needs one.

**For processes** (see the table further down): a process address space is a root table whose upper half
(entries 256-511 on x86-64) is the kernel's and whose lower half is its own. The kernel needs no temporary
mappings to reach user pages: every page of RAM has a direct-map address.

## virtio: one set of drivers, two transports

`drivers/virtio.h` is the interface the drivers use: `virtio_find()`, `virtio_begin()`, `virtio_queue()`,
`virtio_ready()`, `virtq_add()`, `virtq_kick()`, `virtq_take()`, `virtio_cfg_r8/r32/w8()`, `virtio_irq_ack()`.
The queue code (`drivers/virtio.c`) is shared; only register access differs:

* `drivers/bus/virtio_mmio.c`: modern virtio-mmio (ARM64 `virt`, the primary transport there).
* `drivers/bus/virtio_pci.c`: modern virtio-pci on top of `include/pci.h` (amd64; on ARM64 for the GPU).

Interrupts: `virtio_irq_request(dev, handler, arg)` delivers the device's interrupt on both transports (the
slot's GIC line on virtio-mmio, `pci_irq_request()` on virtio-pci: INTx today) and returns false when the
platform cannot, in which case the driver polls. The handler runs in interrupt context and calls
`virtio_irq_ack()`, which returns 0 when a shared line was raised by another device. `vnet.c` (receive) and
`vinput.c` use it; `vblk.c` and `vrng.c` poll. `vinput_set_notify()` and `vinput_irq_driven()`
(`drivers/vinput.h`) let the display server sleep until there is input.

## PCI, DMA memory and the boot framebuffer (for driver branches: USB, Intel GPU, network)

Three small headers are the contract. Drivers include them and nothing from `soc/` or `arch/`.

### `include/pci.h`

| Need | Call |
|---|---|
| Find a device by vendor, device, class, subclass, prog-if (any may be `PCI_ANY`) | `pci_find(&(struct pci_match){...}, nth)`; by address: `pci_at(bus, dev, fn)`; all: `pci_count()`, `pci_get(i)` |
| Configuration space at any offset | `pci_cfg_r8/r16/r32`, `pci_cfg_w8/w16/w32` (offsets above 255 need ECAM) |
| Capabilities | `pci_find_cap(dev, id, after)`, `pci_find_ext_cap(dev, id, after)` |
| BARs: address, size, 64-bit, prefetchable | `pci_bar(dev, n, &bar)`; mapped pointer: `pci_map_bar(dev, n, IO_UNCACHED or IO_WRITE_COMBINE, &bar)` |
| Memory decoding and bus mastering | `pci_enable(dev)`; separately `pci_enable_memory(dev)` and `pci_set_master(dev, on)` |
| Interrupts: the shared legacy line, or a message of the function's own, registrable handler | `pci_irq_request(dev, handler, arg)`, `pci_msi_request()` and `pci_msi_release()`; negative when the platform cannot deliver it (then the driver polls) |
| DMA memory: zeroed, aligned, physically contiguous, physical address returned, optional below 4 GB | `dma_alloc(size, align, DMA_BELOW_4G or 0, &phys)`, `dma_free(p)` |
| Map any physical range (ACPI tables, OpRegion, VBT) | `arch_map_io(phys, size, cache)` in `hal.h` (`IO_CACHED`: host memory behind a BAR, [virtio-gpu.md](../graphics/virtio-gpu.md)) |
| Delays | `platform_delay_us(us)` busy-waits and works with interrupts off; `task_sleep(ms)` (`sleep_ms` in apps) gives the CPU away. Both exist on both architectures. |

Guarantees: enumeration only reads; it never resets a device, never disables decoding and never moves a BAR
the firmware assigned. A BAR is sized (and assigned from the platform's window if the firmware left it at
zero) only when a driver asks for it. There is no IOMMU support: VT-d must be off or pass-through. A driver
that depends on that asks `iommu_translation()` (`include/iommu.h`) and declines unless the answer is `IOMMU_OFF`; the
weak default in `drivers/iommu.c` answers `IOMMU_UNKNOWN` and no platform implements it yet
([intel-gpu-design.md](../graphics/intel-gpu-design.md#dma-remapping-vt-d)).
Drivers may start on different cores at the same time: the first call scans the bus under a mutex, and a BAR
is sized and placed with interrupts masked (the kernel lock). A platform's `cfg_read` and `cfg_write` must be
safe against each other; a hook that goes through an address and a data port masks interrupts for the pair.

The core is `drivers/pci.c` and `drivers/dma.c` and has no architecture in it. A platform describes its
machine with the **hook** at the end of `pci.h`:

    bool platform_pci_host(struct pci_host *h);   /* ECAM pointer and/or cfg_read/cfg_write, bus range,
                                                     memory window for unassigned BARs (0 = never assign) */
    int  platform_pci_intx(dev, handler, arg);    /* route the legacy INTx line; negative = cannot */
    int  platform_pci_msi(handler, arg, &addr, &data);   /* allocate an MSI message; negative = none */
    void platform_pci_msi_free(data);

| Platform | File | State |
|---|---|---|
| amd64 QEMU PC | `soc/qemu-pc/platform.c` | configuration through ports 0xCF8/0xCFC (offsets 0-255, so no extended capabilities yet), all buses scanned, firmware BARs kept, INTx through the PIC with shared lines, MSI through the local APIC. ECAM comes with ACPI MCFG in the UEFI work. |
| ARM64 QEMU virt | `soc/qemu-virt/pci_host.c` | **stub: reports no PCI.** Replace this file with the real hook (ECAM base, bus range and memory window from the device tree; INTx through the GIC). On this machine the firmware may leave BARs unassigned, which is what `mem_base`/`mem_size` are for. |

Not implemented yet in the core: MSI-X table setup, device memory above 1 GB on ARM64, I/O-port BARs are described but not mapped. On amd64 device memory at any
address is mapped into the direct map (verified with QEMU placing virtio BARs above 4 GB) and
`IO_WRITE_COMBINE` is real write-combining through the page attribute table. `lspci` lists what was found.

On a real PC legacy INTx routing needs the ACPI interpreter (`_PRT`), which MeoOS will not have: drivers there
should expect MSI or MSI-X and treat INTx as the QEMU/ARM64 fallback.

### Memory that a program maps write combining or uncached

A GPU buffer may be mapped into a program with another cache type than the kernel uses for the same pages (the
GPU core's `enum gpu_cache`; **Planned** here: it comes with that core). The kernel's own map of RAM is write back
and stays, so the same page then has two types, which the CPU does not keep coherent. Whoever maps RAM this way
keeps these rules:

1. Only a device's buffers get such a type: never anonymous memory, never pages of the page cache. All mappings
   of one buffer, in every program and through every descriptor of it, use the same type.
2. Before the first such mapping, write back and invalidate the CPU caches for every page of the buffer
   (`clflush` and `mfence` on x86-64, `dc civac` and `dsb` on ARM64). The page was zeroed through the kernel's
   map: a dirty line left behind would later be written over what the program or the device put there.
3. While such a mapping exists, the kernel does not read or write the pages through its own map. A system call
   that is handed a pointer into such a range must fail with `EFAULT`; nothing enforces that yet.
4. Before the pages serve another purpose, flush them again: the CPU may have filled lines through the kernel's
   map on its own.
5. On x86-64 write combining is entry 1 of the page attribute table, set on every core. On ARM64 uncached memory is
   Device memory: an unaligned access of the program faults.

### `include/bootfb.h`: the firmware framebuffer and how a native driver takes over

`platform_boot_fb()` returns a `struct boot_fb` (physical address, width, height, pitch in bytes, bits per
pixel, channel bit positions, and the PCI address of the owning device when the loader knows it) or `NULL`.
The header states the take-over rules: the driver checks the owner, inherits the mode without a modeset,
registers with the display layer, and on any failure before that leaves the firmware framebuffer in use.

State: on amd64 `platform_boot_fb()` returns the UEFI GOP framebuffer (with its owner when it is a PCI
device); under Multiboot and on ARM64 there is none. Nothing draws to it yet. On QEMU the screen is
virtio-gpu or ramfb, reached through the display interface ([display-interface.md](../graphics/display-interface.md):
mode, present with damage, vsync, cursor); the firmware framebuffer will be one backend behind it. The
display server already takes the screen size from the display.

### Boot handover (amd64)

`struct boot_info` (`arch/x86_64/bootinfo.h`) is the one structure a loader hands to the kernel: usable and
reserved memory ranges (only `BOOT_MEM_USABLE` ever reaches an allocator; ACPI NVS, reserved and graphics
stolen memory never do), the `boot_fb` above, the ACPI RSDP, and the GPT disk GUID and ESP partition GUID of
the device the image came from (so the data partition is taken from that same stick and internal drives are
left alone). `start64` in `start.S` takes its physical address; the Multiboot entry converts the Multiboot
memory map into the same structure (`boot.c`) and leaves the other fields empty; the UEFI entry (`efi.c`)
fills all of it. Readers: `platform_boot_fb()` and `boot_disk_guid()` (`bootinfo.h`; NULL when the loader
passed none, as under Multiboot). A framebuffer that lies in RAM is taken out of the usable ranges.

## User processes

Apps run as user processes ([syscall-design.md](../kernel/syscall-design.md)), so every architecture implements them.
Everything portable is in `proc/` (page pool,
`struct proc`, ELF loader, file descriptors, the system call table and handlers, permission hooks) and in
`user/` (the C library for apps, `libc3.a`). This section is the contract of the per-architecture part.

### What the architecture implements

| Piece | Contract | ARM64 |
|---|---|---|
| Address spaces (`include/mm.h`) | `mm_create(mm)`, `mm_destroy`, `mm_map(mm, va, page, prot)`, `mm_unmap(mm, va, npages)`, `mm_lookup`, `mm_protect`, `mm_switch(mm or NULL)`. `page` is the kernel's address of a page from `page_alloc()`. User addresses are `USER_BASE` to `USER_TOP`; the kernel is mapped below, privileged only, in every address space, so a system call switches no page tables. Writable is never executable; user pages are never executable for the kernel. The page-table format is visible only inside this file. | `arch/arm64/mmu.c`: 39-bit, three levels, the kernel's first-level entries below `USER_BASE` shared, ASID |
| First entry and the way out | `long user_run(entry, user_sp, kctx)` enters user mode with cleared registers and returns the exit code when the process ends; `user_return(kctx, code)` (no return) is that way out, called from a system call or fault of the process. `kctx` is `proc->kctx[13]`. | `arch/arm64/start.S` |
| Trap from user mode | Save a full frame on the **kernel stack of the task** (never a shared exception stack), run the handler **with interrupts enabled** (a system call may sleep and is preempted like any task), restore and return. System call: `syscall_dispatch(p, number, args[6])`, result into the return register. Page fault: `proc_fault(p, address, write, exec)`; when it answers false, call `proc_fault_fatal(p)` (it logs and records a memory limit if that was the reason), report and `proc_exit(128 + 11)`. Any other trap: report and `proc_exit`. | `el0_sync` in `start.S`, `el0_sync_handler` in `trap.c` |
| State at a task switch | The address space of the next task (`mm_switch`), and for a thread of a process its thread pointer (`uthread->tls`) and FP/SIMD state (`uthread->fpstate`: saved when a thread leaves a core and loaded when it gets one, never lazily, because another core may resume it). | `switch_user_state` in `trap.c` |
| Hooks | `arch_thread_init(u)` when a thread is created (its FP state; false when out of memory); `arch_proc_enter(p)` just before `user_run`; `arch_proc_gone(p)` when a process is destroyed (leave its address space); `arch_set_tls(u)` loads `u->tls` into the CPU's thread pointer (`C3_set_tls`). | `trap.c` (`TPIDR_EL0`, which a program may also write itself; it is saved at every switch) |
| Threads | `arch_thread_frame(u, a, sp)` copies the registers of the calling system call for a new thread, with 0 as the result and `sp` as the stack; `arch_user_start(frame)` enters user mode with them; `arch_proc_leave_frame(p)` builds a trap frame that returns from `user_run` of the first task (`exit_group` in another thread). `struct uthread.frame` has `USER_FRAME_WORDS` words. For `vfork`: `user_run_frame(frame, kctx)` is `user_run` that loads a frame instead of cleared registers, and `arch_thread_inherit(u)` gives a child the caller's thread pointer and FP registers. | `trap.c`, `start.S` |
| Page pool ranges | `platform_ram_pool(n, &base, &end)` (`include/hal.h`): the RAM of the pool as **kernel virtual** addresses; `platform_ram()`, the heap's range, ends where it begins. | `soc/qemu-virt/platform.c`: everything above `_heap_start` + 16 MB, from the device tree; one range below 4 GB and one above |
| More of `include/mm.h` | `mm_protect_range(mm, start, end, prot)`, `mm_sync_code(page)`, `mm_sync_pages(pages, n)` (the instruction caches of all cores; nothing to do where they are coherent). Flags: `MM_KEEP`, `MM_SHARED`, `MM_CLEAN` for a page; `MM_NOWRITE`, `MM_NOEXEC` belong to a range. `mm_unmap`, `mm_protect` and `mm_destroy` return only when no core can use the old translation. The right to write of a page of a shared file mapping is its dirty mark, so a write after `mm_protect` took it must fault. A page may be writable and executable only when asked for (the jit permission); the kernel never executes a user page. For `fork`: `mm_fork(dst, src)` shares the pages and `mm_unshare(mm, va, prot)` gives the last user of one its rights back; both need a software bit in the entry for `MM_COW`, and no protect function may give write access to a private page with more than one reference. | `mmu.c`: broadcast TLB invalidation; `WXN` off, every user page `PXN` |
| System calls with every register | A handler added with `SYSCALL_FRAME()` (`clone`, `execve`, `rt_sigreturn`, `sigaltstack`) is given the trap frame **as its argument array**: words 0 to 5 of the frame must be the six arguments, or dispatch has to build both. | `x0`-`x5` are the frame's first words |
| Signals (`include/signal.h`) | `arch_signal_frame`, `arch_signal_return`, `arch_signal_sp/pc/result/arg/restart`; the trap code calls `signal_deliver` after a system call, `signal_interrupt` when an interrupt returns to user mode, and offers a fault to the program's handler first. The frame on the user stack is Linux's for that architecture; without `SA_RESTORER` the architecture maps a trampoline that calls `rt_sigreturn`. | `arch/arm64/signal.c` |
| CPU features | `arch_user_hwcap()` (`AT_HWCAP`, Linux's bits of that architecture). User code is built without FP in C and without outline atomics; the kernel does atomics (`__atomic_*`, also on futex words through its own address of the page) with what the compiler emits for the CPU of `arch.mk`. | `trap.c`; `-mcpu=cortex-a53` |
| Constants (`arch.h`) | `ARCH_ELF_MACHINE` (the only ELF machine the loader accepts), `ARCH_UNAME`, `arch_counter_hz()` (the counter that user code reads for time). | `arch/arm64/arch.h` |
| User side | `arch/<arch>/abi.h`: what of Linux's ABI differs between architectures, for the kernel and the programs (system call numbers, `struct stat`, `struct epoll_event`, some flags, the address of the system page); `user/arch/<arch>/c3sys_arch.h`: the trap instruction (`c3_syscall`) and the counter read (`c3_counter`), included by the shared `sdk/user/include/c3sys.h`; `user/arch/<arch>/crt0.S`: `_start` passes the initial stack to `__c3_start`; `sdk/user/app.ld` links programs at `USER_BASE`. In `arch.mk`: `RUST_TARGET`, and the flags of user programs `USER_ARCH_CFLAGS`, `USER_ARCH_LDFLAGS`, `USER_RUSTFLAGS` (never the kernel's `ARCH_CFLAGS`). | `user/arch/arm64/` |

The portable code calls exactly these architecture functions: `mm_create`, `mm_destroy`, `mm_map`, `mm_unmap`,
`mm_lookup`, `mm_protect` (and `mm_switch` only from the architecture itself), `user_run`, `user_return`,
`arch_thread_init`, `arch_thread_frame`, `arch_thread_inherit`, `user_run_frame`, `arch_user_start`, `arch_proc_leave_frame`, `arch_proc_enter`,
`arch_proc_gone`, `arch_set_tls`, `arch_counter_hz`, the others of the table above, and the ordinary HAL (`arch_irq_save`,
`platform_time_us`, `platform_ram_pool`). It reads the trap frame only as the argument array of `SYSCALL_FRAME()`, never assumes that a user
address fits in 32 bits (they are `uint64_t`), and reaches user memory only through `proc/umem.c`, which uses
the kernel's own address of each page.

**Page pointers are kernel virtual addresses, never physical ones.** `page_alloc()` returns the kernel's
address of a page, and that is what portable code passes to `mm_map`. `mm_lookup`, `mm_unmap` and `mm_destroy`
hand back or free exactly the pointer that was given to `mm_map`, for pool pages and for `MM_KEEP` pages of
the system image alike. On ARM64 the page-table code converts with `virt_to_phys()` / `phys_to_virt()`
(`arch.h`) when it writes or reads an entry; RAM below 4 GB, the image included, is identity mapped, and RAM
above is in the upper half, as are the devices. Portable code does not rely on that and never does arithmetic between page pointers and
physical addresses.

### Address space and numbers

- The layout of a process is the same on every architecture (`include/proc.h`, `include/mm.h`): program at
  `USER_BASE` (`arch.h`; or in the low window, `USER_LOW_BASE` to `USER_LOW_END`), `mmap` area, font atlases, system page, stack below `USER_STACK_TOP`.
- **The kernel works with the Linux arm64 ("generic") system call numbers on every architecture**, and MeoOS's
  own calls start at 0x1000. There is one table (`SYSCALL()` entries collected by the linker, looked up in
  `syscall_dispatch`). An architecture whose Linux numbers differ translates at its entry (`abi.h`).
- The linker script of the kernel must keep the tables: `.syscalls` (`__syscalls_start`/`_end`), `sockfam`,
  and the system image `.sysimg` with the font atlas page-aligned (see `soc/qemu-virt/link.ld`).

### What is still ARM64 in portable code

- **Packages**: `pkg_native_arch()` (`kernel/pkg.c`) has its own `#if` per architecture.
- **Tools**: `tools/proc-test.py` runs on both (`ARCH=amd64`); the other QEMU tests of processes start
  `qemu-system-aarch64`.
- **Test programs**: what they do in assembly is in `user/tests/arch/<arch>/`.

### The dynamic loader

The kernel maps the program's `PT_INTERP` file beside it and passes `AT_BASE`; everything else is the linker
(musl's `ld-musl-<arch>.so.1` for Linux programs): its relocations, thread-local storage layout and thread
pointer (`C3_set_tls`, or the architecture's own instruction), `AT_HWCAP`, and file mappings with private
copy-on-write. It tells libraries apart by `st_dev` and `st_ino`.

### Planned changes to this contract

- ARM64: the kernel image itself moves to the upper half of the address space (today only the RAM above 4 GB is
  seen there). **Planned.**
- ARM64: 48-bit user addresses with four levels of tables, programs linked at `0x400000` and `mmap` growing down.
  **Planned** (amd64 has the addresses).

### What `tools/proc-test.py` expects

A kernel built with `TESTS=1` (the script does that) that boots to the serial login in QEMU with the programs `chello`, `hellogui`, `counter`, `explorer`,
`editor`, `taskmgr` and `prefs` in the system image, `/proc/procs` and `/proc/meminfo`, a fault report line
containing "write to a bad address" / "read of a bad address" for a user fault, and a display server
(`ramfb`). The QEMU command line in the script is the ARM64 one.

### amd64

`arch/x86_64/`: `mmu_user.c` (address spaces), `user.c` (CPU set-up, task switches, system calls, faults),
`user.S` (`syscall` entry, first entry and way out), `signal.c`, `abi.h`; the frame and the per-core block are in
`arch.h`, traps from ring 3 arrive through `start.S`.

- **Addresses.** `USER_BASE` is `0x400000` and `USER_TOP` 128 TB. Programs are linked low because x86-64 code
  is by default (and Linux's `ET_EXEC` programs are), so the kernel is not below them: it has the upper half.
- **Page tables.** Four levels. A process's PML4 gets the kernel's upper half by copying its entries; all the
  entries the kernel can ever use (the direct map up to the CPU's physical address size) are made before the
  first copy. Kernel pages are global: after changing one, `invlpg` it on every core. No PCID: a switch of
  address space drops the program's translations.
- **Rings.** `TSS.rsp0` and the per-core `kstack_top` are the running thread's. `syscall` builds the same frame
  as an interrupt; its first six words are the arguments. It returns with `sysret` only when `rcx` and `r11`
  still are `rip` and `rflags`, else with `iretq`; neither is ever given an address outside the lower half.
  Exceptions of ring 3 run on the thread's kernel stack with interrupts on. NMI, double fault and machine
  check have their own stack and read the GS base to know whether `swapgs` is due.
- **Protection.** NX, SMEP and SMAP where the CPU has them. The kernel never dereferences a user address
  (`proc/umem.c` uses its own address of the page), so there is no `stac` anywhere.
- **Thread state.** FS base (`C3_set_tls`), and FPU, SSE and AVX with `xsave` (`fxsave` without it) at every
  switch. A signal handler's frame carries the whole area and the handler starts with the registers as a program
  does, as on Linux; what comes back is made harmless before `xrstor`.
  A handler without `SA_RESTORER` returns through a page of the kernel's image, as on ARM64.
- **Numbers and layouts** are Linux's x86-64 ones (`abi.h`): the entry translates the number to the generic one,
  so handlers and restriction levels are the same on both architectures. An unknown number is `ENOSYS`. MeoOS's
  own calls, `C3_batch` entries included, use the kernel's numbers.
- **The calls only x86-64 has** (`compat.c`) are passed on to the newer forms, so restrictions and permissions
  apply to them alike: `open`, `creat`, `stat`, `lstat`, `access`, `link`, `unlink`, `rename`, `mkdir`, `rmdir`,
  `readlink`, `chmod`, `chown`, `lchown`, `mknod`, `pipe`, `dup2`, `poll`, `select` (the time left is not written back),
  `fork`, `vfork`, `time`, `eventfd`, `epoll_create`, `epoll_wait`, `inotify_init` and `arch_prctl`.
  **Not offered**, because the kernel has no call that does the same: `symlink` (the system creates no links by name), `truncate`, `fchdir`, `utime`, `utimes`,
  `futimesat`, `alarm`, `pause`, `getpgrp`, `signalfd`, `getdents` (the C libraries use `getdents64`).
  `tools/proc-test.py` checks them (`user/tests/oldcalls.c`). The dynamic loader of x86-64's glibc lives in `/lib64`, which is a place of installed
  code like `/lib`. Checked with programs built by another toolchain (Debian's hello and coreutils, and the
  programs of `tools/glibc/`: threads with thread-local storage, `dlopen()`, C++ exceptions, the auxiliary vector
  and a signal), in QEMU without acceleration: `tools/glibc-test.py BUILD TREE`, where TREE holds those binaries
  (they are not in the repository).
- **Not done:** mitigations for speculative execution flaws of the CPU (no page table isolation, no IBRS or
  retpolines). **Planned:** several cores (the per-core block and the TLB shootdown are
  made for it).

## For whoever merges branches

* Files that used to be in `soc/qemu-virt/` and are not ARM64-board-specific moved (pure renames in one commit,
  so git follows edits made on other branches):
  `compositor.c gfx.c gfx_fontdata.c rust_apps.c app_gtest.c` to `gui/`; `vblk.c vinput.c vinput.h display.c`
  to `drivers/`; `settings.c` to `kernel/`; `cmd_unix.c` to `shell/`; `libc_shim.c` to `lib/`; the
  libc headers to `include/libc/`.
* A **new** file that another branch added to `soc/qemu-virt/` stays there after a merge and is then built for
  ARM64 only. Unless it really is specific to the ARM64 `virt` board, move it to the shared directory that fits
  (`gui/`, `drivers/`, `kernel/`), otherwise the amd64 build misses it.
* A table that code fills through a linker section (`APP()`, `SOCK_FAMILY()`, sandbox records) is declared once,
  in `include/link_tables.ld`, which both linker scripts include. Do not add `KEEP` lines to one `link.ld`.
* `vblk.c` and `vinput.c` were rewritten on top of `drivers/virtio.h`; a branch that changed them needs its
  change re-applied by hand.
* The Rust build rule moved from `soc/qemu-virt/soc.mk` to the top-level `Makefile`.
