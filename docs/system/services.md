# Services

A service is a program that init runs in the background: all the time, at set times, or only when somebody
connects to it. This page is for somebody who
uses or adds a service: the `service` command, the service file, and what init does when a service ends.
How it is built is in [kernel.md](../kernel/overview.md#start-up-and-services); where it is going (services as
processes, package services) is in [services-design.md](services-design.md).

Code: `kernel/init.c` (the manager), `kernel/svc_file.c` (file parser, built-in definitions),
`kernel/svc_proc.c` (programs), `kernel/svc_log.c` (their logs), `kernel/svc_listen.c` (start on demand), `kernel/cron.c` (times), `kernel/svc_cmd.c` (the command and
`/proc/services`), `kernel/svc.h`, `include/service.h`, `proc/sys_svc.c` (the switch of an app's task).

## The `service` command

Root only, except that the user signed in at the unlocked screen may `start`, `stop`, `enable` and `disable` the
[tasks of apps](#background-tasks-of-apps).

```
service                       list every service
service status <name>         state, pid, uptime, definition, why it failed
service log <name>            what it has written
service start <name>          start it now, or let it wait for connections (also leaves "failed")
service stop <name>           end it; it stays off until "start" or the next boot
service restart <name>        stop, then start
service disable <name>        do not start it at boot
service enable <name>         start it at boot again
service reload                read the service files again
```

```
root@meoos:~# service
NAME            STATE      PID  AT BOOT  RESTARTS  LAST END
console         running      4  on              0  -
sshd            disabled     -  off             0  -
httpd           disabled     -  off             0  -
...
```

| State | Meaning |
|---|---|
| `running` | its task is alive |
| `waiting` | armed, with no task: a connection or its timer will start it |
| `starting` | it ended and waits for the restart delay (`service status` shows how long) |
| `stopping` | the task was told to end and is not gone yet. A service is `off`, and can be started again, only when its task is gone: collected, so that no second instance can run beside it. Usually a moment; a task that holds a kernel lock ends when it leaves it. If the task is still there after 5 s the service becomes `failed` (`its task does not end`) and is not started |
| `off` | not running and not waiting: stopped by hand, `start = manual`, or ended with `restart = never` |
| `disabled` | not running and not started at boot |
| `not allowed` | a task of an app that the signed-in user has not allowed to run in the background (`not-allowed` in `/proc/services`) |
| `failed` | init gave up: a bad file, a bad `after` list, or ten quick ends in a row. `service status` says which |

- `stop` ends the task; there is no request to end politely yet (**Planned**). The command returns at once
  and the service is listed as `stopping` until its task is gone. `restart` starts the new instance only
  then, and a service removed by `reload` keeps its line, as `stopping`, until then.
- `stop` and `restart` are refused for the essential services (`console`, `gui`, `syslogd`) and for any
  service whose task the kernel protects (`permd`). Their tasks cannot be ended with `kill` either: init
  marks them with `task_set_essential()` at every start.
- `disable` and `enable` change what happens at the next boot, for every service. They do not stop or start
  it now. The choice is kept in `/etc/services.off`: a line `name` keeps a service off, a line `+name`
  switches on a service whose file says `enabled = no`, a line `<app id>.<task>:<uid>` keeps an app's task off for
  that user.
- On a service on demand or by timer, `stop` also closes its port or stops its timer, and `start` switches
  it on again; `start` on a timer service also runs it at once.
- `reload` adds services whose file is new, removes (and ends) those whose file is gone, and reads changed
  files for the **next** start of their service. A running service is not restarted. A new service with
  `start = boot` is started.

## Where services come from

| Source | Owner shown | Can be changed by |
|---|---|---|
| Built-in definitions in the system image: `console`, `sshd`, `httpd`, `sharing` ([sharing.md](../network/sharing.md); switched by System Settings), `timesync`, `trash-clean`, `gui`, `syslogd` (`svc_builtins[]` in `kernel/svc_file.c`) | `system` | a system update only |
| `SERVICE()` apps linked into the image that have no built-in definition (`settingsd`, `sysmon`, `permd`): `start = boot`, `restart = always` | `system` | a system update only |
| Files `/etc/services.d/<name>.svc` | `admin` | root |
| Lines `name:once:command` and `name:respawn:command` in `/etc/inittab` | `admin` | root |
| Background tasks that installed packages declare, listed as `<app id>.<task>` | the app id | installing, updating and removing the package |

The name of a system service cannot be used by a file or an inittab line: the second definition is ignored
with a log line. At most 32 services exist at a time.

`/etc/inittab` used to list the system services. Lines for them left on an older disk are ignored. Its
`name:sysinit:command` lines still run at boot, one after another, before any service starts; by default that
is `sh /etc/rc`.

## Writing a service file

Create `/etc/services.d` if it does not exist, and put one file per service in it. The file name without
`.svc` is the service's name: 1 to 15 characters from `a-z`, `0-9` and `-`. The file must belong to root and
must not be writable by anybody else, or it is ignored. It may be at most 512 bytes.

```
# /etc/services.d/ticker.svc
exec    = sh
args    = /root/ticker.sh
start   = boot
restart = always
after   = syslogd
```

```
root@meoos:~# service reload
root@meoos:~# service status ticker
```

One `key = value` per line. A line that starts with `#` is a comment. There is no quoting and no
continuation line. **An unknown key or a bad value makes the whole file invalid**: the service is listed as
`failed` with `bad file, line N` and is never started. (Line N is one past the last line when the file as a
whole is wrong, for example when `exec` is missing.)

| Key | Value | Default | Meaning |
|---|---|---|---|
| `exec` | a command name or a path, no spaces | required | a command of the kernel, or a [program](#programs) |
| `args` | text | empty | its arguments. `exec` and `args` together: at most 95 characters |
| `user` | account name | `root` | for a program: the account it runs as |
| `mem_max` | `<n>K` or `<n>M` | none | for a program: the most memory it may have |
| `cpu` | `normal` or `low` | `normal` | for a program: `low` runs below every app |
| `log_max` | `<n>K`, 4K to 1024K | 64K | for a program: the size at which its log is renamed |
| `start` | `boot` \| `demand` \| `timer` \| `manual` | `manual` | `boot`: started with the system. `demand`: at the first connection to `listen`. `timer`: when `timer` says so. `manual`: only by `service start` |
| `listen` | `tcp:<port>` or `tcp:<address>:<port>` | none | required for `demand` |
| `timer` | five cron fields, or `every <n>m` | none | required for `timer`, see [Timers](#timers) |
| `idle_exit` | seconds, 0 = never | 0 | for `demand`: told to the service, which ends after this long with nothing to do |
| `restart` | `never` \| `on-failure` \| `always` | `on-failure` | whether it is started again when it ends by itself. A program fails if it does not exit with status 0. Of a command of the kernel init cannot see the status, so for it `on-failure` and `always` do the same |
| `after` | 1 to 4 service names | none | these services are started first, and this one is not started unless they are running |
| `enabled` | `yes` \| `no` | `yes` | `no`: off at boot until `service enable <name>` |

Accepted and checked, but for a later version (**Planned**, [services-design.md](services-design.md)):

| Key | Today |
|---|---|
| `start = login`, a `unix:` socket in `listen` | the file is valid, the service is `failed` with `needs a later version of the system` |
| `essential` | allowed only in built-in definitions; in a file it makes the file invalid |

## Programs

A definition whose `exec` is a path, or a name that is not a command of the kernel but a program, is run as a
**user process** of its own. Everything else is a **command of the kernel** and runs as a kernel task.

- It runs as `user` (with that account's group), in the account's home directory, with `HOME`, `USER` and
  `SERVICE` (the service's name) in its environment. A command of the kernel always runs as root; a `user`
  other than root makes it `failed`.
- The command line is split at blanks, at most 16 words. There is no shell: no quoting, no redirection.
- Standard input is empty. Standard output and standard error go to
  `/var/log/services/<name>/<name>.log`. The directory and the files belong to the service's user (modes 0750
  and 0640), so the process writes with its own rights and no more. Output waits in a buffer of 1 KB for at
  most a second (it is written when the buffer is full and when the service ends), so a power cut can lose
  that much; a service can therefore alter its own
  log (failures are in the kernel log too). At `log_max` the file is renamed to `<name>.log.0`; at
  most 32 KB are written in 10 s (the rest is dropped, and the log says how much); nothing is written when
  the filesystem is nearly full.
- **How it ended** is known: `exit:<status>`, `fault`, `killed`, `limit` (it ran into `mem_max`) or
  `nostart:<errno>`. A failure is written to the kernel log and to the service's log.
- **Exit status 78** means "do not start me again": the service is `failed` until `service start`.
- A timer job that fails is tried again with the delays of a service; after the tenth try it waits for its
  next time.
- `service stop` kills it; there is no request to end politely. Processes it started end with it.
- With `mem_max`, `malloc` and `mmap` fail first; a program that touches memory it cannot have is ended
  (`limit`). A small C program that
  sleeps has 196 KB of pages (`RSS_KB` in `/proc/procs`, which includes pages it shares), 24 KB of page tables
  and 16 KB of kernel stack (measured on QEMU arm64). Rust programs have not been measured. There is no
  smallest value: too little shows as `limit` or `nostart`.
- **Planned:** start on demand for programs.

`service log <name>` prints the two log files. For a command of the kernel, which has none, it prints the
lines of the system log that contain `[<name>]`.

## Start on demand

A service with `start = demand` is `waiting`: init holds its listening socket and no task exists. The first
connection starts it. The connection stays in the queue of the socket until the service accepts it.

The program has to know this: it asks for the socket with `service_listen_fd()` (`include/service.h`) and
must not close it. `sshd` and `httpd` do; so only they can be started this way today. A program that does not
ask ends without accepting, and is treated as one that failed. Started by hand from a shell, `sshd` and
`httpd` open their own socket, which fails while init holds the port.

- `idle_exit`: with no connection for that long the service calls `service_idle_exit()` and ends. It is then
  `waiting` again, with the same socket.
- A run that ends in any other way gets a new socket (connections still queued are dropped). If it ran for a
  minute or more it waits again at once; a shorter run counts as a failure, and the next start is delayed as
  for any service (connections queue meanwhile). After ten in a row it is `failed` and the port is closed.
- At most 4 services can hold a port at a time.
- `sshd` listens on the `Port` of `/etc/ssh/sshd_config` ([ssh.md](../network/ssh.md)), not on the port of its
  definition. After changing it: `service restart sshd`.

`sshd` and `httpd` are off by default. For the web server, `service enable httpd` and `service start httpd` switch it
on (for SSH the same with `sshd`); it then runs only while it is used (idle exit after 60 s).

`sshd` and `httpd` are opened in the [firewall](../network/firewall.md) for the local network while init holds their
socket. A service of your own that listens needs a rule (`firewall allow <port>`).

## Timers

A service with `start = timer` is run when its time comes and waits again when it ends. Its end is not a
failure and it is not restarted: init cannot see whether a kernel task succeeded, so a job that must not give
up has to retry by itself (`timesync` does).

- `timer = every <n>m` (1 to 44640): first run when the timer is switched on (at boot), then every `n`
  minutes. It needs no known time.
- `timer = <five fields>`: as in `/etc/crontab`, in local time, with the rules of [time.md](time.md#cron).
  Nothing runs while the time is unknown.
- A time that comes while the job still runs is skipped, with one log line.

### Jobs of the signed-in user

A built-in definition with `user = session` and `start = timer` acts in the files of whoever is signed in to
the desktop. A file in `/etc/services.d` cannot ask for this (it is invalid).

- At a sign-in the timer is switched on: **first run 5 minutes later**, then by its period. The job runs as
  that user, in that user's home.
- At a sign-out the timer is switched off and a running job is stopped, before the session's other tasks end.
- Nothing is remembered between sessions: a session shorter than five minutes gets no run.
- While nobody is signed in the service is `off`, and `service start` refuses.
- Its log is kept per user, `/var/log/services/<name>/<uid>/<name>.log`, so that one user cannot read what it
  said about another's files. `service log` (root) shows that of the last user it ran for.

The one such job is **`trash-clean`** (every 24 hours, `cpu = low`): it removes what has been in the user's
Trash for more than 30 days ([trash.md](trash.md#automatic-cleaning)). `service disable trash-clean` keeps
it from running; so does the setting `trash.autoclean`.

`/etc/crontab` is run by init the same way.

## Background tasks of apps

An installed app may bring programs that run without a window ([packages.md](../packages/packages.md#background-tasks)).
The manager runs each as a service `<app id>.<task>`:

- Only while somebody is signed in at the screen, as that user, in their home. A serial or SSH login starts none,
  and **nothing runs before a sign-in**. Locking changes nothing.
- Only if the user allows the app to **"Background"** (Settings, Privacy; `sandbox allow <id> background
  <user>`). Not yet asked counts as no; a task can never raise the question itself, and it gets no window (nor
  does anything it starts). Taking the permission away ends the tasks at once; giving it starts them.
- Fixed limits: `mem_max` 32 MB, `cpu = low`, `restart = on-failure`. The process is the app, with the app's
  grants; its label in `/proc/procs` is the task's name.
- `start`: `login` at sign-in; `timer:<s>` every `s` seconds, first one period after the sign-in; `manual` only by
  `service start`.
- At sign-out all are ended; the log out waits for them, at most 2 s.
- The switch (Settings, Services) ends a task and keeps it from starting, also after a restart; `service disable`
  only does the latter, as for every service. The switch belongs to the signed-in user (`<app id>.<task>:<uid>` in
  `/etc/services.off`): each user has their own, it needs somebody signed in, and it goes when the account does.
- An update ends the tasks before it changes any file and starts those of the new version; a removal drops them
  and their lines in `/etc/services.off`.
- The log of a task is per user, `/var/log/services/<app id>.<task>/<uid>/`; it stays when the app is removed.
- The table of 32 is shared: an install whose tasks do not fit is refused.

## When a service ends

- A service that ends without `service stop` is started again unless its file says `restart = never`, or
  `restart = on-failure` and it is a program that exited with status 0. (For
  services on demand and by timer see the two sections above.)
- If it had been running for a minute or more, it is started again at once.
- Otherwise init waits first: 1 s, then 2, 4, 8, 16, 32 and from then on 60 s for each further quick end in
  a row. The console shows `[init] <name> ended, restart in <n> s`.
- After **ten** quick ends in a row the service is `failed` and is left alone until `service start <name>`.
  That takes about four minutes.
- The essential services (`console`, `gui`, `syslogd`) are never given up: they are tried again every 60 s.
- `after`: when a service is to be started and one of its requirements is neither running nor waiting for
  its restart or for its time, it becomes `failed` (`requirement <name> is not running`). A requirement that ends later does
  not stop the services that named it.
- An `after` list that names a service that does not exist, or lists that form a cycle, make the services
  involved `failed` when the files are loaded.

A service's output goes where it went before: `kprintf` lines to the kernel log (`dmesg`,
`/var/log/messages`), text written to its terminal to the serial console. A log file per service is
**Planned**.

## `/proc/services`

For programs (Task Manager, Settings, tests). One header line, then one line per service; fields are
separated by one space and no field contains a space. New fields will be added before `OWNER`.

```
NAME STATE PID START RESTARTS LAST_END UPTIME_S RSS_KB BOOT ENDED_S OWNER
sshd running 6 boot 0 - 512 0 on - system
ticker starting - boot 3 ended 0 0 on 4 admin
```

| Field | Values |
|---|---|
| `STATE` | `off`, `disabled`, `not-allowed`, `waiting`, `starting`, `running`, `stopping`, `failed` |
| `PID` | task id, or `-` |
| `START` | `manual`, `boot`, `demand`, `timer`, `login` (a task of an app, or a file written for a later version) |
| `RESTARTS` | restarts by init since boot |
| `LAST_END` | `-` never ended, `stopped` by `service stop`; a command of the kernel: `ended`; a program: `exit:<status>`, `fault`, `killed`, `limit`, `nostart:<errno>` |
| `UPTIME_S` | seconds since its start, 0 when it is not running |
| `RSS_KB` | always 0 today (a kernel task has no memory of its own to count) |
| `BOOT` | `on`, `off` |
| `ENDED_S` | seconds since it last ended or changed to stopped; `-` if it never ended or is running |
| `OWNER` | `system`, `admin`, or the app id of a task |

A sandboxed app sees only the lines of the system, of the administrator and of its own tasks.

The file has a buffer of its own (`SVC_PROC_SIZE`, 4608 bytes: the header and 32 lines of at most 140
bytes), so a full table is never cut short.

## Limits

| Limit | Value | Constant (`kernel/svc.h`) |
|---|---|---|
| services | 32 | `SVC_MAX` |
| name | 15 characters; 47 for a task of an app (`<app id>.<task>`) | `SVC_NAME_MAX`, `SVC_FULL_NAME_MAX` |
| tasks of one app | 4 | `PKG_TASKS_MAX` (`sdk/include/pkg.h`) |
| command line (`exec` and `args`) | 95 characters | `SVC_CMD_MAX` |
| names in `after` | 4 | `SVC_AFTER_MAX` |
| services that hold a port | 4 | `SVC_LISTEN_MAX` |
| service file | 512 bytes | `SVC_FILE_MAX` |
| `/etc/services.off` | 4095 bytes; a switch that would not fit is refused with an error. Written beside the file and renamed over it | `SVC_STATE_MAX` |
| `/etc/inittab` | 1023 bytes are read | |

## Tests

`tools/svc-test.py <build dir>` builds an image with the C test programs in `<build dir>-tests`, boots it on
QEMU with a fresh disk and checks programs (user, exit statuses, stop, memory limit, log), the list and status output, stop and
start, five restarts without a pause (exactly one instance afterwards), the restart of a killed service after 1 s, the ten tries and their delays, that programs ending all at once each keep their exit status, bad files, a dependency
cycle, a missing requirement, the protection of system names, reload, start on demand, an `every` timer, a
five-field timer and a crontab line, that init uses almost no CPU time between
its times,
that essential services refuse `stop`, `disable` across a reboot, and an inittab of the old kind.
It takes about eight minutes and uses host ports from `SVC_TEST_HTTP_PORT` (default 54080) up.
`tools/svclog-test.sh` checks the size and rate rules of the logs on the build machine.
`tests/cases/30_app_tasks.py` (`tests/run.sh app_tasks`) checks the background tasks of apps with the sample
package: the permission, lock and log out, the table limit, the rights of the user, the switch across a restart,
update and removal.
