//! Date & Time: set the clock, choose the time zone and the form of the clock in the top bar.
//! The zone is chosen by a city (`crate::zonepick`, the data; `Ui::picker_dialog`, the list).
use crate::tz::Table;
use crate::zonepick;
use meokit::settings;
use meokit::ui::{PickEvent, PickRow, PickTexts, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

const MONTHS: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];

/// The two fields. They follow the clock until the user types in one of them.
pub struct State {
    date: String,
    time: String,
    edited: bool,
    /// Why the clock was not set, empty if nothing failed.
    error: &'static str,
    /// The system's zone table, read when the page is first shown (empty: it could not be had).
    zones: Option<Vec<u8>>,
    /// The "Time zone" dialog, while it is open.
    picker: Option<Picker>,
}

struct Picker {
    query: String,
    selected: Option<usize>,
}

impl State {
    pub fn new() -> State {
        State { date: String::new(), time: String::new(), edited: false, error: "", zones: None, picker: None }
    }

    /// The page is left: what was typed and not set is dropped.
    pub fn leave(&mut self) {
        self.edited = false;
        self.error = "";
        self.picker = None;
        self.zones = None; // 54 KB that only this page needs
    }
}

/// Date and time of "Fri Dec 18 10:53:02 +07 2026".
fn split_clock(text: &str) -> Option<(String, String)> {
    let f: Vec<&str> = text.split_whitespace().collect();
    if f.len() != 6 {
        return None;
    }
    let month = MONTHS.iter().position(|m| *m == f[1])? + 1;
    let day: u32 = f[2].parse().ok()?;
    Some((format!("{}-{:02}-{:02}", f[5], month, day), String::from(f[3].get(..5)?)))
}

const BAD_DATE: &str = "Invalid date";
const BAD_TIME: &str = "Invalid time";

/// "YYYY-MM-DD" of a day that exists, in the years the clock takes.
fn valid_date(text: &str) -> bool {
    if !shaped(text, "0000-00-00") {
        return false;
    }
    let number = |from: usize, to: usize| text[from..to].parse::<u32>().unwrap_or(0);
    let (year, month, day) = (number(0, 4), number(5, 7), number(8, 10));
    let leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    let days = match month {
        1 | 3 | 5 | 7 | 8 | 10 | 12 => 31,
        4 | 6 | 9 | 11 => 30,
        2 if leap => 29,
        2 => 28,
        _ => 0,
    };
    (2000..=2099).contains(&year) && day >= 1 && day <= days
}

/// "HH:MM" of the 24-hour clock.
fn valid_time(text: &str) -> bool {
    shaped(text, "00:00") && &text[..2] < "24" && &text[3..] < "60"
}

/// Does `text` have the shape of `form`, where '0' stands for a digit?
fn shaped(text: &str, form: &str) -> bool {
    text.len() == form.len() && text.bytes().zip(form.bytes()).all(|(c, f)| if f == b'0' { c.is_ascii_digit() } else { c == f })
}

pub fn page(ui: &mut Ui, st: &mut State) {
    if !st.edited {
        (st.date, st.time) = settings::time_text().and_then(|t| split_clock(&t)).unwrap_or_default();
    }
    let zone = settings::get_string("time.zone").unwrap_or_default();
    let city = settings::get_string("time.city").unwrap_or_default();
    let data = st.zones.get_or_insert_with(|| settings::time_zone_table().unwrap_or_default());
    let table = Table::new(data);
    let now = settings::now_utc();
    let shown = match &table {
        Some(t) => zonepick::row_label(t, &zone, &city, now),
        None => zone.clone(),
    };
    let mut open = false;
    ui.section("Clock", Ui::group_height(3), |ui| {
        for (label, bad, text) in [("Date", BAD_DATE, &mut st.date), ("Time", BAD_TIME, &mut st.time)] {
            ui.label_row(label, |ui| {
                if st.error == bad {
                    ui.mark_error();
                }
                if ui.text_input(text).0 {
                    st.edited = true;
                    st.error = "";
                    ui.request_frame();
                }
            });
        }
        open = ui.value_button_row("Time zone", &shown, "Change...", table.is_some());
    });
    ui.section("Format", Ui::group_height(1), |ui| {
        let mut h24 = settings::get_bool("menubar.clock24", true);
        if ui.toggle("24-hour time", &mut h24) {
            settings::set_bool("menubar.clock24", h24);
        }
    });
    if ui.footer_row(st.error, &[("Set date and time", ButtonKind::Primary, true)]) == Some(0) {
        st.error = if !valid_date(&st.date) {
            BAD_DATE
        } else if !valid_time(&st.time) {
            BAD_TIME
        } else if !settings::set_time_local(&format!("{} {}", st.date, st.time)) {
            "Time not set"
        } else {
            st.edited = false;
            ""
        };
        ui.request_frame();
    }
    if let Some(t) = &table {
        if open {
            let at = zonepick::position(&zonepick::rows(t, "", now), zonepick::current(t, &zone, &city));
            st.picker = Some(Picker { query: String::new(), selected: at });
            ui.request_frame();
        }
        zone_dialog(ui, st.picker.as_mut(), t, now).then(|| st.picker = None);
    }
}

/// The "Time zone" dialog, drawn last. True when it is finished.
fn zone_dialog(ui: &mut Ui, picker: Option<&mut Picker>, table: &Table, now: u32) -> bool {
    let Some(p) = picker else { return false };
    let rows = zonepick::rows(table, &p.query, now);
    let shown: Vec<PickRow> = rows.iter().map(|r| PickRow { name: r.city, detail: r.country, value: &r.offset }).collect();
    let words = PickTexts { title: "Time zone", placeholder: "Search", none: "No cities found", confirm: "Change" };
    match ui.picker_dialog(&words, &mut p.query, &shown, &mut p.selected) {
        PickEvent::None => false,
        PickEvent::Typed => {
            p.selected = (!zonepick::rows(table, &p.query, now).is_empty()).then_some(0);
            false
        }
        PickEvent::Cancel => {
            ui.request_frame();
            true
        }
        PickEvent::Confirm => {
            let Some(row) = p.selected.and_then(|i| rows.get(i)) else { return false };
            // the city first: setting the zone is what the system acts on
            settings::set_string("time.city", row.city);
            settings::set_string("time.zone", row.zone);
            ui.request_frame();
            true
        }
    }
}
