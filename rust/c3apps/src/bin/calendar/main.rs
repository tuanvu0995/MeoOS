//! Calendar: month, week and day views over calendars kept as iCalendar files. docs/apps/calendar.md describes the
//! app, its files and the file format.
//!
//! The logic is in the crate `calcore` (tested on the host). Here `state.rs` keeps the calendars and writes
//! them, `system.rs` is the clock, the time zone and the alarm table, `month.rs` and `week.rs` draw the views,
//! `side.rs` the sidebar and the detail pane, `editor.rs` the window of one event and `dialogs.rs` the
//! questions. A calendar that comes from outside goes through [`App::hand_off`].
#![no_std]
#![no_main]

extern crate alloc;

mod dialogs;
mod editor;
mod menus;
mod month;
mod side;
mod state;
mod system;
mod week;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use calcore::conf::View;
use calcore::date::{Date, DateTime, DAY};
use calcore::edit::{self, Scope};
use calcore::event::Calendar;
use calcore::import::{self, Merged};
use calcore::{ical, text, MAX_FILE_BYTES};
use dialogs::Modal;
use editor::{Form, Outcome};
use meokit::gfx::{font_height, Color, Font};
use meokit::{fs, handoff, sys};
use meokit::ui::{self, fit_text, key, segmented_width, theme, Area, DragWord, Icon, Rect, Ui};
use state::{Item, State};

/// The designed size; the display server keeps it inside the screen.
const WIDTH: i32 = 918;
const HEIGHT: i32 = 534;
const MIN_W: i32 = 560;
const MIN_H: i32 = 380;
/// Narrower than this, the day view with an event in its pane does without the sidebar.
const SIDEBAR_MIN_W: i32 = 720;
const VIEWS: [View; 3] = [View::Day, View::Week, View::Month];
const VIEW_NAMES: [&str; 3] = ["Day", "Week", "Month"];

/// What the user did in a part of the window.
enum Action {
    Go(Date),
    Select(Item),
    Edit(Item),
    Duplicate(Item),
    Delete(Item),
    /// The day view of a day ("+N more", a day's name).
    OpenDay(Date),
    /// A new event: start and end in local seconds, whole day.
    New(i64, i64, bool),
    ToggleCalendar(usize),
    CalendarMenu(usize, i32, i32),
    /// The context menu at a place of a view, for a new event starting at `start` (local seconds).
    Menu(i32, i32, i64, bool),
}

/// What a place of a view stands for.
#[derive(Clone, Copy)]
enum Target {
    Day(Date),
    /// A half hour of a day: seconds after midnight.
    Slot(Date, i64),
    Event(Item),
    More(Date),
}

/// The places of a view that react to the pointer, each looked at while the view is drawn, and what a click on
/// one of them means. A later place lies over an earlier one.
#[derive(Default)]
struct Hits(Option<Action>);

impl Hits {
    /// Looks at the place `r`, which stands for `target`; call it before drawing the place.
    fn target(&mut self, ui: &mut Ui, r: Rect, target: Target) -> Area {
        let area = ui.area(r);
        if area.clicked || area.menu {
            self.0 = Some(meaning(ui, &area, target));
        }
        area
    }
}

/// What a click on a place of a view asks for.
fn meaning(ui: &Ui, area: &Area, target: Target) -> Action {
    let (x, y) = ui.mouse;
    if area.menu {
        // a day without a time starts at its midnight
        return match target {
            Target::Day(day) | Target::More(day) => Action::Menu(x, y, DateTime::midnight(day).to_secs(), false),
            Target::Slot(day, secs) => Action::Menu(x, y, DateTime::midnight(day).to_secs() + secs, true),
            Target::Event(item) => Action::Select(item),
        };
    }
    match target {
        Target::Event(item) if area.double => Action::Edit(item),
        Target::Event(item) => Action::Select(item),
        Target::Day(day) if area.double => Action::New(0, DateTime::midnight(day).to_secs(), false),
        Target::Slot(day, secs) if area.double => {
            let start = DateTime::midnight(day).to_secs() + secs;
            Action::New(start, start + 3600, false)
        }
        Target::Day(day) | Target::Slot(day, _) => Action::Go(day),
        Target::More(day) => Action::OpenDay(day),
    }
}

