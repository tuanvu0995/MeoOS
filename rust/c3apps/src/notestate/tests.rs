use super::*;
use crate::notestore::{DirEntry, Error};
use alloc::vec;
use core::cell::RefCell;
use std::collections::BTreeMap;

#[test]
fn saves_a_second_after_the_last_change() {
    let mut a = Autosave::default();
    assert!(!a.pending() && !a.due(5000));
    a.changed(100);
    a.changed(900);
    assert!(a.pending() && !a.due(1899));
    assert_eq!((a.wait_ms(1000), a.wait_ms(5000)), (900, 0));
    assert!(a.due(1900));
    a.clear();
    assert!(!a.due(9000));
    a.changed(u32::MAX - 10); // the millisecond counter wraps
    assert!(!a.due(500) && a.due(1000));
}

#[test]
fn a_match_is_as_long_as_the_query_in_characters() {
    assert_eq!(match_range("Một Hai", 0, "một"), (0, "Một".len()));
    assert_eq!(match_range("abc", 2, "xyz"), (2, 3));
    assert_eq!(match_range("é", 1, "a"), (0, 2));
    assert_eq!(match_range("abc", 9, "a"), (3, 3));
}

#[test]
fn window_state_survives_writing_and_reading() {
    let mut w = Windows::default();
    w.open("sticky-01.md", 8);
    w.open("sticky-02.md", 8);
    let s = w.get_mut("sticky-01.md").unwrap();
    (s.pos, s.size) = (Some((40, -3)), Size::L);
    assert_eq!(Windows::parse(&w.to_text()), w);
    assert_eq!(w.get("sticky-02.md").unwrap().color, 1);
}

#[test]
fn bad_lines_and_values_are_left_out() {
    let w = Windows::parse("\nnotes.md open=1\nsticky-03.md x=5 size=Q color=mauve open=1 junk a=b\nsticky-03.md open=0\n");
    assert_eq!(w.open_names(), ["sticky-03.md"]);
    let s = w.get("sticky-03.md").unwrap();
    assert_eq!((s.pos, s.size, s.color), (None, Size::M, 0));
}

#[test]
fn opening_past_the_limit_hides_the_oldest() {
    let mut w = Windows::default();
    for n in ["sticky-01.md", "sticky-02.md", "sticky-03.md"] {
        w.open(n, 2);
    }
    assert_eq!(w.open_names(), ["sticky-02.md", "sticky-03.md"]);
    w.open("sticky-01.md", 1);
    assert_eq!(w.open_names(), ["sticky-01.md"]);
    w.close("sticky-01.md");
    assert!(w.open_names().is_empty());
    w.keep_only(&[String::from("sticky-02.md")]);
    assert!(w.get("sticky-01.md").is_none() && w.get("sticky-02.md").is_some());
}

#[derive(Default)]
struct Files(RefCell<BTreeMap<String, Option<Vec<u8>>>>); // None: a folder

impl Storage for Files {
    fn read(&self, path: &str, max: usize) -> Result<Vec<u8>> {
        match self.0.borrow().get(path) {
            Some(Some(d)) => Ok(d[..d.len().min(max)].to_vec()),
            _ => Err(Error::NotFound),
        }
    }
    fn write(&self, path: &str, data: &[u8]) -> Result<()> {
        self.0.borrow_mut().insert(path.into(), Some(data.to_vec()));
        Ok(())
    }
    fn rename(&self, from: &str, to: &str) -> Result<()> {
        let data = self.0.borrow_mut().remove(from).ok_or(Error::NotFound)?;
        self.0.borrow_mut().insert(to.into(), data);
        Ok(())
    }
    fn remove(&self, path: &str) -> Result<()> {
        self.0.borrow_mut().remove(path).map(|_| ()).ok_or(Error::NotFound)
    }
    fn read_dir(&self, _: &str) -> Result<Vec<DirEntry>> {
        Ok(vec![])
    }
    fn create_dir(&self, path: &str) -> Result<()> {
        self.0.borrow_mut().insert(path.into(), None);
        Ok(())
    }
    fn stat(&self, path: &str) -> Option<(u32, bool)> {
        self.0.borrow().get(path).map(|d| (d.as_ref().map_or(0, |d| d.len() as u32), d.is_none()))
    }
}

#[test]
fn the_state_file_is_made_with_its_folders() {
    let fs = Files::default();
    assert_eq!(load_windows(&fs, "/root"), Windows::default());
    let mut w = Windows::default();
    w.open("sticky-01.md", 1);
    save_windows(&fs, "/root/", &w).unwrap();
    assert_eq!(load_windows(&fs, "/root"), w);
    let names: Vec<String> = fs.0.borrow().keys().cloned().collect();
    assert_eq!(names, ["/root/.appdata", "/root/.appdata/sticky-notes", "/root/.appdata/sticky-notes/windows.conf"]);
}

#[test]
fn the_task_name_is_a_column_of_its_own() {
    let tasks = "PID PRI STATE STACK_USED STACK_SIZE RUNTIME_MS NAME ESSENTIAL\n4 2 2 100 8192 5 sh 0\n13 2 2 100 16384 7 sticky 0\n15 2 1 100 16384 7 sticky 0\ngarbage\n";
    assert_eq!(other_tasks(tasks, "sticky", 15), [13]);
    assert!(other_tasks(tasks, "0", 15).is_empty() && other_tasks("", "sticky", 1).is_empty());
}
