# Alarms

An alarm is a reminder that an app registers and the system delivers as a notification at its time. The
app does not have to run in between: the alarms live in a small table that the init task keeps, and init
sleeps until the earliest one is due. This page says what is built and how to use it; the design, with the
parts that are still planned, is [services-design.md, section 17](services-design.md#17-alarm-table-stage-s5).

Code: `sdk/include/alarm.h`, `kernel/alarm.c`, the hooks in `kernel/init.c` and `kernel/clock.c`, the `alarm`
command in `shell/cmd_time.c`, the Rust module `sdk/rust/meokit/src/alarm.rs`.

## What works today

| Piece | State |
|---|---|
| Wall-clock, relative and repeating alarms; set (replaces by key), cancel, list | built |
| Store per user in `/var/alarms/<uid>.db`, kept over a reboot | built |
| Waiting for the clock, following a clock set and a zone change | built |
| Missed alarms reported once with their time | built |
| Delivery as a notification under the app's name, respecting mute and the [notification permission](#permission) | built, with `notify_post_ex`; while 8 notifications are live it is tried again a minute later |
| A click on the notification starts the app with `--alarm <key>` | built for system apps and packages; not for the `alarm` command's own entries or other program files |
| `ALARM_ALERT`: stays on screen with Stop and Snooze; `alarm_dismiss` | built and tested on QEMU (see [Alert alarms](#alert-alarms)) |
| `ALARM_SOUND`: the alarm tone | written, **not tested**; only in a build with sound (`AUDIO=1`), silent otherwise |
| System calls 0x1080-0x1083 for apps that are processes | built (`proc/sys_alarm.c`, `sdk/user/lib/alarm.c`) and exercised by `user/tests/alarmtest.c`. The app is `proc->app_id`, the user is the uid of the task; neither comes from an argument. |
| Login sessions | built and tested on QEMU: a sign-in arms that user's alarms (`svc_session_start`), a sign-out goes back to root's, as after boot. Only one user's alarms are armed at a time: root's do not fire while somebody is signed in, and are reported as missed afterwards |
| Real time zones with daylight saving | built (no alarm test with a named zone): a zone name in `/etc/timezone` ([time.md](time.md)); local times go through `kernel/clock.c` |

## Whose alarm it is

An alarm belongs to an **app id and an origin**, and to a user. The origin is where the program comes from
by the loader's own rule: the system image (shell commands and kernel code count as system), an installed
package (`/data/apps/<id>/app.elf`), or any other program file. It is taken from the kernel's record of the
caller, never from an argument. Every call matches both, and the limit of 16 counts per id and origin.

- A package and a system program with the same id have separate alarms and cannot see each other's.
- When a store is taken up (boot, session start) and again when an alarm is due, init checks that a program
  with that id and origin still exists (`alarm_program_exists`: a system id is in the system image or is a
  shell command; a package's file is there and no system program has taken its id). If not, the alarm is
  dropped without being shown and one line is logged: a program that was removed, or another program that
  now has the id, does not inherit it. If the answer cannot be had because of an I/O error, the alarm is
  kept and not fired.
- `alarm_app_removed(app_id)` deletes a removed package's alarms at once, for every user, signed in or not;
  alarms of a system program with that id stay. The installer calls it when it finishes a removal, with or
  without `--purge` (`finish_removal()` in `kernel/pkg.c`, [packages.md](../packages/packages.md)), never for an upgrade,
  so an upgrade keeps the alarms. It may be called twice, for an id without alarms, and at boot from the init
  task itself (when `pkg_boot()` finishes an interrupted removal): a call made by init is carried out on the
  spot instead of being posted to init. A store that cannot be written is logged and keeps its entries; the
  removal does not try again.

## Permission

Setting, listing and cancelling alarms needs no permission. **Showing** one does: the kernel posts the
notification, so it asks the sandbox itself (`alarm_may_notify`, `proc/sys_alarm.c`) each time an entry is due.

| Owner | Shown |
|---|---|
| A program of the system image, a shell command | always |
| An installed package | only while the user of the session has allowed it Notifications |
| Any other program file | only with such an answer for that file; one the sandbox no longer knows is refused |

What is not shown is dropped as for a muted app: no toast, no card, no tone, nothing in the history, and no
retry. The entry itself goes on: it fires at its time, a one-time entry is removed and a repeating one waits for
the next time. Allowing the app later does not bring back what was dropped.

`C3_alarm_set` of a sandboxed app raises the first-use question if the permission is undecided and the app has a
window; it waits for the answer and then sets the alarm whatever the answer was. Without a window nothing is
asked, and the alarm stays silent unless the question is answered some other way (the app's first `notify()` with
a window, or System Settings > Privacy).

## Alert alarms

An entry with `ALARM_ALERT` **rings**: its notification stays on screen, also under Do Not Disturb, with the
buttons **Snooze 10m** (the minutes are the entry's `snooze_min`) and **Stop**, or **Stop** alone when
`snooze_min` is 0.

- **Stop**, or a click on the notification itself (which also opens the app), ends it. A one-time entry is
  then removed; a repeating one waits for its next time.
- **Snooze** makes it ring again after `snooze_min` minutes. It is listed as `snoozed` with that time.
- Nobody answers for 5 minutes: the notification is taken away and the alarm is reported as missed.
- With `ALARM_SOUND` the alarm tone repeats while it rings, until Stop, Snooze or the timeout. Without
  `ALARM_ALERT` the tone plays once.
- Which alarms ring and when a snooze ends is kept in memory. After a restart, a sign-in or a sign-out, an
  entry that was ringing or snoozed is reported as missed.
- At most 8 notifications with buttons exist in the system; an alert that finds no place is tried again a
  minute later.
- A program answers for its own entry with `alarm_dismiss(key, snooze)`.

## From the command line

`alarm` keeps reminders under the app name `alarm`. Times are local time.

```
alarm                                            list: key, kind, state, next time, title
alarm in <seconds> <key> <title> [body]          once, that many seconds from now
alarm at "YYYY-MM-DD HH:MM[:SS]" <key> <title> [body]
alarm daily <HH:MM> <key> <title> [body]         every day
alarm alert <seconds> <snooze minutes> <key> <title>    rings until answered, with the tone
alarm snooze <key>                               as the Snooze button of a ringing alarm
alarm stop <key>                                 as the Stop button
alarm cancel <key>
```

```
root@meoos:~# alarm in 180 tea "Tea is ready"
root@meoos:~# alarm
tea              in    armed    Thu Dec 24 15:41:07 +07 2026 Tea is ready
```

`notify list` shows what was delivered.

## From an app

Rust (`meokit::alarm`):

```rust
use crate::alarm::{self, Alarm, Kind};

alarm::set(&Alarm::new("standup", Kind::Repeat { weekdays: 0b0111110, hour: 9, minute: 30 }, "Stand-up"))?;
alarm::set(&Alarm::new("tea", Kind::Relative { seconds: 180 }, "Tea is ready"))?;
for a in alarm::list()? { /* a.alarm.key, a.next_utc, a.state */ }
alarm::cancel("tea")?;
```

C: `alarm_app_set`, `alarm_app_cancel`, `alarm_app_list`, `alarm_app_dismiss` (`sdk/include/alarm.h`; in a
program they are the system calls `C3_alarm_set` 0x1080, `_cancel` 0x1081, `_list` 0x1082, `_dismiss`
0x1083). The entries belong to the calling app (the app id the loader gave the process) and to the user it
runs as. Notifications carry at most 15 characters of an app name today, so an alarm of an app whose id is
longer is not shown: a limit of the notification (`NOTIFY_BODY_MAX`). Kernel code that acts for somebody else uses `alarm_set(app_id, uid, ...)` and friends.

| Field of `struct alarm` | Meaning |
|---|---|
| `key` | the app's own name for the entry: 1 to 31 characters from `a-z`, `0-9`, `-`. Setting an existing key replaces the entry |
| `kind` | `ALARM_WALL`: once at `when` (UTC seconds). `ALARM_RELATIVE`: once, `when` seconds from now (1 second to 366 days). `ALARM_REPEAT`: at `minute_of_day` (local, hour x 60 + minute) on the days in `weekdays` (bit 0 = Sunday); with `weekdays = 0`, once at the next such time |
| `flags` | `ALARM_ALERT`, `ALARM_SOUND`; other bits are refused |
| `snooze_min` | alert entries: 0 to 60 minutes that Snooze adds; 0 = no Snooze button |
| `title`, `body` | up to 47 and 95 bytes of UTF-8; the title must not be empty |
| `state`, `when` in a list | `ALARM_ARMED_ST`, `ALARM_NO_CLOCK`, `ALARM_RINGING` or `ALARM_SNOOZED`; the next fire time in UTC seconds, 0 if it is not known |

Results: 0 (or the number of entries for a list), or `ALARM_E_INVAL`, `ALARM_E_NOENT`, `ALARM_E_NOSPC`
(16 entries per app and user, 64 per user), `ALARM_E_IO` (the store could not be written: nothing changed),
`ALARM_E_PERM` (no app identity). The values are negative errno numbers.

## Behaviour

- **Precision** is one second; an alarm never fires early. An alarm that is found up to 60 s late is still
  delivered normally.
- **No clock** (`time_now()` is 0): relative alarms run on the time since boot. Wall-clock and repeating
  alarms wait in state `ALARM_NO_CLOCK` and are armed when the clock is set.
- **The clock is set** (`time_set_us`, which every way of setting the time goes through) **or the zone
  changes** (`time_zone_reload` finds another offset): all fire times are worked out again. A relative alarm set
  since the last boot keeps its remaining time, forwards and backwards: its stored time moves with the clock. After a
  reboot it is a time of the wall clock like any other, the only measure of how long the machine was off.
- **Missed**: an alarm whose time passed more than 60 s ago (the machine was off, or the clock jumped past
  it) is delivered once as a notification titled `Missed HH:MM` (local time). Its body is the alarm's body, the
  text a ringing alarm shows under its title, or the title if the body is empty: put what the user wrote in the body.
  A one-time alarm is then removed; a repeating one moves to its next time.
- **A relative alarm set while the clock was unknown** has no real time to store. If the machine restarts
  before the clock is set, its countdown is lost and it is delivered as `Missed alarm`.
- **Colour of the strip**: a relative entry counts as a timer (info), every other entry as an alarm
  (warning), a missed one is an error. No field of the entry chooses it.
- **Notifications**: the alarm is posted under the app's name. If the user muted the app, or the app may
  not post notifications, the alarm is dropped silently when it fires. If the notification system refuses
  for the moment (its rate limit of 3 per app in 5 s; alert entries are not limited), init tries again 2 s later.
- **Reboot**: alarms are on disk and are armed again at boot.
- **Sessions**: the armed alarms are those of the signed-in user, or of root when nobody is signed in.

## Inside

- Only the init task reads and writes the table and the store. A call from another task takes init's
  request slot (`init_request_begin/run/end`, `include/service.h`), puts its arguments in a fixed staging
  area and lets init run the operation; nothing is locked while a task could be killed.
- `alarm_poll()` is called on every pass of init: it handles what is due and returns the milliseconds until
  the next alarm, which becomes init's sleep time (at most a day). With no alarm armed it costs a few
  instructions and init does not wake for alarms at all.
- In memory: the 32 earliest entries of the session user (app, key, due second since boot), about 2.2 KB,
  and a 3.2 KB staging area. Title and body are read from the store when an alarm fires.
- On disk, `/var/alarms/<uid>.db` (owner root, mode 0600, directory 0700): a 16-byte header (`"C3AL"`,
  version u16 = 2, record count u16, record size u16 = 232, boot id u16, FNV-1a checksum u32 of the records)
  and up to 64 records of 232 bytes: `app_id[32]`, the origin (one byte, then seven zero bytes) and
  `struct alarm`, whose `when` is the UTC fire time. A file of another version is ignored; there is no
  migration, since no version was released.
  `reserved` is 3 for a relative alarm set since this boot (it follows elapsed time), 1 for one that counts on the time
  since boot (then `when` is that), and the
  boot id tells whether that boot is still this one. The file is written whole to `<uid>.db.new` and renamed.
  A damaged file is ignored and logged once.
- Cost: 6.5 KB of code and 5.5 KB of static RAM (the design guessed 2 KB of code), no task.

## Limits

| | |
|---|---|
| alarms per app and user | 16 |
| alarms per user | 64 |
| armed at a time | 32 (the rest follow as these fire) |
| key, title, body | 31, 47, 95 bytes |
| app id | 31 characters stored; 15 can be shown by notifications today |

## Tests

`tools/alarm-test.py <build dir>` builds an image with the test programs (`make TESTS=1`, in
`<build dir>-tests`), boots QEMU without a network and with the hardware clock started in 2001 (a time the
system does not believe, so the clock is unknown with or without a hardware clock driver), and checks,
through the `alarm`, `date` and `notify` commands: a relative alarm without a clock, a lost countdown after a
reboot, a wall-clock alarm that waits for the clock and fires after `date -s`, replace and cancel, a muted
app, alarms that survive a reboot, a missed alarm with its time, a daily alarm that moves to the next day, a
zone change, alert alarms (ringing, snooze, stop, replace, a restart while ringing; answered with `alarm stop` and
`alarm snooze`, since nothing clicks), the limit of 16, alarms of a program that is gone (the test program sets two, then the normal
image, which lacks it, is booted on the same disk), and the four system calls from a process (`user/tests/alarmtest.c`: set,
replace, list, cancel, dismiss, bad pointers, bad values, the limit, and that another app's alarms cannot be
seen or removed). About four minutes.

The buttons, the click on the card and sign-out and sign-in are checked by `tests/cases/26_alarm_alerts.py`
(`tests/run.sh alarm_alerts`); the tone is not checked. `ALARM_TEST_SLOW=1` adds the
5-minute timeout. State of the tests (2026-12-25): all 21 cases pass on QEMU arm64 with 2 cores. Before the alert cases
(2026-12-24, on `main` at `72b78ab`) all 15 cases passed on a tree that has this
branch, the hardware clock branch and the `TESTS=1` switch. On this branch alone 13 pass and two cannot:
`process` and `owner-gone` need `alarmtest` in the image, and the `TESTS=1` switch that puts it there comes
with the process work (branch `processes-next`). The Rust module is compiled but no app uses it yet.

`tools/c3pkg/qemu_test.py` ([packages.md](../packages/packages.md)) checks, with the sample package, that an upgrade keeps
a package's alarms and that a removal, also one finished at boot, deletes them for every user. Not tested: a
package and a system program with the same id.
