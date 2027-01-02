# Service manager: background services and background tasks of apps

**Stages S1 to S4 are built** (S5, the alarm table, is described in [alarms.md](alarms.md); package services of
section 10.1 are **Planned**). What runs today is described in [services.md](services.md) and
[kernel.md](../kernel/overview.md#start-up-and-services); where S1 differs from this design is listed in
[section 14](#s1-as-built). [What exists today](#2-what-exists-today) describes the code **before** S1, as the
starting point of the design; its file and line references are to branch `main` at commit `c5a37f5`
unless another branch is named.

MeoOS already has a small supervisor inside `init` (PID 1). This document upgrades it in four stages into a
small manager in the style of `launchd`: one short text file per service, a service runs as its own process
once processes exist, and a service that is not needed is not in memory. It is **not** a clone of systemd.

The rule of the project applies to every choice below: small, light, stable and fast win over features.

## 1. Goals and non-goals

Goals:

1. **One supervisor, in init.** No extra daemon, no IPC protocol, no second place that starts things.
2. **One small file per service**, readable and writable by hand, parsed into fixed-size memory.
3. **Isolation.** A service that can be a user process becomes one, so that its crash or its memory use cannot
   take the kernel down.
4. **Nothing idle in memory.** Services start on a connection, on a timer or at login, and leave when idle.
5. **Predictable failure.** Restart with backoff, a clear `failed` state, a record of how each service ended.
6. **Bounded apps.** An installed app may run in the background only if it declared it, the user allowed it,
   and it stays inside memory and CPU limits. The user can see and switch off every such task.
7. **No busy waiting.** The manager wakes for an event or for the next armed timer, never on a fixed poll.

Non-goals (will not be built):

- targets, runlevels, or any grouping of services other than the `after` list;
- service file templates, instances, drop-in overrides, generators, variable expansion, conditions;
- a message bus between services (no D-Bus equivalent);
- a hierarchy of resource groups: limits are per process, flat;
- a log database or structured log records: logs are size-capped text files;
- socket activation beyond one TCP port or one local socket per service; no UDP, no file-descriptor store;
- relations other than `after` (no `wants`, `conflicts`, `part-of`, `before`);
- per-user service managers: there is one manager and one graphical session;
- limits chosen by apps: an app task gets fixed defaults;
- reopening windowed apps at login (a sticky-notes app, for example): that is a per-user "login items" list
  owned by the session, not a service.

## 2. What exists today

### 2.1 The supervisor in `kernel/init.c`

| Topic | Today | Where |
|---|---|---|
| Table | `struct service services[16]` (`MAX_SERVICES`); 132 bytes per entry, 2116 bytes of `.bss` | `kernel/init.c:9-27` |
| Entry | `name[16]`, `cmd[96]`, `action`, `started`, `stopped`, `quick_exits`, `app`, `pid`, `serial`, `started_at` | `kernel/init.c:13-24` |
| Source 1 | `/etc/inittab`, lines `name:action:command`; actions `sysinit`, `once`, `respawn`; first 1023 bytes are read | `kernel/init.c:44-69` |
| Source 2 | every `SERVICE()` app linked into the image (`CMD_SERVICE` flag in the `.apps` section), always `respawn` | `kernel/init.c:87-103`, `include/c3os.h:34` |
| Source 3 | legacy `.pkg` packages with `CMD_SERVICE`; `init_service_add` / `init_service_remove` are called by `net/pack.c:210,222` | `kernel/init.c:106-151` |
| Start | `shell_spawn(cmd, &console_tty, name)`: a kernel task at priority 2 that runs the command line through the shell; stack is the command's stack or 8192 bytes, whichever is larger | `kernel/init.c:35-42`, `shell/sh_interp.c:1176-1199` |
| Boot order | `users_init`, `net_init`, inittab, `SERVICE()` apps, packages; then `sysinit` entries one after another (each waited for, polled every 20 ms); then everything else at once in table order | `kernel/init.c:220-241` |
| Supervision | init wakes every 250 ms and looks at every entry; a `respawn` entry that is not running is started again at once | `kernel/init.c:242-257` |
| Giving up | 5 ends in a row, each less than 3 s after its start, and the service is left stopped. **Only for `SERVICE()` and package entries** (`s->app`); an inittab entry is restarted for ever, four times a second | `kernel/init.c:248-254` |
| Off at boot | `/etc/services.off`, one name per line, read into a 256-byte buffer; honoured only for `SERVICE()` and package entries. `service disable sshd` writes the name but has no effect at the next boot | `kernel/init.c:10,80-85,101,148,161-178` |
| Command | `service` (root): no argument lists `NAME STATE PID AT BOOT`; `start`, `stop`, `restart`, `enable`, `disable <name>` | `kernel/init.c:180-218` |
| End of a service | detected by polling the task state; **no exit code and no fault reason reach init** | `kernel/init.c:29-33` |
| Concurrency | `cmd_service`, `init_service_add` and `init_service_remove` run in other tasks and change the table without a lock | `kernel/init.c:106,125,180` |

There is no ordering between services, no per-service user, no limits, no per-service log, no stop request
(`stop` is `task_kill`), and no shutdown sequence (`reboot` flushes the log and resets, `shell/cmd_sys.c:141`).

### 2.2 `crond`

`kernel/cron.c`, started from inittab as `crond:respawn:crond`. A kernel task that wakes once a second
(`cron.c:166`); when the local minute changes it reads `/etc/crontab` again (first 2048 bytes, `cron.c:19`),
and runs every matching line with `shell_spawn(cmd, &console_tty, "cron")` as root (`cron.c:148`). Five fields
(`*`, `n`, `a-b`, lists, steps), resolution one minute, no user column. The file must belong to root and not
be writable by others (`cron.c:102-111`). No state between minutes except the last handled minute; the rules for
clock jumps are in [time.md](time.md). Cost: 2415 bytes of code, 5 bytes of data, one 8 KB task stack, one
wake-up per second.

### 2.3 Services today

All of them are kernel tasks in the single address space, running as root. "Stack" is the task stack on the
kernel heap; "static" is `.data` + `.bss` of the object files (measured with `size` on an ARM64 build).

| Service | Started by | Source | Stack | Static RAM | Wakes when idle | Uses the kernel directly for |
|---|---|---|---|---|---|---|
| `init` | `kmain` | `kernel/init.c`, `kernel/main.c:20` | 8 KB | 2.1 KB | 4 per second | everything (it is the supervisor) |
| `console` (`getty`, then the shell) | inittab | `shell/cmd_user.c:230` | 8 KB | shell state | on input | the shell, which is kernel code |
| `gui` (display server) | `SERVICE()` | `gui/compositor.c:1063` | 8 KB | 99.9 KB plus surfaces on the heap | on input and redraw | framebuffer, input devices, window memory of every app |
| `sshd` | inittab | `net/sshd.c:997`, `net/sshd_auth.c` | 8 KB listener; per session 8 KB + 8 KB shell task + about 10 KB `struct ssh` (at most 2 sessions) | 0.2 KB | blocked in `accept` | lwIP sockets, `users.c` password check, starts a shell task on a kernel `tty` |
| `httpd` | inittab | `net/httpd.c:339` | 8 KB listener; 6 KB per request task | 0.3 KB | 1 per second (`accept` timeout, `httpd.c:311`) | lwIP sockets, VFS, calls `HTTP_ROUTE()` handlers that are functions inside kernel apps |
| `ntpd` | inittab | `net/ntp.c:139`, `shell/cmd_time.c:53` | 8 KB | 0 | 1 per second (`ntp.c:165`), works every 6 h | lwIP UDP socket, `clock.c` to set the time |
| `crond` | inittab | `kernel/cron.c:163` | 8 KB | 0 | 1 per second | VFS, `shell_spawn` |
| `syslogd` | `SERVICE()` | `apps/syslogd.c:19`, `kernel/syslog.c` | 8 KB | 0.1 KB | 1 per second | the kernel log ring (`kernel/klog.c`), VFS |
| `settingsd` | `SERVICE()` | `kernel/settings.c` | 8 KB | 10.3 KB (the registry) | none | the settings registry, VFS |
| `sysmon` | `SERVICE()` | `apps/sysmon.c:12` | 8 KB | 0.04 KB | 1 per second | `heap_stats`; an example, not needed by the system |
| `permd` | `SERVICE()` | `gui/rust_apps.c:29` | 40 KB | Rust toolkit | waits for a question | sandbox prompt queue, windows. On branch `sandbox` it is already started on demand and exits when idle |

Kernel tasks that init does not manage: `idle` (task 0), `wdtd` (`kernel/watchdog.c:59`, 1.5 KB stack,
priority 1), `vnet` (`drivers/vnet.c:121`, 4 KB, priority 3), the lwIP `tcpip` thread (`net/sys_arch.c:122`),
`resolvconf` (started when needed, `net/netdev.c:98`) and `updconfirm` (once after an update,
`kernel/update.c:166`). The A/B update code has no resident task.

The task table has 24 slots (`MAX_TASKS`, `include/kernel.h:78`; 64 on branch `processes`). Ten of them are held
by the rows above before any app runs.

### 2.4 Where files live

There is **no read-only filesystem**. The immutable system is the kernel image alone (kernel, commands, apps,
fonts, factory defaults); `/` is one read-write littlefs on the data partition, and `/etc`, `/var`, `/home`
and `/data` are plain directories on it ([immutable.md](immutable.md), [filesystem.md](filesystem.md)). The
default `/etc` files are strings inside the image that `users_init` writes when a file is missing
(`kernel/users.c:281-325`). `/data` is not created at boot; the package installer creates `/data/apps` on
demand (branch `packages`).

Existing parsers of small text files that a service file parser can follow:

| Parser | Format | Where |
|---|---|---|
| settings registry | `key=value` lines, fixed table | `kernel/settings.c` (`/etc/settings.conf`) |
| `sshd_config` | `key value` lines with `#` comments, defaults in a struct, range-checked numbers (`parse_u32`) | `net/sshd_auth.c:14-100` |
| inittab | `name:action:command`, split in place | `kernel/init.c:44-69` |
| crontab | five time fields into bit sets | `kernel/cron.c:31-91` |
| `pkg.info` (branch `packages`) | `key=value`, fixed 321-byte buffer, unknown keys ignored | `kernel/pkg.c` `read_info` |

### 2.5 Logs

| Piece | Today | Where |
|---|---|---|
| Kernel log ring | 256 KB, with 2048 time stamps; `dmesg` | `kernel/klog.c:5-11` |
| Persistent log | `syslogd` appends new ring content to `/var/log/messages`; rotation to `messages.0` at 65536 bytes (one old file); storm guard 8192 bytes per 60 s; nothing is written below 32 free blocks | `kernel/syslog.c:14-28`, [reliability.md](reliability.md#persistent-log) |
| Per-service log | none. A service that calls `kprintf` lands in the ring; text written to its `tty` goes to the serial console only (`console_tty`) and is not kept | `kernel/init.c:37` |

### 2.6 What the other branches provide

Read on 2026-12-24 from the working trees of the branches; none of this is merged, and all of it can change.
This is what the code offers **today**; what the owners agreed to add is in [section
15](#15-interfaces-with-other-work).

**`processes`** (11 commits ahead of `main`; `docs/kernel/syscall-design.md` there is the authority):

| Question | Answer |
|---|---|
| Spawn from kernel code | There is no "start a process, return its pid". `int proc_exec(const char *name_or_path, int argc, char **argv)` (`include/proc.h:71`, `proc/exec.c:220`) turns the **calling task** into the process and returns its exit code when it ends. Init reaches it through `shell_spawn` -> shell -> `proc_cmd_lookup` -> `proc_exec`, with a 16 KB kernel stack (`PROC_KSTACK`) |
| fds 0, 1, 2 | always the task's `tty` (`proc_fds_init`, `proc/proc.c:132`). Per-process table of descriptors (256, up to 1024); kinds `PFD_TTY`, `PFD_FILE`, `PFD_DIR`, `PFD_OTHER` |
| Passing descriptors | not possible: `proc_exec` has no such parameter. `proc_fd_install(p, ops, obj)` (`proc/proc.c:54`) exists but is only used for files |
| Sockets, pipes, poll | **none for processes.** No socket system call; lwIP sockets are a separate integer namespace for kernel code only. Planned there, in this order: threads; `pipe2`/`ppoll`/`wait4`; local sockets; network sockets; delivered signals |
| uid, cwd | task attributes inherited from the creating task; a spawner sets its own before `proc_exec` |
| Environment | fixed: `PATH`, `USER`, `C3_APPDATA` (`proc/exec.c:172-180`) |
| Identity (`app_id`, system or not) | derived by the loader from the load path, never passed in (`proc/exec.c:87-104`) |
| Exit status | only the return value of `proc_exec` inside the process's own task. No `wait`, no callback, no exit code stored in `struct task` or `struct proc`. A user-mode fault ends the process with code 139 and one log line; a kill leaves no code |
| Memory accounting | `struct mm` counts `pages` (shared pages included) and `tables` (`include/mm.h:17-22`). No per-process cap. Pool reserve of 4 MB (`PROC_RESERVE_KB`) |
| Where a cap could hook | `proc_fault` (`proc/umem.c:54-61`, demand paging, already holds the reserve check) or `mm_map` (`arch/arm64/mmu.c:76`, sees every mapping) |
| Scheduler | strict priorities, higher number first; no aging; 10 ms slice; `prio` set only at `task_create`. Kernel tasks and processes started by the shell run at 2, init and `tcpip` at 3, `wdtd` at 1. `task->runtime` counts microseconds per task. No CPU quota |
| Kill | `task_kill(id)` (`kernel/sched.c:222`), immediate. No signals: a non-zero signal number kills. `task_reap` closes descriptors and frees pages. **lwIP sockets of a killed kernel task are not closed** |
| `/proc/procs` | `PID RSS_KB TABLES_KB SYSCALLS FAULTS SYSTEM APP_ID EXE`, new fields go before `APP_ID` (`proc/proc.c:182-199`) |

**`sandbox`** (newer than `sandbox-standalone`, which is the version merged into `main`):
`enum sbx_perm` in `sdk/include/sandbox.h`, append only. Numbers 0 to 13 are taken on `sandbox` (12 and 13 are
Downloads and Desktop); `main` ends at 11. Grants are per app, system-wide, in `/etc/sandbox.db`. Checks
that never prompt: `sbx_query(app_id, perm)`. The prompt (`sbx_request_for`, `sbx_ask`) **blocks the caller
for up to 120 s** and is refused without asking when nobody is signed in or the screen is locked. A new
permission needs: the enum, `descs[]` in `sdk/kernel/sandbox_core.c`, `enum Permission` and `Permission::ALL` in
`rust/c3apps/src/sandbox.rs`, the table in `docs/security/sandbox-design.md`, and the list in the SDK
(`meoapplib/project.py`). The Privacy pane and the manifest parser follow automatically. The manifest is a
16-byte ELF note and is strict: an unknown bit invalidates the whole manifest on an older kernel.

**`packages`**: source `package.conf` (`key = value`; keys `id`, `name`, `version`, `glyph`, `color`), built
into a signed `<id>.c3pkg`, installed to `/data/apps/<id>/` (`app.elf`, `pkg.info`, resource files).
`pkg_boot()` runs in init before services start; `pkg_install`, `pkg_remove`; `pkg_generation()` changes on
every install and removal; `pkg_removed(id)` is a single weak hook already taken by the sandbox; there is no
"installed" hook. `stop_app(id)` kills the running app before an update or removal. That branch removes the
legacy `pack` system together with `init_service_add` / `init_service_remove`.

**`login`**: one graphical session (`include/session.h`, `gui/session.c`): `session_state()`,
`session_uid()`, `session_user()`, and `session_subscribe(fn, arg)` with the events `LOGIN`, `LOCK`, `UNLOCK`,
`LOGOUT`. At most 4 listeners; a listener is kernel code, runs with the display server lock held and must not
block. Tasks without a window can outlive a log-out today (listed there as a known weak point).

## 3. Architecture

```
                 +--------------------- init (PID 1, kernel task) ----------------------+
 service files   |  load -> table[32] -> order (after) -> state machine per service     |
 /etc/services.d |                                                                      |
 app packages    |  wake sources: exit notice | request from `service` | listen socket  |
 built-in table  |                | timer deadline | session event | package change    |
                 +-------+------------------+--------------------+----------------------+
                         | start / stop     | log lines          | /proc/services
                 kernel-task services   user-process services    (Task Manager, Settings)
```

- **The manager is init.** `kernel/init.c` keeps its role and its place. It is one kernel task with one fixed
  table. There is no separate manager process, no control socket, no wire protocol.
- **Single writer.** Only the init task changes the table. The `service` command, the installer, the session
  listener and the exit notice post a small request (a fixed slot guarded by a semaphore) and wake init. This
  removes today's unlocked writes from other tasks.
- **Event driven.** Init sleeps in `sem_wait_timeout` until the earliest deadline (a restart delay, a stop
  timeout, a timer, an idle check). With nothing armed it does not wake at all.
- **Two kinds of service body**, chosen by what `exec` resolves to: a kernel task (a command or `SERVICE()` in
  the image, as today) or a user process (an ELF, from stage S2). The life cycle, the file format and the
  commands are the same for both; limits and separate logs apply to processes only. A process service may have
  several threads; ending it ends them all.

### What stays in the kernel and what becomes a process

| Piece | Decision | Reason |
|---|---|---|
| `init` / the manager | kernel | it must outlive everything it supervises; if it dies nothing useful survives |
| display server (`gui`) | kernel | owns the framebuffer and input devices and maps the pixels of every app; a process boundary on every frame costs speed, and no desktop survives its crash anyway |
| network stack (lwIP `tcpip`, `vnet`, `resolvconf`), drivers | kernel | hardware and interrupts |
| kernel log ring, `syslogd` | kernel, own task | the log must work exactly when user space is broken; the writer reads the ring directly. It is not folded into init: a blocked file write must not block the supervisor |
| `settingsd` | kernel, own task | the registry lives in the kernel and is read by the display server on every frame; the saver is 20 lines. Not folded into init, for the same reason. It sleeps on a semaphore until a setting changes |
| `wdtd` | kernel, unmanaged | it proves the scheduler works; it must not depend on init |
| console (`getty`, shell) | kernel for now | the shell is kernel code today; follows the shell when the shell becomes a process |
| `crond` | **disappears** | its parser becomes the manager's timer source; no resident task |
| `ntpd` | **becomes a timer job** that sets the clock and exits; zero memory between runs. Kernel command first (`ntpdate` exists, `net/ntp.c:176`), a process when processes have UDP sockets and a "set clock" system call |
| `sshd` | **leaves the built-in list** (owner's decision): the SSH server is off unless the user wants it and becomes an installable package service ([section 10.1](#101-package-services)). Interim: the kernel `sshd` stays, built only into development images (a build option of the network work), started on demand in S3 and **off by default from S3**; that change is announced to the network and merging work first, because `tools/ssh-test.py`, `tools/net-test.py` and the SDK agent rely on it. When branch `arm64-network` is merged, the built-in `sshd` entry in `svc_builtins[]` is wrapped in `#ifndef CONFIG_NO_SSHD` (set by `SSHD=0` in the top Makefile); the macro is not on `main` yet, so S1 does not have it |
| `httpd` | **kernel task started on demand, off by default.** `HTTP_ROUTE()` is kept, and its handlers are functions inside kernel apps that a process could not call, so moving `httpd` out of the kernel is later work, not part of S1 to S4 |
| `sysmon` | removed in S1 | an example; it holds a task slot and wakes every second for nothing (the testing work removes the app, S1 drops its `SERVICE()` entry) |
| `permd` | process, started on demand by the sandbox (already so on branch `sandbox`); listed by the manager, not started by it |
| app background tasks | process, always | never trusted in the kernel |

## 4. Service file

### 4.1 Sources

`/etc` is writable and no read-only filesystem exists, so the outline "system files in a read-only
`/etc/services.d`" cannot be had as written. The goal behind it (a system service definition cannot be changed
by anything on the data partition) is kept like this:

| Owner | Where the definition lives | Writable at run time | Trust |
|---|---|---|---|
| **system** | a constant table of service file texts **inside the kernel image** (same format, same parser), next to the code that today writes the default inittab | no: part of the image, replaced only by a system update | full |
| **admin** | `/etc/services.d/<name>.svc` on the data partition; must belong to root and not be writable by others (the crontab rule, `cron.c:102`) | yes, by root | full; a file named like a system service is refused with a log line |
| **app** | `task.*` lines in the app's `package.conf`, kept by the installer in `/data/apps/<id>/pkg.info` and read through the packages function `pkg_tasks()`; **not a service file** | no: appears and disappears atomically with the app | restricted and with fixed limits, see [section 10](#10-background-tasks-of-apps) |

Nothing extra is written at install, so an uninstall cannot leave a stale definition behind, and the manager
never parses a file that belongs to the installer.

`/etc/services.off` stays as the one writable **state file** (one service name per line = "do not start
automatically"), with the same format as today, so existing disks keep their choices. It now applies to every
service, not only to `SERVICE()` apps. A line `+name` switches on a service whose definition says
`enabled = no`. Its read buffer grows from 256 bytes to 1536 (32 names of up to 47 bytes).

`/etc/inittab` remains readable for one purpose: lines whose name is not a known service (an administrator's
own entries, and `rc:sysinit:sh /etc/rc`) are converted in memory to admin services with `start = boot`.
Lines named like a system service (`sshd`, `httpd`, `ntpd`, `crond`, `console`) are ignored with one log line,
and `users_init` stops writing them.

### 4.2 Format

Plain text, one `key = value` per line, `#` starts a comment line, blank lines ignored, spaces around `=`
ignored, no quoting, no continuation lines, no variables. The service name is the file name without `.svc`.
An unknown key or a bad value makes the whole file invalid: the service is listed as
`failed` with the reason `bad file, line N` and is never started. Fail closed, as the sandbox manifest does.

| Key | Value | Default | Meaning |
|---|---|---|---|
| `exec` | command name or absolute path | required | what to run. A command or `SERVICE()` name gives a kernel task; an ELF gives a process |
| `args` | up to 95 bytes | empty | arguments, split at spaces (at most 12, the limit of the shell's `run_plain`) |
| `user` | account name | `root` | uid and gid the service runs with; home becomes its working directory. **Built-in definitions only:** `user = session` runs it as whoever is signed in to the graphical session (see 6.2) |
| `start` | `boot` \| `demand` \| `timer` \| `login` \| `manual` | `manual` | when it starts: with the system; on the first connection to `listen`; when `timer` fires; when the graphical session starts (stopped when it ends); only by `service start` |
| `listen` | `tcp:<port>` \| `unix:<path>` | none | required for `demand`. The manager owns the socket. `unix:` waits for local sockets in the process work |
| `timer` | five cron fields \| `every <n>m` | none | required for `timer`. Same field syntax as `/etc/crontab`; `every <n>m` counts from boot (first run at boot) and does not need a known wall-clock time |
| `after` | up to 4 service names | none | order and requirement, see [section 7](#7-dependencies) |
| `restart` | `never` \| `on-failure` \| `always` | `on-failure` | when to start it again after it ends ([section 5](#5-life-cycle)) |
| `mem_max` | `<n>K` \| `<n>M` | none | cap on the memory of the process; ignored with a log line for a kernel task |
| `cpu` | `normal` \| `low` | `normal` | scheduling class ([section 8](#8-limits)) |
| `idle_exit` | seconds, 0 = never | 0 | for `demand`: stop the service after this long without a connection or child |
| `log_max` | `<n>K`, 4K to 1024K | 64K | size at which the service's log file is rotated |
| `enabled` | `yes` \| `no` | `yes` | `no`: off until `service enable <name>` (used for `httpd`) |
| `essential` | `yes` \| `no` | `no` | **built-in definitions only**; a file on disk that sets it is invalid. Protected from kill and never given up ([section 12](#12-crashes-and-reliability)) |

Fourteen keys, thirteen of them usable in a file on disk. A new key needs a reason as strong as these.

Hard limits (constants in `kernel/init.c`, quoted here and in [kernel.md](../kernel/overview.md) when built):

| Limit | Value | Why |
|---|---|---|
| services | 32 | today 16 are nearly reached with apps; 32 definitions cost about 6 KB and most are not running |
| service file size | 512 bytes | read into one stack-free buffer from the heap, freed after parsing |
| name | 15 bytes, `[a-z0-9-]` (today's `name[16]`); an app task is `<app id>.<task>`, up to 47 bytes | fits the 15-character process label; the dot cannot occur in an app id, so the two kinds never clash |
| app tasks | 4 per package (checked by the package tool and the installer) | when the table of 32 is full, further tasks are not registered and one log line says so; from S4 the installer should refuse such an install |
| `exec` | 63 bytes; `args` 95 bytes | today's `cmd[96]` |
| `after` | 4 names | keeps the order computation trivial |
| listening sockets | 4 | one lwIP socket each; the whole system has 16 (`MEMP_NUM_NETCONN`), and connections need the rest |
| armed timers | 32 (one per service) plus `/etc/crontab` lines as today | |

### 4.3 Examples

`sshd` (the interim kernel server of development images; from S3 with `enabled = no`). No task and no session
memory until somebody connects:

```
# Secure shell server
exec      = sshd
start     = demand
listen    = tcp:22
enabled   = no
restart   = on-failure
idle_exit = 60
mem_max   = 4M
```

`timesync` (system; replaces the resident `ntpd`). Runs, sets the clock, exits:

```
# Set the clock from the network every 6 hours, and once at boot
exec    = ntpdate
start   = timer
timer   = every 360m
restart = on-failure
```

A run that cannot reach the network exits with an error and is retried with the normal backoff; after the
retry limit it waits for the next timer tick instead of becoming `failed` for good.

Time at boot without a network is not the job of this service: the kernel sets the clock from the hardware
clock before any task runs, and a time sync writes it back ([time.md](time.md#hardware-clock); `include/rtc.h`,
`kernel/rtc.c`). QEMU `virt` has the PL031 driver; a PC CMOS driver is still **Planned**.

`httpd` (system; in the image). Off until the administrator runs `service enable httpd`; then it listens and
starts on the first request:

```
# Web server for /var/www and app routes
exec      = httpd
start     = demand
listen    = tcp:80
enabled   = no
idle_exit = 60
```

An app background task is not a service file. The author writes it in the app's `package.conf`
([section 10](#10-background-tasks-of-apps)); this one is listed as `mail-lite.sync`:

```
id = mail-lite
name = Mail Lite
version = 1.2.0
permissions = background
task.sync.exec = bin/sync
task.sync.start = timer:900
```

## 5. Life cycle

### 5.1 States

| State | Meaning | Memory held |
|---|---|---|
| `off` | defined, not running, not armed (`manual`, or ended with `restart = never`, or stopped by the user until the next boot) | table entry |
| `disabled` | named in `/etc/services.off`, or `enabled = no` and not switched on, or an app task whose permission is not "allowed" (shown as `not allowed`); never starts automatically | table entry |
| `waiting` | armed: the manager holds its listening socket or its timer, or waits for the session to start | table entry, plus one socket for `demand` |
| `starting` | spawn requested; for a restart, the backoff delay is running | as running |
| `running` | the task or process is alive | the service itself |
| `stopping` | stop requested, waiting for it to end | as running |
| `failed` | bad file, missing requirement, dependency cycle, or the restart limit was reached | table entry |

```
            enable/boot                first connection / timer / login / start
 disabled <-------------> off|waiting ----------------------------------------> starting
                              ^   ^                                               |  spawned
                              |   |  clean end, idle exit, stop done              v
                              |   +------------------------------- stopping <-- running
                              |                                                   |
                              |       ended and restart applies: backoff          |
                              +---- failed <--- limit reached --- starting <------+
```

`service start <name>` leaves `failed` and `off`; `service enable` leaves `disabled`.

### 5.2 Restart

Replaces "five ends within 3 s, then stopped" (which today never applies to inittab services).

- A service that ends is started again if `restart = always`, or if `restart = on-failure` and it ended with a
  non-zero exit code, a fault or a limit kill. A stop asked for by the user or the manager is never a failure.
- The delay before the next start is 1 s, then doubles per consecutive failure: 1, 2, 4, 8, 16, 32, 60, 60 s.
- The failure count returns to zero once the service has stayed up for 60 s.
- **10 consecutive failures** put the service in `failed`, with one log line that names the command to try
  again. A `timer` service is armed again for its next tick instead.
- **Exit code 78** means "configuration problem, do not restart me": the service becomes `failed` at once
  with the reason `refused to start`, and `service status` shows the last line of its log. It is tried again
  only by `service start` or `service enable`. This applies once services are processes (S2); a kernel task
  has no exit code that init can see.
- Services with `essential = yes` (the console, `syslogd`, `gui`) never enter `failed`: they keep retrying
  every 60 s, because a machine without them cannot be repaired from inside.

Worst case for a service that dies at once: 10 starts in about 4 minutes, then none. Today: 4 starts per second
without end for an inittab service.

### 5.3 Stop

1. The manager closes the listening socket it owns for the service (no new work arrives).
2. **Stop request.** Agreed with the process work: a no-op today, the termination signal once signals are
   delivered. A kernel task has no request mechanism.
3. If the service is still alive after the timeout (**3 s**), it is killed; a kill ends every thread of a
   process. With today's no-op request the manager does not wait: stop is step 1, then kill.
4. At the end of the graphical session all `login` services are stopped together under one hard cap of
   **2 s** (request, then kill), so a log-out can never hang ([section 10](#10-background-tasks-of-apps)).

`restart` is stop followed by start, performed by the manager (the command only posts the request).

As built: a service counts as stopped only when its task is gone (collected), and a new instance is started
only then; a task that is still there 5 s after it was ended makes the service `failed`. The `service` command
is answered at once and the listing shows `stopping` in between ([services.md](services.md)).

### 5.4 Boot and shutdown

Boot: `users_init`, `net_init`, `pkg_boot`, load all definitions, compute the order, run `sysinit` inittab
entries one after another as today, then start `boot` services in order and arm `demand` and `timer`
services; `login` services start when the session starts. A service does not wait for the one before it to be
"ready": there is no readiness
protocol. `after` gives start order and requirement only.

Shutdown (new: `reboot` and a future power-off call `init_shutdown()` and wait for it, at most 5 s in total):
stop `login` services, then all others in **reverse start order**, each as in 5.3; flush the logs; then reset.

## 6. Start on demand, timers, idle exit

### 6.1 On a connection

1. At load the manager opens the socket named by `listen`, binds and listens (backlog 4), and registers it as a
   wake source. The service is `waiting`. The firewall check (`net_allowed`) stays in the service.
2. When the socket becomes readable the manager does **not** accept. It starts the service and hands it the
   listening socket; the service accepts the pending connection itself. The manager stops watching the socket
   while the service runs.
3. When the service ends, the manager watches the socket again. Connections that arrived meanwhile are still in
   the listen queue. If the service ended in failure, the backoff delay applies before the next start, so a
   peer that connects in a loop cannot spin a broken service faster than the restart limit allows.

Handing over the socket:

- **Kernel-task service** (possible before processes merge): the socket is the lwIP descriptor, passed in a
  field the service reads with `service_listen_fd()`. `sshd` and `httpd` change from "create, bind, listen" to
  "take the given socket, or create one when started by hand". This also fixes a leak that exists today:
  a listener that is killed never closes its lwIP socket, because nothing closes lwIP sockets of a dead task
  (found by reading `task_reap`; not yet reproduced in QEMU).
- **Process service**: the process starts with the listening socket as **descriptor 3**, passed as an
  "extra inherited descriptor" in the start structure the process work agreed to add
  ([section 15](#15-interfaces-with-other-work)). It also needs network sockets as process descriptors, which
  are not scheduled; no service in S1 to S4 depends on this path.

How the manager is woken by a listening socket (lwIP's `select`, or the netconn event callback posting init's
semaphore) is decided in S3; `LWIP_NETCONN` is on, `select` support in the current `lwipopts.h` has to be
checked. The callback is preferred because it adds no second wait primitive.

### 6.2 On a timer

The field parser and the minute matching of `kernel/cron.c` become the manager's timer source (`cron.c` turns
from a task into two functions; its clock-jump rules are kept as they are). Once per minute boundary, and only
while at least one cron-style timer or crontab line is armed, the manager evaluates them. `every <n>m` timers
are plain uptime deadlines and need no known wall-clock time, which is what a time-sync job needs. A timer
that fires while its service is still running is skipped and logged once. An app task's `timer:<seconds>` is
the same kind of uptime deadline.

`/etc/crontab` keeps working unchanged (format, root-only rule, `crontab -l`); its lines are run by the
manager as before through the shell. `crond` as a task and its inittab line disappear; `service` no longer
lists it.

**Timers of the signed-in user** (built; built-in definitions only). A system job that must act
in a user's files runs as that user, and only while that user is signed in:

```
# Empty old items out of the user's Trash
exec  = trash-clean
start = timer
timer = every 1440m
user  = session
cpu   = low
```

- `user = session` together with `start = timer`: the timer exists only while a graphical session is open.
  It is armed when the session starts (`svc_session_start`), with the **first run 5 minutes after login**
  (not at login, which is busy enough), then every 24 hours of that session for `every 1440m`.
- The job runs as the session's user with that user's home as its working directory, at low CPU priority.
- At log-out (`svc_session_end`) the timer is disarmed and a running job is stopped with the session's
  other tasks, inside the same 2 s.
- Nothing is remembered across sessions: a user who signs in for less than five minutes gets no run. A job
  for which that matters keeps its own "last done" stamp in the user's files.
- Not available to files in `/etc/services.d` or to packages: `user = session` in a file on disk makes the
  file invalid. An app's own per-user work is an app task (section 10).

The first user of this is `trash-clean`.

### 6.3 Idle exit

For a `demand` service with `idle_exit = N`: the service ends itself when it has had no session for N seconds
(the simple, reliable way: it knows best), and exits with code 0. The manager then returns it to `waiting`.
`idle_exit` is passed to the service (argument for a kernel task, environment variable `C3_IDLE_EXIT` for a
process). The manager does not guess idleness from outside.

### 6.4 What it saves

Today, resident with nobody connected (from the table in 2.3): `sshd`, `httpd`, `ntpd`, `crond`, `sysmon` hold
5 x 8 KB of stack = **40 KB**, **5 of the 24 task slots**, and cause **4 wake-ups per second** between them;
init adds 4 per second. After S3 these five hold no stack and no slot when idle; the manager holds one
listening socket (port 22; port 80 only if `httpd` is enabled) and wakes zero times per second with no timer
armed.

With a 118 MB kernel heap, 40 KB is not the point. The point is the cost **after** services become processes:
a process needs at least a 16 KB kernel stack, page tables, its program pages and a user stack. Measured in
S2 (QEMU arm64, a small C program that sleeps): 196 KB of pages, 24 KB of page tables and the 16 KB kernel
stack. Start on demand keeps that at zero for time sync and app tasks now, and for `sshd` and
`httpd` when they move out of the kernel later.

## 7. Dependencies

One relation: `after = a b`. It means both "start me after `a` and `b` were started" and "do not start me if
`a` or `b` cannot be started".

- At load the manager sorts the table topologically (at most 32 nodes and 4 edges each: a few hundred steps,
  no heap).
- A cycle is an error: one log line names the services, and every service on the cycle becomes `failed`.
- A name that does not exist makes the dependent `failed` (`requirement <name> missing`).
- A service whose requirement is `failed` or `disabled` is not started and is shown as `failed`
  (`requirement <name> failed`).
- A requirement that is `waiting` (on demand or timer) counts as satisfied: it is armed, which is all it
  promises.
- Stopping a service does not stop its dependents, and a dependent is not restarted when its requirement
  restarts. Anything stronger is a non-goal.

## 8. Limits

Limits apply to **processes**. A kernel-task service shares the kernel's memory and cannot be bounded; the
manager ignores `mem_max` for it and says so once in the log.

**Memory (`mem_max`).** A per-process limit set in the start structure; the process work agreed to enforce it
where user pages are handed out (on that branch today: `brk` and `mmap` in `proc/syscall.c:429-472`,
`proc_fault` in `proc/umem.c:54-61`, window pixel memory). **The allocation fails first**: the program gets
`ENOMEM` and can react. The process is ended only on a fault that cannot be served within the limit; that is
recorded as `limit` and counts as a failure for the restart rule. Shared read-only pages (text of a system
app, fonts) should not count; whether the limit counts private pages only is the process work's choice.

**CPU (`cpu`).** Two classes, mapped to the priorities that exist: `normal` = 2 (what every app gets),
`low` = 1. The scheduler is strictly by priority, so a `low` service runs only when nothing at 2 or 3 wants
the CPU; that is the wanted meaning of "background". `wdtd` also runs at 1 and shares time fairly with `low`
services, so a spinning `low` service cannot starve the watchdog feeder. No scheduler change is needed.

A hard percentage cap is **not** in the design: it needs per-period budget accounting in `sched_tick`, and
strict priority already stops a `low` service from slowing anything the user sees. If the SMP work adds
scheduling classes, `low` maps onto its lowest class.

**App background tasks** always run with `mem_max = 32M` and `cpu = low`. An app declares no limits and cannot
change these; they are two constants in the manager.

## 9. Logs

Path: the persistent log already lives in `/var/log`; `/data` is not a standard directory. Service logs
therefore go to **`/var/log/services/<name>.log`** (mode 0640, owner root), not `/data/log/...`.

- **Process services**: descriptors 1 and 2 are a `tty` object owned by the manager (the mechanism shell
  pipelines already use: a `struct tty` with its own `write`). Lines collect in a 256-byte buffer per running
  service and are appended to the file by the manager at most once per second, and when the service ends.
  At `log_max` (default 64 KB) the file is renamed to `<name>.log.0` (one old file, the previous one deleted),
  the same rule as `messages`. The storm guard and the free-space floor of `kernel/syslog.c` apply: the write
  path is shared, not copied.
- **Kernel-task services** print with `kprintf`, which goes to the kernel ring and through `syslogd` to
  `/var/log/messages`, prefixed `[name]` by convention. They get no file of their own; `service log <name>`
  filters the system log by that prefix.
- **The manager's own lines** (`[init] sshd started`) go to the kernel log. State changes are logged;
  successful timer runs are not.
- **Death record.** Every time a service ends other than by a requested stop, the manager writes one line:
  name, exit code or fault reason, time, restart count, next delay. It goes to the service's own log (process
  service) and to the kernel log. This is the crash evidence until a crash-record interface exists
  ([section 12](#12-crashes-and-reliability)).
- `service log <name>` prints `<name>.log.0` then `<name>.log` (or the filtered system log); `-f` keeps
  printing new lines until Ctrl-C.
- Worst-case disk use: 32 services x 2 files x 64 KB = 4 MB; in practice a handful of services log at all.

## 10. Background tasks of apps

Agreed with the packages, sandbox and login work; names of their functions are theirs and may still change.

**Declaring.** In the app's `package.conf`, at most **4 tasks per package**:

```
task.<name>.exec  = <path inside the package, relative>
task.<name>.start = login | timer:<seconds> | manual
```

`<name>` is `[a-z0-9-]{1,15}`. A timer period under 60 s is refused. Nothing else can be declared: no user, no
limits, no socket, no dependencies. The package tool refuses a package with `task.*` lines unless its
`permissions` line lists `background`.

**Registering.** The installer writes nothing extra: the declarations are part of `/data/apps/<id>/pkg.info`,
which appears and disappears atomically with the app (directories under `/data/apps` whose name starts with a
dot are staging and are ignored). The manager never reads `pkg.info`; it calls the packages function
`pkg_tasks(id, out[], max)`. The installer calls three hooks, weak no-ops on its side and strong in the manager:

| Hook | Called | Manager does |
|---|---|---|
| `svc_pkg_stopping(id)` | before files are replaced or deleted | stops the app's tasks and returns only when they have ended; they are not restarted until one of the next two calls |
| `svc_pkg_installed(id)` | after an install or upgrade | reads the tasks again with `pkg_tasks` and arms them |
| `svc_pkg_removed(id)` | after a removal | drops the entries and their lines in `/etc/services.off` |

At boot the manager lists installed apps after `pkg_boot()` and calls `pkg_tasks` for each. The manager offers
`int svc_name_reserved(const char *name)`, so the installer refuses an app id equal to a system service name.
A task is listed as `<app id>.<task>`.

**State never leaks between owners.** Everything the manager stores about a package's task or service (its
switch in `/etc/services.off`, restart counts, log file name) is keyed by `<app id>.<name>`, never by the bare
name. A dot cannot occur in the name of a system or admin service, so a package's setting can never apply to
a built-in service of the same name, nor a built-in one to a package. The lines of a package are deleted when
the package is removed (`svc_pkg_removed`), so a later package with the same id starts clean; an upgrade
keeps them. The alarm table follows the same rule with an explicit origin ([section 17](#17-alarm-table-stage-s5)).

**Permission.** `SBX_BACKGROUND` = 14 (bit `0x4000`), manifest key `background`, shown as "Run in the
background" (branch `sandbox`, commit `93c05b9`). Denied by default for installed apps; system apps are exempt,
as with every sandbox check, but
their tasks are listed and can be switched off the same way.

- Grants are **per user** (branch `sandbox`, commit `0130c06`). A task is started only if the app's manifest
  declares `SBX_BACKGROUND` **and** `int sbx_query(const char *app_id, int uid, int perm)`, which never shows
  a dialog, answers "allowed" for the uid the task will run as. "Denied" and "not yet asked" both leave the
  task off, shown as `not allowed`. The manager never prompts and never blocks on the sandbox.
- The question is a separate request call that only the app itself can make, in the foreground, in an unlocked
  session. A task has no window and can never raise a prompt: on its own it stays "not yet asked", which is off.
- Changes arrive through `sbx_on_change(cb)` (at most 8 subscribers), with
  `cb(const char *app_id, int uid, int perm, bool allowed)`. It also fires when an upgrade or a removal takes
  a grant away. The callback runs while the sandbox lock is held: it must not block and must not change
  grants. It only marks the task and wakes init; the manager stops or arms the task from its own loop. The
  generation counter `sbx_version()` is the fallback.

**Running.** Through the normal loader, as a process with the app's own `app_id` and grants, never as a system
process; as the user of the graphical session, with that user's home (`user_by_uid()`) as working directory,
the fixed limits of [section 8](#8-limits), and the task name as its process label.

- The login work calls `void svc_session_start(int uid)` and `void svc_session_end(int uid)` (declared in
  `include/session.h`, no-op defaults in `gui/session.c` on branch `login`; never called for lock or
  unlock). At session start the manager starts `login` tasks and arms `timer` tasks; `manual` tasks wait for
  the app or the user.
- Order at log-out on the login side: the `LOGOUT` event is delivered and the state becomes `SESSION_NONE`;
  then `svc_session_end(uid)`; then the close request to windows (1.5 s), the remaining session tasks are
  ended, clipboard and notification history are wiped. Inside `svc_session_end` the session state is
  therefore already `SESSION_NONE`.
- `svc_session_end` is synchronous, and the login side does not cap the wait: the manager's own hard cap of
  2 s (stop request, then kill) is the only guard against a log-out that hangs. Every task of that user is
  gone when it returns.
- `session_subscribe` listeners run under the display server's lock and must not block; the manager does its
  work in the two hooks and uses no listener.
- There is one graphical session at a time. A serial or SSH login is not a session and starts no tasks.
  **No app task ever runs before a user has logged in.** Locking is not logging out: tasks keep running.
- When an account is deleted (`SESSION_EV_USER_REMOVED` with uid, name and `delete_secrets`) the manager drops
  that user's state, including the alarm store of [section 17](#17-alarm-table-stage-s5).

**User control** (structure only; the look belongs to the UI design work, whose base design is not approved
yet; patterns from `docs/ui/design-system.md` sections 8 and 9 on branch `ui-design`):

- General page: a titled panel **"Background tasks"**, a "table with switch cells": one row per app task with a
  "status dot" (green running, yellow waiting, grey off), app and task name, and a switch. A detail panel below
  the table shows state, last end and a "Show log" action. The panel becomes its own sidebar page, after
  Privacy & Security, if it grows past about six rows. Settings has a flat sidebar and no sub-pages.
- General page: a second titled panel **"System services"**, the same table without the switch column.
- Privacy & Security: a **"Background"** switch column in the "App permissions" table; this is the permission.
- The task switch writes the task's name and the signed-in user's uid to `/etc/services.off` through a call that
  needs root or the Settings app. Both switches must be on for a task to run.

### 10.1 Package services

A second, stronger kind of declaration, for servers that ship as packages: the SSH server first, and the
SDK agent (owned by the SDK work) in the same form. In `package.conf`, at most **2 per package**:

```
service.<name>.exec   = <path inside the package, relative>
service.<name>.listen = tcp:[<address>:]<port>
service.<name>.user   = <account>
```

| Rule | |
|---|---|
| Who may declare one | only a **system-signed** package. The installer refuses others; the manager checks `pkg_signer_is_system(id)` again before every start. There is no separate permission |
| After install | always off (`disabled`); the administrator switches it on with `service enable`, which only records the choice and arms the socket: **no step supplied by the package runs** at enable time |
| Start | on demand only: the manager owns the listening socket and hands it over as descriptor 3 at spawn ([section 6.1](#61-on-a-connection)) |
| Session | runs outside the login session: it is not started at login and not stopped at log-out |
| User | a dedicated system account named by `user`; root only when the file says `user = root` explicitly |
| Instances | one process serves all connections and exits by itself when idle; `idle_exit` reaches it as a hint in the environment (`C3_IDLE_EXIT`). The manager then takes the socket back and waits again |
| Output | stdout and stderr to `/var/log/services/<name>.log` |
| Limits | the defaults of a system service; none can be declared |

The packages reader returns tasks and services through the one function of section 10, with a kind field.
Package services need more from the process work than tasks do: network sockets, pseudo-terminals, and
starting a process as another user. They come after S4.

## 11. The `service` command and `/proc/services`

Existing forms keep working, with the same words and the same columns first:

```
service                          list: NAME STATE PID AT BOOT, then the new columns
service start|stop|restart <name>
service enable|disable <name>    now for every service, stored in /etc/services.off
```

New:

| Form | Does |
|---|---|
| `service status <name>` | state, pid, owner (system, admin or app id), start mode, memory (RSS of a process), restarts since boot, uptime, last end (`code N`, `fault`, `killed`, `limit: memory`, `stopped`) with its time, the next timer or backoff deadline, and the reason when `failed` |
| `service log <name> [-f]` | the service's log ([section 9](#9-logs)) |
| `service reload` | read the definitions again: new files are added, removed files are stopped and dropped, a changed file takes effect at the service's next start. Running services are not restarted |

Root only, as today, except that the user of the graphical session may `start`, `stop`, `enable` and `disable`
app tasks.

**`/proc/services`**, a generator in `fs/proc.c` like `/proc/tasks` and (on `processes`) `/proc/procs`. One
header line, then one line per service, fields separated by one space, no field contains a space:

```
NAME STATE PID START RESTARTS LAST_END UPTIME_S RSS_KB BOOT OWNER
sshd waiting - demand 0 0 0 0 on system
timesync waiting - timer 0 0 0 0 on system
gui running 7 boot 0 - 5123 0 on system
httpd disabled - demand 0 - 0 0 off system
mail-lite.sync running 31 timer 1 139 42 2816 on mail-lite
```

| Field | Values |
|---|---|
| `NAME` | service name, or `<app id>.<task>` |
| `STATE` | `off`, `disabled`, `waiting`, `starting`, `running`, `stopping`, `failed` |
| `PID` | task id, or `-` |
| `START` | `boot`, `demand`, `timer`, `login`, `manual` |
| `LAST_END` | exit code of the last run; `-` never ended; `fault`, `killed`, `limit` |
| `RSS_KB` | from `struct mm` for a process, 0 for a kernel task |
| `BOOT` | `on`, `off` (the result of `/etc/services.off` and `enabled`) |
| `OWNER` | `system`, `admin`, or the app id; always last |

The format is an interface for Task Manager and Settings: new fields are added before `OWNER`, existing ones
keep their position. A full table needs about 2 KB, more than the 1536-byte `/proc` buffer (`PROC_BUF`,
`fs/vfs.c:9`). Lifting that limit is on the fix list of the process work; `/proc/services` depends on it and
defines no truncation rule. The same work adds a UID column and the process label to `/proc/procs`, which is
where Task Manager finds the user of a task.

## 12. Crashes and reliability

- **What is recorded per service** (in the table, in memory): how the last run ended (exit code, or fault, or
  killed, or limit), the uptime tick when it ended, consecutive failures, total restarts since boot. Shown by
  `service status` and `/proc/services`, and written as one line to the kernel log, which `syslogd` makes
  persistent.
- **Fault details** stay where they are: the trap code prints the registers and, for a kernel-mode fault,
  saves the crash record ([reliability.md](reliability.md)). On branch `processes` a user-mode fault prints one
  `[proc] ... ended` line and ends the process with code 139, indistinguishable from a program that exits with
  139. The agreed exit notice carries the cause as a value, also when the process is killed from outside
  ([section 15](#15-interfaces-with-other-work)). There is no crash-record interface for processes yet: the
  death record in the service's log ([section 9](#9-logs)) is the evidence. The testing work adds
  `void crash_note(const char *name, const char *reason)` (`include/reliab.h`, branch `tests`, commit
  `577d991`); the manager's death path calls it once it is on `main`.
- **Kill protection belongs to the testing work**: a per-task essential flag (branch `fix-essential-tasks`;
  today's list is idle, init, `wdtd`, timer, `tcpip`, `vnet`, `gui`, `permd`): `TF_ESSENTIAL` on the task, set
  and cleared with `int task_set_essential(int id, bool on)` (0, or `KILL_DENIED`, `KILL_NO_TASK`,
  `KILL_PROTECTED`), shown in the column `ESSENTIAL` of `/proc/tasks`. The manager decides which services are
  essential (`essential = yes`: the console, `syslogd`, `gui`) and sets the flag at every start
  (`start_now()`). `service stop` and `restart` are refused for them.
- **Init**: a fault inside init is a kernel fault and resets the machine, as today (init is kernel code). The
  manager's code therefore stays small, uses
  no recursion, no unbounded loops over file content, and allocates only at load.
- **`essential` cannot be claimed from disk**: the key is accepted only in built-in definitions. It protects
  from kill and from giving up, not from root: `service disable gui` stays possible for a machine used over
  the console and ssh.
- **A broken data partition cannot stop the boot**: system definitions are in the image. A damaged
  `/etc/services.d` file or app file disables that one service. A damaged `/etc/services.off` is ignored (all
  services enabled), as today.
- **A killed task that holds the filesystem lock** is a known problem of the tree (noted in the process
  design). Stop-then-kill makes it more likely to matter; the stop request and the 3 s wait exist to keep
  kills rare.

## 13. Cost budget

| | Today | Target |
|---|---|---|
| Code of `init.c` | 4857 bytes | at most 10 KB, including the file parser, order, state machine, timers and log writer |
| Code of `cron.c` | 2415 bytes | about 2 KB: the same parser without the task loop (not part of the 10 KB above) |
| Static RAM | 2116 bytes (16 x 132) | at most 8 KB: 32 entries of at most 240 bytes, 4 listening sockets, the request slot |
| Heap | 1 KB while reading inittab | 512 bytes while loading one file; 256 bytes of log buffer per **running process** service |
| Task stacks | init 8 KB + crond 8 KB + ntpd 8 KB | init 8 KB |
| Wake-ups when idle | init 4, crond 1, ntpd 1, httpd 1, sysmon 1 per second | 0, except armed timers: one per minute while a cron-style timer or crontab line exists |
| Task slots held at idle | init, crond, ntpd, sshd, httpd, sysmon | init (`syslogd` and `settingsd` keep theirs) |

If a stage cannot meet these numbers, the feature that breaks them is cut, not the budget.

## 14. Stages

Each stage is one branch from `main`, with its doc changes in the same commits ([kernel.md](../kernel/overview.md),
[apps.md](../apps/apps.md), [time.md](time.md), [shell.md](shell.md), [filesystem.md](filesystem.md) as they apply).
Each stage extends one QEMU test in the suite of the testing work (`tests/run.sh`, `tests/cases/*.py`,
`tests/arch/arm64.py` on branch `tests`): **`tests/cases/NN_services.py`**; the number and the case to copy
from are named by that work.

| Stage | Content | Files | Needs | Test |
|---|---|---|---|---|
| **S1** | built-in service table and `/etc/services.d`; parser; `after` and order; all seven states; restart backoff; `/etc/services.off` and `enabled` for every service; single-writer requests; event-driven wait; exit notice for kernel tasks; `essential`; `service status`, `reload`, `log` (filtered system log); `/proc/services`; `init_shutdown`; inittab reduced to admin lines; `sysmon` entry dropped; `svc_name_reserved` | `kernel/init.c`, `kernel/users.c` (defaults), `kernel/sched.c` (exit notice in `task_reap`), `fs/proc.c`, `shell/cmd_sys.c` (`reboot`), `apps/sysmon.c` | nothing to start; the essential-flag call and the `PROC_BUF` fix when they land | list and status output; bad file -> `failed`; cycle -> `failed`; a service that exits at once shows delays 1, 2, 4 s and ends `failed` after 10; `disable sshd` survives a reboot; an old disk with the old inittab boots with the same services; init's `RUNTIME_MS` in `/proc/tasks` does not grow on an idle system |
| **S2** | services as processes: start structure (uid, cwd, environment, descriptors, label), exit notice with cause, `mem_max`, `cpu = low`, per-service log files, rotation and death records, stop request | `kernel/init.c` | **the process work**: merged, with the start structure, the kernel spawn that returns a pid, the exit notice and the memory limit of section 15 | a test ELF service: runs as the given user; output lands in its log and rotates at `log_max`; an allocation over `mem_max` gets `ENOMEM`, a fault over it is recorded as `limit` and restarted with backoff; a `low` spinner does not slow a `normal` task; RSS in `/proc/services` matches `/proc/procs` |
| **S3** | start on demand (`listen`) for the kernel tasks `sshd` and `httpd`, handing over the socket; `httpd` off by default; timers; `crond` and `ntpd` tasks removed, `timesync` job; idle exit | `kernel/init.c`, `kernel/cron.c`, `net/sshd.c`, `net/httpd.c`, `net/ntp.c`, `shell/cmd_time.c`, `kernel/users.c` | S1 only (can come before S2) | no `sshd` task after boot; an `ssh` connection starts it and logs in; it is gone `idle_exit` seconds after the session; port 80 is closed until `service enable httpd`; the cron cases of `tools/time-test.sh` still pass; `timesync` sets the clock against `tools/fake-sntp.py` and leaves no task; ten connections to a service that crashes do not start it more often than the backoff allows |
| **S4** | app background tasks: `pkg_tasks`, the three package hooks, `SBX_BACKGROUND` query and change notice, session hooks, rights of the session user in `service`, the Settings panels | `kernel/init.c`; on the owners' side `kernel/pkg.c`, `sdk/tools/c3pkg.py`, `sdk/include/sandbox.h`, `gui/session.c`, a Settings pane | S2; `packages`, `sandbox`, `login` merged; the approved page design | install a sample package with a task: `not allowed` before the permission is granted; runs after login as that user with the fixed limits; survives a lock; an install that would overflow the service table is refused (to be agreed with packages); gone within 2 s of log-out; the switch stops it and it stays off after a reboot; an upgrade stops it before files change; removal leaves no line in `/proc/services` |
| **S5** | the alarm table ([section 17](#17-alarm-table-stage-s5)): shared reminders for the Clock and Calendar apps | `kernel/init.c`, a new `kernel/alarm.c`, `sdk/include/alarm.h`, the Rust binding | S1; the hardware clock (built); the calls of section 17 from the time, Clock and notifications owners. **Not** S2 to S4 | set, list, fire, reboot, clock set |

### S2 as built

Built: a service whose `exec` is a program runs as a user process (`user`, home, environment, label), its
exit record decides restart and backoff (with exit status 78), its output goes to its own log, `service log`,
`mem_max`. Differences:

| Topic | Design | S2 |
|---|---|---|
| Log path and owner | `/var/log/services/<name>.log`, root's | `/var/log/services/<name>/<name>.log`, the service user's: the process writes it itself, so no privilege is raised |
| Log writing | 256-byte buffer, appended by the manager at most once per second | 1 KB buffer: appended when full (by the writer), when the service ends, and by the manager 1 s after its first byte. Without it a program got about 20 lines a second on QEMU |
| Storm guard | shared with `syslog.c` | the same free-space floor; a rate limit of its own per service |
| `service log -f` | follows | not built |
| `cpu = low` | priority 1 | not built |
| Stop request and 3 s wait | before the kill | not built: signals are not delivered yet |
| `env` | | no key: `HOME`, `USER`, `SERVICE` only |
| Kernel task daemons (`sshd`, `httpd`) | | unchanged; programs cannot be started on demand |

### S4 as built

Built: background tasks of installed apps ([services.md](services.md#background-tasks-of-apps),
[packages.md](../packages/packages.md#background-tasks)), the permission, the session and package hooks, the rights of the
session user and the Settings page. Differences:

| Topic | Design | S4 |
|---|---|---|
| Declarations | in `pkg.info` | a signed file `app.tasks` of the package, checked at install: the package header has no place for them |
| Manifest of a task's program | | the app's is that of `app.elf`; a task's program runs as the app `<id>` only when the manager starts it; `libexec/` is refused |
| The task switch | one for the machine | one per user: `<app id>.<task>:<uid>` in `/etc/services.off`, dropped with the account |
| "No window" | stated | enforced: window creation fails in a task and in what it starts |
| `sbx_on_change` | 4 subscribers, under the sandbox lock | as the sandbox has it: 8, called with no lock held |
| State without permission | `disabled`, shown as `not allowed` | a word of its own, `not-allowed` in `/proc/services` |
| Settings | two panels on General, Background switch column in Privacy | one page "Services" with both panels; the permission is the row "Background" of Privacy |
| Room in the table | "free entries" call | `svc_pkg_room(id)`, asked by the installer |
| Stop request | before the kill | not built (S2): a task is killed |
| Account removed | the user's state is dropped | nothing per user is stored for tasks but their logs, which stay |

### S3 as built

Built: start on demand with idle exit (`sshd` and `httpd`, both off by default), `timer =` (five fields and `every <n>m`),
`/etc/crontab` run by init, the `timesync` job in place of `ntpd`, no `crond`. Differences:

| Topic | Design | S3 |
|---|---|---|
| Waking init | decided in S3 | the socket's netconn callback is wrapped (`kernel/svc_listen.c`); no `select` task, no change in lwIP |
| `timesync` | runs `ntpdate`, retried by the manager | its own command: init cannot see a kernel task's exit code, so the job retries until the clock is set and then ends |
| Failure of a service on demand | by exit code | a run shorter than 60 s that did not end as idle |
| Listening socket after a failure | stays | opened anew: a killed task may leave it in any state. Queued connections are dropped |
| `sshd` port | `listen` | the `Port` of `sshd_config`, as before |
| Timers of the signed-in user (`user = session`, `trash-clean`) | planned for S3 | not built: needs logins and processes |

### S1 as built

Done: the built-in table, the parser, `/etc/services.d`, `after` with cycle detection, the states, restart
with backoff for every service, `/etc/services.off` with `+name` and `enabled`, single-writer requests,
event-driven init, `service status` and `reload`, `/proc/services`, `svc_name_reserved`, inittab reduced to
`sysinit` and root's own lines, and the test (as `tools/svc-test.py`, until the suite of the testing work is
on `main`). Differences from the sections above:

| Topic | Design | S1 |
|---|---|---|
| `SERVICE()` | replaced by the built-in table | kept: an app without a built-in definition gets `start = boot`, `restart = always`. `settingsd`, `sysmon` and `permd` come in this way, and test builds rely on it |
| `sysmon` | entry dropped in S1 | untouched: its code is still on `main` |
| Restart delay | 1 s after every end | none after a run of 60 s or more (a log-out on the console gives the next login prompt at once); 1 s doubling to 60 s after a shorter run |
| `on-failure` | by exit code | the exit code of a kernel task is not visible to init: every end that was not asked for counts as a failure, so `on-failure` equals `always` |
| Exit notice | a hook with pid, code and cause | one line in `task_reap` (`kernel/sched.c`) that wakes init, which then looks at its table; no code, no cause. `LAST_END` is `ended` or `stopped` |
| `exec`, `args` | 63 and 95 bytes | together 95 bytes (today's command line) |
| Keys of later stages | | checked and ignored (`listen`, `timer`, `mem_max`, `cpu`, `idle_exit`, `log_max`); `start = demand|timer|login` and a `user` other than root give a `failed` service that says so |
| `essential` | sets the kill-protection flag | as designed: `task_set_essential()` at every start (the flag reached `main` while S1 was built), never given up, and `service stop` / `restart` are refused for these services and for any service whose task the kernel protects |
| `service log` | filtered system log | not built: `logread | grep` does the same today |
| `init_shutdown` | stop in reverse order at reboot | not built: stop is still a kill, and killing tasks right before a reset adds risk (a task killed inside a file write) and no benefit |
| Code size | at most 10 KB | 14253 bytes in three objects (was 4857): `init.c` 8131 (loading from four sources 2.5 KB, the state machine and requests 3 KB, log texts 1.2 KB), `svc_file.c` 3094 (parser, including the checks of keys that only later stages use), `svc_cmd.c` 3028 (list, status, `/proc/services`). Static RAM 8152 bytes, as planned |
| Old inittab | lines of system services are ignored | so a **commented-out** `sshd` line no longer keeps `sshd` off (that worked before, undocumented, because the default lines were only added when the name did not occur in the file at all): use `service disable sshd` |
| Listening sockets | fixed in S3 | the leak was confirmed on QEMU (`service restart httpd` could not listen again) and fixed now with `struct net_listener` in `net/net.c`, used by `sshd` and `httpd` |
| `/proc/services` | waits for a larger `/proc` buffer | built; since the process work gave each `/proc` file its own buffer size, it has `SVC_PROC_SIZE` (2624 bytes) and a full table always fits |


Order of work after S1: S5 (the hardware clock it builds on is in), then S2 to S4 as the process, package, sandbox and login
work lands.

S1 and S3 deliver most of the visible gain (fewer tasks, no polling, sane restart, a closed port 80) without
waiting for any other branch.

**Bugs of today's code that S1 fixes** (found while reading for this design):

| Bug | Where | Fixed by |
|---|---|---|
| An inittab service (`sshd`, `httpd`, `ntpd`, `crond`, console) that ends at once is restarted four times per second without limit | `kernel/init.c:248` (`s->app` only) | backoff and the `failed` state for every service |
| `service disable <name>` has no effect at the next boot for an inittab service | `kernel/init.c:101,148` | `/etc/services.off` honoured for every service |
| The `service` command and the package hooks change the table from another task without a lock | `kernel/init.c:106,125,180` | single-writer requests |
| A killed `sshd` or `httpd` leaves its lwIP listening socket open, so the restarted service cannot listen | no `lwip_close` on the reap path | confirmed on QEMU and fixed in S1 (`struct net_listener`) |

## 15. Interfaces with other work

"agreed" = the owner agreed to the interface and will add it; names are final only in the owner's own doc.
The process rows were checked against the code on `main` at `e9bdff3` (the merge of the process work):
**S2 cannot start on the base yet**: the start structure, the spawn that returns a pid, the exit notice and
the memory limit are written on branch `processes-next` but not built or merged; the UID column is missing
there too.
"to be added by owner" = requested here, not yet confirmed in detail.

| Owner | Interface | Status |
|---|---|---|
| processes | A start structure: `struct proc_start { stdio[3] (paths), env[4], cwd, uid, gid, label, mem_max }` with `proc_exec_start(name, argc, argv, &st)` | written on branch `processes-next` (`89c8c43`), not built. Missing in it: an inherited descriptor for a listening socket (needed in S3), a priority (`cpu = low`), a size cap for the log files |
| processes | `int proc_spawn(name, argc, argv, const struct proc_start *st, struct tty *tty, uint32_t *serial)`: returns the pid and its serial at once, copies everything it is given (1 KB), errors `-ENOENT`, `-ENOMEM`, `-E2BIG`, `-EINVAL`, `-EAGAIN`; a start that fails later ends with code 126 | written on branch `processes-next` (`89c8c43`), not built |
| processes | Exit record `struct task_exit { code, reason, addr }` with `EXIT_NORMAL`, `EXIT_FAULT`, `EXIT_KILLED`, `EXIT_LIMIT`; `task_exit_hook(fn)` called once for every task when it is collected; `task_wait(id, serial, &out, timeout_ms)` for one task | written on branch `processes-next` (`89c8c43`), not built. The record lives in the task slot until the slot is reused, so the manager copies it inside the hook. Requested: `task_fault()` should record a kernel task's fault (today it looks like a clean exit), and the shell's background task should record the command's status |
| processes | `mem_max` per process (pages, in `proc_start`); a fault over the limit ends the process with `EXIT_LIMIT` | written on branch `processes-next` (`89c8c43`), not built. `brk` and `mmap` do not fail first yet, as was agreed |
| processes | Stop is "stop request (no-op today, termination signal later), then kill after a timeout"; a kill ends every thread | agreed; signals are still accepted and ignored (`proc/syscall.c:532`), so stop is kill |
| processes | A UID column and the label in `/proc/procs` | agreed; not on the base and not on `processes-next` |
| processes | A size per `/proc` file | **on the base** (`fs/proc.c:70,89`); `/proc/services` uses it (`SVC_PROC_SIZE`) |
| processes | Network sockets as process descriptors | **on the base**: `socket` to `shutdown` (198-210) and `0x1070`, `0x1071` (`net/net_syscalls.c:261-274`); handing a listening socket over at spawn needs the start structure |
| processes | The system call block 0x1080-0x108F for alarms and the service manager | **on the base** as a reserved line in the registry of `docs/kernel/syscall-design.md` |
| processes | Pseudo-terminal descriptors; account check and "set clock" system calls; lwIP sockets closed when a task is reaped | to be added by owner; needed only to move `sshd`, `httpd` and time sync out of the kernel, after S4 |
| smp / scheduler | A class below "normal" that still shares fairly with `wdtd` (`cpu = low` is priority 1 today); notice if priorities are renumbered | to be added by owner |
| sandbox | `SBX_BACKGROUND` = 14 (bit `0x4000`), key `background`, "Run in the background"; default deny, system apps exempt | agreed (`sandbox` `93c05b9`) |
| sandbox | `sbx_query(app_id, uid, perm)`, per user, never shows a dialog: allowed, denied, not yet asked; a separate request call for a foreground app in an unlocked session | agreed |
| sandbox | `sbx_on_change(cb)` with `cb(app_id, uid, perm, allowed)`, called after the change with no lock held, at most 8 subscribers; generation counter `sbx_version()` as fallback | agreed |
| packages | `task.<name>.exec` and `task.<name>.start` in `package.conf`, kept in `pkg.info`; 4 tasks per package; period of at least 60 s; `permissions` must list `background` | agreed |
| packages | `pkg_tasks(id, out[], max)`; hooks `svc_pkg_stopping`, `svc_pkg_installed`, `svc_pkg_removed` (weak no-ops there) | agreed (function name approximate) |
| packages | Uses `svc_name_reserved(name)`, provided by the manager in S1 | agreed |
| packages | `service.<name>.*` declarations (2 per package, system-signed only), `pkg_signer_is_system(id)`, one reader function with a kind field ([section 10.1](#101-package-services)) | agreed |
| network | a build option that keeps the kernel `sshd` out of release images | to be added by owner |
| packages | The installer refuses an install whose tasks would overflow the service table (the manager would offer a "free entries" call) | to be agreed in S4 |
| login | `void svc_session_start(int uid)`, `void svc_session_end(int uid)` in `include/session.h` (synchronous; the 2 s cap is the manager's); `SESSION_EV_USER_REMOVED`; `user_by_uid()` | agreed; on branch `login` |
| testing | `int task_set_essential(int id, bool on)`, `TF_ESSENTIAL`, column `ESSENTIAL` in `/proc/tasks` | on `main`; used by S1 |
| testing | `void crash_note(const char *name, const char *reason)` in `include/reliab.h` (branch `tests`, `577d991`) | agreed; not on `main` yet, the death record in the log stands in |
| time, Clock, notifications | what the alarm table needs ([section 17](#17-alarm-table-stage-s5)): clock-set and zone-change calls, the zone reader, click-to-start and persistent notifications with actions | to be added by owners |
| time | `rtc_read` / `rtc_write` in `include/rtc.h` | on `main`; QEMU `virt` only |
| testing | Removal of `sysmon`; the suite that hosts `tests/cases/NN_services.py` | agreed |
| UI design | The panels "Background tasks" and "System services" and the "Background" column ([section 10](#10-background-tasks-of-apps)) | draft; base design not approved |
| Task Manager | Reads `/proc/services`; says which extra fields it wants before the format is frozen | to be added by owner |

## 16. Decisions to confirm with the owner

Choices made while aligning this design. Each can be overruled; the cost of the other choice is given.

| # | Decision | Other choice |
|---|---|---|
| 1 | `/etc/services.d` exists: root can add a service with the same parser; a built-in name cannot be redefined | only image and packages as sources: one directory scan and one ownership check less |
| 2 | `httpd` is off by default (`enabled = no`); once enabled it starts on demand. `sshd` stays on, started on demand | `httpd` on as today: port 80 open on every machine. Note that an existing disk loses its running `httpd` at the update that brings S3 |
| 3 | An app task never runs before a user has logged in | tasks at boot would need per-user grants and a user to run as |
| 4 | Shortest timer period for an app task: 60 s | longer (for example 15 min) saves wake-ups; the fixed limits already bound the damage |
| 5 | `HTTP_ROUTE()` is kept, so `httpd` stays a kernel task; moving it out is later work | drop routes and move `httpd` out together with `sshd` |
| 6 | `syslogd` and `settingsd` keep their own tasks | folding them into init frees two task slots but puts file writes into the supervisor |
| 7 | `/proc/services` uses the per-file buffer size that the process work added; no truncation rule | (settled) |
| 8 | `essential` services: the console, `syslogd`, `gui` | `gui` not essential, so a broken display server is given up after 10 tries |

Still open, with no effect on S1 to S4:

- **Timers and a sleeping machine.** There is no suspend today. When there is: do missed timers run on wake?
  Today's cron rule is "missed minutes are not made up".
- **`unix:` for `listen`** depends on local sockets in the process work; no system service needs one. The value
  is reserved and rejected until then.

## 17. Alarm table (stage S5)

**Planned; approved by the owner together with the Clock and Calendar apps. No code exists yet.** One shared
table of reminders: an app registers "tell the user at this time", and no process of that app has to run
until the moment comes. The manager arms one deadline for the earliest entry and never polls.

Build order: after S1 is handed over, this stage. S5 may come before S2 to S4: for
system apps it needs nothing from the process, package or sandbox work. It needs:

| From | What | State |
|---|---|---|
| S1 | the event-driven wait in init (one more deadline source) | built |
| time | a correct clock at boot without a network | on `main`; QEMU `virt` only ([time.md](time.md#hardware-clock)) |
| time-setting owner | `alarm_clock_changed()` called after every clock set and every zone change | built (`kernel/clock.c`) |
| Clock work | the zone reader (17.5) | on `main` (`lib/tz.c`) |
| notifications | `notify_post_ex()` (17.4): a post that names the app, starts it on click, and for `ALERT` stays with two actions | built ([notifications.md](../ui/notifications.md#notifications-with-actions)); the manager uses it for click-to-start, not yet for `ALERT` |
| login | `svc_session_start` / `svc_session_end` (section 10) | agreed |

Built on branch `alarms` (what works and what waits is listed in [alarms.md](alarms.md)): the kernel side
with all three kinds, the store, missed entries, the clock and zone hooks, the `alarm` command and the Rust
module. Differences from this section: the store header carries a boot id instead of a zero field, and a
relative entry set without a clock is reported as missed after a reboot instead of counting on (its
remaining time cannot be known); the system calls 0x1080-0x1083 are in `proc/sys_alarm.c` and take
the app and its origin from the loader's record of the process, while kernel-task apps are named by their task; root's entries are
armed from boot until sessions exist; the code is 6.5 KB, not 2 KB.

### 17.1 The entry

`sdk/include/alarm.h`. One fixed struct is the argument of the calls, the result of `list`, and (after the app
id) the record on disk.

```c
#define ALARM_KEY_MAX    32     /* bytes with the final 0: 1 to 31 characters, [a-z0-9-] */
#define ALARM_RING_SECONDS 300  /* a ringing ALERT entry that nobody answers becomes a missed one */
#define ALARM_TITLE_MAX  48     /* bytes with the final 0, UTF-8 */
#define ALARM_BODY_MAX   96     /* bytes with the final 0, UTF-8 */
#define ALARM_PER_APP    16     /* entries one app may hold for one user */
#define ALARM_PER_USER   64     /* entries in one user's store */
#define ALARM_ARMED      32     /* entries held in memory, system-wide */

enum alarm_kind  { ALARM_WALL = 1, ALARM_RELATIVE = 2, ALARM_REPEAT = 3 };
enum alarm_flag  { ALARM_ALERT = 1, ALARM_SOUND = 2 };
enum alarm_state { ALARM_ARMED_ST = 1, ALARM_NO_CLOCK = 2, ALARM_RINGING = 3, ALARM_SNOOZED = 4 };

struct alarm {                  /* 192 bytes, little endian, no padding */
    char     key[ALARM_KEY_MAX];        /* the app's own name for the entry; set replaces an entry with the same key */
    uint8_t  kind;                      /* enum alarm_kind */
    uint8_t  flags;                     /* enum alarm_flag bits; unknown bits are refused */
    uint8_t  weekdays;                  /* REPEAT: bit 0 = Sunday ... bit 6 = Saturday; 0 = once, at the next such time */
    uint8_t  snooze_min;                /* ALERT: minutes that Snooze adds, 1 to 60; 0 = no Snooze action */
    uint16_t minute_of_day;             /* REPEAT: local time, hour * 60 + minute, 0 to 1439 */
    uint8_t  state;                     /* list: enum alarm_state; ignored by set */
    uint8_t  reserved;                  /* 0 */
    uint64_t when;                      /* WALL: UTC seconds. RELATIVE: seconds from now when set.
                                           list: the next fire time in UTC seconds, 0 if not known */
    char     title[ALARM_TITLE_MAX];
    char     body[ALARM_BODY_MAX];
};
```

| Kind | Fires | Notes |
|---|---|---|
| `ALARM_WALL` | once, at the UTC time `when` | stays `ALARM_NO_CLOCK` until the time is known; follows the clock when it is set |
| `ALARM_RELATIVE` | once, `when` seconds after the call | counted on the boot counter (`ticks`), so setting the clock does not move it. Stored with its UTC fire time when the clock is known, so it survives a reboot; stored as remaining seconds when it is not, and then counts on from the next boot |
| `ALARM_REPEAT` | at `minute_of_day` local time on each day in `weekdays` | the next fire time is computed with the zone reader; computed again after every fire, clock set and zone change. `weekdays = 0`: once, at the next local `minute_of_day`, then removed (an alarm "at 07:00" that follows the zone) |

A one-time entry is deleted when it has fired (with `ALERT`: when the user has stopped it) and is then gone
from `list`. A snoozed entry stays in `list` with state `ALARM_SNOOZED` and its next fire time. A repeating
entry stays until the app cancels it.

Flags: `ALARM_ALERT` = the notification stays until the user dismisses it, with the actions Stop and, if
`snooze_min` is not 0, Snooze (which fires the entry again `snooze_min` minutes later; state
`ALARM_SNOOZED`). `ALARM_SOUND` is reserved and has no effect.

### 17.2 Calls for apps

Every call is scoped to the calling app (its `app_id`, taken from the kernel's record of the caller, never
from an argument) and to the user the caller runs as. An app cannot see or change another app's entries.

| Number | Call | Returns |
|---|---|---|
| 0x1080 | `C3_alarm_set(const struct alarm *a)`: add, or replace the entry with the same key | 0, or an error |
| 0x1081 | `C3_alarm_cancel(const char *key)`: remove it, ringing or not | 0, `-ENOENT` |
| 0x1082 | `C3_alarm_list(struct alarm *out, int max)`: the app's entries, earliest first | number written (0 to 16), or an error |
| 0x1083 | `C3_alarm_dismiss(const char *key, int snooze)`: what Stop (0) and Snooze (1) do, for an app that shows a ringing alarm in its own window | 0, `-ENOENT`, `-EINVAL` if it is not ringing |

**The block 0x1080-0x108F is confirmed by the process work.** It is the next free block
after process layer 0x1000-0x103F, terminal 0x1040-0x104F, sandbox 0x1050-0x105F, packages 0x1060-0x106F and
network 0x1070-0x107F (`docs/kernel/syscall-design.md` on branch `processes`). 0x1080-0x1087 would be alarms,
0x1088-0x108F stays free for the service manager (listing and switching tasks from Settings).

Errors: `-EINVAL` (bad key, kind, flags, minute, snooze value, a text that is not 0-terminated
inside its field, a `WALL` time of 0), `-ENOSPC` (the app already has 16 entries, or the user's store has
64), `-ENOENT`, `-EFAULT` (bad pointer), `-EIO` (the store could not be written; the entry was not accepted),
`-EPERM` (the caller has no app identity, for example a shell command that is not a system app).

Rust, module `meokit::alarm` (safe wrappers in the binding layer):

```rust
pub enum Kind { Wall { utc: u64 }, Relative { seconds: u64 }, Repeat { weekdays: u8, hour: u8, minute: u8 } }
pub struct Alarm { pub key: String, pub kind: Kind, pub title: String, pub body: String,
                   pub alert: bool, pub snooze_min: u8 }
pub struct Listed { pub alarm: Alarm, pub next_utc: Option<u64>, pub state: State }
pub enum State { Armed, NoClock, Ringing, Snoozed }

pub fn set(a: &Alarm) -> Result<(), Error>;
pub fn cancel(key: &str) -> Result<(), Error>;
pub fn list() -> Result<Vec<Listed>, Error>;
pub fn dismiss(key: &str, snooze: bool) -> Result<(), Error>;
```

Kernel callers (kernel-task apps today, the system call layer later) use the same operations with the
identity spelled out:

```c
int  alarm_set(const char *app_id, int uid, const struct alarm *a);
int  alarm_cancel(const char *app_id, int uid, const char *key);
int  alarm_list(const char *app_id, int uid, struct alarm *out, int max);
int  alarm_dismiss(const char *app_id, int uid, const char *key, int snooze);
void alarm_clock_changed(int64_t jumped_us);   /* the clock was set or the zone changed: compute every fire time
                                                * again; jumped_us: how far the clock was moved (0: zone change,
                                                * or unknown before) */
void alarm_session_start(int uid);      /* called from svc_session_start: load, report missed entries, arm */
void alarm_session_end(int uid);        /* called from svc_session_end: disarm; the store stays on disk */
void alarm_user_removed(int uid);       /* delete that user's store */
```

These functions post a request to init like `svc_request()` does; only the init task touches the table and
the store.

### 17.3 Store and table

- **Owner of an entry**: app id **and origin** (system image, installed package, other file), both from the
  kernel's record of the caller. A package and a system program with the same id never share entries; an entry
  whose program is gone or has changed origin is dropped unseen at load and at fire; `alarm_app_removed(id)`
  deletes a removed package's entries for every user (from `svc_pkg_removed`, never on an upgrade). As built
  the record is 232 bytes (origin after the app id) and the store version is 2 ([alarms.md](alarms.md)).
- **On disk, per user**: `/var/alarms/<uid>.db`, owner root, mode 0600, so no app can write it. A 16-byte
  header (`"C3AL"`, version u16 = 1, record count u16, record size u16 = 224, 0 u16, checksum u32 = FNV-1a
  of the records) and up to 64 records of 224 bytes: `app_id[32]` then `struct alarm` (with `when` holding
  the UTC fire time, or the remaining seconds of a relative entry set without a clock, marked in `state`).
  At most 14352 bytes. Written whole to `<uid>.db.new` and renamed, as the sandbox grant store is. A file
  with a bad header or checksum is ignored and logged once: alarms are lost, nothing else breaks.
- **In memory**: 32 armed entries for the whole system, each `app_id`, key, fire tick and flags (about 80
  bytes, 2.6 KB together); title and body are read from the store when an entry fires. Only the session
  user's entries are armed, the 32 that are due first; the table is filled again from the store after a fire.
- Entries of a user who is not signed in are not armed: there is nobody to show them to. They are handled
  as missed entries at that user's next login.

### 17.4 Firing

1. Init's wait gets one more deadline: the earliest armed entry, to the second. Nothing wakes before it.
2. When it is due, the manager checks the **notifications permission** of the app (`notify_allowed`, and
   the sandbox's `notifications` permission for an installed app) at that moment. Without it the entry is
   handled as fired but nothing is shown and nothing is logged. Registering never needs a permission, and
   the `background` permission plays no part.
3. It posts a notification in the app's name with the entry's title and body, through the call the
   notifications work provides: `int notify_post_ex(const struct notify_req *r, uint32_t *id_out)`, with
   `open_args` (up to 47 bytes) = `--alarm <key>`, so a click starts the app with those arguments; the app is
   not running before that. Results: `NOTIFY_OK`; `NOTIFY_FULL` (the manager tries again a minute later);
   `NOTIFY_MUTED` (the entry is dropped as in step 2); `NOTIFY_INVAL`.
4. With `ALARM_ALERT` the request carries `NOTIFY_F_STICKY | NOTIFY_F_ALARM` and the actions Stop and
   Snooze. The choice arrives through `on_action(id, action, ctx)`, which is called from the display server's
   task: it only records the answer and wakes init. A ringing entry that nobody answers within
   `ALARM_RING_SECONDS` (300) becomes a missed entry: the manager closes the sticky notification with
   `notify_close(id)` and posts the missed one.
5. **Built so far**: the post with click-to-start. Step 4 is **Planned**: an `ALERT` entry is still shown as a
   normal notification and treated as stopped. The post is isolated in one function (`deliver()`).
6. A one-time entry is removed, a repeating entry gets its next fire time, the store is written.

**While the clock is unknown** (`time_now()` is 0): relative entries run; wall-clock and repeating entries
wait in state `ALARM_NO_CLOCK` and are armed the moment the clock is set.

**Clock set and zone change** (`alarm_clock_changed()`): every wall-clock and repeating fire time is
computed again and the table is armed again. Relative entries do not move. A wall-clock entry whose time is
now in the past by less than a minute fires; older ones are missed entries.

**Missed entries** (the machine was off, the user was not signed in, or the clock was unknown at the time):
at the user's next login each is shown once, as a normal notification whose **title is the original time**
("Missed 07:00") and whose body is the entry's title. A one-time entry is then removed; a repeating entry simply
moves on to its next
time. Showing alarms on the lock screen is between the login and notifications owners and not part of this
stage.

### 17.5 Zones

The Clock work's reader is on `main` (`include/tz.h`, `lib/tz.c`, `docs/apps/clock.md`)
provides `tz_open`, `tz_find(name)`, `tz_utc_to_local(table, zone, utc, &tz_time)` and
`tz_local_to_utc(table, zone, &tz_time, &utc)`. It does not allocate, block or keep state, and uses under
100 bytes of stack, so init may call it. A local time that the clocks skip gives the first instant after the
gap; one that happens twice gives its first occurrence. The table (about 54 KB for the years 2000 to 2040,
embedded with `.incbin`) is not in the image yet.

- The system zone is the settings key `time.zone`, holding the **IANA name** (zone numbers change with every
  table build). It is resolved at boot and whenever it changes; `/etc/timezone` stays as the fallback offset.
- The first commit of S5 moves `time_zone()` in `kernel/clock.c` onto the table; this stage owns that step.
  It is done only once the table is embedded.
- The manager reaches the zone through two wrappers, so that repeating entries work on the fixed offset until
  then:

```c
int zone_to_local(uint64_t utc, struct datetime *local);        /* 0, or negative if the zone is not usable */
int zone_to_utc(const struct datetime *local, uint64_t *utc);   /* gap and repeated hour as described above */
```

### 17.6 Limits and cost

| Limit | Value |
|---|---|
| entries per app and user | 16 |
| entries per user | 64 |
| armed in memory | 32 |
| key, title, body | 31, 47, 95 bytes |
| precision | 1 second; a fire is never early |
| snooze | 1 to 60 minutes |

Estimated cost: about 2 KB of code in the manager, 2.6 KB of static RAM, no task, no wake-up except the one
armed deadline. Test: a case in the service test that sets a relative entry of a few seconds and one
wall-clock entry, checks `list`, the notification history, a reboot in
between, and a clock set that moves a wall-clock entry.
