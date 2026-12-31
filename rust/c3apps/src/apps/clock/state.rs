//! The app's state: what the data file holds, what the tabs keep while the window is open, the system's time,
//! and the housekeeping between Clock's alarm list and the system's alarm table.

use super::alarms::AlarmsUi;
use super::timer::TimerUi;
use super::world::WorldUi;
use crate::alarm::{self, Alarm, Kind};
use crate::clock::alarms::{id_of_key, AlarmItem};
use crate::clock::mark::Now;
use crate::clock::store::{self, Data};
use crate::clock::timefmt;
use crate::tz::Table;
use crate::zonepick;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::{fs, sandbox, settings, sys};

pub const TAB_WORLD: usize = 0;
pub const TAB_ALARMS: usize = 1;
pub const TAB_TIMER: usize = 2;
pub const TAB_STOPWATCH: usize = 3;
/// The key of the timer's entry in the alarm table.
pub const TIMER_KEY: &str = "timer";
/// Milliseconds between two looks at the alarm table: while the Alarms tab shows, and otherwise.
pub const SYNC_SHOWN_MS: u32 = 5_000;
const SYNC_HIDDEN_MS: u32 = 60_000;

/// The system's zone as its settings name it.
#[derive(Default)]
pub struct Zone {
    pub zone: String,
    pub city: String,
    /// `settings::version` when it was read.
    version: Option<u32>,
}

pub struct App {
    pub data: Data,
    /// The system's time zone table; empty if it cannot be had.
    pub table: Vec<u8>,
    pub zone: Zone,
    /// The two clocks, read at the start of the frame.
    pub now: Now,
    /// The system's offset from UTC, and when it was read.
    pub offset: i32,
    offset_minute: u32,
    offset_version: Option<u32>,
    next_sync_ms: Option<u32>,
    /// The end of the earliest pending snooze (UTC seconds), as the alarm table last reported it.
    pub snooze_end: Option<u64>,
    pub world: WorldUi,
    pub alarms: AlarmsUi,
    pub timer: TimerUi,
}

fn read_clocks() -> Now {
    let utc = settings::now_utc();
    Now {
        mono_ms: sys::now_ms(),
        utc: (utc != 0).then_some(utc),
    }
}

/// Clock's folder in the user's home. A system app is not sandboxed, so it names the folder itself.
fn data_folder() -> String {
    format!("{}/.appdata/clock", sandbox::home_dir().trim_end_matches('/'))
}

fn data_file() -> String {
    format!("{}/clock.conf", data_folder())
}

/// The entry of the system's alarm table for one of Clock's alarms.
fn table_entry(a: &AlarmItem) -> Alarm {
    Alarm {
        key: a.key(),
        kind: Kind::Repeat {
            weekdays: a.weekdays,
            hour: a.hour,
            minute: a.minute,
        },
        title: "Alarm".into(),
        body: a.label.clone(),
        alert: true,
        snooze_min: a.snooze_min,
    }
}

impl App {
    /// Read the data file (a missing or damaged one gives an empty Clock) and put the marks in order.
    pub fn load() -> App {
        let now = read_clocks();
        let mut data = store::parse(&fs::read_to_string(&data_file()).unwrap_or_default());
        data.stopwatch.restore(&now);
        data.timer.restore(&now);
        let timer = TimerUi::new(data.timer.duration_s);
        App {
            data,
            table: settings::time_zone_table().unwrap_or_default(),
            zone: Zone::default(),
            now,
            offset: 0,
            offset_minute: u32::MAX,
            offset_version: None,
            next_sync_ms: None,
            snooze_end: None,
            world: WorldUi::default(),
            alarms: AlarmsUi::default(),
            timer,
        }
    }

    /// Write the data file. Called after every change the user makes, never per frame.
    pub fn save(&self) {
        let folder = data_folder();
        if let Some((parent, _)) = folder.rsplit_once('/') {
            let _ = fs::create_dir(parent); // fails when it exists, which is fine
        }
        let _ = fs::create_dir(&folder);
        let path = data_file();
        if fs::save(&path, store::format(&self.data).as_bytes()).is_err() {
            sys::print(&format!("clock: could not save {}\n", path));
        }
    }

    /// The system's offset from UTC now, in seconds: the kernel's own answer, the one the bar and `date`
    /// show. Read again when the minute changes.
    fn read_offset(&mut self) {
        let Some(utc) = self.now.utc else { return };
        if self.offset_minute == utc / 60 && self.zone.version == self.offset_version {
            return;
        }
        if let Some(offset) = settings::time_text().and_then(|t| timefmt::system_offset(&t, utc)) {
            self.offset = offset;
            self.offset_minute = utc / 60;
            self.offset_version = self.zone.version;
        }
    }

