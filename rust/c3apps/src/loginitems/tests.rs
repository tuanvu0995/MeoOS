use super::*;
use crate::notestore::{DirEntry, Error};
use core::cell::RefCell;
use std::collections::BTreeMap;

#[derive(Default)]
struct MemFs(RefCell<BTreeMap<String, Vec<u8>>>);

impl Storage for MemFs {
    fn read(&self, path: &str, max: usize) -> Result<Vec<u8>> {
        let files = self.0.borrow();
        let data = files.get(path).ok_or(Error::NotFound)?;
        Ok(data[..data.len().min(max)].to_vec())
    }
    fn write(&self, path: &str, data: &[u8]) -> Result<()> {
        self.0.borrow_mut().insert(String::from(path), data.to_vec());
        Ok(())
    }
    fn rename(&self, from: &str, to: &str) -> Result<()> {
        let data = self.0.borrow_mut().remove(from).ok_or(Error::NotFound)?;
        self.write(to, &data)
    }
    fn remove(&self, path: &str) -> Result<()> {
        self.0.borrow_mut().remove(path).map(|_| ()).ok_or(Error::NotFound)
    }
    fn read_dir(&self, _: &str) -> Result<Vec<DirEntry>> {
        unreachable!()
    }
    fn create_dir(&self, _: &str) -> Result<()> {
        unreachable!()
    }
    fn stat(&self, path: &str) -> Option<(u32, bool)> {
        self.0.borrow().get(path).map(|d| (d.len() as u32, false))
    }
}

fn file(fs: &MemFs) -> Option<String> {
    fs.0.borrow().get("/home/u/.login-items").map(|d| String::from_utf8(d.clone()).unwrap())
}

#[test]
fn an_app_adds_and_removes_only_its_own_name() {
    let fs = MemFs::default();
    remove(&fs, "/home/u", "stickynotes").unwrap();
    assert_eq!(file(&fs), None);
    add(&fs, "/home/u/", "clock").unwrap();
    add(&fs, "/home/u", "stickynotes").unwrap();
    add(&fs, "/home/u", "stickynotes").unwrap();
    assert_eq!(file(&fs).unwrap(), "clock\nstickynotes\n");
    remove(&fs, "/home/u", "stickynotes").unwrap();
    assert_eq!(file(&fs).unwrap(), "clock\n");
}

#[test]
fn a_full_list_stays_and_junk_is_dropped() {
    let fs = MemFs::default();
    for i in 0..MAX_ITEMS {
        add(&fs, "/home/u", &format!("app{i}")).unwrap();
    }
    let full = file(&fs).unwrap();
    add(&fs, "/home/u", "late").unwrap();
    assert_eq!(file(&fs).unwrap(), full);
    fs.write("/home/u/.login-items", &[0xFF, b'\n']).unwrap();
    add(&fs, "/home/u", "clock").unwrap();
    assert_eq!(file(&fs).unwrap(), "clock\n");
}
