# Real time, NTP and cron

The kernel counts microseconds since boot; the wall clock (`kernel/clock.c`, `include/clock.h`) is that
counter plus an offset. Until something sets the offset the time is **unknown**: `time_now()` returns 0,
`date` says so, and no cron time is acted on.

## Hardware clock
A machine with a battery-backed clock is set from it at boot, before any task runs, so the time is known
without a network (`kernel/rtc.c`, `include/rtc.h`). QEMU `virt` (ARM64) has a PL031 driver
(`drivers/pl031.c`), a PC its CMOS clock (below).
A hardware time from before the kernel was built is not believed. Every later setting of the system clock
(`timesync`, `date -s`) is written back when the two differ by more than 2 seconds. On a machine without a
hardware clock the time stays unknown until `timesync` gets an answer after the network is up, or root sets
it.

### The PC's CMOS clock

`soc/qemu-pc/cmos_rtc.c` reads the clock behind ports 0x70 and 0x71; `cmos_time.c` decodes it
(`tests/host/cmos_time_test.c`).

- **Read only.** The only write is the index of the register to be read, into port 0x70. Port 0x71 is never
  written, so `hwclock -w` is refused and a network time is not stored for the next boot.
- **Reading.** Wait while an update is in progress (bounded), then read until two reads agree. BCD or binary and
  12 or 24 hours as status register B says. The century register is read only if the ACPI FADT names one;
  without it the century is 20. A year outside 2024 to 2099, or a field that cannot be, leaves the clock unset
  and one line in the log.
- **Proposed, not built:** a setting that says the hardware clock holds local time; the time from it would then be
  shifted by `time.zone` when the settings are read, until the network gives UTC.
- **UTC is assumed.** The clock does not say what zone it holds and the system has no setting for it. On a PC
  that also runs Windows, which keeps local time there, the time is off by the zone until it arrives from the
  network.

## Set time automatically
System Settings, page Date & Time. The switch is the setting `time.auto` (on by default; `settings set
time.auto 0` from the shell). While it is on, `timesync` keeps the clock, and the page shows the date and time
without letting them be typed. While it is off, `timesync` ends without asking anybody and the page has a field
for the date and one for the time. **Time server** is the server of `/etc/ntp.conf`: Apply writes the file and
asks the new server at once (an empty field means `pool.ntp.org`; comments in the file are replaced). **Sync
now** asks at once. "Time not synced" under the page says that the last run got no answer.

The switch does not stop root: `date -s`, `ntpdate` and `hwclock -s` set the clock as before, and the next run
of `timesync` replaces that time. `service disable timesync` also keeps it from running at boot, whatever the
switch says. Setting the time zone from the location is **Planned** (it needs an outside service).

```mermaid
flowchart LR
    page["System Settings: Date & Time"] -->|"time.auto (setting)"| settings["kernel/settings.c"]
    page -->|"C3_SYS_TIME_SERVER"| conf["/etc/ntp.conf"]
    page -->|"C3_SYS_TIME_SYNC"| now["time_sync_now()"]
    settings -->|"switched on"| now
    conf -->|"written"| now
    now -->|"restarts"| timesync["service timesync (net/ntp.c)"]
    init["init: at boot, every 6 h"] --> timesync
    timesync -->|"reads time.auto and the server"| clock["wall clock (kernel/clock.c)"]
```

## Commands
| command | what it does |
|---|---|
| `date [-u]` | print the local (or UTC) time, e.g. `Fri Dec 18 10:53:02 +07 2026` |
| `date [-u] -s "YYYY-MM-DD HH:MM:SS"` | set the clock (root only; local time unless `-u`; years 2000-2099) |
| `ntpdate [host[:port]]` | ask one NTP server once and set the clock (root) |
| `hwclock` | print the hardware clock (UTC); `hwclock -w` writes the system time to it, `hwclock -s` sets the system time from it (both root) |
| `crontab -l` | print `/etc/crontab` and point out invalid lines (edit the file with `vi`) |
| `tz <Zone/Name> [utc-seconds]` | print the local time in an IANA time zone, with its daylight-saving rules, now or at a UTC instant ([clock.md](../apps/clock.md)); does not touch the system's zone |
| `uptime` | shows the time of day in front once the clock is known |

## Files
* `/etc/timezone` - the name of a time zone or a fixed offset. A **name** of the table built into the image
  (`Europe/Berlin`, `Asia/Ho_Chi_Minh`; [clock.md](../apps/clock.md)) brings daylight saving with it. A fixed offset
  is `+07:00`, `-0330`, `+7` or `UTC`. Anything else counts as UTC. Default `+00:00`. The setting `time.zone`
  writes this file; System Settings chooses a zone by one of its cities.
