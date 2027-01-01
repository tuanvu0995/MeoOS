// Host test wrapper for what the About page of System Settings says (run by tools/test-input.sh).
extern crate alloc;
// about_rules.rs takes the size formatter from the toolkit's crate: here this crate stands in for it.
extern crate self as meokit;
#[path = "../sdk/rust/meokit/src/size.rs"]
pub mod size;
#[path = "../rust/c3apps/src/apps/prefs/about_rules.rs"]
mod about_rules;
use about_rules::*;

const G: u64 = 1 << 30;

fn disk(name: &str, size: u64, system: bool, mounted: bool) -> Disk {
    Disk { name: name.into(), size, system, mounted }
}

fn facts() -> Facts {
    Facts {
        version: Some("0.4.0".into()),
        arch: Some("amd64".into()),
        build: Some("27 Dec 2026".into()),
        slot: Some('A'),
        uptime_s: Some(2 * 3600 + 14 * 60 + 59),
        processor: Some("Example CPU".into()),
        threads: 12,
        mhz: Some(4200),
        memory: Some((G * 12 / 10 + (1 << 20), G * 317 / 10 + (1 << 20))),
        screen: Some((1920, 1080)),
        disks: vec![disk("Fast SSD", 500 * G, true, false), disk("Old disk", 894 * G, false, false)],
        root: Some((G * 214 / 10 + (1 << 20), 465 * G)),
        wired_mbps: Some(1000),
        address: Some("10.0.2.15".into()),
    }
}

#[test]
fn version_and_build_date_come_from_proc_version() {
    let (v, d) = parse_version("MeoOS version 0.4.0 (gcc 14.2.0 (GCC)) #1 Dec  7 2026 10:00:00\n");
    assert_eq!(v.as_deref(), Some("0.4.0"));
    assert_eq!(d.as_deref(), Some("7 Dec 2026"));
    assert_eq!(parse_version(""), (None, None));
}

#[test]
fn times_and_threads() {
    assert_eq!(running_for(59), "0 min");
    assert_eq!(running_for(3599), "59 min");
    assert_eq!(running_for(26 * 3600 + 180), "26 h 3 min");
    assert_eq!(threads(0, Some(4200)), None);
    assert_eq!(threads(1, None).as_deref(), Some("1 thread"));
    assert_eq!(threads(8, Some(2995)).as_deref(), Some("8 threads, 3.0 GHz"));
}

#[test]
fn the_copied_text_has_no_address() {
    assert_eq!(
        copy_text(&facts()),
        "MeoOS: 0.4.0, amd64\n\
         Build:            27 Dec 2026\n\
         Started from:     Fast SSD, slot A\n\
         Running for:      2 h 14 min\n\
         Processor:        Example CPU\n\
         Cores:            12 threads, 4.2 GHz\n\
         Memory:           1.2G of 31.7G in use\n\
         Display:          1920 x 1080\n\
         Fast SSD:         21.4G of 465G\n\
         Old disk:         894G, not in use\n\
         Wired:            1000 Mb/s\n"
    );
}

#[test]
fn what_cannot_be_read_has_no_row_and_no_panel() {
    assert!(panels(&Facts::default()).is_empty());
    let f = Facts { screen: Some((800, 600)), ..Facts::default() };
    let p = panels(&f);
    assert_eq!(p.len(), 1);
    assert_eq!(p[0].title, "Graphics");
    assert_eq!(copy_text(&f), "MeoOS\nDisplay:          800 x 600\n");
}

#[test]
fn disks() {
    let f = Facts {
        disks: vec![
            disk("A very long disk model name", 10 * G, false, true),
            disk("Reader", 0, false, false),
            disk("Stick", G, false, false),
            disk("Stick", G, false, false),
            disk("Root", 20 * G, true, false),
        ],
        ..Facts::default()
    };
    let p = panels(&f);
    let rows: Vec<(&str, &str, Option<i32>)> = p[1].rows.iter().map(|r| (r.label.as_str(), r.value.as_str(), r.bar)).collect();
    // a mounted disk is in use; "/" cannot be read, so the system disk shows its size and has no bar
    assert_eq!(
        rows,
        [
            ("A very long disk model name", "10.0G", None),
            ("Stick", "1.0G, not in use", None),
            ("Stick 2", "1.0G, not in use", None),
            ("Root", "20.0G", None),
        ]
    );
    assert!(copy_text(&f).contains("A very long disk model name: 10.0G\n"));
    let full = Facts { root: Some((5 * G, 20 * G)), ..f };
    assert_eq!(panels(&full)[1].rows[3].bar, Some(25));
}

#[test]
fn the_system_disk_has_the_same_name_in_both_places() {
    let f = Facts {
        disks: vec![disk("virtio-blk", G, false, false), disk("virtio-blk", 2 * G, true, false)],
        root: Some((1 << 10, 2 * G)),
        ..Facts::default()
    };
    let p = panels(&f);
    assert_eq!(p[0].rows[0].value, "virtio-blk 2");
    assert_eq!(p[1].rows[1].label, "virtio-blk 2");
    // almost nothing is still something
    assert_eq!(p[1].rows[1].bar, Some(1));
}