/// The fill of a place the pointer is on or holds down (design-system.md, "States").
fn state_fill(area: &Area) -> Option<Color> {
    if area.pressed {
        Some(theme::line())
    } else {
        area.hover.then(theme::hover_bg)
    }
}

/// The fill of a solid block (an event, today's cell) under the pointer or held down: its own colour with
/// white mixed in, in both themes. The text on it does not change.
fn lit(color: Color, area: &Area) -> Color {
    let white = if area.pressed {
        30
    } else if area.hover {
        15
    } else {
        return color;
    };
    let mix = |shift: u32| {
        let c = color >> shift & 0xFF;
        (c + (0xFF - c) * white / 100) << shift
    };
    color & 0xFF00_0000 | mix(16) | mix(8) | mix(0)
}

/// The accent fill of a calendar colour (`calcore::conf::COLORS`).
fn color_of(index: u8) -> Color {
    [theme::blue(), theme::teal(), theme::yellow(), theme::green(), theme::red(), theme::pink()][index as usize % 6]
}

/// The text colour of Saturday and Sunday.
fn weekend_ink() -> Color {
    theme::accent_line()
}

/// One line of text in `r`, cut with "…" when it does not fit.
fn draw_fit(ui: &mut Ui, font: Font, r: Rect, text: &str, color: Color) {
    if r.w > 0 {
        let fitted = fit_text(font, text, r.w);
        ui.canvas().text(font, r.x, r.y + (r.h - font_height(font)) / 2, &fitted, color);
    }
}

/// How long a new window is given to get its final size.
const SETTLE_MS: u32 = 150;

/// Whether the window shows a picture of itself. The event window runs its own loop, so whatever the main window
/// has not drawn by then stays blank behind it. A new window that is larger than the screen is made smaller only
/// after its first pictures.
#[derive(Default)]
struct Picture {
    /// When the first frame ran.
    started: Option<u32>,
    size: (i32, i32),
    /// The frames shown when the size last changed.
    stamp: u32,
}

impl Picture {
    fn on_screen(&mut self, ui: &Ui) -> bool {
        let started = *self.started.get_or_insert_with(sys::now_ms);
        if self.size != (ui.w, ui.h) {
            self.size = (ui.w, ui.h);
            self.stamp = ui.frames_shown();
        }
        ui.frames_shown() > self.stamp && sys::now_ms().wrapping_sub(started) >= SETTLE_MS
    }
}

struct App {
    state: State,
    picture: Picture,
    modal: Modal,
    /// The time grid has been scrolled to the morning since the view was opened.
    scrolled: bool,
    /// The event window to open at the end of the frame.
    editing: Option<(Option<Item>, Form)>,
    /// The event that was copied, ready to be pasted.
    clipboard: Option<Form>,
    /// Files that are still to be taken in, as (verb, path), the next one first.
    incoming: Vec<(&'static str, String)>,
    /// What another app handed over, until nothing else is asked or typed.
    handed: Option<handoff::Item>,
    /// An item may wait with the system: at start, and after the system said so.
    handoff_waits: bool,
}

impl App {
    fn open_editor(&mut self, item: Option<Item>, start: i64, end: i64, all_day: bool) {
        let calendar = self.state.conf.calendars.iter().position(|c| c.shown).unwrap_or(0);
        self.editing = Some((item, Form::new(&self.state, item, start, end, all_day, calendar)));
    }

    /// A new event on the day in view.
    fn new_event(&mut self) {
        let start = self.state.default_start(self.state.day);
        self.open_editor(None, start, start + 3600, false);
    }

    fn delete(&mut self, item: Item) {
        let series = self.state.event(&item).is_some_and(edit::is_series);
        self.modal = if series { Modal::Scope { item, change: None } } else { Modal::DeleteEvent(item) };
    }

    fn act(&mut self, action: Action) {
        match action {
            Action::Go(day) => {
                self.state.selected = None;
                self.state.go(day);
            }
            Action::OpenDay(day) => {
                self.state.selected = None;
                self.state.go(day);
                self.state.set_view(View::Day);
            }
            Action::Select(item) => {
                self.state.selected = Some(item);
                self.state.go(DateTime::from_secs(item.occ.start).date);
            }
            Action::Edit(item) => {
                self.state.selected = Some(item);
                self.open_editor(Some(item), 0, 0, false);
            }
            Action::Duplicate(item) => self.duplicate(item),
            Action::Delete(item) => self.delete(item),
            // a double click on a day of the month view has no time of its own
            Action::New(0, day, _) => {
                let day = DateTime::from_secs(day).date;
                let start = self.state.default_start(day);
                self.open_editor(None, start, start + 3600, false);
            }
            Action::New(start, end, all_day) => self.open_editor(None, start, end, all_day),
            Action::ToggleCalendar(i) => self.state.toggle_shown(i),
            Action::CalendarMenu(i, x, y) => self.modal = Modal::CalendarMenu(i, x, y),
            Action::Menu(x, y, start, timed) => self.modal = Modal::GridMenu { x, y, start, timed },
        }
    }

