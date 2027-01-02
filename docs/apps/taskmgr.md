# Task Manager

`taskmgr` (MeoOS menu ▸ Task Manager, or `taskmgr &`) is one screen of titled panels and a process table, as
drawn in [design-system.md](../ui/design-system.md) section 9. It follows the system theme (`ui.dark`), and the
window can be resized and maximized.

Source: `rust/c3apps/src/apps/taskmgr.rs` (window, sampling) and `rust/c3apps/src/taskmodel.rs` (parsing
`/proc` and every decision about a task; host test `tools/test_taskmodel.rs`, run by `tools/test-input.sh`).

## What is shown and where the numbers come from

| Panel | Shows | Source |
|---|---|---|
| CPU Usage | a meter per core | `/proc/uptime` (uptime and idle time); per core: see below |
| Memory | used/total without the file cache, which the title names from 1 MB on: "Memory (1.2G cache)" | `/proc/meminfo` (`MemTotal`, `MemUsed`: what programs and the kernel hold; `Cached`: the file cache. Its clean part is in spare memory, given back when programs need it and not counted as used; data that write-back has not written yet is in `MemUsed` too) |
| Network | interface name, received/sent bytes per second | `net_info()` (`sdk/include/netinfo.h`): the interface with the default route, else the first one with counters. The bar is the share of the link speed, and stays empty when the driver reports none |
| Processes (N) | PID, name, CPU%, memory | `/proc/tasks`, plus `/proc/procs` for memory |
| Footer | uptime, End task | `/proc/uptime` |

Everything is sampled once a second.

- **Network** is shown only when an interface keeps counters; Memory then takes the full width.
- **Memory** of a row is what a process holds for itself (`PRIVATE_KB` of `/proc/procs`: heap, stack, data
  and the pixels of its windows, not the program code and font that processes share). A kernel without that
  column gives the resident memory (`RSS_KB`), which counts the shared pages too. A kernel task shows `-`: the
  kernel does not report its memory. A window's pixels are kept twice (the window and the toolkit's back
  buffer), so the figure grows with the window: 4 bytes a pixel, twice.
- **Details** (context menu) adds a two-minute history graph to the CPU, Memory and Network panels and a
  Disk panel for the system disk (`vfs_statfs()`, read every 30 s). The Network graph has a line for
  received (blue) and one for sent (green) bytes per second, against the highest value either shows, at least
  100 KB/s. The design's
  screen has none of these, so they are off by default.
- There is no swap line and no temperature panel: MeoOS has no swap and no temperature sensor API.

## CPU figures

`Stats::sample_cpu` is the only code that knows where the CPU figures come from.

- **Today:** `/proc/uptime` is one line, `uptime idle` in seconds with two decimals (`12.34 10.20`). The
  kernel keeps one idle counter for the whole machine, so there is one meter, `CPU0`: 100 % minus the share of
  the last second that was idle.
- **Planned (multi-core):** when the file `/proc/cpus` exists (the name is provisional and no kernel on this
  branch provides it), it is used instead: one line per core, `cpuN busy_us idle_us`, microseconds since boot
  that only grow. Other lines and further columns are ignored. More than four cores are shown in two columns,
  more than 12 in four, with shorter bars; up to 32 (`MAX_CORES`). With more than 24 the window opens two rows
  higher, so that the details fit too.

A task's CPU% is its run time gained since the last sample divided by the time passed on all cores, so the
rows add up to about the average of the meters, not to 100.

## What it reads about a task

Both files have a header line, and columns are **found by name**. A column a file does not have, or a `-`,
means unknown.

- `/proc/tasks`: `PID`, `PRI`, `STATE`, `RUNTIME_MS`, `NAME`, `ESSENTIAL` (0 or 1).
- `/proc/procs` (its `PID` is the task's number): `PRIVATE_KB` (else `RSS_KB`), and when the kernel has them `SERIAL`, `WINDOWS`,
  `ESSENTIAL`, `LABEL` (not empty: a service). Today's file has `RSS_KB` only
  ([syscall-design.md](../kernel/syscall-design.md)).

Nothing is decided by a task's name: an installed program may be called anything.

## Which tasks are listed

- The idle task (priority 0) is never listed. Its run time is the CPU's free time, which the CPU Usage panel
  already shows.
- By default the list shows what is active, and the title says so: `Processes (1-6 of 6 active)`. A system
  task (the kernel's tasks and the services that are running, `sysmon`, plus the tasks End
  task refuses) is left out once it has been asleep for five samples in a row: not running, and less than
  0.1 % CPU in each. These are the tasks whose state reads Sleeping, Waiting or Ending; a task that is only
  Ready at the moment of a sample but used no measurable time is treated the same, because services that
  wake for an instant every second would otherwise never leave the list.
- Everything else (apps, commands started from a shell) stays listed while asleep so that it can be ended.
  The kernel does not report which tasks are services or which own a window, so this is decided by name.
- The selected task, and the task an open End task dialog asks about, stay listed whatever they do.
- The **All** check box in the panel's top border, the A key, or View ▸ Show All Tasks lists every task
  except idle; the title then reads `Processes (1-14 of 15)`.

## Using it

- Click a column header to sort by it; click again to reverse. The header shows the sort mark once a column
  was clicked. The start order is by CPU, highest first.
- Click a row (or Up/Down, PgUp/PgDn, Home/End) to select; the selection follows the process when the order
  changes. Esc clears it.
- **Right click** opens the context menu: End task, Show all tasks, Show details. The window has no menus.
- **End task** (the button at the bottom right, Delete, or the context menu) opens a confirmation dialog
  focused on Cancel, so Enter and Esc both cancel. It is disabled for essential tasks and for Task Manager
  itself. The kernel is the guard either way: `task_kill()` refuses an essential task and another user's task,
  and the reason is shown in the footer for four seconds. Success is shown by the row disappearing.
- The dialog remembers the task it was opened for. On confirmation the task list is read again; if the PID now
  belongs to another task (another name, or another `SERIAL` where the kernel reports one), nothing is ended.
  Without `SERIAL`, a new task with the same PID and name cannot be told apart.
- Ctrl+R samples at once, Ctrl+W closes.

## Cost

It runs on the toolkit (`ui::run`), which draws and presents only what changed, and asks for its next frame
when the next sample is due (`request_frame_in`).

Its CPU use has **not been measured** since the restyle; the figure measured for the earlier screen (which
drew its own panels) does not apply.

## Appearance

Colors and sizes are the theme's (`sdk/rust/meokit/src/theme.rs`, tokens `UI_DS_TASKMGR_*` of
`sdk/include/uitheme.h` for its window, columns and graphs). Series colors: teal, yellow, pink, green, blue, then
again from teal. Graph lines in the light theme take the darker text color of
the same accent, which shows on the light background.
