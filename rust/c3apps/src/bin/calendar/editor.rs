//! "New event" / "Edit event": a window of its own over the main one.

use super::state::{Item, State};
use super::{color_of, draw_fit};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use calcore::date::{Date, DateTime, Weekday, DAY};
use calcore::edit::Draft;
use calcore::event::{Freq, Rule, Time, Zone};
use calcore::text::{self, REMINDERS};
use meokit::editor::Editor;
use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{self, key, theme, Rect, Ui};
use meokit::win;

const WIDTH: i32 = 418;
/// The height it opens with; it then follows its rows.
const HEIGHT: i32 = 310;
/// Where the controls start, and the labels.
const CONTROL_X: i32 = 88;
const LABEL_X: i32 = 12;
const ROW_STEP: i32 = 26;
const DATE_W: i32 = 96;
const TIME_W: i32 = 56;
const EVERY_W: i32 = 32;
const DAY_W: i32 = 22;
const CHOICE_W: i32 = 96;
const LIST_W: i32 = 160;
const NOTES_H: i32 = 56;
/// The line over the buttons and the space around them.
const FOOT_H: i32 = theme::CTRL_H + 2 * theme::SP3 + theme::BORDER;
const SWATCH: i32 = 10;
const FREQS: [(&str, Option<Freq>); 5] =
    [("Never", None), ("Daily", Some(Freq::Daily)), ("Weekly", Some(Freq::Weekly)), ("Monthly", Some(Freq::Monthly)), ("Yearly", Some(Freq::Yearly))];
const DAY_LETTERS: [&str; 7] = ["M", "T", "W", "T", "F", "S", "S"];
/// What each repeat choice counts in "every N".
const UNITS: [&str; 5] = ["", "day", "week", "month", "year"];
/// How a series ends.
const ENDS: [&str; 3] = ["Forever", "On date", "After"];
const ON_DATE: usize = 1;
const AFTER: usize = 2;
/// Most occurrences a series can be limited to here.
const MAX_COUNT: u32 = 999;

/// The fields that say how an event repeats; unchanged ones keep the rule as it was, with what the window
/// cannot show (a count, ordinals).
#[derive(Clone, PartialEq)]
struct Repeat {
    freq: usize,
    every: String,
    days: [bool; 7],
    /// An index into [`ENDS`], and what goes with it.
    ends: usize,
    until: String,
    count: String,
}

impl Repeat {
    fn never() -> Repeat {
        Repeat { freq: 0, every: "1".into(), days: [false; 7], ends: 0, until: String::new(), count: "10".into() }
    }
}

/// What the window holds.
pub struct Form {
    title: String,
    all_day: bool,
    start_date: String,
    start_time: String,
    end_date: String,
    end_time: String,
    repeat: Repeat,
    first_repeat: Repeat,
    rule: Option<Rule>,
    /// 0: none; then [`REMINDERS`]; then the event's own, if it is none of them.
    reminder: usize,
    own_reminder: Option<i32>,
    pub calendar: usize,
    location: String,
    notes: Editor,
    zone: Zone,
    offset: i32,
    /// The start as last typed: the end moves along with it.
    start_was: Option<i64>,
    error: &'static str,
    focused: bool,
    /// The content height the window was last asked to take.
    height: i32,
}

impl Form {
    /// Everything the user can change, to tell whether closing the window would lose something.
    fn typed(&self) -> String {
        let r = &self.repeat;
        format!(
            "{:?}",
            (
                (&self.title, self.all_day, &self.start_date, &self.start_time, &self.end_date, &self.end_time),
                (r.freq, &r.every, r.days, r.ends, &r.until, &r.count),
                (self.reminder, self.calendar, &self.location, &self.notes.text),
            )
        )
    }

