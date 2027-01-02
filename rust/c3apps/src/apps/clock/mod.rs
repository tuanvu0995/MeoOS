//! Clock: world clock, alarms, timer, stopwatch. docs/apps/clock.md describes the app and its data file.
//!
//! `crate::clock` is everything that can be tested without a screen; here one file per tab draws it,
//! `editor.rs` is the window of one alarm, `widgets.rs` the pieces the tabs share, and `state.rs` ties them
//! to the system (time, the data file, the alarm table).

mod alarms;
mod editor;
mod state;
mod stopwatch;
mod timer;
mod widgets;
mod world;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::ui::{self, Ui};
use state::{App, TAB_ALARMS, TAB_STOPWATCH, TAB_TIMER, TAB_WORLD};

const TABS: [&str; 4] = ["World", "Alarms", "Timer", "Stopwatch"];
const WIDTH: i32 = 320;
/// With the title bar and the frame the window is 420 px high, as designed.
const HEIGHT: i32 = 394;

/// The key after `--alarm`, which the system passes when the user clicks an alarm notice: in the arguments
/// of a start, or in those handed to the running instance.
fn alarm_key(args: &[String]) -> Option<&str> {
    let at = args.iter().position(|a| a == "--alarm")?;
    args.get(at + 1).map(String::as_str)
}

pub fn main(args: Vec<String>) {
    let mut app = App::load();
    if let Some(key) = alarm_key(&args) {
        app.open_alarm(key);
    }
    ui::run("Clock", WIDTH, HEIGHT, |ui| frame(ui, &mut app));
}

fn frame(ui: &mut Ui, app: &mut App) {
    if let Some(key) = ui.open_requested_args().as_deref().and_then(alarm_key) {
        app.open_alarm(key);
    }
    app.tick();
    ui.edge_to_edge();
    if ui.tabs(&TABS, &mut app.data.tab) {
        app.save();
        app.sync_alarms();
    }
    match app.data.tab {
        TAB_WORLD => world::draw(ui, app),
        TAB_ALARMS => alarms::draw(ui, app),
        TAB_TIMER => timer::draw(ui, app),
        TAB_STOPWATCH => stopwatch::draw(ui, app),
        _ => app.data.tab = TAB_WORLD,
    }
}
