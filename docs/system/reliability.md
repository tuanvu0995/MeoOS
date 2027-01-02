# Reliability: watchdog, reset reason, crash record, persistent log

How MeoOS recovers from faults and what evidence it leaves. Code: `kernel/watchdog.c`, `kernel/crashrec.c`,
`kernel/syslog.c`, `apps/syslogd.c`, `kernel/klog.c`, `include/reliab.h`; the fault path is in
`arch/arm64/trap.c` ([kernel.md](../kernel/overview.md#traps-and-context-switch-arm64)).

## What works on QEMU today

| Piece | Portable code | On the QEMU `virt` machine |
|---|---|---|
| A faulting task is killed, the system continues | yes | **works** (checked: `crash`) |
| A fault in the kernel resets the machine | yes | **works** (checked: `kpanic now` reboots through PSCI) |
| Watchdog supervisor `wdtd` | yes | runs, but there is **no hardware watchdog**: `platform_watchdog_present()` is false, so a hung system is not reset. The boot log says so: `[wdt] no hardware watchdog on this machine: a hung system is not reset`, and `/proc/watchdog` shows `armed: 0` |
| Reset reason | yes | **works** for the two cases QEMU has: `power-on` (QEMU was started) and `software reset` (`reboot`, the Restart menu, a kernel fault). QEMU has no reset-reason register; `platform_reboot` leaves a mark in memory that survives the reset |
| Crash record across a reset | yes | **works**: after `kpanic now` the next boot prints `[crash] record from the previous run: KERNEL fault ...` once and `/proc/reset` shows it; the boot after that shows `crash: none` |
| Persistent log `/var/log/messages` | yes | works; survives because it is on the disk |

The remaining gap on QEMU is the watchdog device; it is listed in [code-audit.md](../project/code-audit.md).

Memory that survives a reset: QEMU writes the whole loaded image again at a system reset, including its
zero-filled parts, so the `.noinit` section cannot be inside the image. `soc/qemu-virt/link.ld` places it in
the last 64 KB of the first 2 MB block of RAM (0x401F0000), outside every loaded segment. A newly started QEMU
has that memory zeroed, which is how a power-on is told from a reset.

## Faults

A synchronous exception that is not `svc` prints the exception class, `pc`, `far` (fault address), `lr`,
`sp` and `x0`-`x3`, then calls `crash_save` and `task_fault`.

- **In an ordinary task:** the task is killed; its memory, files, windows and threads are reclaimed; the
  console shows `task killed, kernel keeps running`. The exception lines are flushed to the persistent log
  within about a second.
- **In the kernel** (the idle task, inside an interrupt handler, or after `kpanic now`): `fault_kernel()`
  shows the panic screen ([boot-screen.md](../ui/boot-screen.md)) and resets the machine after 5 s. Without a screen
  to draw on it waits 5 s only if the uptime is below 10 s, so a crash at boot cannot loop at full speed.
  Built with `-DC3OS_FAULT_HALT` it halts instead.

Test commands (root only): `crash` starts a task that faults; `kpanic now` faults the kernel on purpose;
`kpanic spin` starts a thread that never yields (at priority 3, the highest an app thread can get; its
message still says 9).

## Watchdog supervisor

The task `wdtd` (priority 1, just above idle) is the only feeder. Once a second it wakes and calls
`platform_watchdog_feed()`. A feed therefore proves that the timer wakes sleepers and that the scheduler still
reaches low-priority tasks; a spinning
high-priority task or a stuck scheduler stops the feeding and a hardware watchdog would reset the machine
after `C3OS_WDT_TIMEOUT_MS` (20 s).

- HAL: `platform_watchdog_present()`, `platform_watchdog_start(timeout_ms)`, `platform_watchdog_feed()`,
  `platform_watchdog_stop()`. The watchdog is started, and the boot line `[wdt] hardware watchdog armed` printed,
  only when `platform_watchdog_present()` is true and the build does not set `C3OS_WDT_DISABLE`.
- Code that keeps the CPU or interrupts away for long wraps itself in `wdt_stretch(max_ms)` ...
  `wdt_stretch_end()`; calls nest, and the supervisor does not feed while stretched.
- Build switches: `-DC3OS_WDT_TIMEOUT_MS=<ms>`, `-DC3OS_WDT_DISABLE=1`.
- `/proc/watchdog`: `armed`, `timeout_ms`, `feeds`, `stretched`.

## Reset reason and crash record

- At boot `reliab_boot()` prints `[boot] reset reason: ...` from `platform_reset_reason()` (power-on,
  software, watchdog, brown-out, other).
- `crash_save` stores the exception class, `pc`, link register, `sp`, fault address (fields `pc`, `link`, `sp`,
  `addr`, register width; on amd64 `link` holds the frame pointer), task id and name, uptime and a
  kernel/task flag in the `.noinit` section, which
  start-up code does not clear, guarded by a magic number and an FNV-1a checksum. It uses plain stores only:
  no heap, no locks.
- At the next boot a valid record is printed as `[crash] record from the previous run: ...`, kept for
  `/proc/reset`, and erased. A record is ignored when the reset reason is power-on, because RAM content is
  then undefined.
- `/proc/reset`: `reason`, `code`, `name` and the previous crash, or `crash: none`; then one `note:` line per
  death reported since this boot (below). An installed app gets the first three only: the rest names
  programs ([sandbox-design.md](../security/sandbox-design.md#what-an-app-sees-of-other-processes)).

### Deaths reported by kernel components

    void crash_note(const char *name, const char *reason);      /* include/reliab.h */

For anything that is not a trap: a service that ended unexpectedly, a driver that gave up. It prints
`[crash] <name>: <reason>` to the kernel log (which `syslogd` writes to `/var/log/messages` within about a
second) and keeps the newest 8 (`CRASH_NOTES`) in memory. `/proc/reset` lists them oldest first as
`note: <uptime ms> <UTC seconds, 0 if the clock is not set> <name>: <reason>`. It takes no lock and does not
sleep, so it may be called with interrupts off; name (15 characters) and reason (47) are copied.

## Persistent log

The kernel log is a 256 KB ring (`dmesg`, `KLOG_SIZE`). The same text, with the uptime in front of each line, is also appended to the boot
log (`include/bootlog.h`, `kernel/bootlog.c`): 16 KB on QEMU, and the start of what a PC keeps for its log
files ([pc-boot.md](../platforms/pc-boot.md)). The service `syslogd` appends new lines to `/var/log/messages`, each
prefixed with the uptime (`[    12.345] `). If the ring wrapped before a line was read, a
`[syslog] N bytes of kernel log were overwritten` line says so. A burst above the storm guard (below) is dropped
from the file but is still in the ring: `dmesg` shows it.

| Build setting (`-D`) | Default | Meaning |
|---|---|---|
| `SYSLOG_FIRST_MS` | 5000 | first write after boot (boot messages, reset reason, crash record) |
| `SYSLOG_FLUSH_MS` | 45000 | a line waits at most this long in RAM |
| `SYSLOG_BATCH_BYTES` | 1536 | or until this much is pending |
| `SYSLOG_MAX_FILE` | 65536 | beyond this `messages` becomes `messages.0` (the old one is deleted) |
| `SYSLOG_RATE_BYTES` / `SYSLOG_RATE_WINDOW_MS` | 8192 / 60000 | storm guard: more is dropped and counted in one line |
| `SYSLOG_BOOT_BYTES` | 65536 | lines printed in the first window of uptime are kept up to this, beside the guard |
| `SYSLOG_MIN_FREE_BLOCKS` | 32 | nothing is written when fewer 4 KB blocks are free |

- Flushes also happen on `reboot` and when a task faults. Lines printed in the last seconds before a
  *kernel* fault are lost: flushing from a trap would be unsafe.
- `logread` flushes and prints `messages.0` then `messages`. Files are mode 0640, owner root.
- `/proc/syslog`: flushes, bytes written, rotations, dropped lines, errors, pending bytes.
- The prefix is uptime, not wall-clock time; `line_prefix()` in `kernel/syslog.c` is the one place to change.
- `syslogd` is a `SERVICE()`, so init starts it without an `/etc/inittab` entry (`service` controls it).

## Shutdown and restart

Everything that switches the system off or restarts it on purpose calls `system_shutdown(restart)`
(`kernel/power.c`): the `reboot` and `poweroff` commands, Restart and Shut Down in the power menu of the bar,
`update apply -r`, `update_restart()` (the Software Update pane, which asks the apps first) and the system call apps use
(`C3_sys_ctl` with `C3_SYS_REBOOT` or `C3_SYS_POWEROFF`, root only). The menus of the bar and the buttons of System Settings
ask the apps and the user first (`system_shutdown_request()`); every other caller gets a bounded wait instead ([lifecycle.md](../ui/lifecycle.md)). In this
order it:

1. prints `[power] restarting` or `[power] shutting down`;
2. if windows are open, asks their apps to close and waits at most 5 s (from a task named `poweroff`);
3. replaces the desktop with the logo ([boot-screen.md](../ui/boot-screen.md));
4. writes pending settings (`settings_flush`, which also waits for a save in progress);
5. writes the rest of the kernel log to `/var/log/messages` (`syslog_flush`);
6. syncs every open file and then keeps the filesystem lock for good (`vfs_shutdown`), so no task can start a
   write that the power-off would cut in half;
7. calls `platform_restart()` or `platform_poweroff()`, which stop the devices and then reset or switch off the
   machine (on a PC: [pc-boot.md](../platforms/pc-boot.md#power-off-and-restart)).

The kernel log also reaches its file on a boot stick (`platform_log_flush()`) before the disk is closed.

`system_shutting_down()` is true from the first of these steps on. If `system_shutdown()` is called a second
time while it runs (the power menu clicked during `reboot`), the later caller does nothing and never returns:
the first one finishes.

Two paths reset without it, on purpose: a fault in the kernel (`fault_kernel`: writing to the disk from there
would be unsafe) and the updater's rollback early in the boot.

## Power loss

A power cut gives no warning. What holds then comes from littlefs and from how files are replaced:

- A write that had returned to its caller is on the disk: the block driver waits for every request.
- A file that is rewritten in one open-write-close keeps its old content until the close commits the new one.
- `/etc/settings.conf` and the account files (`kernel/users.c`) are written to a `.new` file and renamed.
- A file that was being created may be missing or empty; a file being copied may be missing or empty.
- If littlefs cannot mount the disk at boot, `vfs_init` formats it (`[fs] no filesystem found ... formatting`).
  The power-cut test treats that line after the first boot as a failure, because it means everything is lost.

`tests/cases/10_power.py` checks the orderly paths and cuts the power (kills QEMU) at random moments during
writes ([testing.md](../development/testing.md#power-cut-test)). It has **not been run yet**, so the list above is what the
code is meant to guarantee, not a measured result.

## Limits

- No hardware watchdog on QEMU (table above). A reset from outside the system (QEMU's own `system_reset`)
  counts as a power-on, and so does a kernel fault followed by a real power cycle: the record is then lost.
- One crash record; a second fault overwrites the first.
- No core dump, no stack trace: only the registers listed above.
- The log is text on the data partition: a full disk stops logging, and nothing ships logs off the machine.

## Tests

`tests/cases/09_reliability.py` ([testing.md](../development/testing.md)) checks on QEMU: a clean boot reports power-on and no
crash; the watchdog line matches the machine; a task fault is survived; `kpanic now` resets the machine, the
next boot reports the record once and the boot after it reports none; a power cycle reports none;
`crash_note` reaches `/proc/reset`, the kernel log and `/var/log/messages`. Log rotation and the storm guard are not covered by a test.