    /// The form of an existing occurrence, or of a new event from `start` to `end` (local seconds).
    pub fn new(state: &State, item: Option<Item>, start: i64, end: i64, all_day: bool, calendar: usize) -> Form {
        let ev = item.and_then(|i| state.event(&i));
        let (start, end, all_day, calendar) = match item {
            Some(i) => (i.occ.start, i.occ.end, i.occ.all_day, i.cal),
            None => (start, end, all_day, calendar),
        };
        let date = |secs: i64| text::date_field(DateTime::from_secs(secs).date);
        // the end of a whole-day event is typed as its last day
        let shown_end = if all_day { (end - DAY).max(start) } else { end };
        let rule = ev.and_then(|e| e.rule.as_deref().cloned());
        let mut repeat = Repeat::never();
        if let Some(r) = &rule {
            repeat.freq = FREQS.iter().position(|(_, f)| *f == Some(r.freq)).unwrap_or(0);
            repeat.every = format!("{}", r.interval);
            r.by_day.iter().filter(|(ord, _)| *ord == 0).for_each(|(_, d)| repeat.days[d.index() as usize] = true);
            if let Some(u) = r.until {
                repeat.ends = ON_DATE;
                repeat.until = text::date_field(u.at.date);
            } else if let Some(n) = r.count {
                repeat.ends = AFTER;
                repeat.count = format!("{n}");
            }
        }
        let first = ev.and_then(|e| e.more().alarms.first().map(|a| a.trigger));
        let known = first.and_then(|t| REMINDERS.iter().position(|(s, _)| -s == t));
        let own_reminder = first.filter(|_| known.is_none());
        let reminder = match (first, known) {
            (None, _) => 0,
            (_, Some(i)) => i + 1,
            _ => REMINDERS.len() + 1,
        };
        let mut notes = Editor::new();
        notes.line_numbers = false;
        notes.wrap = true;
        notes.small = true;
        notes.set_text(ev.map_or("", |e| &e.description));
        Form {
            title: ev.map_or(String::new(), |e| e.summary.clone()),
            all_day,
            start_date: date(start),
            start_time: text::time_of(start),
            end_date: date(shown_end),
            end_time: text::time_of(end),
            first_repeat: repeat.clone(),
            repeat,
            rule,
            reminder,
            own_reminder,
            calendar,
            location: ev.map_or(String::new(), |e| e.location.clone()),
            notes,
            zone: state.zone_of(item),
            offset: state.clock.offset,
            start_was: None,
            error: "",
            focused: false,
            height: 0,
        }
    }

    /// Puts the texts of a file into the window of a new event.
    pub fn fill(&mut self, title: &str, location: &str, notes: &str) {
        self.title = title.into();
        self.location = location.into();
        self.notes.set_text(notes);
    }

    /// A copy of one occurrence, without the repeat rule.
    pub fn copy_of(state: &State, item: Item) -> Form {
        let mut form = Form::new(state, Some(item), 0, 0, false, item.cal);
        form.repeat = Repeat::never();
        form.first_repeat = Repeat::never();
        form.rule = None;
        form
    }

    /// Moves the event to start at `start` (local seconds), keeping its length; without `timed` it keeps its
    /// time of day.
    pub fn move_to(&mut self, start: i64, timed: bool) {
        let (Some(was), Some(end)) = (self.start_secs(), self.end_secs()) else { return };
        let day = start - start.rem_euclid(DAY);
        let start = if self.all_day {
            day
        } else if timed {
            start
        } else {
            day + was.rem_euclid(DAY)
        };
        let end = start + (end - was);
        let shown_end = if self.all_day { end - DAY } else { end };
        self.start_date = text::date_field(DateTime::from_secs(start).date);
        self.start_time = text::time_of(start);
        self.end_date = text::date_field(DateTime::from_secs(shown_end).date);
        self.end_time = text::time_of(end);
        self.start_was = None;
    }

    fn start_secs(&self) -> Option<i64> {
        let day = DateTime::midnight(text::parse_date(&self.start_date)?).to_secs();
        if self.all_day {
            Some(day)
        } else {
            Some(day + text::parse_time(&self.start_time)?)
        }
    }

    fn end_secs(&self) -> Option<i64> {
        let day = DateTime::midnight(text::parse_date(&self.end_date)?).to_secs();
        if self.all_day {
            Some(day + DAY)
        } else {
            Some(day + text::parse_time(&self.end_time)?)
        }
    }