    /// The event window for a new event like `item`.
    fn duplicate(&mut self, item: Item) {
        self.editing = Some((None, Form::new(&self.state, Some(item), 0, 0, false, item.cal)));
    }

    fn show_view(&mut self, view: View) {
        self.scrolled = false;
        self.state.set_view(view);
    }

    /// Remembers the selected event for `paste`: one occurrence of it, without its repeat rule.
    fn copy(&mut self) {
        if let Some(item) = self.state.selected {
            self.clipboard = Some(Form::copy_of(&self.state, item));
        }
    }

    /// Puts the copied event at `start` (local seconds); at its own time of day unless `timed`.
    fn paste(&mut self, start: i64, timed: bool) {
        let Some(form) = &mut self.clipboard else { return };
        form.move_to(start, timed);
        if let Ok(draft) = form.draft() {
            let calendar = form.calendar.min(self.state.conf.calendars.len().saturating_sub(1));
            self.state.save_event(None, Scope::All, &draft, calendar);
        }
    }

    /// Runs the event window and does what it says.
    fn edit(&mut self, ui: &mut Ui, item: Option<Item>, mut form: Form) {
        let calendars: Vec<(String, u8)> = self.state.conf.calendars.iter().map(|c| (c.name.clone(), c.color)).collect();
        match editor::run(ui, &mut form, item.is_some(), &calendars) {
            Outcome::Cancel => {}
            Outcome::Delete => {
                if let Some(item) = item {
                    self.delete(item);
                }
            }
            Outcome::Save => {
                let Ok(draft) = form.draft() else { return };
                match item {
                    Some(i) if self.state.event(&i).is_some_and(edit::is_series) => {
                        self.modal = Modal::Scope { item: i, change: Some((draft, form.calendar)) };
                    }
                    _ => self.state.save_event(item, Scope::All, &draft, form.calendar),
                }
            }
        }
    }

    fn keys(&mut self, ui: &mut Ui) {
        if let Some(c) = ui.char_typed() {
            match c.to_ascii_lowercase() {
                't' => self.state.go_today(),
                'd' => self.show_view(View::Day),
                'w' => self.show_view(View::Week),
                'm' => self.show_view(View::Month),
                _ => return,
            }
            ui.request_frame();
        }
        let Some(k) = ui.key_pressed().filter(|k| k.plain()) else { return };
        match (k.code, self.state.selected) {
            (key::LEFT, _) => self.state.step(-1),
            (key::RIGHT, _) => self.state.step(1),
            (key::ENTER, Some(item)) => self.open_editor(Some(item), 0, 0, false),
            (key::DELETE, Some(item)) => self.delete(item),
            (key::ESC, _) => self.state.selected = None,
            _ => return,
        }
        ui.request_frame();
    }

    fn toolbar(&mut self, ui: &mut Ui) {
        let title = match self.state.conf.view {
            View::Month => text::month_title(self.state.day),
            View::Week => text::week_title(self.state.day.week_start()),
            View::Day => text::day_title(self.state.day),
        };
        let mut selected = VIEWS.iter().position(|v| *v == self.state.conf.view).unwrap_or(2);
        let (mut today, mut back, mut on, mut switched, mut new) = (false, false, false, false, false);
        ui.toolbar(|ui| {
            today = ui.tool_button("Today");
            back = ui.icon_button(Icon::Back, true);
            on = ui.icon_button(Icon::Forward, true);
            ui.spacer(theme::SP3);
            ui.bold(&title);
            let right = segmented_width(&VIEW_NAMES) + theme::ROW_GAP + ui.button_width("+ New");
            ui.push_right(right);
            switched = ui.segmented(&VIEW_NAMES, &mut selected);
            new = ui.primary_button("+ New");
        });
        // the arrow keys are for the calendar, not for the control that was just clicked
        if today || back || on || switched || new {
            ui.blur();
            ui.request_frame();
        }
        if today {
            self.state.go_today();
        }
        if back || on {
            self.state.step(if back { -1 } else { 1 });
        }
        if switched {
            self.show_view(VIEWS[selected]);
        }
        if new {
            self.new_event();
        }
    }

