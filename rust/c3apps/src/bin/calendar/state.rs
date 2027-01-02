//! What the app keeps: the calendars and their files, the day and view on screen, the occurrences of the range
//! shown, and every change, which is written to disk before it counts.

use super::system::{self, Clock};
use alloc::format;
use alloc::rc::Rc;
use alloc::string::String;
use alloc::vec::Vec;
use calcore::conf::{self, Conf, Entry, View};
use calcore::date::{Date, DateTime, DAY, VIEW_YEARS};
use calcore::edit::{self, Draft, Scope};
use calcore::event::{Calendar, Event, Time, Zone};
use calcore::recur::{Occurrence, Series};
use calcore::reminder::{parse_alarm_key, uid_hash};
use calcore::import::{self, Merged};
use calcore::{ical, ical_write, MAX_CALENDARS, MAX_FILE_BYTES};
use meokit::{fs, sandbox, sys};

/// Most occurrences of one calendar that a view holds.
const MAX_SHOWN: usize = 3000;
/// Ranges of occurrences kept at once.
const CACHED_RANGES: usize = 4;
/// How often the alarm table is looked at, apart from after a change.
const ALARM_PERIOD_MS: u32 = 15 * 60 * 1000;
/// How long a message of the status bar stays.
pub const NOTICE_MS: u32 = 5000;

/// What a cached list of occurrences was made for: first and end second, and the revision of the calendars.
type Range = (i64, i64, u32);

/// One calendar: its line of the settings file and the content of its `.ics` file.
pub struct Cal {
    pub data: Calendar,
    /// The file exists but could not be read: it is never written over.
    pub locked: bool,
}

/// One occurrence on screen.
#[derive(Clone, Copy, PartialEq)]
pub struct Item {
    pub cal: usize,
    pub occ: Occurrence,
}

pub struct State {
    pub conf: Conf,
    pub cals: Vec<Cal>,
    pub clock: Clock,
    /// The day the views are about.
    pub day: Date,
    /// The user has not gone anywhere yet: a clock that is set later moves the view to today.
    follow_today: bool,
    pub selected: Option<Item>,
    /// What went wrong last, for the status bar.
    pub error: String,
    notice: Option<(String, u32)>,
    /// The last few ranges asked for (the view, the mini month), so that a frame computes none of them twice.
    cache: Vec<(Range, Rc<[Item]>)>,
    revision: u32,
    alarms_at: Option<u32>,
}

fn folder() -> String {
    format!("{}/.appdata/calendar", sandbox::home_dir().trim_end_matches('/'))
}

fn conf_path() -> String {
    format!("{}/calendar.conf", folder())
}

fn calendar_path(file: &str) -> String {
    format!("{}/calendars/{}", folder(), file)
}

fn make_folders() {
    let folder = folder();
    if let Some((parent, _)) = folder.rsplit_once('/') {
        let _ = fs::create_dir(parent); // fails when it exists, which is fine
    }
    let _ = fs::create_dir(&folder);
    let _ = fs::create_dir(&format!("{folder}/calendars"));
}

fn load(entry: &Entry) -> Cal {
    match fs::read_limited(&calendar_path(&entry.file), MAX_FILE_BYTES) {
        Ok(data) => match ical::parse(&data) {
            Ok(data) => Cal { data, locked: false },
            Err(_) => Cal { data: Calendar::default(), locked: true },
        },
        Err(e) => Cal { data: Calendar::default(), locked: e != fs::Error::NOT_FOUND },
    }
}

/// Writes a calendar's file all at once. The message of what went wrong otherwise.
fn store(entry: &Entry, data: &Calendar) -> Result<(), String> {
    let text = ical_write::write(data);
    if text.len() > MAX_FILE_BYTES {
        return Err(format!("{} is full", entry.name));
    }
    make_folders();
    fs::save(&calendar_path(&entry.file), text.as_bytes()).map_err(|e| format!("Not saved: {}", e.message()))
}

impl State {
    pub fn load() -> State {
        let conf = conf::parse(&fs::read_to_string(&conf_path()).unwrap_or_default());
        let cals: Vec<Cal> = conf.calendars.iter().map(load).collect();
        let error = match cals.iter().position(|c| c.locked) {
            Some(i) => format!("Cannot read {}", conf.calendars[i].file),
            None => String::new(),
        };
        let clock = Clock::new();
        let day = clock.local().map_or(Date { year: 2026, month: 1, day: 1 }, |t| DateTime::from_secs(t).date);
        State { conf, cals, clock, day, follow_today: true, selected: None, error, notice: None, cache: Vec::new(), revision: 1, alarms_at: None }
    }

