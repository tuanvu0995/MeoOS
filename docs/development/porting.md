# Porting MeoOS

Everything outside `arch/` and `soc/` is portable C. It reaches the hardware only through
`include/hal.h`. A port provides two directories and is selected with `make SOC=<name>`.

> MeoOS is a hobby project, provided as is and used at your own risk; back up before running it on a real
> machine. See [the note in the README](../../README.md#use-at-your-own-risk).

## Where shared code lives

`soc/<soc>/` holds only what is specific to one machine. Code that any machine with a display and virtio
devices can use is shared and built for every target:

| Old path (before the layout change) | New path |
|---|---|
| `soc/qemu-virt/{compositor,gfx,gfx_fontdata,app_gtest}.c` | `gui/` (`rust_apps.c` is gone: Rust apps are programs, see syscall-design.md) |
| `soc/qemu-virt/{vblk,vinput,display}.c`, `vinput.h` | `drivers/` |
| `soc/qemu-virt/{assert,ctype,errno,inttypes,stdio,stdlib,string}.h` | `include/libc/` |
| `soc/qemu-virt/settings.c` | `kernel/settings.c` |
| `soc/qemu-virt/cmd_unix.c` | `shell/cmd_unix.c` |
| `soc/qemu-virt/libc_shim.c` | `lib/libc_shim.c` |
| Rust build rule in `soc/qemu-virt/soc.mk` | top-level `Makefile` (`RUST_TARGET` comes from `arch/<arch>/arch.mk`) |

`soc/qemu-virt/` keeps `platform.c gic.c uart.c soc.h soc.mk link.ld`. A new file belongs in `soc/<soc>/` only
if it would be useless on another machine.

## 1. Architecture: `arch/<arch>/`

User processes add a second, smaller contract (page tables, entry from user mode, lazy FP state): see
"What an architecture provides" in [syscall-design.md](../kernel/syscall-design.md).

| File      | Provides |
|-----------|----------|
| `arch.mk` | `ARCH_CFLAGS`, `ARCH_LDFLAGS`, `RUST_TARGET` |
| `arch.h`  | `ARCH_NAME`, `irq_state_t`, inline `arch_irq_mask/unmask/on/flags_on/enabled` (this core only; `hal.h` builds `arch_irq_save/restore/enable` from them and the kernel lock), `arch_current_task`, `arch_set_current_task`, `arch_cpu_relax` |
| `*.c/*.S` | entry point that sets up a stack, clears `.bss`, copies `.data` and calls `kmain()` |
|           | `arch_idle()`, `arch_yield()`, `arch_stack_init()` |
|           | interrupt/exception entry: save the context on the task stack, store the stack pointer in `current_task->sp` (offset 0), run the handler on the core's interrupt stack (`current_task->cpu->irq_stack_top`), take the kernel lock if the interrupted code had interrupts on, call `sched_pick()` if `need_resched` is set, release the lock if the task being resumed has interrupts on, then restore from `current_task->sp` |

On a fault the arch code prints its registers and calls `task_fault()`.

**Kernel and physical addresses.** A kernel pointer is not a physical address; each architecture has its own
maps (`arch.h`; ARM64 is identity mapped below 4 GB and sees the RAM above through the upper half). Whatever goes to a device (virtio
queues and buffers, fw_cfg), into a page table or a translation base register, to firmware (PSCI) or comes from
it (the device tree's RAM range) is physical: convert with `virt_to_phys()` and `phys_to_virt()`, never with a
cast. The device base addresses in a `soc.h` are already the kernel's (`DEVICE()` in `soc/qemu-virt/soc.h`); the
stage loader in `soc/qemu-virt/boot/` runs identity mapped and uses physical addresses as they are.

**Device registers.** Drivers read and write device memory only with `mmio_read8/16/32()` and
`mmio_write8/16/32()` from `arch.h`, never through a `volatile` pointer. Each must compile to one plain
load or store: under a hypervisor (HVF, KVM) a device access traps and is emulated from the fault syndrome,
which the CPU does not provide for other forms (post-indexed, load pair), and the compiler is free to pick
those for a pointer access. A new architecture provides the same accessors.
`arch/arm64/` is about 300 lines and is the reference (an earlier RISC-V port was removed).

Notes for specific targets:

- **ARM Cortex-M**: use PendSV for the context switch and SVC for `arch_yield()`.
- **amd64**: done, see `arch/x86_64/` and [amd64-qemu.md](../platforms/amd64-qemu.md). [arch-porting.md](arch-porting.md)
  lists every interface with its ARM64 and amd64 implementation.

## 2. Chip or board: `soc/<soc>/`

| File          | Provides |
|---------------|----------|
| `soc.mk`      | `ARCH`, `CROSS`, `LDSCRIPT`, and optional `flash`/`qemu` targets |
| linker script | `_bss_start/_bss_end`, `_data_start/_data_end`, `_heap_start`, `_ram_end` |
| RAM range (optional) | `platform_ram(&base, &end)` when the machine can report its memory: the kernel heap's range; the default is `[_heap_start, _ram_end)`. If the range does not hold the image, all of it is heap |
| Page pool (with user processes) | `platform_ram_pool(n, &base, &end)`: all the RAM the heap does not have, range by range, mapped |
| `platform.c`  | the `platform_*` functions and `console_tty` from `hal.h` |
| commands      | `platform_cmds[]`, board-specific shell commands (may be empty) |

The minimum is a polled console (`platform_console_putc`), a console `struct tty`, a periodic
timer that calls `sched_tick()`, and `platform_time_us()`. `platform_ram_bytes()` says how much RAM the machine has, for limits that grow with it. `platform_ram()` reports the RAM range; a platform that
cannot ask the machine returns the range fixed in its linker script. `platform_rootdev()` may return
`NULL`; the system then runs with only `/proc` and `/dev`. A machine with a hardware clock provides
`platform_rtc_read()` and `platform_rtc_write()` (`include/rtc.h`, optional: [time.md](../system/time.md)). `platform_net_start()` adds the
board's network interfaces to lwIP (see `soc/qemu-virt/platform.c`); it may add none.

## Several cores

The model is in [smp.md](../kernel/smp.md). A port with one core needs none of the platform functions below (the
defaults in `kernel/smp.c` report one core), but the arch items are used on one core too.

Architecture:

| Item | Requirement |
|---|---|
| `arch_irq_mask()`, `arch_irq_unmask(f)`, `arch_irq_on()`, `arch_irq_flags_on(f)`, `arch_irq_enabled()` | mask and restore interrupts on the calling core, and tell from saved flags whether they were on |
| `arch_current_task()` | the running task, read in a way that a move to another core cannot tear (one instruction: a per-core register that holds the task pointer). `arch_set_current_task(t)` is called by the scheduler with interrupts masked |
| trap entry and exit | the lock rule above; the handler runs on the core's own interrupt stack; `struct task` starts with `sp` then `cpu`, `struct cpu` with `irq_stack_top` |
| `arch_cpu_relax()` | pause hint for spin loops |
| `arch_secondary_entry` | entry point of a started core: same privilege level, MMU and vector setup as the boot core, the shared page tables, current task = the idle task passed as argument, stack = that task's `sp`, then `smp_secondary_main()` |
| atomics | the kernel lock uses the compiler's `__atomic` builtins; they must compile to inline instructions |

Platform (`hal.h`):

| Function | Requirement |
|---|---|
| `platform_cpu_count()` | cores of the machine |
| `platform_cpu_start(cpu, idle)` | start a core at `arch_secondary_entry` with `idle` as its argument |
| `platform_cpu_init()` | on the started core: its interrupt controller interface, the inter-processor interrupt, its tick source (off) |
| `platform_cpu_tick(on)` | the calling core's periodic `sched_tick()` on or off |
| `platform_timer_sleep(us)` | idle core 0: one `sched_tick()` after `us` in place of the periodic one, 0 for none; optional |
| `platform_ipi(cpu)` | raise the inter-processor interrupt on a core; its handler calls `smp_ipi()` |
| `platform_irq` | device interrupts go to core 0; the tick of every core calls `sched_tick()` on that core |
| `platform_time_us()` | one clock for all cores |

## Assumptions in the portable code

- No per-task address spaces: all tasks run in the kernel's privilege level.
- Pointers may be 32 or 64 bits wide; the heap aligns to `2 * sizeof(void *)`.
- Heap sizes and file offsets are 32-bit.