* `/etc/ntp.conf` - the first non-comment line is the server, `host` or `host:port` (a leading `server` word
  is allowed). Default `pool.ntp.org`. Read again at every query.
  While the default is in use and it does not answer, `timesync` also asks `time.google.com` and
  `time.cloudflare.com`; a server you configure yourself is the only one contacted.
* `/etc/crontab` - see below.

## Limits of named zones
* **System Settings offers the cities of the zone table**; a zone none of them is in, or a fixed offset, has to
  be set by hand (`settings set time.zone ...`).
* **The hour that daylight saving skips has no cron time**: a crontab line or a five-field timer set in it does
  not run that night. The hour that happens twice runs its lines once. A time somebody types or an alarm in the
  skipped hour moves to the first instant after it.

## Services
`timesync` is a system service with a built-in definition (`kernel/svc_file.c`): a timer job that runs at boot
and then every six hours; Sync now, a new server and switching "Set time automatically" on restart it. There is no `ntpd` and no `crond` task; lines for them in an `/etc/inittab` written
by an older version are ignored, and `ntpd` in `/etc/services.off` keeps `timesync` off. Control it like any
service: `service start timesync` asks for the time now, `service disable timesync` keeps it off at boot
([services.md](services.md)).

## timesync (SNTP, RFC 4330)
Ends at once while `time.auto` is off. Otherwise it waits for an IP address, asks the server over UDP (lwIP sockets, 3 s timeout), sets the clock, logs one line
`[timesync] time set from ...` and **ends**. While it gets no answer it stays and tries again after 10 s,
20 s, 40 s ... at most every 30 min, and logs only the first failure of a row. If the network goes away while
it waits to try again, it asks as soon as the network is back.
Checks: the socket is connected (other senders are dropped), the reply echoes our random 64-bit transmit
value (an off-path attacker cannot forge it), mode 4, version 3/4, stratum 1-15, leap indicator not 3,
and the time lies between 2025-01-01 and 2100. SNTP is **not authenticated**: someone who can modify
traffic between the board and the server can set a wrong time, which in turn affects cron. Point
`/etc/ntp.conf` at a server on a network you trust if that matters.

## cron
Format of `/etc/crontab` (root's jobs; the command is run with the shell as root):

    # minute hour day-of-month month day-of-week  command
    */5 8-18 * * 1-5   echo tick >> /root/ticks

Fields: `*`, a number, a range `a-b`, a list `a,b-c`, each with optional step (`*/n`, `a-b/n`).
Day-of-week 0 or 7 = Sunday. If both day fields are restricted a day matching either counts (as in Vixie
cron). Times are local time. There is no `%` handling and no user column. The same five fields are used by
`timer =` in a service file ([services.md](services.md#timers)).

* There is no daemon: init sleeps to the start of the next minute, then re-reads the file (so edits apply at
  once) and runs the matching lines with `shell_spawn()`; output goes to the console. The code is
  `kernel/cron.c`.
* Time unknown: nothing runs.
* The clock appears or jumps forward (first NTP answer, `date -s`): only the current minute is run, missed
  minutes are not made up.
* The clock steps back by up to 60 minutes: waits until it passes the last handled minute, so no minute
  runs twice. A bigger step back is treated as a new setting.
* The file is ignored (with a log line) unless it belongs to root and is not writable by others. Invalid
  lines are skipped and logged once. Only the first 2 KB are read. These log lines start with `[crond]`.

## For apps
`c3os.h` exports `time_now()` (UTC seconds, 0 = unknown), `time_local()`, `time_to_date()` and
`time_format()` (the `date` string). SenFS, the default file system, stamps files with this clock (0 while
the time is unknown); littlefs keeps no times ([filesystem.md](filesystem.md)).

## Tests
`tests/cases/56_time_auto.py` checks the switch against `tools/fake-sntp.py`. `tools/svc-test.py <build dir>` checks on QEMU arm64 that an `every` timer, a five-field timer and a crontab
line run ([services.md](services.md#tests)). `tools/rtc-test.py` covers the hardware clock,
`tools/tz-test.py` (host) and `tools/tz-boot-test.py` the zone table, and `tools/alarm-test.py` alarms when
the clock or the zone changes ([alarms.md](alarms.md)). The rules for bad NTP replies and the cron rules for
jumps of the clock have no test today; `tools/fake-sntp.py` is an NTP server to try the former by hand.
