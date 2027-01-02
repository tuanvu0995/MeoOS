//! Battery: the charge and condition of a laptop's battery (/proc/power) and the machine's temperatures and fans
//! (/proc/sensors). Read only. The page is listed only where there is something to show.
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::ui::{theme, Ui};

/// The `key=value` lines of a file of /proc.
fn pairs(path: &str) -> Vec<(String, String)> {
    let text = fs::read_to_string(path).unwrap_or_default();
    text.lines().filter_map(|l| l.split_once('=')).map(|(k, v)| (String::from(k), String::from(v))).collect()
}

fn get<'a>(list: &'a [(String, String)], key: &str) -> Option<&'a str> {
    list.iter().find(|(k, _)| k == key).map(|(_, v)| v.as_str())
}

fn number(list: &[(String, String)], key: &str) -> u32 {
    get(list, key).and_then(|v| v.parse().ok()).unwrap_or(0)
}

pub fn present() -> bool {
    get(&pairs("/proc/power"), "battery") == Some("present") || !pairs("/proc/sensors").is_empty()
}

/// The name of the place of a temperature, from its key in /proc/sensors.
fn place(key: &str) -> &str {
    match key {
        "cpu" => "CPU",
        "battery" => "Battery",
        "palm_rest" => "Palm rest",
        "chipset" => "Chipset",
        "memory" => "Memory",
        "wifi" => "Wi-Fi",
        "heatsink" => "Heat sink",
        other => other,
    }
}

pub fn page(ui: &mut Ui) {
    let power = pairs("/proc/power");
    if get(&power, "battery") == Some("present") {
        battery(ui, &power);
    }
    let sensors = pairs("/proc/sensors");
    let rows: Vec<(String, String)> = sensors.iter().filter_map(|(key, value)| {
        if let Some(at) = key.strip_prefix("temp_") {
            Some((String::from(place(at)), format!("{value} °C")))
        } else {
            let fan = key.strip_suffix("_rpm")?.strip_prefix("fan")?;
            if fan.contains('_') {
                return None; // the least and the most a fan can do
            }
            let several = get(&sensors, "fan2_rpm").is_some();
            let name = if several { format!("Fan {fan}") } else { String::from("Fan") };
            Some((name, format!("{value} rpm")))
        }
    }).collect();
    if !rows.is_empty() {
        ui.section("Sensors", Ui::group_height(rows.len() as i32), |ui| {
            for (name, value) in &rows {
                ui.value_row(name, value);
            }
        });
    }
}

fn battery(ui: &mut Ui, power: &[(String, String)]) {
    let percent = number(power, "percent");
    let minutes = number(power, "minutes");
    let state = get(power, "state").unwrap_or("unknown");
    let mut status = String::from(match state {
        "discharging" => "On battery",
        "charging" => "Charging",
        "full" => "Fully charged",
        "not charging" => "Not charging",
        _ => "Not known",
    });
    if minutes > 0 {
        let what = if state == "charging" { "to full" } else { "left" };
        status = format!("{status}, {} h {:02} {what}", minutes / 60, minutes % 60);
    }
    let (full, design) = (number(power, "charge_full"), number(power, "charge_design"));
    let cycles = number(power, "cycles");
    let known = |ok: bool, text: String| if ok { text } else { String::from("Not known") };
    ui.section("Battery", Ui::group_height(4), |ui| {
        ui.meter_row("Charge", percent as i32, &format!("{percent}%"), theme::green());
        ui.value_row("Status", &status);
        ui.value_row("Health", &known(design > 0, format!("{}% of new", (full as u64 * 100 / design.max(1) as u64).min(100))));
        ui.value_row("Cycles", &known(cycles > 0, format!("{cycles}")));
    });
}