    /// What the World tab calls the system's zone: the chosen city, unless the settings name a zone that is
    /// not the one the system goes by at the moment; then the offset.
    pub fn zone_label(&self, table: Option<&Table>) -> String {
        let utc = self.now.utc.unwrap_or(0);
        match table {
            Some(t) if zonepick::utc_offset(Some(t), &self.zone.zone, utc) == self.offset => {
                zonepick::row_label(t, &self.zone.zone, &self.zone.city, utc)
            }
            _ => zonepick::offset_label(self.offset),
        }
    }

    /// Seconds on the local clock, when the clock is set.
    pub fn local_now(&self) -> Option<i64> {
        self.now.utc.map(|utc| utc as i64 + self.offset as i64)
    }

    /// Once per frame: read the clocks and the zone, end a timer that ran out, look at the alarm table from
    /// time to time.
    pub fn tick(&mut self) {
        self.now = read_clocks();
        let version = Some(settings::version());
        if self.zone.version != version {
            self.zone = Zone {
                zone: settings::get_string("time.zone").unwrap_or_default(),
                city: settings::get_string("time.city").unwrap_or_default(),
                version,
            };
        }
        self.read_offset();
        if self.data.timer.tick(&self.now) {
            self.save();
        }
        // the monotonic clock wraps: "due" is "not more than half its range before the time set"
        if self
            .next_sync_ms
            .map_or(true, |at| self.now.mono_ms.wrapping_sub(at) < u32::MAX / 2)
        {
            self.sync_alarms();
        }
    }

    /// Open on what an alarm notice was about: `--alarm alarm-3` or `--alarm timer`.
    pub fn open_alarm(&mut self, key: &str) {
        if key == TIMER_KEY {
            self.data.tab = TAB_TIMER;
        } else if let Some(id) = id_of_key(key) {
            self.data.tab = TAB_ALARMS;
            self.alarms.selected = self.data.alarms.iter().position(|a| a.id == id);
        }
    }

    /// Put one alarm into the system's table, or take it out, after the user changed it.
    pub fn apply_alarm(&mut self, index: usize) {
        let Some(a) = self.data.alarms.get(index) else { return };
        let done = if a.enabled {
            alarm::set(&table_entry(a))
        } else {
            alarm::cancel(&a.key())
        };
        if let Err(e) = done {
            if a.enabled || e != alarm::Error::NotFound {
                sys::print(&format!("clock: {}: {:?}\n", a.key(), e));
            }
        }
        self.save();
        self.sync_alarms();
    }

    /// Make the system's table and Clock's list agree.
    ///
    /// - a once-only alarm whose moment has passed is switched off in the list (the table has dropped it);
    /// - an alarm that is on but not in the table is put there (the table lost it);
    /// - a table entry for an alarm that is off or gone is removed.
    pub fn sync_alarms(&mut self) {
        let period = if self.data.tab == TAB_ALARMS {
            SYNC_SHOWN_MS
        } else {
            SYNC_HIDDEN_MS
        };
        self.next_sync_ms = Some(self.now.mono_ms.wrapping_add(period));
        let Ok(listed) = alarm::list() else { return };
        self.snooze_end = listed
            .iter()
            .filter(|l| l.state == alarm::State::Snoozed && id_of_key(&l.alarm.key).is_some())
            .filter(|l| self.data.alarms.iter().any(|a| a.enabled && a.key() == l.alarm.key))
            .filter_map(|l| l.next_utc)
            .min();
        let mut changed = false;
        if let Some(local) = self.local_now() {
            for a in self.data.alarms.iter_mut().filter(|a| a.spent(local)) {
                // still listed means ringing or snoozed: leave it on until the user has answered
                if !listed.iter().any(|l| l.alarm.key == a.key()) {
                    a.enabled = false;
                    changed = true;
                }
            }
        }
        for a in self.data.alarms.iter().filter(|a| a.enabled) {
            if !listed.iter().any(|l| l.alarm.key == a.key()) {
                let _ = alarm::set(&table_entry(a));
            }
        }
        for l in &listed {
            if let Some(id) = id_of_key(&l.alarm.key) {
                if !self.data.alarms.iter().any(|a| a.id == id && a.enabled) {
                    let _ = alarm::cancel(&l.alarm.key);
                }
            }
        }
        if changed {
            self.save();
        }
    }
}