    /// Once per frame.
    pub fn tick(&mut self) {
        let was_set = self.clock.utc > 0;
        if self.clock.read() {
            self.revision += 1;
        }
        if let (false, true, Some(today)) = (was_set, self.follow_today, self.today()) {
            self.day = today;
        }
        let now = sys::now_ms();
        if (!was_set && self.clock.utc > 0) || self.alarms_at.is_none_or(|at| now.wrapping_sub(at) >= ALARM_PERIOD_MS) {
            self.sync_alarms();
        }
    }

    fn sync_alarms(&mut self) {
        self.alarms_at = Some(sys::now_ms());
        // reminders come from every calendar, shown or not
        let mut events: Vec<Event> = Vec::new();
        for c in &self.cals {
            events.extend(c.data.events.iter().filter(|e| !e.more().alarms.is_empty() || e.more().recurrence_id.is_some()).cloned());
        }
        if !system::sync_alarms(&events, &self.clock) {
            self.error = "Reminders not set".into();
        }
    }

    /// Today, when the clock is set.
    pub fn today(&self) -> Option<Date> {
        self.clock.local().map(|t| DateTime::from_secs(t).date)
    }

    pub fn save_conf(&mut self) {
        make_folders();
        if fs::save(&conf_path(), conf::format(&self.conf).as_bytes()).is_err() {
            self.error = "Settings not saved".into();
        }
    }

    pub fn go(&mut self, day: Date) {
        self.follow_today = false;
        self.day = Date::from_days(day.to_days().clamp(
            Date { year: VIEW_YEARS.0, month: 1, day: 1 }.to_days(),
            Date { year: VIEW_YEARS.1, month: 12, day: 31 }.to_days(),
        ));
    }

    pub fn go_today(&mut self) {
        if let Some(today) = self.today() {
            self.go(today);
        }
        self.follow_today = true;
    }

    /// Previous or next month, week or day.
    pub fn step(&mut self, by: i32) {
        let day = match self.conf.view {
            View::Month => self.day.add_months(by),
            View::Week => self.day.add_days(7 * by),
            View::Day => self.day.add_days(by),
        };
        self.selected = None;
        self.go(day);
    }

    /// The calendar offered for a new event from outside: the one an event was last put into, else "Personal".
    pub fn preferred_calendar(&self) -> usize {
        let find = |file: &str| self.conf.calendars.iter().position(|c| c.file == file);
        find(&self.conf.last).or_else(|| find("personal.ics")).unwrap_or(0)
    }

    /// Remembers that an event was put into calendar `cal`.
    fn used(&mut self, cal: usize) {
        let Some(file) = self.conf.calendars.get(cal).map(|c| c.file.clone()) else { return };
        if self.conf.last != file {
            self.conf.last = file;
            self.save_conf();
        }
    }

    pub fn set_view(&mut self, view: View) {
        if self.conf.view != view {
            self.conf.view = view;
            self.save_conf();
        }
    }

    /// The occurrences of the shown calendars between the two days (the last not included), by start.
    pub fn items(&mut self, from: Date, to: Date) -> Rc<[Item]> {
        let key = (from.to_days() as i64 * DAY, to.to_days() as i64 * DAY, self.revision);
        if let Some((_, items)) = self.cache.iter().find(|(k, _)| *k == key) {
            return items.clone();
        }
        let mut items = Vec::new();
        let mut out = Vec::new();
        for (i, (entry, cal)) in self.conf.calendars.iter().zip(&self.cals).enumerate() {
            if entry.shown {
                out.clear();
                Series::new(&cal.data.events, self.clock.offset).occurrences(key.0, key.1, MAX_SHOWN, &mut out);
                items.extend(out.iter().map(|&occ| Item { cal: i, occ }));
            }
        }
        items.sort_by_key(|i: &Item| (i.occ.start, i.cal, i.occ.event));
        let items: Rc<[Item]> = items.into();
        self.cache.retain(|(k, _)| k.2 == self.revision);
        if self.cache.len() >= CACHED_RANGES {
            self.cache.remove(0);
        }
        self.cache.push((key, items.clone()));
        items
    }

    /// The event an item is an occurrence of.
    pub fn event(&self, item: &Item) -> Option<&Event> {
        self.cals.get(item.cal)?.data.events.get(item.occ.event)
    }

    /// The title an item is shown with.
    pub fn title(&self, item: &Item) -> &str {
        match self.event(item).map(|e| e.summary.as_str()) {
            Some("") | None => "(No title)",
            Some(s) => s,
        }
    }

    fn changed(&mut self) {
        self.revision += 1;
        self.selected = None;
        self.sync_alarms();
    }

