// Host test for the shortcuts of the Keyboard page (rust/c3apps/src/apps/prefs/shortcut_rules.rs). Run by tools/test-input.sh.
extern crate alloc;
#[path = "../rust/c3apps/src/apps/prefs/shortcut_rules.rs"]
mod shortcut_rules;
use shortcut_rules::*;

#[test]
fn the_display_server_has_the_same_table() {
    let c = include_str!("../gui/hotkeys.c");
    let table = &c[c.find("defaults[NBINDINGS] = {").unwrap()..];
    let table = &table[..table.find("};").unwrap()];
    let rows: Vec<(String, u8, u8)> = table.lines().filter(|l| l.contains('"')).map(|l| {
        let f: Vec<&str> = l.trim().trim_start_matches('{').trim_end_matches("},").split(',').map(str::trim).collect();
        let mods = match f[2] { "0" => 0, "KM_SHIFT" => SHIFT, "KM_CTRL" => CTRL, "KM_ALT" => ALT, other => panic!("{other}") };
        (f[0].trim_matches('"').to_string(), mods, f[3].parse().unwrap())
    }).collect();
    let ours: Vec<(String, u8, u8)> = ACTIONS.iter().map(|a| (a.name.to_string(), a.mods, a.code)).collect();
    assert_eq!(rows, ours);
}

#[test]
fn every_action_is_listed_once() {
    let mut seen: Vec<usize> = (0..GROUPS.len()).flat_map(rows).filter_map(|r| match r { Row::Edit(n, _) => Some(index(n)), _ => None }).collect();
    seen.sort();
    assert_eq!(seen, (0..ACTIONS.len()).collect::<Vec<_>>());
}

#[test]
fn the_setting_holds_what_was_changed() {
    let mut k = Keys::parse("");
    assert_eq!(k.text(), "");
    k.set(index("close"), 0, 45);
    assert_eq!(k.text(), "close=0:45");
    // the keys of another action move; that one is left with none
    k.set(index("minimize"), 0, 45);
    assert_eq!(k.text(), "close=0:0;minimize=0:45");
    assert_eq!(Keys::parse(&k.text()), k);
    assert_eq!(Keys::parse("close=x:1;none;quit=9:3"), Keys::parse(""));
}

#[test]
fn every_change_fits_in_a_setting() {
    let mut k = Keys::parse("");
    for i in 0..ACTIONS.len() {
        k.set(i, SHIFT | CTRL | ALT, 100 + i as u8);
    }
    assert!(k.text().len() < 256, "{}", k.text().len());
}

#[test]
fn what_a_key_press_asks_for() {
    assert_eq!(pressed(0, 1), Pressed::Cancel);
    assert_eq!(pressed(0, 14), Pressed::Clear);
    assert_eq!(pressed(LEADER, 37), Pressed::Set(0, 37));
    assert_eq!(pressed(LEADER | CTRL, 96), Pressed::Set(CTRL, 28));
    assert!(matches!(pressed(CTRL, 37), Pressed::Refused(_)));
    assert!(matches!(pressed(LEADER, 46), Pressed::Refused(_)));
    assert!(matches!(pressed(LEADER, 15), Pressed::Refused(_)));
    assert!(matches!(pressed(LEADER, 3), Pressed::Refused(_)));
    assert!(matches!(pressed(LEADER, 0x110), Pressed::Refused(_)));
    assert_eq!(label(SHIFT, 47), "+Shift+V");
    assert_eq!(label(0, 0), "None");
}
