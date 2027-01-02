//! The data file: everything Clock remembers, as `key = value` lines of text.
//!
//! ```text
//! version = 1
//! tab = 3
//! city = Europe/Berlin|Berlin
//! alarm = 3|07:00|62|10|1|0|Wake up
//! timer = 300|running|272000|81234|1798090000
//! stopwatch = 15000|90211|1798090000
//! lap = 4000
//! ```
//!
//! `city`, `alarm` and `lap` lines repeat, in display order. Reading never fails: a line that is not
//! understood, a value out of range or an entry over a limit is left out, so a damaged file costs the
//! entries that were damaged and nothing else. The exact fields are in docs/apps/clock.md.

use super::alarms::{AlarmItem, MAX_ALARMS};
use super::mark::Mark;
use super::stopwatch::{Stopwatch, MAX_LAPS};
use super::timer::{State, Timer, MAX_SECONDS};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

pub const VERSION: u32 = 1;
pub const MAX_CITIES: usize = 24;
pub const TABS: usize = 4;
/// Bytes of a zone name or a city name in a `city` line.
const NAME_MAX: usize = 48;

/// A city of the World tab: the IANA zone name (zone numbers change between table builds) and the name shown.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct CityRef {
    pub zone: String,
    pub name: String,
}

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Data {
    pub tab: usize,
    pub cities: Vec<CityRef>,
    pub alarms: Vec<AlarmItem>,
    pub timer: Timer,
    pub stopwatch: Stopwatch,
}

fn mark_text(mark: Option<Mark>) -> String {
    match mark {
        Some(m) => format!("{}|{}", m.mono_ms, m.boot_utc),
        None => "-".into(),
    }
}

pub fn format(d: &Data) -> String {
    let mut out = format!("version = {}\ntab = {}\n", VERSION, d.tab);
    for c in &d.cities {
        out += &format!("city = {}|{}\n", c.zone, c.name);
    }
    for a in &d.alarms {
        out += &format!(
            "alarm = {}|{:02}:{:02}|{}|{}|{}|{}|{}\n",
            a.id, a.hour, a.minute, a.weekdays, a.snooze_min, a.enabled as u8, a.once_at, a.label
        );
    }
    let (state, left, mark) = match d.timer.state {
        State::Idle => ("idle", 0, None),
        State::Running { mark, left_ms } => ("running", left_ms, Some(mark)),
        State::Paused { left_ms } => ("paused", left_ms, None),
        State::Done => ("done", 0, None),
    };
    out += &format!(
        "timer = {}|{}|{}|{}\n",
        d.timer.duration_s,
        state,
        left,
        mark_text(mark)
    );
    out += &format!("stopwatch = {}|{}\n", d.stopwatch.base_ms, mark_text(d.stopwatch.mark));
    for lap in &d.stopwatch.laps {
        out += &format!("lap = {}\n", lap);
    }
    out
}

fn num<T: core::str::FromStr>(text: Option<&str>) -> Option<T> {
    text?.parse().ok()
}

/// "mono|boot" from the rest of a split, or "-" for no mark. The outer `None` is a line that cannot be read.
fn parse_mark<'a>(f: &mut impl Iterator<Item = &'a str>) -> Option<Option<Mark>> {
    match f.next()? {
        "-" => Some(None),
        mono => Some(Some(Mark::saved(mono.parse().ok()?, num(f.next())?))),
    }
}

fn parse_city(value: &str) -> Option<CityRef> {
    let (zone, name) = value.split_once('|')?;
    let ok = |s: &str| !s.is_empty() && s.len() <= NAME_MAX && !s.contains(|c: char| c.is_control());
    (ok(zone) && ok(name) && !zone.contains(' ')).then(|| CityRef {
        zone: zone.into(),
        name: name.into(),
    })
}

