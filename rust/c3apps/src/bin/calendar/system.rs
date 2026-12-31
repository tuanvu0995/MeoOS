//! Everything Calendar asks of the system about time: the clock, the time zone and the alarm table. One file,
//! so that a change of where these live is a change of this file only.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3apps::zonepick;
use calcore::date::{DateTime, DAY};
use calcore::event::Event;
use calcore::reminder::{alarm_key, upcoming};
use calcore::text;
use meokit::{alarm, random, settings, sys, tz};

/// Places in the system's alarm table that one app has.
const ALARMS: usize = 16;

/// The clock and the zone as last read.
#[derive(Default)]
pub struct Clock {
    /// Seconds since 1970 UTC; 0 while the clock is not set.
    pub utc: i64,
    /// The offset of local time from UTC now, in seconds.
    pub offset: i32,
    zone: String,
    table: Vec<u8>,
    version: Option<u32>,
    minute: i64,
}

impl Clock {
    pub fn new() -> Clock {
        let mut c = Clock { table: settings::time_zone_table().unwrap_or_default(), minute: -1, ..Clock::default() };
        c.read();
        c
    }

    /// Reads the clock; the zone and the offset again when the minute or the settings changed. True when the
    /// offset changed.
    pub fn read(&mut self) -> bool {
        self.utc = settings::now_utc() as i64;
        let version = Some(settings::version());
        if version != self.version {
            self.zone = settings::get_string("time.zone").unwrap_or_default();
        } else if self.minute == self.utc / 60 {
            return false;
        }
        (self.version, self.minute) = (version, self.utc / 60);
        let old = self.offset;
        // what the system itself shows: the answer the bar and `date` give
        let shown = settings::time_text().and_then(|t| c3apps::clock::timefmt::system_offset(&t, self.utc as u32));
        self.offset = shown.unwrap_or_else(|| self.offset_at(self.utc));
        old != self.offset
    }

    /// The zone's offset at another moment (summer time), from the system's zone table.
    fn offset_at(&self, utc: i64) -> i32 {
        let table = tz::Table::new(&self.table);
        zonepick::utc_offset(table.as_ref(), &self.zone, utc.clamp(0, u32::MAX as i64) as u32)
    }

    /// Seconds on the local clock; `None` while the clock is not set.
    pub fn local(&self) -> Option<i64> {
        (self.utc > 0).then(|| self.utc + self.offset as i64)
    }
}

/// An identifier for a new event that no other calendar program will make.
pub fn new_uid(clock: &Clock) -> String {
    let r: [u8; 8] = random::bytes().unwrap_or_else(|| (sys::now_ms() as u64).to_le_bytes());
    format!("{:x}-{:016x}@meoos", clock.utc, u64::from_le_bytes(r))
}

/// Makes the system's alarm table hold the next reminders of `events`, so that they arrive while Calendar is
/// closed. Entries that are ringing or snoozed are left alone. Returns false when the table cannot be used.
pub fn sync_alarms(events: &[Event], clock: &Clock) -> bool {
    if clock.utc <= 0 {
        return true; // without a clock no reminder time means anything; asked again once it is set
    }
    let Ok(listed) = alarm::list() else { return false };
    let mut wanted: Vec<alarm::Alarm> = Vec::new();
    for r in upcoming(events, clock.utc, clock.offset, ALARMS) {
        let ev = &events[r.event];
        // the offset in force at the reminder's own time, for a change to or from summer time in between
        let drift = clock.offset_at(r.at) - clock.offset_at(clock.utc);
        let key = alarm_key(&ev.uid, r.start);
        if wanted.iter().any(|a| a.key == key) || r.at - drift as i64 <= clock.utc {
            continue;
        }
        let title = if ev.summary.is_empty() { "Event" } else { &ev.summary };
        let mut a = alarm::Alarm::new(&key, alarm::Kind::Wall { utc: (r.at - drift as i64) as u64 }, title);
        // the notice of a missed alarm shows only the body, so it names the event too
        let when = if ev.all_day() {
            text::day_short(DateTime::from_secs(r.start).date)
        } else {
            let length = ev.duration_secs();
            format!("{} - {}", text::time_of(r.start), text::time_of(r.start + length.clamp(0, DAY)))
        };
        a.body = format!("{title}, {when}");
        wanted.push(a);
    }
    let mut done = true;
    for l in &listed {
        if l.state == alarm::State::Armed && !wanted.iter().any(|a| a.key == l.alarm.key) {
            done &= alarm::cancel(&l.alarm.key).is_ok();
        }
    }
    for a in &wanted {
        let same = listed.iter().any(|l| l.alarm.key == a.key && l.alarm.kind == a.kind && a.title.starts_with(&l.alarm.title));
        if !same {
            done &= alarm::set(a).is_ok();
        }
    }
    done
}
