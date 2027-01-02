//! Sound: the output and its volume and balance, the microphone where there is one, and alert sounds
//! (docs/system/audio-design.md, "The sound control"). The outputs are read from /proc/audio; choosing one writes the
//! setting `sound.output.device`.
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use c3audio::{Format, Player, Recorder};
use meokit::fs;
use meokit::settings;
use meokit::ui::{theme, Ui};
use meokit::ui_extra::ButtonKind;

const OUTPUT_KEY: &str = "sound.output.device";
/// How often the outputs are read again, and the level meter moves.
const LOOK_MS: u32 = 500;
const METER_MS: u32 = 100;

#[derive(Default)]
pub struct State {
    /// Open while the page is shown, for the level meter.
    microphone: Option<Recorder>,
    level: u8,
}

impl State {
    /// Stop listening: the page is no longer shown.
    pub fn leave(&mut self) {
        *self = State::default();
    }
}

struct Output {
    kind: String,
    place: &'static str,
    name: String,
    current: bool,
}

fn icon(kind: &str) -> &'static str {
    match kind {
        "headphones" => "headphones",
        "monitor" => "screen",
        _ => "speakers",
    }
}

/// The "port <id> <kind> <place> <plugged|empty> [current] [name]" lines: those with something plugged in.
fn outputs(text: &str) -> Vec<Output> {
    let mut found = Vec::new();
    for line in text.lines().filter(|l| l.starts_with("port ")) {
        let mut words = line.split_whitespace().skip(2);
        let (Some(kind), Some(place), Some("plugged")) = (words.next(), words.next(), words.next()) else { continue };
        let mut rest: Vec<&str> = words.collect();
        let current = rest.first() == Some(&"current");
        // "held": switched off after a hang, listed all the same
        if current || rest.first() == Some(&"held") {
            rest.remove(0);
        }
        let name = match (rest.is_empty(), kind) {
            (false, _) => rest.join(" "),
            (true, "headphones") => "Headphones".to_string(),
            (true, "monitor") => "Monitor".to_string(),
            _ => "Speakers".to_string(),
        };
        let place = match place {
            "rear" => "Rear jack",
            "front" => "Front jack",
            "hdmi" => "HDMI",
            _ => "Built-in",
        };
        found.push(Output { kind: kind.to_string(), place, name, current });
    }
    found
}

/// The page's sliders share their place: the track, and the column of the value at the right.
const TRACK_W: i32 = 136;
const VALUE_W: i32 = 48;

/// A slider for a setting from 0 to 100.
fn volume_row(ui: &mut Ui, label: &str, key: &str, default: i32) -> bool {
    let mut v = settings::get_int(key, default);
    let changed = ui.slider_row(label, &mut v, TRACK_W, VALUE_W, |v| format!("{v}%"));
    if changed {
        settings::set_int(key, v);
    }
    changed
}

pub fn page(ui: &mut Ui, st: &mut State) {
    ui.request_frame_in(LOOK_MS);
    let state = fs::read_to_string("/proc/audio").unwrap_or_default();
    output_panel(ui, &outputs(&state));
    if state.lines().any(|l| l == "input yes") {
        input_panel(ui, st);
    }
    ui.section("Alerts", Ui::group_height(2), |ui| {
        let mut on = settings::get_bool("sound.alert.notifications", true);
        if ui.toggle("Play a sound for notifications", &mut on) {
            settings::set_bool("sound.alert.notifications", on);
        }
        volume_row(ui, "Alert volume", "sound.alert.volume", 70);
    });
    if ui.footer_row("", &[("Test sound", ButtonKind::Normal, !outputs(&state).is_empty())]) == Some(0) {
        test_sound();
    }
}

fn output_panel(ui: &mut Ui, list: &[Output]) {
    let list_h = list.len().max(1) as i32 * theme::ROW_H;
    ui.section("Output", list_h + Ui::group_height(3), |ui| {
        if list.is_empty() {
            ui.label("No sound output.");
        } else {
            let rows: Vec<(&str, &str, &str)> = list.iter().map(|o| (icon(&o.kind), o.name.as_str(), o.place)).collect();
            let mut selected = list.iter().position(|o| o.current);
            if ui.choice_rows(&rows, &mut selected) {
                if let Some(o) = selected.and_then(|i| list.get(i)) {
                    if o.kind == "monitor" {
                        settings::set_bool("sound.output.hdmi", true); // chosen by hand (docs/system/audio-design.md)
                    }
                    settings::set_string(OUTPUT_KEY, &o.kind);
                }
            }
        }
        // the default is the kernel's (include/audio.h, AUDIO_DEFAULT_VOLUME), which wins over this one
        if volume_row(ui, "Volume", "sound.output.volume", 30) {
            settings::set_bool("sound.output.mute", false); // meant to be heard, as on the bar
        }
        let mut mute = settings::get_bool("sound.output.mute", false);
        if ui.toggle("Mute", &mut mute) {
            settings::set_bool("sound.output.mute", mute);
        }
        let mut at = settings::get_int("sound.output.balance", 0).clamp(-50, 50) + 50;
        let name = |at: i32| match at - 50 {
            0 => "centre".to_string(),
            b if b < 0 => format!("L {}", -b),
            b => format!("R {b}"),
        };
        if ui.slider_row("Balance", &mut at, TRACK_W, VALUE_W, name) {
            // the middle catches: it is hard to hit by hand
            let b = at - 50;
            settings::set_int("sound.output.balance", if (-3..=3).contains(&b) { 0 } else { b });
        }
    });
}

fn input_panel(ui: &mut Ui, st: &mut State) {
    if st.microphone.is_none() {
        st.microphone = Recorder::open(1).ok().filter(|r| r.set_nonblocking(true).is_ok());
    }
    if let Some(r) = &st.microphone {
        let mut samples = [0i16; 2048];
        let mut peak = 0;
        while let Ok(n @ 1..) = r.read(&mut samples) {
            peak = peak.max(c3audio::level(&samples[..n]));
        }
        st.level = peak;
        ui.request_frame_in(METER_MS);
    }
    ui.section("Input", Ui::group_height(3), |ui| {
        ui.label("Microphone");
        volume_row(ui, "Volume", "sound.input.volume", 80);
        let db = decibels(st.level);
        ui.meter_row("Level", (db + 60) * 100 / 60, &format!("{db} dB"), theme::teal());
    });
}

/// A peak of 0..=100 percent of full scale in decibels, down to -60.
fn decibels(percent: u8) -> i32 {
    // the percent figures at -54, -48, ... 0 dB: every step is twice the one before
    const AT: [(u8, i32); 7] = [(1, -40), (2, -34), (4, -28), (7, -22), (13, -18), (25, -12), (50, -6)];
    if percent >= 100 {
        return 0;
    }
    AT.iter().rev().find(|(p, _)| percent >= *p).map_or(-60, |(_, db)| *db)
}

/// Half a second of a soft 440 Hz tone on the current output.
fn test_sound() {
    const RATE: u32 = 48000;
    let Ok(player) = Player::open_with_buffer(Format { rate: RATE, channels: 1 }, 128 * 1024) else { return };
    let period = (RATE / 440) as i32;
    let frames = (RATE / 2) as i32;
    let fade = frames / 20;
    // a triangle wave: soft, and no floating point
    let samples: Vec<i16> = (0..frames)
        .map(|i| {
            let phase = i % period;
            let tri = (4 * phase - 2 * period).abs() - period;
            let gain = i.min(frames - i).min(fade);
            (tri * 6000 / period * gain / fade) as i16
        })
        .collect();
    let _ = player.write_all(&samples);
}