fn parse_alarm(value: &str) -> Option<AlarmItem> {
    let mut f = value.splitn(7, '|');
    let id = num(f.next())?;
    let (hour, minute) = f.next()?.split_once(':')?;
    let a = AlarmItem {
        id,
        hour: hour.parse().ok()?,
        minute: minute.parse().ok()?,
        weekdays: num(f.next())?,
        snooze_min: num(f.next())?,
        enabled: match f.next()? {
            "1" => true,
            "0" => false,
            _ => return None,
        },
        once_at: num(f.next())?,
        label: f.next()?.into(),
    };
    a.valid().then_some(a)
}

fn parse_timer(value: &str) -> Option<Timer> {
    let mut f = value.split('|');
    let duration_s = num::<u32>(f.next())?;
    let (state, left_ms) = (f.next()?, num::<u64>(f.next())?);
    let mark = parse_mark(&mut f)?;
    if !(1..=MAX_SECONDS).contains(&duration_s) || left_ms > MAX_SECONDS as u64 * 1000 {
        return None;
    }
    let state = match (state, mark) {
        ("idle", None) => State::Idle,
        ("done", None) => State::Done,
        ("paused", None) => State::Paused { left_ms },
        ("running", Some(mark)) => State::Running { mark, left_ms },
        _ => return None,
    };
    Some(Timer { duration_s, state })
}