    /// Applies `change` to a copy of calendar `cal`, writes it, and only then keeps it.
    fn modify(&mut self, cal: usize, change: impl FnOnce(&mut Calendar)) -> bool {
        let Some(c) = self.cals.get_mut(cal).filter(|c| !c.locked) else {
            self.error = "Calendar cannot be written".into();
            return false;
        };
        let mut data = c.data.clone();
        change(&mut data);
        match store(&self.conf.calendars[cal], &data) {
            Ok(()) => {
                c.data = data;
                self.error.clear();
                true
            }
            Err(e) => {
                self.error = e;
                false
            }
        }
    }

    pub fn delete(&mut self, item: Item, scope: Scope) {
        let offset = self.clock.offset;
        if self.modify(item.cal, |c| edit::delete(&mut c.events, item.occ.event, item.occ.original, scope, offset)) {
            self.changed();
        }
    }

    /// Saves what the editor holds into calendar `into`. `target` is the occurrence that was edited.
    pub fn save_event(&mut self, target: Option<Item>, scope: Scope, draft: &Draft, into: usize) {
        let offset = self.clock.offset;
        let uid = system::new_uid(&self.clock);
        let stamp = (self.clock.utc > 0).then(|| Time::utc(DateTime::from_secs(self.clock.utc)));
        let from = target.map_or(into, |t| t.cal);
        let at = target.map(|t| (t.occ.event, t.occ.original));
        let done = if from == into {
            self.modify(into, |c| {
                edit::apply(&mut c.events, at, scope, draft, &uid, stamp, offset);
            })
        } else {
            let second = system::new_uid(&self.clock);
            let Some(source) = self.cals.get(from).filter(|c| !c.locked) else {
                self.error = "Calendar cannot be written".into();
                return;
            };
            let mut source = source.data.clone();
            let index = edit::apply(&mut source.events, at, scope, draft, &uid, stamp, offset);
            edit::make_standalone(&mut source.events, index, &second);
            let moved = edit::take_with_uid(&mut source.events, index);
            // the new place first: a failure in between leaves the event twice, never nowhere
            self.modify(into, |c| edit::move_into(c, moved, &source)) && self.modify(from, |c| *c = source)
        };
        if done {
            self.used(into);
            self.go(draft.start.at.date);
        }
        self.changed();
    }

    pub fn toggle_shown(&mut self, cal: usize) {
        if let Some(e) = self.conf.calendars.get_mut(cal) {
            e.shown = !e.shown;
            self.revision += 1;
            self.selected = None;
            self.save_conf();
        }
    }

    fn contents(&self) -> Vec<&Calendar> {
        self.cals.iter().map(|c| &c.data).collect()
    }

    /// True when a calendar already holds an event of `file`.
    pub fn holds_one_of(&self, file: &Calendar) -> bool {
        file.events.iter().any(|e| import::home(&self.contents(), &e.uid).is_some())
    }

    /// True when taking in `file` needs the user to choose a calendar: it has events that are stored nowhere,
    /// or no events at all.
    pub fn needs_calendar(&self, file: &Calendar) -> bool {
        file.events.is_empty() || file.events.iter().any(|e| import::home(&self.contents(), &e.uid).is_none())
    }

    /// Takes in `file` (docs/apps/calendar.md, "Import and export"). Stored events are updated where they are; the
    /// others go into calendar `into`, or into a new one named after the file, else `name`.
    pub fn import(&mut self, file: Calendar, into: Option<usize>, name: &str) -> Result<Merged, String> {
        let wants_calendar = self.needs_calendar(&file);
        let mut parts = import::split_up(&self.contents(), file);
        let mut done = Merged::default();
        for (cal, part) in core::mem::take(&mut parts.known) {
            self.merge_into(cal, part, &mut done)?;
        }
        if !wants_calendar {
            return Ok(done);
        }
        if let Some(cal) = into {
            self.merge_into(cal, parts.new, &mut done)?;
            self.used(cal);
            return Ok(done);
        }
        if self.conf.calendars.len() >= MAX_CALENDARS {
            return Err(format!("{MAX_CALENDARS} calendars at most"));
        }
        let stem = name.rsplit_once('.').map_or(name, |(s, _)| s);
        let title: String = parts.new.prop("X-WR-CALNAME").unwrap_or(stem).chars().filter(|c| !c.is_control()).take(24).collect();
        let title = if title.trim().is_empty() { String::from("Imported") } else { title };
        let color = (0..5).find(|c| !self.conf.calendars.iter().any(|e| e.color == *c)).unwrap_or(4);
        let entry = Entry { file: conf::file_for(&title, &self.conf.calendars), color, shown: true, name: title };
        self.conf.calendars.push(entry);
        self.cals.push(Cal { data: Calendar::default(), locked: false });
        if let Err(e) = self.merge_into(self.cals.len() - 1, parts.new, &mut done) {
            self.conf.calendars.pop();
            self.cals.pop();
            return Err(e);
        }
        self.used(self.cals.len() - 1);
        self.changed();
        Ok(done)
    }

