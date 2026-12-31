//! What the Archiver shows: the folders and files of one folder of an archive, and the texts made from names,
//! times and counts. Pure functions, tested on a host: tools/arctool-test.sh.

extern crate alloc;

use alloc::collections::BTreeMap;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// An entry of the archive, its path already cleaned (`safe_path`).
pub struct Item {
    pub path: String,
    pub is_dir: bool,
    pub size: Option<u64>,
    /// Seconds since 1970, UTC.
    pub mtime: Option<i64>,
}

/// A row of the table.
#[derive(Debug, PartialEq)]
pub struct Row {
    pub name: String,
    pub is_dir: bool,
    pub size: Option<u64>,
    pub mtime: Option<i64>,
}

/// What lies directly in `folder` (empty: the top of the archive), folders first, each group by name without
/// regard to case. A folder that the archive only implies through the paths in it is listed too.
pub fn rows(items: &[Item], folder: &str) -> Vec<Row> {
    let mut found: BTreeMap<(bool, String, &str), Row> = BTreeMap::new();
    for item in items {
        let rest = match folder {
            "" => item.path.as_str(),
            folder => match item.path.strip_prefix(folder).and_then(|r| r.strip_prefix('/')) {
                Some(rest) => rest,
                None => continue,
            },
        };
        let (name, deeper) = match rest.split_once('/') {
            Some((name, _)) => (name, true),
            None => (rest, false),
        };
        let is_dir = deeper || item.is_dir;
        let row = found.entry((!is_dir, name.to_lowercase(), name)).or_insert_with(|| Row {
            name: String::from(name),
            is_dir,
            size: None,
            mtime: None,
        });
        // what the entry itself says wins over what was implied by its contents
        if !deeper {
            row.size = item.size.filter(|_| !is_dir);
            row.mtime = item.mtime;
        }
    }
    found.into_values().collect()
}

/// The folder above `folder`; empty above the first level.
pub fn parent(folder: &str) -> &str {
    folder.rsplit_once('/').map_or("", |(parent, _)| parent)
}

/// `24 Dec 14:04` from the system's time text, `Fri Dec 24 14:04:00 +07 2026`; empty when it is not that.
pub fn short_date(text: &str) -> String {
    let mut words = text.split_whitespace().skip(1);
    match (words.next(), words.next(), words.next()) {
        (Some(month), Some(day), Some(time)) if time.len() >= 5 => format!("{day:0>2} {month} {}", &time[..5]),
        _ => String::new(),
    }
}

/// The name of the archive that compressing `names` creates.
pub fn archive_name(names: &[String]) -> String {
    match names {
        [one] => format!("{one}.zip"),
        _ => String::from("Archive.zip"),
    }
}

/// `1 item`, `6 items`.
pub fn counted(count: u64, one: &str) -> String {
    format!("{count} {one}{}", if count == 1 { "" } else { "s" })
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn item(path: &str, is_dir: bool, size: u64) -> Item {
        Item { path: String::from(path), is_dir, size: Some(size), mtime: Some(size as i64) }
    }

    #[test]
    fn folders_of_an_archive() {
        let items = [item("b.txt", false, 2), item("A.txt", false, 1), item("z/deep/f", false, 3), item("z", true, 0)];
        let names = |rows: &[Row]| rows.iter().map(|r| (r.name.clone(), r.is_dir)).collect::<Vec<_>>();
        let top = rows(&items, "");
        assert_eq!(names(&top), [("z".into(), true), ("A.txt".into(), false), ("b.txt".into(), false)]);
        assert_eq!((top[0].size, top[0].mtime, top[2].size), (None, Some(0), Some(2)));
        assert_eq!(names(&rows(&items, "z")), [("deep".into(), true)]);
        assert_eq!(rows(&items, "z/deep")[0].size, Some(3));
        assert!(rows(&items, "no").is_empty());
        assert_eq!((parent("z/deep"), parent("z"), parent("")), ("z", "", ""));
    }

    #[test]
    fn texts() {
        assert_eq!(short_date("Fri Dec 4 09:05:00 +07 2026"), "04 Dec 09:05");
        assert_eq!(short_date(""), "");
        assert_eq!(archive_name(&vec!["src".into()]), "src.zip");
        assert_eq!(archive_name(&vec!["a".into(), "b".into()]), "Archive.zip");
        assert_eq!((counted(1, "item"), counted(0, "item")), ("1 item".into(), "0 items".into()));
    }
}