pub fn parse(text: &str) -> Data {
    let mut d = Data::default();
    for line in text.lines() {
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        let (key, value) = (key.trim(), value.trim());
        match key {
            "tab" => d.tab = value.parse().ok().filter(|t| *t < TABS).unwrap_or(0),
            "city" => {
                if let Some(c) = parse_city(value).filter(|c| d.cities.len() < MAX_CITIES && !d.cities.contains(c)) {
                    d.cities.push(c);
                }
            }
            "alarm" => {
                if let Some(a) =
                    parse_alarm(value).filter(|a| d.alarms.len() < MAX_ALARMS && d.alarms.iter().all(|b| b.id != a.id))
                {
                    d.alarms.push(a);
                }
            }
            "timer" => d.timer = parse_timer(value).unwrap_or_default(),
            "stopwatch" => {
                let mut f = value.split('|');
                if let (Some(base_ms), Some(mark)) = (num::<u64>(f.next()), parse_mark(&mut f)) {
                    d.stopwatch.base_ms = base_ms;
                    d.stopwatch.mark = mark;
                }
            }
            "lap" => {
                // totals only grow; a lap that does not is damage
                if let Some(total) = value
                    .parse::<u64>()
                    .ok()
                    .filter(|t| d.stopwatch.laps.last().map_or(true, |l| t >= l))
                {
                    if d.stopwatch.laps.len() < MAX_LAPS {
                        d.stopwatch.laps.push(total);
                    }
                }
            }
            _ => {} // "version", and keys of a newer Clock
        }
    }
    d
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Data {
        Data {
            tab: 3,
            cities: alloc::vec![
                CityRef {
                    zone: "Europe/Berlin".into(),
                    name: "Berlin".into()
                },
                CityRef {
                    zone: "Asia/Ho_Chi_Minh".into(),
                    name: "Ho Chi Minh City".into()
                },
            ],
            alarms: alloc::vec![
                AlarmItem {
                    id: 3,
                    hour: 7,
                    minute: 0,
                    weekdays: 62,
                    snooze_min: 10,
                    enabled: true,
                    once_at: 0,
                    label: "Wake up".into()
                },
                AlarmItem {
                    id: 1,
                    hour: 23,
                    minute: 5,
                    weekdays: 0,
                    snooze_min: 5,
                    enabled: true,
                    once_at: 1_798_153_500,
                    label: "a|b = c".into()
                },
            ],
            timer: Timer {
                duration_s: 300,
                state: State::Running {
                    mark: Mark::saved(81_234, 1_798_090_000),
                    left_ms: 272_000,
                },
            },
            stopwatch: Stopwatch {
                base_ms: 15_000,
                mark: Some(Mark::saved(90_211, 1_798_090_000)),
                laps: alloc::vec![4_000, 9_500],
            },
        }
    }

    #[test]
    fn round_trip() {
        let d = sample();
        let text = format(&d);
        assert!(text.starts_with("version = 1\ntab = 3\ncity = Europe/Berlin|Berlin\n"));
        assert!(text.contains("alarm = 3|07:00|62|10|1|0|Wake up\n"));
        assert!(text.contains("alarm = 1|23:05|0|5|1|1798153500|a|b = c\n"));
        assert!(text.contains("timer = 300|running|272000|81234|1798090000\n"));
        assert!(text.contains("stopwatch = 15000|90211|1798090000\nlap = 4000\nlap = 9500\n"));
        assert_eq!(parse(&text), d);
        for state in [State::Idle, State::Done, State::Paused { left_ms: 1_500 }] {
            let d = Data {
                timer: Timer { duration_s: 90, state },
                ..Data::default()
            };
            assert_eq!(parse(&format(&d)), d);
        }
        assert_eq!(parse(&format(&Data::default())), Data::default());
    }

    #[test]
    fn empty_and_unknown_input() {
        assert_eq!(parse(""), Data::default());
        assert_eq!(parse("version = 9\nnew-key = 1\nrubbish\n\n= =\n"), Data::default());
        assert_eq!(parse("tab = 9\n").tab, 0);
        assert_eq!(parse("tab=2\r\n").tab, 2);
    }

    #[test]
    fn damaged_lines_cost_only_themselves() {
        let d = parse("city = Europe/Berlin|Berlin\ncity = NoBar\ncity = |x\ncity = A B|x\n\
                       alarm = 1|07:00|62|10|1|0|ok\nalarm = 2|24:00|0|10|1|0|bad hour\nalarm = 3|07:00|62|7|1|0|bad snooze\n\
                       alarm = 4|07:00|62|10|2|0|bad flag\nalarm = 1|08:00|0|10|1|0|same id\nalarm = 16|08:00|0|10|1|0|bad id\n\
                       alarm = 5|0800|0|10|1|0|no colon\nalarm = 6|08:00|0|10|1|0\nalarm = 7|08:00|0|10|1|-5|negative\n\
                       timer = 0|idle|0|-\nstopwatch = x|-\nlap = 10\nlap = 5\nlap = 20\n");
        assert_eq!(d.cities.len(), 1);
        assert_eq!(d.alarms.iter().map(|a| a.id).collect::<Vec<_>>(), [1]);
        assert_eq!(d.timer, Timer::default());
        assert_eq!(d.stopwatch.base_ms, 0);
        assert_eq!(d.stopwatch.laps, [10, 20]);
    }

    #[test]
    fn timer_state_must_match_its_mark() {
        assert_eq!(parse("timer = 60|running|5000|-\n").timer, Timer::default());
        assert_eq!(parse("timer = 60|paused|5000|1|2\n").timer, Timer::default());
        assert_eq!(
            parse("timer = 60|paused|5000|-\n").timer,
            Timer {
                duration_s: 60,
                state: State::Paused { left_ms: 5000 }
            }
        );
        assert_eq!(parse("timer = 60|sleeping|0|-\n").timer, Timer::default());
    }

    #[test]
    fn limits_hold() {
        let mut text = String::new();
        for i in 0..40 {
            text += &format!(
                "city = Zone/{}|City {}\nalarm = {}|07:00|0|10|1|0|x\n",
                i,
                i,
                i % 15 + 1
            );
        }
        for i in 0..150 {
            text += &format!("lap = {}\n", i * 100);
        }
        text += "city = Zone/0|City 0\n";
        let d = parse(&text);
        assert_eq!(
            (d.cities.len(), d.alarms.len(), d.stopwatch.laps.len()),
            (MAX_CITIES, MAX_ALARMS, MAX_LAPS)
        );
    }
}
