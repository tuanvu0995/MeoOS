//! Host tests of the list of drives (rust/c3apps/src/drives_rules.rs).
//! rustc --edition 2021 --test tools/test_drives.rs -o /tmp/drives && /tmp/drives

extern crate alloc;

#[path = "../rust/c3apps/src/drives_rules.rs"]
mod rules;

use alloc::collections::BTreeMap;
use rules::*;

fn disk(id: u32, external: bool, parts: &[(u32, &str)]) -> Disk {
    Disk { id, external, ejected: false, name: "USB stick".into(), mountable: parts.iter().map(|p| (p.0, p.1.into())).collect() }
}

fn volume(disk: u32, part: u32, at: &str) -> Volume {
    Volume { disk, part, at: at.into(), readonly: false }
}

#[test]
fn an_outside_disk_is_listed_mounted_or_not_and_an_internal_one_only_mounted() {
    let mut labels = BTreeMap::new();
    let disks = [disk(2, true, &[(1, "")]), disk(3, false, &[(1, "Internal")])];
    let list = rows(&disks, &[], &mut labels);
    assert_eq!(list.len(), 1);
    assert_eq!((list[0].label.as_str(), &list[0].at), ("USB stick", &None));
    let list = rows(&disks, &[volume(3, 1, "/volumes/Data")], &mut labels);
    assert_eq!(list.iter().map(|d| d.label.as_str()).collect::<Vec<_>>(), ["USB stick", "Data"]);
}

#[test]
fn the_label_stays_after_the_volume_is_unmounted() {
    let mut labels = BTreeMap::new();
    let disks = [disk(2, true, &[(1, "part name")])];
    assert_eq!(rows(&disks, &[], &mut labels)[0].label, "part name");
    rows(&disks, &[volume(2, 1, "/volumes/Photos 2")], &mut labels);
    assert_eq!(rows(&disks, &[], &mut labels)[0].label, "Photos 2");
}

#[test]
fn an_ejected_disk_and_a_pulled_one_have_no_row() {
    let mut labels = BTreeMap::new();
    let mut ejected = disk(2, true, &[(1, "")]);
    ejected.ejected = true;
    assert!(rows(&[ejected], &[], &mut labels).is_empty());
    // pulled: still mounted for a moment, no longer a disk
    assert!(rows(&[], &[volume(2, 1, "/volumes/a")], &mut labels).is_empty());
}

#[test]
fn another_stick_in_the_same_folder_is_not_the_one_that_was_there() {
    let mut labels = BTreeMap::new();
    let before = rows(&[disk(2, true, &[])], &[volume(2, 1, "/volumes/a")], &mut labels);
    let after = rows(&[disk(5, true, &[])], &[volume(5, 1, "/volumes/a")], &mut labels);
    assert_eq!(gone(&before, &after), ["/volumes/a"]);
    assert!(gone(&before, &before).is_empty());
    assert_eq!(gone(&before, &[]), ["/volumes/a"]);
}

#[test]
fn a_path_is_on_a_volume_by_whole_names_and_read_only_follows_it() {
    let mut v = volume(2, 1, "/volumes/a");
    v.readonly = true;
    let list = rows(&[disk(2, true, &[])], &[v], &mut BTreeMap::new());
    assert!(holding(&list, "/volumes/a").is_some() && holding(&list, "/volumes/a/x/y").is_some());
    assert!(holding(&list, "/volumes/ab").is_none() && holding(&list, "/volumes").is_none());
    assert!(read_only(&list, "/volumes/a/x") && !read_only(&list, "/root"));
}