    /// Keeps the length when the start is typed anew.
    fn follow_start(&mut self) {
        let Some(start) = self.start_secs() else { return };
        if let (Some(was), Some(end)) = (self.start_was, self.end_secs()) {
            if was != start && end >= was {
                let end = end + (start - was) - if self.all_day { DAY } else { 0 };
                self.end_date = text::date_field(DateTime::from_secs(end).date);
                if !self.all_day {
                    self.end_time = text::time_of(end);
                }
            }
        }
        self.start_was = Some(start);
    }

    fn time(&self, local: i64) -> Time {
        let at = DateTime::from_secs(local);
        if self.all_day {
            return Time::date(at.date);
        }
        match self.zone {
            Zone::Utc => Time::utc(DateTime::from_secs(local - self.offset as i64)),
            Zone::Date => Time::floating(at),
            zone => Time { at, zone },
        }
    }

    fn rule(&self, start: Date) -> Result<Option<Rule>, &'static str> {
        let r = &self.repeat;
        if *r == self.first_repeat {
            return Ok(self.rule.clone());
        }
        let Some(freq) = FREQS[r.freq].1 else { return Ok(None) };
        let mut rule = Rule::every(freq);
        rule.interval = r.every.trim().parse().ok().filter(|n| (1..=999).contains(n)).ok_or("Every: 1 to 999")?;
        if freq == Freq::Weekly {
            rule.by_day = (0..7).filter(|&i| r.days[i]).map(|i| (0, Weekday::from_index(i as u8))).collect();
        }
        rule.count = None;
        rule.until = None;
        if r.ends == AFTER {
            rule.count = Some(r.count.trim().parse().ok().filter(|n| (1..=MAX_COUNT).contains(n)).ok_or("After: 1 to 999 times")?);
        } else if r.ends == ON_DATE {
            let until = text::parse_date(&r.until).filter(|u| *u >= start).ok_or("Until: a date from the start on")?;
            // the whole of that day, on the clock the start is written on
            rule.until = Some(if self.all_day { Time::date(until) } else { self.time(DateTime::midnight(until).to_secs() + DAY - 1) });
        }
        Ok(Some(rule))
    }

    /// What is to be saved, or what is wrong with the fields.
    pub fn draft(&self) -> Result<Draft, &'static str> {
        let start = self.start_secs().ok_or("Starts: YYYY-MM-DD HH:MM")?;
        let end = self.end_secs().ok_or("Ends: YYYY-MM-DD HH:MM")?;
        if end < start {
            return Err("Ends before it starts");
        }
        let reminder = match self.reminder {
            0 => None,
            i if i <= REMINDERS.len() => Some(-REMINDERS[i - 1].0),
            _ => self.own_reminder,
        };
        Ok(Draft {
            summary: self.title.trim().into(),
            location: self.location.trim().into(),
            description: self.notes.text.clone(),
            start: self.time(start),
            end: self.time(end),
            rule: self.rule(DateTime::from_secs(start).date)?,
            reminder,
        })
    }
}

/// How the window was left.
pub enum Outcome {
    Cancel,
    Save,
    Delete,
}

/// Shows the window over the main one and returns when it closes.
pub fn run(ui: &mut Ui, form: &mut Form, existing: bool, calendars: &[(String, u8)]) -> Outcome {
    let mut outcome = Outcome::Cancel;
    let opened_with = form.typed();
    // a window that keeps its size: it is as high as its rows
    let title = if existing { "Edit event" } else { "New event" };
    let opts = win::Opts { title, pos: None, size: (WIDTH, HEIGHT), flags: 0 };
    ui.run_over_with(&opts, |ui| {
        // log out, shut down and restart wait for an event that was changed and not saved (docs/ui/lifecycle.md)
        ui.intercept_close(true);
        if ui.close_requested() {
            if ui.close_reason() != ui::CloseReason::Close && form.typed() != opened_with {
                ui.hold_close("An event is not saved");
            } else {
                ui.close();
            }
        }
        if let Some(o) = fields(ui, form, existing, calendars) {
            match o {
                Outcome::Save => match form.draft() {
                    Ok(_) => {
                        outcome = Outcome::Save;
                        ui.close();
                    }
                    Err(e) => {
                        form.error = e;
                        ui.request_frame();
                    }
                },
                other => {
                    outcome = other;
                    ui.close();
                }
            }
        }
    });
    ui.request_frame();
    outcome
}

