//! The drives a file window lists, as data: which rows there are, their names, and which of them are no longer
//! what they were. No system calls (host test: tools/test_drives.rs); asking the system is crate::drives.

use alloc::collections::BTreeMap;
use alloc::string::String;
use alloc::vec::Vec;

/// A disk as far as the list cares.
pub struct Disk {
    pub id: u32,
    pub external: bool,
    /// Ejected and still plugged in.
    pub ejected: bool,
    /// Its model, else the system's name of it: what a volume without a label is called.
    pub name: String,
    /// (number, the name in the partition table) of each volume that can be mounted.
    pub mountable: Vec<(u32, String)>,
}

/// A mounted volume.
pub struct Volume {
    pub disk: u32,
    pub part: u32,
    pub at: String,
    pub readonly: bool,
}

/// One row: a volume of an outside disk, or any mounted volume of another disk than the system's.
#[derive(Clone, Debug, PartialEq)]
pub struct Drive {
    pub disk: u32,
    pub part: u32,
    /// As the disk has it: untrusted, to be drawn through `files_rules::drawn`.
    pub label: String,
    /// Where it is mounted.
    pub at: Option<String>,
    pub readonly: bool,
}

/// Is `path` the folder `root` or something in it?
pub fn within(path: &str, root: &str) -> bool {
    path.strip_prefix(root).is_some_and(|rest| rest.is_empty() || rest.starts_with('/'))
}

/// The rows, by disk and partition. `labels` keeps the name each volume had while it was mounted, which is the
/// only time the system tells it.
pub fn rows(disks: &[Disk], volumes: &[Volume], labels: &mut BTreeMap<(u32, u32), String>) -> Vec<Drive> {
    let mut rows = Vec::new();
    for disk in disks {
        // a volume whose disk was pulled is not in this loop, though it may still be mounted for a moment
        for v in volumes.iter().filter(|v| v.disk == disk.id) {
            let label = String::from(v.at.rsplit('/').next().unwrap_or_default());
            labels.insert((v.disk, v.part), label.clone());
            rows.push(Drive { disk: v.disk, part: v.part, label, at: Some(v.at.clone()), readonly: v.readonly });
        }
        if !disk.external || disk.ejected {
            continue;
        }
        for (part, name) in &disk.mountable {
            if volumes.iter().any(|v| v.disk == disk.id && v.part == *part) {
                continue;
            }
            let known = labels.get(&(disk.id, *part)).filter(|l| !l.is_empty());
            let label = known.cloned().unwrap_or_else(|| if name.is_empty() { disk.name.clone() } else { name.clone() });
            rows.push(Drive { disk: disk.id, part: *part, label, at: None, readonly: false });
        }
    }
    rows.sort_by_key(|d| (d.disk, d.part));
    rows
}

/// The mount points that no longer hold the volume they held: the disk left or was ejected, also when another
/// one has taken the same folder since.
pub fn gone(before: &[Drive], now: &[Drive]) -> Vec<String> {
    before
        .iter()
        .filter_map(|b| {
            let at = b.at.as_ref()?;
            let same = now.iter().any(|n| (n.disk, n.part) == (b.disk, b.part) && n.at.as_ref() == Some(at));
            (!same).then(|| at.clone())
        })
        .collect()
}

/// The mounted volume that `path` is on.
pub fn holding<'a>(drives: &'a [Drive], path: &str) -> Option<&'a Drive> {
    drives.iter().find(|d| d.at.as_deref().is_some_and(|at| within(path, at)))
}

/// May nothing be written at `path`?
pub fn read_only(drives: &[Drive], path: &str) -> bool {
    holding(drives, path).is_some_and(|d| d.readonly)
}