    /// The status bar: what is selected, or how much the day holds; the time zone at the right.
    fn status(&mut self, ui: &mut Ui) {
        let day = self.state.day;
        let view = self.state.conf.view;
        let items = self.state.items(day, day.add_days(1));
        let count = match items.len() {
            1 => String::from("1 event"),
            n => format!("{n} events"),
        };
        let selected = self.state.selected.filter(|i| view != View::Day && self.state.event(i).is_some());
        let left = match selected {
            Some(item) => {
                let date = text::day_short(DateTime::from_secs(item.occ.start).date);
                let calendar = &self.state.conf.calendars[item.cal].name;
                let title = self.state.title(&item);
                if item.occ.all_day {
                    format!("{title}, {date}, {calendar}")
                } else {
                    let (from, to) = (text::time_of(item.occ.start), text::time_of(item.occ.end));
                    format!("{title}, {date} {from} - {to}, {calendar}")
                }
            }
            None if view == View::Day => {
                let now = self.state.clock.local().unwrap_or(i64::MAX);
                match items.iter().find(|i| !i.occ.all_day && i.occ.start > now) {
                    Some(next) => format!("{count}, next: {} {}", self.state.title(next), text::time_of(next.occ.start)),
                    None => count,
                }
            }
            None => format!("{}, {count}", text::day_short(day)),
        };
        let zone = match self.state.clock.utc {
            0 => String::from("Clock not set"),
            _ => {
                let minutes = self.state.clock.offset / 60;
                let sign = if minutes < 0 { '-' } else { '+' };
                format!("UTC{sign}{:02}:{:02}", minutes.abs() / 60, minutes.abs() % 60)
            }
        };
        if self.state.error.is_empty() {
            ui.status_bar_parts(self.state.notice().unwrap_or(&left), &zone, false);
        } else {
            ui.status_bar_parts(&self.state.error, &zone, true);
        }
    }

    fn frame(&mut self, ui: &mut Ui) {
        ui.min_size(MIN_W, MIN_H);
        self.menus(ui);
        if let Some(args) = ui.open_requested_args() {
            self.open(&args);
        }
        self.state.tick();
        self.handoff_waits |= ui.handoff_requested();
        // one item is held at a time, so that a later one stays with the system and replaces nothing
        if self.handed.is_none() && core::mem::take(&mut self.handoff_waits) {
            self.handed = handoff::take().ok();
            ui.request_frame();
        }
        // one file or item in a frame, and the next one after its question was answered
        let on_screen = self.picture.on_screen(ui);
        if on_screen && self.is_free() && !ui.modal_open() {
            if !self.incoming.is_empty() {
                let (verb, path) = self.incoming.remove(0);
                self.take_file(verb, &path);
                ui.request_frame();
            } else if let Some(item) = self.handed.take() {
                self.take_item(item);
                ui.request_frame();
            }
        }
        // the line of the current time and the day that is today move by themselves
        let wait = match self.state.clock.utc {
            _ if self.state.notice().is_some() => state::NOTICE_MS,
            0 => 5_000,
            utc => (60 - utc % 60) as u32 * 1000,
        };
        ui.request_frame_in(wait);

        ui.edge_to_edge();
        if matches!(self.modal, Modal::None) && !ui.modal_open() {
            self.menu_choices(ui);
            self.keys(ui);
        }
        self.toolbar(ui);

        let height = ui.height_available() - theme::STATUS_BAR_H;
        let width = ui.width_available();
        let body = ui.place(width, height);
        let detail_open = self.state.conf.view == View::Day && self.state.selected.is_some();
        let side_w = if detail_open && body.w < SIDEBAR_MIN_W { 0 } else { side::SIDEBAR_W };
        let side = Rect { w: side_w, ..body };
        let mut main = Rect { x: body.x + side.w, w: body.w - side.w, ..body };
        let mut action = if side_w > 0 { side::sidebar(ui, &mut self.state, side) } else { None };
        let day = self.state.day;
        let drawn = match self.state.conf.view {
            View::Month => month::draw(ui, &mut self.state, main),
            View::Week => week::draw(ui, &mut self.state, main, day.week_start(), 7, &mut self.scrolled),
            View::Day => {
                let detail_w = side::detail_width(main.w);
                main.w -= detail_w;
                let pane = Rect { x: main.x + main.w, w: detail_w, ..main };
                let grid = week::draw(ui, &mut self.state, main, day, 1, &mut self.scrolled);
                grid.or_else(|| side::detail(ui, &mut self.state, pane))
            }
        };
        action = action.or(drawn);
        self.status(ui);

        // while the file chooser is up, the window behind it does nothing
        let choosing = matches!(self.modal, Modal::PickImport(_) | Modal::PickExport { .. });
        if let Some(action) = action.filter(|_| !choosing) {
            self.act(action);
            ui.request_frame();
        }
        self.take_drop(ui);
        match dialogs::show(ui, &mut self.state, &mut self.modal, self.clipboard.is_some()) {
            Some(dialogs::Menu::New(start, timed)) => {
                self.act(if timed { Action::New(start, start + 3600, false) } else { Action::New(0, start, false) });
                ui.request_frame();
            }
            Some(dialogs::Menu::Today) => {
                self.state.go_today();
                ui.request_frame();
            }
            Some(dialogs::Menu::Paste(start, timed)) => {
                self.paste(start, timed);
                ui.request_frame();
            }
            Some(dialogs::Menu::Import(path)) => {
                self.incoming.push(("open", path));
                ui.request_frame();
            }
            None => {}
        }
        if let Some((item, form)) = self.editing.take() {
            self.edit(ui, item, form);
        }
        if (!self.incoming.is_empty() || self.handed.is_some()) && self.is_free() {
            if on_screen {
                ui.request_frame();
            } else {
                ui.request_frame_in(SETTLE_MS);
            }
        }
    }

