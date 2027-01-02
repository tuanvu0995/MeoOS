# Boot: from the loader to the desktop

Read this when the system does not come up, or when you add something that must run at start-up. It describes
ARM64 on QEMU `virt`; the [last section](#amd64) lists what differs on amd64.

**Covers:** `soc/qemu-virt/boot/` (stage loader), `arch/arm64/start.S` (entry of every core), `kernel/main.c`
(`kmain`), `kernel/smp.c` (other cores), `kernel/init.c` and `kernel/svc_file.c` (`init`, services), and the
start of `gui/compositor.c`. Change this page together with those files.

## The whole path

```mermaid
flowchart TB
    qemu["QEMU"]
    loader["loader_main (c3boot.elf)<br/>only with make qemu-ab"]
    start["_start, start.S<br/>EL1, stack, .bss, MMU"]
    kmain["kmain<br/>platform, heap, scheduler, disk, tasks, other cores"]
    idle["kmain's loop<br/>= idle task of core 0"]
    init["init_task<br/>mount, users, network, services"]
    gui["service gui<br/>display server, login screen"]
    qemu -- "make qemu: loads c3os.elf" --> start
    qemu -.-> loader
    loader -- "boot_jump" --> start
    start --> kmain
    kmain --> idle
    kmain -- "task_create" --> init
    init --> gui
```

## Loader and `_start`

The **stage loader** (`soc/qemu-virt/boot/loader.c`) runs with the MMU and caches off. It reads the A/B boot
state from the disk, picks a system slot, checks its signature and hash, copies it to RAM, leaves a note for
the kernel (`struct ab_handoff`) and jumps with `boot_jump`. Trial boots and rollback:
[updates.md](../system/updates.md). Without the loader, QEMU loads `c3os.elf` itself and enters `_start`.

`_start` (`arch/arm64/start.S`), on the boot core:

1. masks interrupts and leaves EL2 if QEMU started there (`drop_to_el1`),
2. takes the boot stack and runs `cpu_setup` (FP/SIMD access, vector table `_vectors`, user access to the
   virtual counter),
3. clears `TPIDR_EL1` (no current task yet) and `.bss`,
4. builds the identity map and turns on the MMU and caches (`mmu_init`, `mmu_enable`): devices below 1 GB, RAM
   from 1 GB to 4 GB, the image's code and read-only data read-only ([immutable.md](../system/immutable.md)),
5. calls `kmain`.

## `kmain`

`kernel/main.c`, on the boot stack, with interrupts masked until the end.

| Call, in order | What it does |
|---|---|
| `platform_init` | `gic_init`, `uart_init`, reads RAM size, cores and the PSCI method from the device tree |
| `heap_init`, `sched_init` | kernel heap, the boot context becomes task 0 (`idle`) |
| `splash_start` | logo on the screen, if the display needs no tasks ([boot-screen.md](../ui/boot-screen.md)) |
| `reliab_boot`, `rtc_boot` | crash record and reset reason, wall clock from the PL031 |
| `vfs_init` | finds the root disk (`platform_rootdev`: virtio-blk, else a RAM disk). Nothing is mounted yet |
| `procs_init` | page pool, the shared clock page, the system call tables |
| `platform_timer_start` | starts the 1 kHz tick of this core |
| `task_create("init", ...)` | the first task after `idle` |
| `wdt_init`, `reaper_init` | watchdog supervisor `wdtd`, the `reaper` that collects dead tasks |
| `smp_init` | starts the other cores |
| `arch_irq_enable` | releases the kernel lock: multitasking starts |

`kmain` then loops in `arch_idle` (`wfi`): it is the idle task of core 0.

## The other cores

`smp_init` gives each core an idle task and an interrupt stack, then asks the firmware to start it (PSCI
`CPU_ON`, `platform_cpu_start`). It waits up to 1 s for each to report.

```mermaid
sequenceDiagram
    participant B as Core 0 (smp_init)
    participant F as PSCI (QEMU)
    participant N as New core

    B->>F: CPU_ON(arch_secondary_entry, idle task)
    F->>N: enter arch_secondary_entry, MMU off
    N->>N: drop_to_el1, cpu_setup, mmu_enable
    N->>N: smp_secondary_main sets started
    N->>N: kernel_lock, spins while core 0 holds it
    B-->>B: arch_irq_enable releases the lock
    N->>N: platform_cpu_init (GIC, tick off), online
    N->>N: arch_irq_enable, task_yield, idle loop
```

Why nothing that core 0 wrote is read before the new core's caches are on, and the rest of the rules:
[smp.md](smp.md#starting-the-cores-arm64-qemu-virt).

## `init` and the services

`init_task` (`kernel/init.c`) does the start-up work that needs tasks and may sleep:

```mermaid
flowchart TB
    a["vfs_mount_root<br/>task mount, then task fsflush"] --> b["users_init<br/>first boot: accounts, /etc files<br/>cacerts_init: PEM certificates"]
    b --> c["net_init<br/>lwIP task, platform_net_start"]
    c --> m["modules_init, then platform_net_start<br/>only with MODULES=1: the network drivers are modules"]
    m --> d["audio_init<br/>only with AUDIO=1"]
    d --> e["pkg_boot<br/>finish or undo an install"]
    e --> f["load_all<br/>definitions, sysinit lines, launch"]
    f --> g["alarm_boot"]
    g --> h["loop: scan, then sem_wait_timeout(wake)"]
```

`load_all` reads the definitions, runs the `sysinit` lines of `/etc/inittab` one after another, sorts the
services by their `after` lists and launches them. From then on `init` only reacts: to a dead task, a request
from `service`, a connection or a time.

| Service (built in) | When it runs |
|---|---|
| `console` (`getty`), `gui`, `syslogd` | at boot, restarted when they end |
| `settingsd` | at boot: a `SERVICE()` in `kernel/settings.c` with no definition of its own |
| `sshd`, `httpd` | off by default. When enabled, started on the first connection |
| `timesync` | on a timer (every 6 hours) |
| `trash-clean` | on a timer, as a job of the signed-in user |

The definitions are `svc_builtins` in `kernel/svc_file.c`. More come from `/etc/services.d`, inittab and
installed packages: [services.md](../system/services.md).

## The desktop

The `gui` service (`gui/compositor.c`) is a kernel task. It takes the screen from the boot screen
(`splash_display`), sets up input (`vinput_init`; with driver modules it was started before, by the init task), and calls `session_init`, which starts the `session`
task for the login screen or automatic login ([login-lock.md](../ui/login-lock.md)). Then it loops: read input,
compose, sleep 8 ms. The first frame ends the boot screen (`splash_finish`). Without a display the service
sleeps, and the serial console works as usual.

## amd64

`SOC=qemu-pc` has no stage loader of its own and uses one core.

- `_start` (`arch/x86_64/start.S`) is a Multiboot entry in 32-bit mode. It builds page tables and switches to
  long mode, then `x86_init` (`arch.c`) reads the memory map, loads the TSS and IDT and sets page protections.
- `kmain` and `init` are the same code. `platform_init` sets up the 8259 controller, COM1 and the TSC.
- There are no user processes yet ([arch-porting.md](../development/arch-porting.md#user-processes)). Details of the
  machine: [amd64-qemu.md](../platforms/amd64-qemu.md).
