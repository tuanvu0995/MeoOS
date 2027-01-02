# Clock app and time zone data

Clock is a system app (world clock, alarms, timer, stopwatch): see [The app](#the-app). This page also
describes the data it needs to know the local time anywhere: a time zone table built from IANA tzdata and linked
into the system image, a C reader and a Rust reader.

| Part | File | State |
|---|---|---|
| tzdata source | `third_party/tzdata/tzdata.zi` | vendored, release 2026f |
| City list | `tools/tz-cities.txt` | 162 cities |
| Table builder | `tools/mktz.py` | works on the host |
| C reader | `lib/tz.c`, `include/tz.h` | in the image, used by `tz` |
| Rust reader | `sdk/rust/meokit/src/tz.rs` | part of `meokit`; used by System Settings and the Trash cleanup |
| Host test | `tools/tz-test.py`, `tools/test_tz.c`, `tools/test_tz.rs` | passes |
| Table in the system image | `lib/tz_data.S`, `lib/tz_builtin.c`, rule in `Makefile` | works (ARM64 booted; amd64 only assembled) |
| `tz` command | `shell/cmd_time.c` | works |
| Boot test | `tools/tz-boot-test.py` | passes |
| Wall clock, bar, `date`, alarms and cron using a named zone | `kernel/clock.c`: a zone name in `/etc/timezone` | works (ARM64 booted: summer and winter time of one zone, `tools/svc-test.py`; amd64 not built) |
| The Clock app | `rust/c3apps/src/apps/clock/`, `rust/c3apps/src/clock/` | works on ARM64 (checked by hand in QEMU); amd64 does not have it |

## What the table holds

Built from tzdata 2026f it is **54,304 bytes**:

- **514 zone names**: all 345 zones of tzdata and 169 of its 253 links (second names for a zone). Kept are
  the links written as `Area/City`, because they are still what people and other systems write: old city
  spellings (`Asia/Saigon`, `Asia/Calcutta`, `Europe/Kiev`, `America/Buenos_Aires`) and cities tzdata has
  merged into a neighbour with the same clock (`Europe/Amsterdam`, `Europe/Copenhagen`), plus `UTC` and
  `GMT`. Left out are the 84 legacy spellings: `US/*`, `Canada/*`, `Brazil/*`, `Chile/*`, `Mexico/*`,
  Australian state names (`Australia/NSW`), bare country and abbreviation names (`Japan`, `Eire`, `EST`,
  `CET`) and the extra `Etc/` names (`Etc/Zulu`).
- For each zone the moments its UTC offset, abbreviation or daylight-saving flag change **from 2000-01-01 to
  2040-12-31 UTC**, 6580 changes in all. Zones with the same history in that range share one record
  (218 records), which is why a link costs only its name.
- **162 cities** (city, country, zone) for the app's search.

Where the bytes go (2000 to 2040): the history records are about 40 KB, the names about 10 KB. So the
choice of links matters little, and the years covered matter most:

| Links (`mktz.py --links`) | Names | Table |
|---|---|---|
| `all`: every link | 598 | 55,452 bytes |
| `common`: the default, described above | 514 | 54,304 bytes |
| `none`: zones only (a city on a link is filed under its zone) | 345 | 50,904 bytes |
| for comparison only, `common` with the years 2020 to 2040 | 514 | 24,592 bytes |

Limits that follow from this:

- A legacy name such as `US/Pacific` is not found; the caller must treat an unknown name as an error or
  fall back to UTC. Build with `--links all` if they are ever needed.

- Before 2000 a zone is shown with its state at 2000-01-01, after 2040 with its state at the end of 2040
  (a zone with daylight saving stays in whatever it had on 2040-12-31). Rebuild the table from a newer tzdata
  before that matters.
- Governments change their rules a few times a year. The table is as right as the tzdata release it was
  built from; updating it means a new system image.
- tzdata's "rearguard" form is used, so daylight saving is never negative: in `Europe/Dublin` the summer is
  the saving time, as on most systems.
- Names and abbreviations are ASCII. An abbreviation has at most 6 characters.

## Building and updating the table

```sh
tools/mktz.py -o tzdata.bin --stats     # Python 3 standard library only, about half a second
tools/mktz.py --links all -o all.bin    # every link of tzdata; --links none: zones only
tools/tz-test.py                        # build, then compare with Python's zoneinfo (needs cc and rustc)
```

`mktz.py` is a small zic: it reads the `R` (rule), `Z` (zone) and `L` (link) lines of `tzdata.zi` and works
out each zone's changes the way zic's `outzone()` and `writezone()` do. Same input, same bytes: the build
needs no network and nothing from the host's own zoneinfo.

To move to a new tzdata release: replace `third_party/tzdata/tzdata.zi` with the `tzdata.zi` of the release
(any form; `make tzdata.zi` in the tz distribution writes it, and most systems install one next to their
zoneinfo files), update the release and checksum in `third_party/tzdata/README.c3os`, `NOTICE.md` and
`third-party-notes.md`, and run `tools/tz-test.py` on a host whose zoneinfo is the same release (the test
refuses to compare different releases). To add a city, add a `City;Country;Zone` line to
`tools/tz-cities.txt`; the builder rejects a zone that is not in the table.

## Table format (version 1)

All integers are little-endian. Offsets are from the start of the table unless stated. Nothing needs to be
aligned in memory; the readers fetch bytes.

Header, 48 bytes:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic `C3TZ` |
| 4 | 2 | format version, 1 |
| 6 | 2 | number of zone names |
| 8 | 2 | number of history records |
| 10 | 2 | number of cities |
| 12 | 4 | offset of the zone table |
| 16 | 4 | offset of the history index |
| 20 | 4 | offset of the city table |
| 24 | 4 | offset of the string pool |
| 28 | 4 | length of the string pool |
| 32 | 4 | first UTC second covered (2000-01-01) |
| 36 | 4 | first UTC second not covered (2041-01-01) |
| 40 | 8 | tzdata release, NUL-padded (`2026f`); the last byte is always 0 |

Sections:

| Section | Record | Content |
|---|---|---|
| Zone table | 4 bytes | `u16` name (offset in the string pool), `u16` history number. Sorted by the bytes of the name; **the position is the zone id** |
| History index | 4 bytes | `u32` offset of the history record |
| City table | 6 bytes | `u16` city name, `u16` country name (both in the string pool), `u16` zone id. Sorted by city name without regard to case |
| String pool | | NUL-terminated ASCII strings, each stored once; its last byte is 0 |
| History records | variable | see below; each starts on a multiple of 4 |

A history record:

| Size | Field |
|---|---|
| 2 | `ntrans`: number of changes |
| 1 | `ntypes`: number of types, at least 1 |
| 1 | 0 |
| 12 × `ntypes` | types: `i32` seconds east of UTC (saving included), `u8` 1 for daylight saving time, 7 bytes of abbreviation, NUL-padded with the last byte 0 |
| 4 × `ntrans` | `u32` UTC second of each change, ascending |
| 1 × `ntrans` | the type that each change starts |

Type 0 is in effect before the first change (so a zone that never changes has one type and no changes).

A zone id is a position in one build of the table and moves when tzdata adds a name. **Store zone names**
(in settings, in data files), and look the id up after opening the table.

## Reader interface

Both readers take the table as bytes (pointer and length in C, a slice in Rust), check it once, and then
answer from it without allocating, blocking, keeping state or using floating point. They may be called from
any task. The C reader has no dependency on the kernel (it includes only `stdint.h` and `stddef.h`), uses
under 100 bytes of stack per call and is 2.5 KB of code on ARM64.

C (`include/tz.h`), for init, the service manager and the bar:

```c
struct tz_table t;
struct tz_time lt;                              /* year month day hour minute second weekday utoff dst abbr */
uint32_t utc;

if (tz_open(&t, data, len) != 0) ...            /* not a table: fall back to /etc/timezone's fixed offset */
int zone = tz_find(&t, "Asia/Ho_Chi_Minh");     /* -1: unknown name */
tz_utc_to_local(&t, zone, time_now(), &lt);     /* lt.hour, lt.utoff, lt.abbr ... */
tz_local_to_utc(&t, zone, &lt, &utc);           /* reads year..second only */
```

Also `tz_version`, `tz_zone_count`, `tz_zone_name`, `tz_city_count`, `tz_city`. Functions that can fail return
0 or -1. `struct tz_table` is filled in by `tz_open` and can live on the stack or in a static; the bytes it
points to must stay valid and unchanged while it is used.

Rust (`meokit::tz`), for apps:

```rust
let t = tz::Table::new(bytes)?;                         // None: not a table
let zone = t.find_zone("Europe/Berlin")?;
let l = t.utc_to_local(zone, utc)?;                     // l.time.hour, l.weekday, l.utoff, l.dst, l.abbr
let utc = t.local_to_utc(zone, &l.time)?;
for city in t.search_cities("ho chi") { ... }           // name or country contains the text, ASCII case ignored
```

Rules both readers follow, and the test checks:

- UTC is `u32` seconds since 1970, as in `include/clock.h` (0 is an ordinary instant here; "unknown" is the
  caller's business).
- **A local time that does not exist** (the clocks skip it when daylight saving starts) converts to the first
  instant after the gap: 02:30 on 2026-03-29 in `Europe/Berlin` gives 01:00 UTC, which is 03:00 local.
- **A local time that happens twice** (when daylight saving ends) converts to its first occurrence: 02:30 on
  2026-10-25 in `Europe/Berlin` gives 00:30 UTC, the one still in summer time.
- An impossible date (30 February, hour 24) or a result outside 1970..2106 is an error, not a guess.
- A table that fails the check is refused as a whole. A table that passes cannot make a reader read outside
  the bytes it was given, whatever it contains.

## The table in the system image

The system image is immutable and holds everything the system needs ([immutable.md](../system/immutable.md)); the data
partition holds only user data. So the table is part of the image, as read-only data, not a file:

- The top-level `Makefile` runs `tools/mktz.py` (default link set, 2000 to 2040) into
  `$(BUILD)/gen/tzdata.bin` whenever the builder, the city list or `tzdata.zi` changes. No network.
- `lib/tz_data.S` places those bytes in `.rodata` with `.incbin`. It holds no instructions, so the same
  file serves ARM64 and amd64.
- `tz_builtin(&len)` (`lib/tz_builtin.c`, declared in `include/tz.h`) returns the pointer and length to pass
  to `tz_open()`. The reader itself stays independent of the image, which is what lets the host test build it.

Cost on ARM64, from the link map: 54,304 bytes of table and about 2.3 KB of code (the reader functions in
use and the `tz` command), 56.9 KB of read-only image in all, no RAM. The linker drops reader functions
nothing calls (`--gc-sections`).

The system zone is what `/etc/timezone` says: a zone name (`kernel/clock.c` then asks this table, so daylight
saving applies to the wall clock, alarms and cron) or a fixed offset. It is read again when the `time.zone`
setting changes and once a minute by init. A program reads the table with `meokit::settings::time_zone_table` (the call `C3_tz_table`: every program may,
sandboxed or not, and it is read only; `tools/tz-sandbox-test.py` checks it), and the
system zone is the `time.zone` setting, a zone name or a fixed offset ([time.md](../system/time.md)).

## The `tz` command

```
tz <Zone/Name> [utc-seconds]
```

prints the local time in a zone, now or at the given UTC instant (seconds since 1970), through the C reader
and the built-in table:

```
root@meoos:~# tz Europe/Berlin 1782900000
Wed 2026-07-01 12:00:00 CEST (UTC+02:00, daylight saving)
root@meoos:~# tz Mars/Olympus
tz: unknown time zone 'Mars/Olympus' (tzdata 2026f)
```

It does not read or change the system's own zone. Without the second argument it needs the clock to be set.

## Tests

`tools/tz-test.py` (host, about 20 seconds) builds the table and then:

1. reads it back with a third, independent reader and compares **every history record, change by change**
   (time, offset, abbreviation, daylight-saving flag) with what Python's `zoneinfo` gives for that zone, found
   by sampling zoneinfo every 12 hours over 2000..2040 and bisecting to the second;
2. writes about 135,000 expected results from zoneinfo, for every one of the 514 names: UTC to local around
   every change and at random instants; local to UTC on both sides of every change and inside every gap
   (13,828 cases) and overlap (14,183 cases); plus cases written by hand, names that must not be found, the
   city list and city searches;
3. runs them through the C reader, built with the address and undefined-behaviour sanitizers, and the Rust
   reader, built with overflow checks. Both also get every truncation of the table (all must be refused) and
   3000 tables with random damage (those that still open must be safe to query).

`tools/tz-test.py --links all` (or `none`) tests the other link sets the same way; all three pass.

It needs `cc`, `rustc` and a host zoneinfo of the same tzdata release as the table; otherwise it says so and
stops.

`tools/tz-boot-test.py <build dir>` checks the table inside a built image: one headless ARM64 boot on a fresh
disk, then `tz` for `Asia/Ho_Chi_Minh`, `Europe/Berlin` and `America/New_York` in summer and winter,
`Asia/Kathmandu`, a kept link, an unknown name, a legacy link and bad arguments, each against a fixed answer.
A few seconds; `TZ_TEST_PORT` picks the forwarded host ports (default 54310 and 54311).

Not tested: the amd64 image (its `tz_data.S` assembles, the image was not built or booted with it).

## The app

Clock is a program of its own like the other system apps (`rust/c3apps/src/bin/clock.rs`), in the Start menu. One instance runs for each user. The window is 320 x 420 with its title bar; four tabs.

### Tabs

- **World**: the local time in large digits, below it the date and the chosen city of the system's zone (the
  offset, "UTC+7", when the settings name a zone the system does not go by at the moment); then up to 24
  cities with day label (`Yesterday`, `Tomorrow`), offset from local time (`+2h`, `-15h`, `+5.5h`) and time;
  Add, Remove, Up, Down. Add opens the toolkit's picker over the city list of the time zone table; cities whose
  name starts with what was typed come first.
- **Alarms**: up to 15 alarms with time, label, repeat text and a switch; Add, Edit, Remove (at once, no question). New and Edit are a
  window of their own (`Ui::run_over`): hour and minute, label, seven day toggles from Monday (none chosen:
  once) and snooze of 5, 10 or 15 minutes. The status bar names the next ring, a pending snooze included, and the wait
  for it.
- **Timer**: one countdown with its end time, a progress bar, Start/Pause and Reset, three duration fields and
  the presets 1, 5, 10, 15 and 30 minutes (at most 99:59:59). The duration is fixed while it counts.
- **Stopwatch**: tenths while running, hundredths when stopped; Start/Stop, Lap, Reset; up to 99 laps, newest
  first with the running lap on top, the fastest tagged `min` and the slowest `max`.

A click on an alarm notice starts Clock with `--alarm <key>`, or hands the two words to the running instance
(`Ui::open_requested_args`): it opens on the Alarms tab with that alarm selected, or on the Timer tab for the
key `timer`. The same click stops the ringing ([alarms.md](../system/alarms.md)).

### Files

| File | Content |
|---|---|
| `apps/clock/mod.rs` | entry, arguments, the tab strip |
| `apps/clock/world.rs`, `alarms.rs`, `timer.rs`, `stopwatch.rs` | one tab each |
| `apps/clock/editor.rs` | the window of one alarm |
| `apps/clock/widgets.rs` | centred lines, list rows laid out to the design, button bars |
| `apps/clock/state.rs` | state, the data file, the system's time and offset, keeping the alarm list and the alarm table in step |
| `clock/` | no screen, no system: dates and texts, start marks, stopwatch, timer, alarm rules, the data file. Host test `tools/clock-test.sh` |

The lists are drawn by the app (`Ui::area`, `Ui::canvas`, theme tokens) because the toolkit's table has no
switch, no second dim column and no bold or colored cell.

### Time

The local time uses the offset the system itself goes by, the one the top bar and `date` show, read from
`settings::time_text` once a minute. The cities use the time zone table (`settings::time_zone_table`).

Nothing counts ticks. A running stopwatch or timer is a *mark* on the monotonic clock and the reading is
"now minus the mark". The mark is saved with the UTC time the system started, which names the boot:

| Situation when the app starts again | The mark |
|---|---|
| same boot (start times within 3 s) | is used as it is |
| another boot, clock set then and now | becomes a UTC instant: the stopwatch has run through the restart |
| clock not set when it was saved, or not set now | is dropped: the stopwatch shows what it had before that run, the timer shows as paused |

While something on screen changes on its own the app asks for the next frame: World every 250 ms, a running
timer every 200 ms, a running stopwatch every 100 ms, the Alarms tab every 5 s.

### Alarms and the timer

Both are entries of the system's alarm table (`meokit::alarm`, [alarms.md](../system/alarms.md)), so they ring while
Clock is closed. Alarms are `alarm-1` to `alarm-15`, each a `Repeat` entry (weekdays 0 = once) with title
"Alarm", the label as body, `alert` and the chosen snooze. The timer is `timer`, a `Relative` entry (the
system takes the look of the notice from the kind) with title "Timer" and the duration as body.

At start, after every change, every 5 s on the Alarms tab and every 60 s elsewhere the two lists are put in
step: an alarm that is on but missing from the table is set again, a table entry for an alarm that is off or
gone is cancelled, and a once-only alarm is switched off after its moment has passed and the table no longer
lists it. The Alarms and Timer tabs show a red line while Clock's notifications are off.

### While the screen is locked

The system fires an alarm or a timer on time whether the screen is locked or not. While it rings, the lock screen
shows it in the date's place ([login-lock.md](../ui/login-lock.md#ringing-alarms)): the title, "Alarm" or "Timer" and
not the label, with Snooze and Stop, or Stop alone for the timer. The buttons answer the pointer only, so it can
be stopped or snoozed without unlocking; Clock is not started. With several ringing, the oldest shows first. The
lock screen reads the list once a second and Clock has no part in it. This has not been tested together with
Clock: on a build from before it, the card with Stop and Snooze appeared at the unlock.

A card nobody answers for 5 minutes is taken away and reported as "Missed alarm", which shows at the unlock
(seen on that earlier build). A default build has no sound.

### Behaviour of the notices

| Case | What happens |
|---|---|
| Snooze | the card comes back after the chosen minutes; the Alarms status bar names that time; a once-only alarm stays on until answered with Stop |
| Missed (the time passed more than 60 s ago) | a short "Missed HH:MM" card, also kept in the notification list; a click opens Clock on that alarm; a once-only alarm is switched off, a repeating one stays on |
| Notifications of Clock switched off | no card and no history entry; the Alarms and Timer tabs say "Notifications are off"; the alarm is lost, not delayed |

### Data file

`<home>/.appdata/clock/clock.conf`, written whole and atomically after each change the user makes, never per
frame. Text, one `key = value` per line:

| Line | Fields, separated by `\|` |
|---|---|
| `version = 1` | |
| `tab = N` | the tab last shown, 0 to 3 |
| `city = ...` (repeats, in display order, at most 24) | IANA zone name, name shown |
| `alarm = ...` (repeats, at most 15) | id 1-15, `hh:mm`, weekday mask (bit 0 = Sunday, 0 = once), snooze minutes (5, 10, 15), `1` on or `0` off, local second it was armed for (once-only alarms, else 0), label (rest of the line, at most 40 bytes) |
| `timer = ...` | duration in seconds, `idle` / `running` / `paused` / `done`, milliseconds left at the mark or at the pause, then the mark (`mono_ms\|boot_utc`) or `-` |
| `stopwatch = ...` | milliseconds gathered before the mark, then the mark or `-` (stopped) |
| `lap = N` (repeats, oldest first, at most 99) | the stopwatch total at that lap, in milliseconds |

Reading never fails: an unknown key, a line that does not parse, a value out of range or an entry over a limit
is skipped. Cities are stored by zone name because zone ids change between table builds.

### Not done

The repeating alarm tone, a 12-hour clock, and the amd64 build.