    /// No question stands and no event is being edited: something from outside may be taken in.
    fn is_free(&self) -> bool {
        matches!(self.modal, Modal::None) && self.editing.is_none()
    }

    /// Takes in what another app handed over (docs/apps/handoff.md).
    fn take_item(&mut self, item: handoff::Item) {
        let verb = if item.verb == handoff::Verb::Add { "add" } else { "open" };
        let data = match item.content {
            handoff::Content::Data(data) => Ok(data),
            handoff::Content::File(file) => read_handed(file),
        };
        match data {
            Ok(data) => self.hand_off(verb, &data, ""),
            Err(why) => self.modal = Modal::ImportFailed(why),
        }
    }

    /// Reads a file and hands its content over.
    fn take_file(&mut self, verb: &str, path: &str) {
        match fs::read_limited(path, MAX_FILE_BYTES) {
            Ok(data) => self.hand_off(verb, &data, fs::file_name(path)),
            Err(e) => {
                let why = if e == fs::Error::TOO_BIG { ical::Error::TooLarge.message().into() } else { e.message() };
                self.modal = Modal::ImportFailed(why);
            }
        }
    }

    /// The one way a calendar from outside comes in: `data` is the content of an `.ics` file, at most
    /// [`MAX_FILE_BYTES`], and `name` its file name or nothing. `verb` "open" takes it in and shows its event.
    /// "add" opens the event window filled from it; a file that is a cancellation, or has a stored `UID`, is
    /// taken in as by "open", so that nothing is stored twice. Call it only while no question is open.
    fn hand_off(&mut self, verb: &str, data: &[u8], name: &str) {
        let file = match ical::parse(data) {
            Ok(file) => file,
            Err(e) => return self.modal = Modal::ImportFailed(e.message().into()),
        };
        if verb == "add" && !import::is_cancel(&file) && !self.state.holds_one_of(&file) {
            match import::seed(data) {
                Ok(seed) => self.new_from(seed),
                Err(e) => self.modal = Modal::ImportFailed(e.message().into()),
            }
            return;
        }
        if import::is_cancel(&file) {
            match self.state.cancellable(&file) {
                0 => self.state.say("The cancelled event is not in a calendar".into()),
                count => {
                    let title = file.events.iter().find(|e| !e.summary.is_empty()).map_or("(No title)", |e| &e.summary);
                    let title = fit_text(Font::Bold, title, 200);
                    self.modal = Modal::Cancelled { file: file.into(), title, count };
                }
            }
        } else if self.state.needs_calendar(&file) {
            self.modal = dialogs::import(file, name, self.state.preferred_calendar());
        } else {
            match self.state.import(file.clone(), None, name) {
                Ok(done) => report(&mut self.state, &file, done),
                Err(e) => self.modal = Modal::ImportFailed(e),
            }
        }
    }