/// Text in the small face in a row of controls.
fn word(ui: &mut Ui, text: &str) {
    let r = ui.place(text_width(Font::Small, text), theme::CTRL_H);
    ui.canvas().text(Font::Small, r.x, r.y + (r.h - font_height(Font::Small)) / 2, text, theme::fg());
}

/// The next row: its label at the left. Returns the place of its controls.
fn row(ui: &mut Ui, label: &str) -> Rect {
    let width = ui.width_available();
    let r = ui.place(width, ROW_STEP);
    ui.canvas().text(Font::Small, r.x + LABEL_X, r.y + (r.h - font_height(Font::Small)) / 2, label, theme::text2());
    Rect { x: r.x + CONTROL_X, y: r.y + (r.h - theme::CTRL_H) / 2, w: r.w - CONTROL_X - LABEL_X, h: theme::CTRL_H }
}

/// A row whose controls `f` lays out from left to right.
fn controls(ui: &mut Ui, label: &str, f: impl FnOnce(&mut Ui)) {
    let r = row(ui, label);
    ui.region(r, |ui| ui.row(f));
}

fn fields(ui: &mut Ui, form: &mut Form, existing: bool, calendars: &[(String, u8)]) -> Option<Outcome> {
    ui.edge_to_edge();
    ui.spacer(theme::SP3);
    let wide = ui.w - CONTROL_X - LABEL_X;
    let mut save = false;

    controls(ui, "Title", |ui| {
        if !form.focused {
            form.focused = true;
            ui.autofocus();
        }
        save |= ui.text_input_w(&mut form.title, wide).1;
    });
    let r = row(ui, "All day");
    // the switch comes in a row of its own height: centred on this one, it is level with its label
    let level = Rect { y: r.y - (theme::ROW_H - theme::CTRL_H) / 2, w: theme::SWITCH_W, h: theme::ROW_H, ..r };
    ui.region(level, |ui| {
        ui.toggle("", &mut form.all_day);
    });
    form.follow_start();
    let all_day = form.all_day;
    controls(ui, "Starts", |ui| {
        save |= ui.text_input_w(&mut form.start_date, DATE_W).1;
        if !all_day {
            save |= ui.text_input_w(&mut form.start_time, TIME_W).1;
        }
    });
    controls(ui, "Ends", |ui| {
        save |= ui.text_input_w(&mut form.end_date, DATE_W).1;
        if !all_day {
            save |= ui.text_input_w(&mut form.end_time, TIME_W).1;
        }
    });
    let names: Vec<&str> = FREQS.iter().map(|f| f.0).collect();
    controls(ui, "Repeat", |ui| {
        ui.dropdown_w(&names, &mut form.repeat.freq, CHOICE_W);
        if form.repeat.freq != 0 {
            word(ui, "every");
            save |= ui.text_input_w(&mut form.repeat.every, EVERY_W).1;
            let one = form.repeat.every.trim() == "1";
            let unit = UNITS[form.repeat.freq];
            word(ui, &if one { String::from(unit) } else { format!("{unit}s") });
        }
    });
    if FREQS[form.repeat.freq].1 == Some(Freq::Weekly) {
        let r = row(ui, "On");
        for (i, letter) in DAY_LETTERS.iter().enumerate() {
            let on = form.repeat.days[i];
            let cell = Rect { x: r.x + i as i32 * (DAY_W + theme::SP1), w: DAY_W, ..r };
            ui.region(cell, |ui| {
                if ui.button_w(letter, DAY_W, on, true) {
                    form.repeat.days[i] = !on;
                    ui.request_frame();
                }
            });
        }
    }
    if form.repeat.freq != 0 {
        controls(ui, "Until", |ui| {
            ui.dropdown_w(&ENDS, &mut form.repeat.ends, CHOICE_W);
            if form.repeat.ends == ON_DATE {
                save |= ui.text_input_w(&mut form.repeat.until, DATE_W).1;
            } else if form.repeat.ends == AFTER {
                save |= ui.text_input_w(&mut form.repeat.count, TIME_W).1;
                word(ui, "times");
            }
        });
    }
    let own = form.own_reminder.map(text::reminder_line);
    let mut reminders: Vec<&str> = core::iter::once("None").chain(REMINDERS.iter().map(|r| r.1)).collect();
    reminders.extend(own.as_deref());
    controls(ui, "Reminder", |ui| {
        ui.dropdown_w(&reminders, &mut form.reminder, LIST_W);
    });
    // the names leave room for the colour square, which is drawn over the closed control
    let padded: Vec<String> = calendars.iter().map(|c| format!("  {}", c.0)).collect();
    let padded: Vec<&str> = padded.iter().map(String::as_str).collect();
    let r = row(ui, "Calendar");
    ui.region(r, |ui| {
        ui.row(|ui| {
            ui.dropdown_w(&padded, &mut form.calendar, LIST_W);
        })
    });
    if let Some((_, color)) = calendars.get(form.calendar) {
        ui.canvas().fill(r.x + theme::SP3 + theme::BORDER, r.y + (r.h - SWATCH) / 2, SWATCH, SWATCH, color_of(*color));
    }
    controls(ui, "Location", |ui| {
        save |= ui.text_input_w(&mut form.location, wide).1;
    });
    let width = ui.width_available();
    let r = ui.place(width, NOTES_H + theme::SP3);
    ui.canvas().text(Font::Small, r.x + LABEL_X, r.y + theme::SP3, "Notes", theme::text2());
    form.notes.radius = theme::RADIUS;
    ui.region(Rect { x: r.x + CONTROL_X, y: r.y + theme::SP2, w: wide, h: NOTES_H }, |ui| {
        ui.text_area(&mut form.notes, NOTES_H);
    });

    // the window takes the height of the rows and the foot; its frame line lies over one more row of pixels
    let height = r.y + r.h + theme::SP3 + FOOT_H;
    if ui.h != height && form.height != height {
        ui.resize_window(WIDTH, height + theme::BORDER);
        ui.request_frame();
    }
    form.height = height;

    // the foot
    let line_y = ui.h - FOOT_H;
    let top = line_y + theme::BORDER + theme::SP3;
    let across = ui.w;
    ui.canvas().fill(0, line_y, across, theme::BORDER, theme::line());
    let mut delete = false;
    let mut cancel = false;
    let right = ui.button_width("Cancel") + theme::ROW_GAP + ui.button_width("Save");
    if !form.error.is_empty() {
        // between the buttons, on their line
        let x = LABEL_X + if existing { ui.button_width("Delete") + theme::ROW_GAP } else { 0 };
        let r = Rect { x, y: top, w: ui.w - LABEL_X - right - theme::ROW_GAP - x, h: theme::CTRL_H };
        draw_fit(ui, Font::Small, r, form.error, theme::text_red());
    }
    if existing {
        let w = ui.button_width("Delete");
        ui.region(Rect { x: LABEL_X, y: top, w, h: theme::CTRL_H }, |ui| ui.row(|ui| delete = ui.danger_button("Delete")));
    }
    ui.region(Rect { x: ui.w - LABEL_X - right, y: top, w: right, h: theme::CTRL_H }, |ui| {
        ui.row(|ui| {
            cancel = ui.button("Cancel");
            save |= ui.primary_button("Save");
        });
    });
    if cancel || matches!(ui.key_pressed(), Some(k) if k.plain() && k.code == key::ESC) {
        Some(Outcome::Cancel)
    } else if delete {
        Some(Outcome::Delete)
    } else if save {
        Some(Outcome::Save)
    } else {
        None
    }
}