    /// Merges `part` into calendar `cal`; its file is written only when something changed.
    fn merge_into(&mut self, cal: usize, part: Calendar, done: &mut Merged) -> Result<(), String> {
        let Some(c) = self.cals.get(cal) else { return Err("Calendar cannot be written".into()) };
        let mut data = c.data.clone();
        let merged = import::merge(&mut data, part);
        done.added += merged.added;
        done.updated += merged.updated;
        done.older += merged.older;
        if data == c.data {
            return Ok(());
        }
        if !self.modify(cal, |c| *c = data) {
            return Err(self.error.clone());
        }
        self.changed();
        Ok(())
    }

    /// How many events and occurrences the cancellation `file` would take away.
    pub fn cancellable(&self, file: &Calendar) -> usize {
        self.cals.iter().map(|c| import::cancel(&mut c.data.clone(), file, self.clock.offset)).sum()
    }

    pub fn cancel(&mut self, file: &Calendar) {
        let offset = self.clock.offset;
        for cal in 0..self.cals.len() {
            let mut data = self.cals[cal].data.clone();
            if import::cancel(&mut data, file, offset) > 0 && self.modify(cal, |c| *c = data) {
                self.changed();
            }
        }
    }

    /// Goes to the event of `file` and selects it, when the file is about one event or series.
    pub fn show_event(&mut self, uid: &str, recurrence: Option<Time>) {
        let found = self.cals.iter().find_map(|c| {
            let mine = c.data.events.iter().filter(|e| e.uid == uid);
            mine.clone().find(|e| e.more().recurrence_id == recurrence).or_else(|| mine.clone().next())
        });
        let Some(start) = found.map(|e| e.start.local_secs(self.clock.offset)) else { return };
        let date = DateTime::from_secs(start).date;
        self.go(date);
        let items = self.items(date, date.add_days(1));
        self.selected = items.iter().copied().find(|i| i.occ.start == start && self.event(i).is_some_and(|e| e.uid == uid));
    }

    /// Says `text` in the status bar for a moment.
    pub fn say(&mut self, text: String) {
        self.notice = Some((text, sys::now_ms()));
    }

    /// What [`State::say`] said, while it is still to be shown.
    pub fn notice(&self) -> Option<&str> {
        let (text, at) = self.notice.as_ref()?;
        (sys::now_ms().wrapping_sub(*at) < NOTICE_MS).then_some(text)
    }

    pub fn export(&mut self, cal: usize, path: &str) -> Result<(), String> {
        let Some(c) = self.cals.get(cal).filter(|c| !c.locked) else { return Err("Calendar cannot be read".into()) };
        fs::save(path, ical_write::write(&c.data).as_bytes()).map_err(|e| e.message())
    }

    /// Takes a calendar out of the list; its file goes to the Trash.
    pub fn delete_calendar(&mut self, cal: usize) {
        if cal >= self.conf.calendars.len() || self.conf.calendars.len() < 2 {
            return;
        }
        let path = calendar_path(&self.conf.calendars[cal].file);
        if fs::exists(&path) && fs::trash(&path).is_err() && fs::remove(&path).is_err() {
            self.error = "Calendar not deleted".into();
            return;
        }
        self.conf.calendars.remove(cal);
        self.cals.remove(cal);
        self.save_conf();
        self.changed();
    }

    /// Shows the occurrence an alarm notice was about.
    pub fn open_alarm(&mut self, key: &str) {
        let Some((hash, start)) = parse_alarm_key(key) else { return };
        let date = DateTime::from_secs(start).date;
        self.go(date);
        self.conf.view = View::Day;
        let items = self.items(date, date.add_days(1));
        self.selected = items.iter().copied().find(|i| i.occ.start == start && self.event(i).is_some_and(|e| uid_hash(&e.uid) == hash));
    }

    /// A new event's times when it is made for `day`: the next whole hour today, 09:00 otherwise.
    pub fn default_start(&self, day: Date) -> i64 {
        let midnight = DateTime::midnight(day).to_secs();
        match self.clock.local() {
            Some(now) if DateTime::from_secs(now).date == day => midnight + ((now - midnight) / 3600 + 1).min(23) * 3600,
            _ => midnight + 9 * 3600,
        }
    }

    /// The zone kind a draft edited from `item` keeps.
    pub fn zone_of(&self, item: Option<Item>) -> Zone {
        item.and_then(|i| self.event(&i)).map_or(Zone::Floating, |e| e.start.zone)
    }
}
