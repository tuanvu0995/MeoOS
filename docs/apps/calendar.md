# Calendar

The Calendar app (`calendar`) shows month, week and day views over calendars kept as iCalendar files, with an
event window, repeating events, reminders through the system's alarm table ([alarms.md](../system/alarms.md)), and
import and export. Its logic is the library `calcore`, which is tested on the host.

## What is where

```
rust/calcore/                     the logic: no_std + alloc, no dependencies, no OS or toolkit calls
  src/date.rs                     civil date math
  src/event.rs                    data model: Calendar, Event, Rule, Alarm, Time
  src/ical.rs                     .ics reader
  src/ical_value.rs               values of .ics lines: times, durations, rules, text (private)
  src/ical_write.rs               .ics writer
  src/recur.rs                    expanding repeating events
  src/edit.rs                     changing and deleting events and series
  src/import.rs                   taking in a file: update by UID, cancellations, fields for a new event
  src/reminder.rs                 the coming reminders and their alarm keys
  src/layout.rs                   where events go in a month row and a day column
  src/text.rs                     the words for dates, times and rules; reading typed dates
  src/conf.rs                     the settings file
  tests/                          host tests
rust/c3apps/src/bin/calendar/     the app, a folder app (app-layout.md)
  main.rs                         window, toolbar, keys, status bar, what an action does
  menus.rs                        the File, Edit and View menus (top bar)
  state.rs                        the calendars and their files, the range on screen, every change
  system.rs                       clock, time zone and alarm table
  month.rs  week.rs  side.rs      month view; week and day views; sidebar and detail pane
  editor.rs  dialogs.rs           the event window; questions and the context menu
  package.conf  icon.png          name, version and icon
  system                          marks it as a system app
tools/calendar-test.py            test on a running system
```

```mermaid
flowchart LR
    subgraph app["bin/calendar"]
        views["month.rs, week.rs, side.rs"] -->|Action| mod["main.rs: App::act"]
        mod --> editor["editor.rs: Form"]
        mod --> dialogs["dialogs.rs: Modal"]
        editor -->|Draft| state["state.rs: State"]
        dialogs --> state
        state --> system["system.rs: Clock, sync_alarms"]
    end
    state --> calcore["calcore: ical, ical_write, edit, recur"]
    system --> reminder["calcore::reminder::upcoming"]
    state -->|fs::save| files[(".ics files, calendar.conf")]
    system --> alarm["meokit::alarm"]
    system --> tz["meokit::tz, zonepick"]
```

## Using it

Calendar starts from All apps or the Apps window. One instance runs.

It is one of the system apps that are updated on their own ([app-kernel-split.md](../system/app-kernel-split.md)): its
version is in `rust/c3apps/updatable.conf` and in its `package.conf`, and both are raised together.

* **Month** shows five or six weeks from Monday; a day has up to three lines, then `+N more`, which opens the
  day. **Week** and **Day** show an "all day" row over a grid of the 24 hours, opened at 07:00. **Day** has a
  pane with the selected event and the buttons Edit, Duplicate and Delete.
* A click selects a day or an event; a double click on empty space makes an event there, on an event opens it.
  A right click on a view offers New event, Go to today and Paste.
* The sidebar has a small month (a mark under each day with events), the list of calendars (click: show or
  hide; right click: export or delete).
* Everything that takes a click shows it: the hover fill under the pointer and the line fill while the button is
  held (days, half hours, events, day names, `+N more`, the small month and its arrows, the calendar rows). A
  solid block (an all-day bar, an event of the week and day views, today in the small month) takes its own
  colour mixed with white instead, 15 % under the pointer and 30 % held down, in both themes; its text does not
  change. Today in the week's day names does not change. In the week view the small month marks the week with
  the hover fill, so a day of that week takes the line fill under the pointer.
* Menus: **File** (New event `Ctrl+N`, Import `Ctrl+O`, Export; the system adds Close), **Edit** (Edit event,
  Duplicate `Ctrl+D`, Delete, Copy, Paste; dimmed while they have nothing to act on) and **View** (Day, Week,
  Month, Today, Previous, Next).
* Keys: `T` today, `D` `W` `M` the views, `Left` `Right` back and on, `Ctrl+N` new event, `Enter` edit, `Delete`
  delete, `Esc` unselect or close, `Ctrl+C` copy the selected event, `Ctrl+V` paste it on the day in view.
  A pasted copy does not repeat.