    /// The event window for a new event filled from `seed`: without a start it begins at the next whole hour.
    fn new_from(&mut self, seed: import::Seed) {
        let offset = self.state.clock.offset;
        let all_day = seed.start.is_some_and(|t| t.is_date());
        let start = match seed.start {
            Some(t) => t.local_secs(offset),
            None => self.state.default_start(self.state.today().unwrap_or(self.state.day)),
        };
        let length = if all_day { DAY } else { 3600 };
        let end = seed.end.map(|t| t.local_secs(offset)).filter(|&end| end > start).unwrap_or(start + length);
        self.open_editor(None, start, end, all_day);
        if let Some((_, form)) = &mut self.editing {
            form.fill(&seed.summary, &seed.location, &seed.description);
        }
    }

    /// `.ics` files dragged onto the window: they are taken in as File > Import does.
    fn take_drop(&mut self, ui: &mut Ui) {
        if !matches!(self.modal, Modal::None) || ui.modal_open() || self.editing.is_some() {
            return;
        }
        let window = Rect { x: 0, y: 0, w: ui.w, h: ui.h };
        if let Some(items) = ui.accept_files(window, DragWord::Open, is_ics) {
            self.incoming.extend(items.iter().filter_map(|i| i.path()).map(|p| ("open", String::from(p))));
            ui.request_frame();
        }
    }

    /// Arguments of a start, or handed to the running app: `--alarm <key>` from a reminder's notice, an `.ics`
    /// file to open, or `--add <file.ics>` for a new event filled from it.
    fn open(&mut self, args: &[String]) {
        if let Some(at) = args.iter().position(|a| a == "--alarm") {
            if let Some(key) = args.get(at + 1) {
                self.scrolled = false;
                self.state.open_alarm(key);
            }
        } else if let Some(path) = args.iter().skip_while(|a| a.ends_with("calendar")).find(|a| is_ics(a)) {
            let verb = if args.iter().any(|a| a == "--add") { "add" } else { "open" };
            self.incoming.push((verb, path.clone()));
        }
    }
}

/// After a file was taken in: says what happened, and shows the event when the file is about only one.
fn report(state: &mut State, file: &Calendar, done: Merged) {
    let events = |n: usize| if n == 1 { String::from("1 event") } else { format!("{n} events") };
    state.say(match (done.added, done.updated) {
        (0, 0) if done.older > 0 => "A newer version is already in the calendar".into(),
        (0, 0) => "Already in the calendar".into(),
        (added, 0) => format!("{} added", events(added)),
        (0, updated) => format!("{} updated", events(updated)),
        (added, updated) => format!("{added} added, {updated} updated"),
    });
    if let Some(first) = file.events.first() {
        if !first.uid.is_empty() && file.events.iter().all(|e| e.uid == first.uid) {
            state.show_event(&first.uid, first.more().recurrence_id);
        }
    }
}

/// The content of a handed-over file, at most [`MAX_FILE_BYTES`].
fn read_handed(mut file: fs::File) -> Result<Vec<u8>, String> {
    let mut data = Vec::new();
    let mut block = [0u8; 4096];
    loop {
        match file.read(&mut block) {
            Ok(0) => return Ok(data),
            Ok(n) if data.len() + n > MAX_FILE_BYTES => return Err(ical::Error::TooLarge.message().into()),
            Ok(n) => data.extend_from_slice(&block[..n]),
            Err(e) => return Err(e.message()),
        }
    }
}

fn is_ics(name: &str) -> bool {
    name.len() >= 4 && name.as_bytes()[name.len() - 4..].eq_ignore_ascii_case(b".ics")
}

fn run(args: Vec<String>) {
    let mut app = App { state: State::load(), picture: Picture::default(), modal: Modal::None, scrolled: false, editing: None, clipboard: None, incoming: Vec::new(), handed: None, handoff_waits: true };
    app.open(&args);
    ui::run("Calendar", WIDTH, HEIGHT, |ui| app.frame(ui));
}

meokit::app!(run);
