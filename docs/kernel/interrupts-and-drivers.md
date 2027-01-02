# Interrupts and drivers

Read this when a driver waits for its device, or when you add an interrupt. It shows the way of one interrupt,
from the device to the task that was waiting for it. It describes ARM64 on QEMU `virt`.

**Covers:** `arch/arm64/start.S` and `trap.c` (entry), `soc/qemu-virt/platform.c`, `gic.c`, `uart.c` and
`pci_host.c` (controller, timer, dispatch), `drivers/` (virtio, PCI, the device drivers), and the wake-up in
`kernel/sched.c`. Change this page together with those files.

## The way of an interrupt

```mermaid
flowchart TB
    dev["Device, timer or another core"] --> gic["GIC"]
    gic --> vec["_vectors to trap_entry<br/>save the frame, take the interrupt stack"]
    vec --> th["trap_handler<br/>kernel lock"]
    th --> pi["platform_irq<br/>gic_ack, dispatch, gic_eoi"]
    pi --> h["sched_tick, smp_ipi, uart_isr,<br/>virtio_mmio_isr, pci_intx_dispatch"]
    h --> post["sem_post: a task is T_READY"]
    post --> pick["trap_handler: sched_pick if resched"]
    pick --> ret["restore the frame of current_task, eret"]
```

**Entry.** An interrupt from the kernel or from a user process takes the same path. `trap_entry`
(`arch/arm64/start.S`) stores all registers as a frame on the stack of the running task, saves `sp` in the
task, moves to the core's interrupt stack and calls `trap_handler` (`trap.c`). The handler takes the kernel
lock if the interrupted code had interrupts on. Interrupts stay masked, so handlers do not nest.

**Exit.** `sched_pick` may have changed `current_task`. The frame that is restored belongs to that task, so
"return from the interrupt" and "switch tasks" are the same instructions.

## GIC and dispatch

`soc/qemu-virt/gic.c` drives GICv2 or GICv3, chosen at boot (`gic_init`). `platform_irq` asks the controller
what fired until nothing is pending:

| Interrupt | Number | Handler | Which core |
|---|---|---|---|
| Inter-processor | SGI 0 | `smp_ipi` | the target |
| Virtual timer | PPI 27 | `timer_ack`, `sched_tick` | every core has its own |
| PL011 console | 33 | `uart_isr` | 0 |
| virtio-mmio slot n | 48 + n | `virtio_mmio_isr` | 0 |
| anything else | | `pci_intx_dispatch` (PCI INTx, shared lines) | 0 |

`gic_enable` turns a line on. Device interrupts always go to core 0; a woken task can still run anywhere.

## The timer

The tick is the ARM virtual timer at 1 kHz (`TICK_HZ`), re-armed by `timer_ack` one period after the time the
last one was due. An idle core has none; idle core 0 sets an absolute compare value for the next sleeper
(`timer_oneshot`). Time itself is read from the counter (`platform_time_us`), not counted in ticks. See
[scheduler.md](scheduler.md#the-tick).

## How a driver wakes a task

A disk read: the task hands the request to the device and sleeps; the interrupt handler only posts a semaphore.

```mermaid
sequenceDiagram
    participant T as Task
    participant V as drivers/vblk.c
    participant S as kernel/sched.c
    participant D as virtio-blk
    participant I as trap_handler on core 0

    T->>V: dev_read, rmutex_lock
    V->>D: submit, virtq_add, virtq_kick
    V->>V: answered, look 64 times
    V->>S: sem_wait_timeout(done, 10 ms)
    Note over S: task is T_BLOCKED,<br/>the core runs something else
    D->>I: interrupt 48 + slot
    I->>V: platform_irq, virtio_mmio_isr, vblk_isr
    V->>S: virtio_irq_ack, sem_post(done)
    Note over S: make_ready: T_READY,<br/>kick an idle core or set resched
    S-->>V: sem_wait_timeout returns
    V->>V: virtq_take, check the status byte
    V-->>T: rmutex_unlock, result
```

- Before multitasking runs, or without an interrupt, the same loop polls with `platform_delay_us`.
- A request without an answer (10 s, a flush 30 s) resets the device and is tried once more. Then the disk is
  taken out of service.

### The other drivers

| Driver | The handler does | Who is woken, or how the data moves |
|---|---|---|
| `vnet.c` | `sem_post(&vn.wake)` | task `vnet` takes received frames and calls `netdev_rx`; also looks every 1 s |
| `vinput.c` | `drain`: events into the ring | nobody: the display server calls `vinput_poll` every 8 ms |
| `vsnd.c` | `snddev_wake` | task `audio` (builds with `AUDIO=1` only) |
| `vgpu.c` | `vgpu_poll`: takes every answer from the control queue | the task that sent the command (`sem_post`), or the callback of a submission sent without waiting |
| `uart.c` | bytes into `rx_buf`, `sem_post(&rx_sem)` | the reader of the console (`console_tty_getc`) |
| `vrng.c` | no interrupt | polled with interrupts masked |

`vinput_set_notify` can wake a consumer from the handler, but nothing registers a function today.

## Rules for an interrupt handler

- It runs with the kernel lock held: keep it short. Copy or acknowledge, then `sem_post`.
- It must not sleep and must not take an `rmutex` ([smp.md](smp.md#rules-for-kernel-code)).
- A line can be shared: call `virtio_irq_ack` first and return if it reports nothing.
- `sem_post` does not switch tasks inside the handler. The switch happens at the end of the trap.

## Asking for an interrupt

```mermaid
flowchart LR
    drv["driver"] -- "virtio_irq_request" --> t{"transport"}
    t -- "mmio" --> m["handlers table (8 entries)<br/>platform_irq_enable, gic_enable"]
    t -- "PCI" --> p["pci_irq_request<br/>platform_pci_intx, gic_enable"]
```

A false result means this device gets no interrupt, and the driver has to poll. `pci_irq_request` also has a
path for message-signalled interrupts, but no platform provides them (**Planned**).

## Driver interfaces

A driver is found by probing and is called by name from the code that needs it. There is no device table.

| Layer | Interface |
|---|---|
| Driver to virtio device | `drivers/virtio.h`: `virtio_find`, `virtio_queue`, `virtq_add`, `virtq_kick` |
| Driver to PCI device | `include/pci.h` |
| Kernel to driver | `struct blockdev`, `struct netdev`, `struct display`, `struct snddev`, the `vinput_*` calls |

Who implements and uses each, the drivers and the QEMU options: [drivers.md](../drivers/overview.md). Network
links: [netif.md](../drivers/netif.md). Displays: [display-interface.md](../graphics/display-interface.md). How to add a driver:
[coding-style.md](../development/coding-style.md#5-how-to-add-things).

**amd64** uses one 8259 pair and the PIT instead of the GIC and the ARM timer, and virtio over PCI only
(`soc/qemu-pc/platform.c`). The drivers and the `sem_post` pattern are the same.