* A change to or deletion of one occurrence of a repeating event asks: All events, This and later, or Only
  this (the one `Enter` takes).

Log out, shut down and restart wait while the event window holds a change that was not saved.

The window opens 918 x 534, or as large as the screen allows, and can be made as small as 560 x 380. Below a
width of 720, the day view leaves out the sidebar while its pane shows an event. The event window keeps its
size and is as high as its rows.

## Import and export

A calendar comes in from **File > Import** (the system's file chooser), from `.ics` files dragged onto the
window, with the app's arguments, or from another app. All of them go through one function, `App::hand_off(verb, data, name)`
in `main.rs`, which takes the content of a file, at most 2 MB (`MAX_FILE_BYTES`):

| Verb | What happens | Arguments that use it |
|---|---|---|
| `open` | the file is taken in (below) and, when it is about one event or series, that event is shown and selected | `calendar <file.ics>` (also File > Import and a drop) |
| `add` | the event window opens, filled with the title, place, notes and times of the file's first event; without a `DTSTART` it starts at the next whole hour of today. Nothing is stored before **Save**. A cancellation, or a file with a stored `UID`, is handled as by `open` | `calendar --add <file.ics>` |

Another app hands over `text/calendar` with either verb ([handoff.md](handoff.md)); `package.conf` declares both.
Calendar takes the item at its start or when the system says that one waits, and holds it while a question or the
event window is open. The content is data or a read-only descriptor and has no file name, so a new calendar is
named after its `X-WR-CALNAME`, else "Imported".

### Taking a file in

Events are matched by `UID` and `RECURRENCE-ID` (`calcore::import`):

* An event whose `UID` is stored is updated in the calendar that holds it, without a question.
* The other events need a calendar, and Calendar asks which one. One event (with the changed occurrences of
  it) is offered as **Add "title"?**, with the calendar an event was last put into preselected, else Personal.
  A file of several events asks **Import**, with a new calendar preselected (named after the file's
  `X-WR-CALNAME`, else the file); a file without events asks the same.
* A stored event is replaced only by one that is not older: a higher `SEQUENCE` (absent counts as 0), or the
  same `SEQUENCE` with a `DTSTAMP` that is not earlier. So a file taken in twice adds nothing, an old
  invitation does not undo a newer one, and it does not undo a change made in Calendar, which gets a new
  `DTSTAMP`.
* The replacing event is stored as the file has it, `ATTENDEE`, `ORGANIZER` and unknown lines included (an
  answer to an invitation arrives this way, as the `PARTSTAT` of its `ATTENDEE` line). One thing stays from
  the stored event: its reminders, when the new one has none.
* An event without a `UID` is added unless the same event is there.

The status bar says for a few seconds what was done.

A file with `METHOD:CANCEL` adds nothing. If it names something that is stored, Calendar asks **Remove this
event?** with **Keep** and **Remove** (Keep has the focus, and Enter and Escape never remove). Without a `RECURRENCE-ID` the whole series goes; with one, only that
occurrence (as an `EXDATE`, or by removing the replaced occurrence). A cancellation with a lower `SEQUENCE`
than the stored event is ignored. A removed event is not remembered: a later file that still has it adds it
again, after the question.

Export asks which calendar, then where to save it.

`.ics` files can be dragged onto the window (`accept_files`): a drop is possible only when every dragged item
ends in `.ics`, and the files are taken in one after the other, each with its question if it has one. Nothing
is taken while a question or the event window is open, nor before the window has shown its first picture
(the event window of `--add` or of a hand-off would leave it blank). After the drop the window comes forward with the
keyboard ([gui.md](../graphics/gui.md)).

## Files

Under `<home>/.appdata/calendar/`:

| Path | Content |
|---|---|
| `calendar.conf` | one `calendar = file, colour, shown\|hidden, name` line per calendar, `view = day\|week\|month`, and `last = file` |
| `calendars/<name>.ics` | one calendar each |

A first start has Personal (blue), Work (teal), Family (yellow) and Holidays (green); a file is made when its
calendar first gets an event. Every change writes the whole file of that calendar: a temporary file renamed
over the old one (`fs::save`). A file that cannot be read is shown in red in the list and is never written
over. Deleting a calendar moves its file to the Trash. There is no way to make an empty calendar, rename one
or change its colour in the app: a new calendar comes from Import.

```mermaid
sequenceDiagram
    participant U as user
    participant E as editor.rs
    participant S as state.rs
    participant C as calcore
    participant D as disk
    U->>E: Save
    E->>S: save_event(target, scope, Draft, calendar)
    S->>C: edit::apply on a copy of the calendar
    S->>C: ical_write::write
    S->>D: fs::save (temporary file, rename)
    S->>S: keep the copy, sync_alarms
```

## Reminders on the system

An event has at most one reminder in the app's window. `system::sync_alarms` puts the 16 coming reminders of
all calendars, hidden ones included, into the alarm table as wall-clock alarms, so they arrive while Calendar
is closed. It runs after every change, when the clock is first set and every 15 minutes while the app runs.
An alarm has the key `calcore::reminder::alarm_key` (a hash of the event's UID and the occurrence's start),
the event's title, and the body `<title>, <time>`. A click on the notice starts the app with
`--alarm <key>`, which opens that day with the event selected.

**Limit:** after the 16 entries have fired, later reminders are set only when Calendar is opened again.

## Time zones

The clock and the zone are the system's (`time.zone`, [time.md](../system/time.md)); the status bar shows the offset in
force, or `Clock not set`, and then no reminder is set. Named zones inside files are not converted (below).

## Running the tests

```sh
cd rust/calcore
cargo test                    # no QEMU
cargo clippy --all-targets    # no warnings
cargo build --release --target aarch64-unknown-none-softfloat    # proves it builds without std for MeoOS
```

### Testing on the system

```sh
make SOC=qemu-virt BUILD=build-<name>
python3 tools/calendar-test.py build-<name>
```

It boots on a fresh disk, writes a sample calendar, sets the clock to 24 December 2026, drives the app with
injected keys and clicks and checks the calendar files after each change. Screenshots, light and dark, large
and small, go to `build-<name>/calendar-test/`. It does not check that a reminder's notice appears.

`tests/run.sh 46_calendar` checks the hover and pressed fills by the colour of the screen, and `.ics` files
dragged from Files: one that fits, one that does not, and two at once.
`tests/run.sh calendar` also runs the case of `46_handoff.py` in which a package hands events to Calendar.

## Dates (`date.rs`)

Proleptic Gregorian calendar in integers. A day number counts days from 1970-01-01; a time is seconds from
1970-01-01 00:00:00 with 86,400 s per day, the unit of `time_now()` ([time.md](../system/time.md)).
`Date` holds years 1 to 9999 so that a foreign file keeps its dates; the app will show 1970 to 2099
(`VIEW_YEARS`). The week starts on Monday (`Weekday::Mon` = 0). `add_months` keeps the day of the month and
falls back to the last day of a shorter month. Functions never panic: values outside the range are held at
the first or last date.

## Data model (`event.rs`)

A `Calendar` is the content of one `.ics` file: `events`, the calendar's own property lines (`props`), every
line of components the library does not interpret (`other`), and the list of time-zone names (`tzids`).

An `Event` has `uid`, `summary`, `location`, `description`, `stamp`, `start`, `end`, `rule`, and `more`: one
pointer to the fields most events leave empty (`duration`, `recurrence_id`, `exdates`, `alarms`, kept `lines`,
kept `params`). An `Event` value is 152 bytes on a 64-bit machine.

A `Time` is a date-time plus a `Zone`:

| Zone | In the file | Meaning |
|---|---|---|
| `Date` | `DTSTART;VALUE=DATE:20261224` | a whole day |
| `Floating` | `DTSTART:20261224T093000` | wall-clock time wherever the reader is |
| `Utc` | `DTSTART:20261224T093000Z` | UTC; shown moved by the system's UTC offset |
| `Tzid(n)` | `DTSTART;TZID=Europe/Paris:20261224T093000` | wall-clock time in zone `tzids[n]` |

**Named time zones are not converted.** MeoOS has one fixed UTC offset and no zone database
([time.md](../system/time.md)), so a `Tzid` time is shown as written, like a floating time, and written back with its
`TZID`. Converting them is **Planned** and needs no change to the stored data.

## File format: the iCalendar subset

Files are iCalendar, RFC 5545. The reader interprets the lines in the table and keeps every other line as text.

| Line | Read as | Notes |
|---|---|---|
| `BEGIN/END:VCALENDAR` | the calendar | several in one file are merged; the properties of the first are kept |
| `BEGIN/END:VEVENT` | an event | without a usable `DTSTART` the whole event is kept as text and not shown |
| `UID` | `uid` | |
| `DTSTAMP` | `stamp` | |
| `DTSTART`, `DTEND` | `start`, `end` | the four forms above; `DTEND` of a whole-day event is the day after its last day |
| `DURATION` | `more.duration` | used when there is no `DTEND`; `P1W`, `P1D`, `PT1H30M` ... |
| `SUMMARY`, `LOCATION`, `DESCRIPTION` | text | escapes `\n` `\,` `\;` `\\` are removed on reading and added on writing |
| `RRULE` | `rule` | parts `FREQ` (`DAILY`, `WEEKLY`, `MONTHLY`, `YEARLY`), `INTERVAL`, `COUNT`, `UNTIL`, `BYDAY` (with ordinals: `1FR`, `-1SU`), `BYMONTHDAY`, `BYMONTH`, `WKST` |
| `EXDATE` | `more.exdates` | several values per line and several lines |
| `RECURRENCE-ID` | `more.recurrence_id` | the event replaces that occurrence of the event with the same `UID` |
| `BEGIN/END:VALARM` | `more.alarms` | only `ACTION:DISPLAY` with a `TRIGGER` relative to the start (`-PT15M`); its `DESCRIPTION` is the text |

Kept as text and written back unchanged:

* every other property (`ATTENDEE`, `ORGANIZER`, `STATUS`, `SEQUENCE`, `CATEGORIES`, `RDATE`, `X-...` ...);
* every other component (`VTIMEZONE`, `VTODO`, `VJOURNAL`, `VFREEBUSY`, anything nested);
* alarms of other kinds (`AUDIO`, `EMAIL`), alarms with a trigger relative to the end or at a fixed time;
* a `RRULE` with any other part (`BYSETPOS`, `BYWEEKNO`, `BYYEARDAY`, `BYHOUR`, `FREQ=HOURLY` ...) or a
  malformed one: the event is then shown on its start only, and `Event::has_foreign_rule()` is true;
* a second copy of a property that may appear once, and any value that cannot be read;
* parameters the library does not interpret on the lines it does (`SUMMARY;LANGUAGE=de`,
  `RECURRENCE-ID;RANGE=THISANDFUTURE`): they are written back on the same property.

`RDATE` is kept but **not expanded**: extra dates of a series are not shown.

### Reading

* Lines may end in CR LF or LF; folded lines are joined before UTF-8 is checked, so a fold inside a character
  is accepted; a byte-order mark is skipped. Property and parameter names are compared without case.
* The reader refuses a file only when it is larger than 2 MB (`MAX_FILE_BYTES`), is not UTF-8, or has no
  `BEGIN:VCALENDAR`; `ical::Error::message()` gives the text to show. Anything else is read: lines that make
  no sense are kept as text, `END` lines that close nothing are dropped, and components left open by a file
  that was cut off are closed.
* Memory is bounded by the file: about twice its size at most. The event list is allocated once.

### Writing

`ical_write::write` produces CR LF lines folded at 75 bytes between characters. Order: `VERSION` and
`PRODID` (added when missing: `-//MeoOS//Calendar//EN`), the calendar's property lines, the kept components,
then the events. Inside an event: `UID`, `DTSTAMP`, `DTSTART`, `DTEND` or `DURATION`, `RRULE`, `EXDATE` (one
line per date), `RECURRENCE-ID`, `SUMMARY`, `LOCATION`, `DESCRIPTION`, the kept lines, the display alarms.

What a round trip changes, and nothing else: the order of lines, the place of folds, empty text fields
(not written), several `EXDATE` values on one line (written one per line), the spelling of a trigger
(`-P0DT0H10M0S` becomes `-PT10M`), and a display alarm without `DESCRIPTION` (written with the event's
title, because the format requires one). Reading the written file and writing it again gives the same
bytes; the tests check this on a sample of another program's output and on 4,000 randomly damaged files.

## Repeating events (`recur.rs`)

`Series::new(&events, utc_offset)` prepares a list of events; `occurrences(from, to, limit, &mut out)` appends
every occurrence that overlaps the range, sorted; `next(index, after)` gives the next occurrence of one
event; `instances(...)` expands one rule. Times are seconds on the local wall clock.

* A rule is expanded on the clock `DTSTART` is written on, so every occurrence keeps the start's time of
  day. UTC events are then moved by `utc_offset` (seconds east of UTC, from the system's time zone).
* The start is always the first occurrence and counts towards `COUNT`, also when the rule itself would not
  select it, and also when `UNTIL` lies before it: an event is never hidden by its own rule.
* `UNTIL` is inclusive. A date-only `UNTIL` includes its whole day; a UTC `UNTIL` on an event written in
  wall-clock time is moved by `utc_offset` first.
* Days that do not exist are skipped (the 31st in a 30-day month, February 29).
* `EXDATE` removes an occurrence; a date-only `EXDATE` removes the occurrence of that day. Removed and
  replaced occurrences still count towards `COUNT`.
* An event with `RECURRENCE-ID` replaces the occurrence of the same `UID` that starts at that moment and is
  itself shown at its own start. `RANGE=THISANDFUTURE` is kept in the file but **not applied**.
* `Occurrence::original` is the start the rule gave an occurrence, on the event's own clock: the value for an
  `EXDATE` or `RECURRENCE-ID` when one occurrence is deleted or changed.
* Without `COUNT` the expansion starts one period before the range, so a view of one month costs the same
  for an event that began in 1990. With `COUNT` it must count from the start.
* Nothing repeats at or after 2100-01-01 (`HORIZON`), and one expansion looks at 200,000 periods at most
  (`MAX_STEPS`), so a rule that never matches cannot hang the app.

The tests run the examples of RFC 5545 section 3.8.5.3 that fall inside the subset (33 rules, listed in
`tests/recur.rs` with the dates the RFC gives): daily, weekly with `WKST`, monthly by weekday and by day of
the month, yearly by month, the 20th Monday of the year, Friday the 13th, U.S. election day, and the
February 30 example. The seven examples that use `BYYEARDAY`, `BYWEEKNO`, `BYSETPOS`, `BYHOUR`/`BYMINUTE` or
`FREQ=HOURLY`/`MINUTELY` are tested to show the start only and to keep their rule.

## Reminders (`reminder.rs`)

`upcoming(&events, after, utc_offset, max)` returns the next `max` moments (UTC seconds) after `after` at
which a display alarm is due, earliest first, with the event and the occurrence each announces. Removed and
replaced occurrences are honoured. `alarm_key` names an occurrence's entry in the alarm table and
`parse_alarm_key` reads the name back.

## Limits

| Limit | Value | Where |
|---|---|---|
| File size | 2 MB | `MAX_FILE_BYTES`; a larger file is refused |
| Calendars | 8 | `MAX_CALENDARS`; an import into a ninth is refused |
| Reminders in the alarm table | 16 | `system::ALARMS`, the system's limit per app |
| Occurrences of one calendar in a view | 3,000 | `state::MAX_SHOWN`; further ones are not drawn, and nothing says so |
| Years | 1 to 9999 stored, 1970 to 2099 shown | `date.rs` |
| Last repeat | before 2100-01-01 | `recur::HORIZON` |
| Periods per expansion | 200,000 | `recur::MAX_STEPS` |
| Entries in one `BYDAY`/`BYMONTHDAY`/`BYMONTH` list | 64 | longer: the rule is kept as text |
| Time-zone names per file | 256 | further ones: the line is kept as text |
| Reminder trigger | within about 68 years of the start | larger: the alarm is kept as text |

## Measurements

Host only (an ARM64 desktop CPU, release build), on a generated calendar of 5,000 events (1.0 MB file, one
event in ten repeating, one in five with a reminder).

| What | Result |
|---|---|
| Read the file | 4 to 8 ms |
| Memory held after reading (also the peak while reading) | 1.3 MB |
| Write the file | 5 ms |
| Occurrences of a six-week month grid | 0.5 ms (2,853 occurrences) |
| The coming reminders | under 1 ms |

On the system (QEMU ARM64 with HVF, so faster than small hardware), with a 571 KB calendar of 5,120 events:

| What | Result |
|---|---|
| Program in the system image | 369 KB |
| Start to window | under 0.1 s |
| Memory of the process (Task Manager) | 5.7 MB |
| Save a new event (the whole file is written) | under 0.1 s |

## Not implemented

* Conversion between named time zones; a time-zone choice per event.
* Dragging events, search, more than one reminder per event, snooze.
* Creating, renaming or recolouring a calendar in the app.
* The month popup of the bar's clock.
* Opening an `.ics` file from Files.
