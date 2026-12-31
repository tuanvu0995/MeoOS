//! The pictures of one folder, in natural order: "img2" comes before "img10", and case does not matter.
//! The app gives the names of the folder's files; this module never touches the file system.

use alloc::string::String;
use alloc::vec::Vec;
use core::cmp::Ordering;

/// Name endings of the files that are shown.
const ENDINGS: [&str; 5] = ["jpg", "jpeg", "png", "gif", "bmp"];

/// A picture by its name. Hidden files (leading dot) are left out, temporary files of `save` among them.
pub fn is_picture(name: &str) -> bool {
    !name.starts_with('.')
        && name.rsplit_once('.').is_some_and(|(_, e)| ENDINGS.iter().any(|k| e.eq_ignore_ascii_case(k)))
}

/// Order of two names: runs of digits count as numbers, letters without case. Equal only for equal names.
pub fn natural(a: &str, b: &str) -> Ordering {
    let (mut x, mut y) = (a, b);
    loop {
        let (Some(p), Some(q)) = (x.chars().next(), y.chars().next()) else {
            return x.len().cmp(&y.len()).then_with(|| a.cmp(b));
        };
        let step = if p.is_ascii_digit() && q.is_ascii_digit() {
            let digits = |s: &str| s.find(|c: char| !c.is_ascii_digit()).unwrap_or(s.len());
            let (m, n) = (digits(x), digits(y));
            let (u, v) = (x[..m].trim_start_matches('0'), y[..n].trim_start_matches('0'));
            let order = u.len().cmp(&v.len()).then_with(|| u.cmp(v));
            (x, y) = (&x[m..], &y[n..]);
            order
        } else {
            (x, y) = (&x[p.len_utf8()..], &y[q.len_utf8()..]);
            p.to_lowercase().cmp(q.to_lowercase())
        };
        if step != Ordering::Equal {
            return step;
        }
    }
}

/// The list and the place in it.
pub struct Folder {
    names: Vec<String>,
    at: usize,
}

impl Folder {
    /// `current` is the opened file. It is in the list even when its name does not look like a picture.
    pub fn new(files: impl IntoIterator<Item = String>, current: &str) -> Folder {
        let mut names: Vec<String> = files.into_iter().filter(|n| is_picture(n) || n == current).collect();
        if !names.iter().any(|n| n == current) {
            names.push(String::from(current));
        }
        names.sort_by(|a, b| natural(a, b));
        names.dedup();
        let at = names.iter().position(|n| n == current).unwrap_or(0);
        Folder { names, at }
    }

    /// None when the last picture was removed.
    pub fn current(&self) -> Option<&str> {
        self.names.get(self.at).map(String::as_str)
    }

    /// (4, 12) for "4 of 12".
    pub fn position(&self) -> (usize, usize) {
        (if self.names.is_empty() { 0 } else { self.at + 1 }, self.names.len())
    }

    /// Go `by` pictures on (back when negative), around the ends.
    pub fn step(&mut self, by: isize) -> Option<&str> {
        let n = self.names.len();
        if n > 0 {
            self.at = (self.at + by.rem_euclid(n as isize) as usize) % n;
        }
        self.current()
    }

    pub fn first(&mut self) -> Option<&str> {
        self.at = 0;
        self.current()
    }

    pub fn last(&mut self) -> Option<&str> {
        self.at = self.names.len().saturating_sub(1);
        self.current()
    }

    /// The current file is gone (moved to Trash): show the one that followed, or the new last one.
    pub fn remove_current(&mut self) -> Option<&str> {
        if self.at < self.names.len() {
            self.names.remove(self.at);
            self.at = self.at.min(self.names.len().saturating_sub(1));
        }
        self.current()
    }

    /// The folder was read again. The place stays on the current file, or where that file would have been.
    pub fn refresh(&mut self, files: impl IntoIterator<Item = String>) {
        let current = self.current().map(String::from).unwrap_or_default();
        let mut names: Vec<String> = files.into_iter().filter(|n| is_picture(n) || *n == current).collect();
        names.sort_by(|a, b| natural(a, b));
        let at = names.partition_point(|n| natural(n, &current) == Ordering::Less);
        self.at = at.min(names.len().saturating_sub(1));
        self.names = names;
    }

    /// Put a file that was just written into the list and go to it (after "Save as" in the same folder).
    pub fn add(&mut self, name: &str) {
        self.at = match self.names.binary_search_by(|n| natural(n, name)) {
            Ok(at) => at,
            Err(at) => {
                self.names.insert(at, String::from(name));
                at
            }
        };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn list(names: &[&str]) -> Vec<String> {
        names.iter().map(|n| String::from(*n)).collect()
    }

    #[test]
    fn natural_order() {
        let mut v = ["img10.png", "IMG2.png", "img1.png", "a.jpg", "img02.png", "ảnh.jpg", "img.png", "img2b.png"];
        v.sort_by(|a, b| natural(a, b));
        assert_eq!(v, ["a.jpg", "img.png", "img1.png", "IMG2.png", "img02.png", "img2b.png", "img10.png", "ảnh.jpg"]);
        assert_eq!(natural("99999999999999999999999.jpg", "100000000000000000000000.jpg"), Ordering::Less);
        assert_eq!(natural("a.jpg", "a.jpg"), Ordering::Equal);
    }

    #[test]
    fn only_pictures() {
        for yes in ["a.JPG", "b.jpeg", "c.Png", "d.gif", "e.bmp"] {
            assert!(is_picture(yes), "{yes}");
        }
        for no in ["a.txt", "jpg", ".a.jpg", "a.jpg.part", ""] {
            assert!(!is_picture(no), "{no}");
        }
    }

    #[test]
    fn walking() {
        let mut f = Folder::new(list(&["b.png", "notes.txt", "a.png", "c.png"]), "b.png");
        assert_eq!((f.current(), f.position()), (Some("b.png"), (2, 3)));
        assert_eq!(f.step(1), Some("c.png"));
        assert_eq!(f.step(1), Some("a.png"), "around the end");
        assert_eq!(f.step(-1), Some("c.png"));
        assert_eq!(f.step(-7), Some("b.png"));
        assert_eq!(f.remove_current(), Some("c.png"));
        assert_eq!(f.remove_current(), Some("a.png"), "the last one was removed");
        assert_eq!(f.remove_current(), None);
        assert_eq!(f.step(1), None);
        assert_eq!(f.position(), (0, 0));
    }

    #[test]
    fn changes_in_the_folder() {
        let mut f = Folder::new(list(&["a.png", "c.png", "e.png"]), "c.png");
        f.refresh(list(&["a.png", "b.png", "c.png"]));
        assert_eq!((f.current(), f.position()), (Some("c.png"), (3, 3)));
        f.refresh(list(&["a.png", "d.png"]));
        assert_eq!(f.current(), Some("d.png"), "where c.png was");
        f.add("b.png");
        assert_eq!((f.current(), f.position()), (Some("b.png"), (2, 3)));
        assert_eq!(Folder::new(list(&[]), "x").current(), Some("x"));
    }
}
