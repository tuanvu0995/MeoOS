// Host test of the copy and move engine against a file system in memory (run by tools/test-input.sh).
extern crate alloc;
// the engine names the toolkit crate: here this crate stands for it
extern crate self as meokit;
#[path = "../sdk/rust/meokit/src/partname.rs"]
pub mod partname;
#[path = "../rust/c3apps/src/copyjob.rs"]
mod copyjob;
use copyjob::*;
use std::collections::BTreeMap;

/// Folders are None, files Some(content). Paths under /usb are a second drive.
#[derive(Default)]
struct Fake {
    nodes: BTreeMap<String, Option<Vec<u8>>>,
    fail_append: bool,
    /// (a folder's other name, where it really is): what a symbolic link to a folder does to paths
    alias: Option<(&'static str, &'static str)>,
    /// Entries that are symbolic links.
    links: Vec<String>,
    /// (a link, what it names)
    targets: Vec<(&'static str, &'static str)>,
    fail_rename: bool,
    /// A folder whose real place cannot be told.
    unresolvable: Option<&'static str>,
    lose_on_close: bool,
    /// Looks at a volume sync before it answers, and whether it fails.
    settle_wait: u32,
    fail_settle: bool,
    log: Vec<String>,
}

impl Fake {
    fn new(items: &[(&str, Option<&str>)]) -> Fake {
        let mut f = Fake::default();
        for (p, c) in [("/", None), ("/a", None), ("/b", None), ("/usb", None)].iter().chain(items) {
            f.nodes.insert((*p).into(), c.map(|s| s.as_bytes().to_vec()));
        }
        f
    }
    fn text(&self, p: &str) -> Option<&str> {
        self.nodes.get(p)?.as_deref().map(|b| std::str::from_utf8(b).unwrap())
    }
    fn has(&self, p: &str) -> bool {
        self.nodes.contains_key(p)
    }
    /// A link at `at` that names `target`.
    fn link(&mut self, at: &'static str, target: &'static str) {
        self.nodes.insert(at.into(), Some(target.as_bytes().to_vec()));
        self.links.push(at.into());
        self.targets.push((at, target));
    }
    /// Every entry but those named is as it was, byte for byte.
    fn unchanged_but(&self, before: &BTreeMap<String, Option<Vec<u8>>>, chosen: &[&str]) {
        for (path, content) in before {
            if !chosen.contains(&path.as_str()) {
                assert_eq!(self.nodes.get(path), Some(content), "{path}");
            }
        }
    }
    fn names(&self) -> Vec<&str> {
        self.nodes.keys().map(|s| s.as_str()).collect()
    }
}

impl Disk for Fake {
    fn stat(&mut self, p: &str) -> Option<Stat> {
        self.nodes.get(p).map(|c| Stat { is_dir: c.is_none(), is_link: self.links.iter().any(|l| l == p), size: c.as_ref().map_or(0, |b| b.len() as u64) })
    }
    fn list(&mut self, dir: &str) -> Result<Vec<(String, Stat)>, String> {
        let pre = format!("{}/", dir.trim_end_matches('/'));
        let names: Vec<String> = self.nodes.keys().filter_map(|k| k.strip_prefix(&pre)).filter(|r| !r.is_empty() && !r.contains('/')).map(String::from).collect();
        Ok(names.into_iter().map(|n| { let s = self.stat(&format!("{}{}", pre, n)).unwrap(); (n, s) }).collect())
    }
    fn real_folder(&mut self, dir: &str) -> Option<String> {
        if self.unresolvable == Some(dir) {
            return None;
        }
        Some(match self.alias {
            Some((link, real)) if dir == link => real.into(),
            Some((link, real)) if dir.starts_with(&format!("{}/", link)) => format!("{}{}", real, &dir[link.len()..]),
            _ => dir.into(),
        })
    }
    fn real_path(&mut self, path: &str) -> Option<String> {
        let mut path = String::from(path);
        for _ in 0..40 {
            match self.targets.iter().find(|t| t.0 == path) {
                Some(t) => path = t.1.into(),
                None => return self.has(&path).then_some(path),
            }
        }
        None
    }
    fn replace(&mut self, from: &str, to: &str) -> Result<(), String> {
        assert!(self.nodes.get(to).is_some_and(|n| n.is_some()), "replace of no file: {}", to);
        assert_eq!(self.drive(from), self.drive(to), "replace across drives");
        if self.fail_rename {
            return Err("refused".into());
        }
        let v = self.nodes.remove(from).ok_or("missing")?;
        self.nodes.insert(to.into(), v);
        self.log.push(format!("replace {} {}", from, to));
        Ok(())
    }
    fn drive(&mut self, p: &str) -> u32 {
        p.starts_with("/usb") as u32
    }
    fn make_dir(&mut self, p: &str) -> Result<(), String> {
        assert!(!self.has(p), "mkdir over {}", p);
        self.nodes.insert(p.into(), None);
        Ok(())
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<(), String> {
        assert!(!self.has(to), "rename over {}", to);
        assert_eq!(self.drive(from), self.drive(to), "rename across drives");
        if self.fail_rename {
            return Err("refused".into());
        }
        let keys: Vec<String> = self.nodes.keys().filter(|k| *k == from || k.starts_with(&format!("{}/", from))).cloned().collect();
        for k in keys {
            let v = self.nodes.remove(&k).unwrap();
            self.nodes.insert(format!("{}{}", to, &k[from.len()..]), v);
        }
        self.log.push(format!("rename {} {}", from, to));
        Ok(())
    }
    fn remove(&mut self, p: &str) -> Result<(), String> {
        if self.nodes.get(p) == Some(&None) && !self.list(p)?.is_empty() {
            return Err("not empty".into());
        }
        self.nodes.remove(p).ok_or("missing")?;
        self.log.push(format!("remove {}", p));
        Ok(())
    }
    fn read_at(&mut self, p: &str, off: u64, buf: &mut [u8]) -> Result<usize, String> {
        let data = self.nodes[p].as_ref().unwrap();
        let n = (data.len() - off as usize).min(buf.len()).min(4);
        buf[..n].copy_from_slice(&data[off as usize..off as usize + n]);
        Ok(n)
    }
    fn create_new(&mut self, p: &str) -> Result<(), String> {
        assert!(!self.has(p), "create over {}", p);
        self.nodes.insert(p.into(), Some(Vec::new()));
        Ok(())
    }
    fn append(&mut self, p: &str, d: &[u8]) -> Result<(), String> {
        if self.fail_append {
            return Err("disk full".into());
        }
        self.nodes.get_mut(p).unwrap().as_mut().unwrap().extend_from_slice(d);
        Ok(())
    }
    fn sync(&mut self, p: &str) -> Result<(), String> {
        self.log.push(format!("sync {}", p));
        Ok(())
    }
    fn settle(&mut self, p: &str) -> Option<Result<(), String>> {
        assert!(self.has(p), "settle by {}", p);
        if self.settle_wait > 0 {
            self.settle_wait -= 1;
            return None;
        }
        self.log.push(format!("settle {}", p));
        Some(if self.fail_settle { Err("Input/output error".into()) } else { Ok(()) })
    }
    fn close(&mut self, p: &str) {
        if self.lose_on_close {
            self.nodes.get_mut(p).unwrap().as_mut().unwrap().pop();
        }
    }
}

fn job(d: &mut Fake, src: &[&str], into: &str, cut: bool) -> Job {
    let src: Vec<String> = src.iter().map(|s| s.to_string()).collect();
    Job::new(d, &src, into, cut).unwrap()
}

fn run(d: &mut Fake, j: &mut Job) -> Status {
    for _ in 0..10_000 {
        if *j.step(d) != Status::Working {
            return j.status().clone();
        }
    }
    panic!("does not end");
}

#[test]
fn copy_a_tree() {
    let mut d = Fake::new(&[("/a/t", None), ("/a/t/x", Some("hello world")), ("/a/t/sub", None), ("/a/t/sub/y", Some("yy"))]);
    let mut j = job(&mut d, &["/a/t"], "/b", false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!((d.text("/b/t/x"), d.text("/b/t/sub/y"), d.text("/a/t/x")), (Some("hello world"), Some("yy"), Some("hello world")));
    assert_eq!((j.bytes_done, j.bytes_total), (13, 13));
    assert!(!d.names().iter().any(|n| n.ends_with(".part")));
}

#[test]
fn move_on_one_drive_is_a_rename() {
    let mut d = Fake::new(&[("/a/x", Some("1"))]);
    let mut j = job(&mut d, &["/a/x"], "/b", true);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.log, ["rename /a/x /b/x"]);
}

#[test]
fn move_across_drives_removes_after_the_copy_is_flushed() {
    let mut d = Fake::new(&[("/a/t", None), ("/a/t/x", Some("data"))]);
    let mut j = job(&mut d, &["/a/t"], "/usb", true);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.log, ["sync /usb/t/.x.part", "rename /usb/t/.x.part /usb/t/x", "sync /usb/t/x", "remove /a/t/x", "remove /a/t"]);
}

#[test]
fn clashes_wait_for_an_answer() {
    let mut d = Fake::new(&[("/a/x", Some("new")), ("/b/x", Some("old"))]);
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(c) if c.can_replace));
    assert_eq!(d.text("/b/x"), Some("old"));
    j.answer(Answer::Skip, false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.text("/b/x"), Some("old"));

    let mut j = job(&mut d, &["/a/x"], "/b", false);
    run(&mut d, &mut j);
    j.answer(Answer::KeepBoth, false);
    run(&mut d, &mut j);
    assert_eq!((d.text("/b/x"), d.text("/b/x (copy)")), (Some("old"), Some("new")));

    let mut j = job(&mut d, &["/a/x"], "/b", false);
    run(&mut d, &mut j);
    j.answer(Answer::Replace, false);
    run(&mut d, &mut j);
    assert_eq!(d.text("/b/x"), Some("new"));
}

#[test]
fn replace_merges_folders_and_holds_for_all() {
    let mut d = Fake::new(&[
        ("/a/t", None), ("/a/t/x", Some("new x")), ("/a/t/y", Some("new y")),
        ("/b/t", None), ("/b/t/x", Some("old")), ("/b/t/y", Some("old")), ("/b/t/keep", Some("k")),
    ]);
    let mut j = job(&mut d, &["/a/t"], "/b", true);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(c) if c.is_dir));
    j.answer(Answer::Replace, true);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!((d.text("/b/t/x"), d.text("/b/t/y"), d.text("/b/t/keep")), (Some("new x"), Some("new y"), Some("k")));
    assert!(!d.has("/a/t"));
}

#[test]
fn a_file_never_replaces_a_folder_or_itself() {
    let mut d = Fake::new(&[("/a/x", Some("1")), ("/b/x", None)]);
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(c) if !c.can_replace));
    j.answer(Answer::Replace, false);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(_)));
    // a copy into its own folder is a second file, without a question
    let mut j = job(&mut d, &["/a/x"], "/a", false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!((d.text("/a/x (copy)"), j.placed.as_slice()), (Some("1"), &["x (copy)".to_string()][..]));
    // moving something to where it is does nothing
    let mut j = job(&mut d, &["/a/x"], "/a", true);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.text("/a/x"), Some("1"));
}

#[test]
fn never_into_itself() {
    let mut d = Fake::new(&[("/a/t", None), ("/a/t/sub", None)]);
    for into in ["/a/t", "/a/t/sub"] {
        assert!(Job::new(&mut d, &["/a/t".to_string()], into, false).is_err());
    }
}

#[test]
fn cancel_and_errors_remove_only_the_half_written_file() {
    let mut d = Fake::new(&[("/a/x", Some("first")), ("/a/y", Some("a long second file"))]);
    let mut j = job(&mut d, &["/a/x", "/a/y"], "/b", false);
    while !d.has("/b/.y.part") || d.text("/b/.y.part") == Some("") {
        j.step(&mut d);
    }
    j.cancel(&mut d);
    assert_eq!(*j.status(), Status::Cancelled);
    assert_eq!(d.names(), ["/", "/a", "/a/x", "/a/y", "/b", "/b/x", "/usb"]);

    d.fail_append = true;
    let mut j = job(&mut d, &["/a/y"], "/usb", true);
    assert_eq!(run(&mut d, &mut j), Status::Failed("disk full".into()));
    assert!(d.has("/a/y") && !d.has("/usb/.y.part") && !d.has("/usb/y"));
}

#[test]
fn a_job_that_failed_says_how_many_items_are_not_done() {
    let mut d = Fake::new(&[("/a/x", Some("one")), ("/a/t", None), ("/a/t/y", Some("two")), ("/a/z", Some("three"))]);
    let mut j = job(&mut d, &["/a/x", "/a/t", "/a/z"], "/usb", false);
    assert_eq!(j.left(), (3, 3));
    while !d.has("/usb/t") {
        j.step(&mut d);
    }
    d.fail_append = true;
    assert_eq!(run(&mut d, &mut j), Status::Failed("disk full".into()));
    assert_eq!(j.left(), (2, 3)); // the folder is half done, the last file not begun
}

#[test]
fn another_drive_is_stored_before_a_job_is_done() {
    let mut d = Fake::new(&[("/a/x", Some("one")), ("/a/e", None)]);
    d.settle_wait = 3;
    let mut j = job(&mut d, &["/a/x"], "/usb", false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.log.iter().filter(|l| l.starts_with("settle")).collect::<Vec<_>>(), ["settle /usb/x"]);
    // the system's own drive is not waited for
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    d.log.clear();
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert!(!d.log.iter().any(|l| l.starts_with("settle")));
    // only a folder: a file made for it names the volume, and is gone after
    let mut j = job(&mut d, &["/a/e"], "/usb", true);
    d.log.clear();
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert!(d.log.iter().any(|l| l.starts_with("settle /usb/.")) && d.has("/usb/e") && !d.has("/a/e"));
    assert!(!d.names().iter().any(|n| n.ends_with(".part")));
}

#[test]
fn a_move_to_the_systems_drive_is_stored_before_an_original_goes() {
    // folders only: no file of them has been waited for when the first original is to go
    let mut d = Fake::new(&[("/usb/t", None), ("/usb/t/sub", None)]);
    let mut j = job(&mut d, &["/usb/t"], "/a", true);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    let stored = d.log.iter().position(|l| l.starts_with("settle /a/.")).expect("the system's drive is not waited for");
    let gone = d.log.iter().position(|l| l.starts_with("remove /usb/")).expect("no original went");
    assert!(stored < gone, "{:?}", d.log);
    assert!(d.has("/a/t/sub") && !d.has("/usb/t") && !d.names().iter().any(|n| n.ends_with(".part")), "{:?}", d.names());
    // a file: the file itself is waited for, as it was
    let mut d = Fake::new(&[("/usb/x", Some("one"))]);
    let mut j = job(&mut d, &["/usb/x"], "/a", true);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.log, ["sync /a/.x.part", "rename /a/.x.part /a/x", "sync /a/x", "remove /usb/x"]);
    // and when the drive cannot be told to keep it, the originals stay
    let mut d = Fake::new(&[("/usb/t", None)]);
    d.fail_settle = true;
    let mut j = job(&mut d, &["/usb/t"], "/a", true);
    assert!(matches!(run(&mut d, &mut j), Status::Failed(_)));
    assert!(d.has("/usb/t"));
}

#[test]
fn what_is_not_synced_is_not_counted_when_the_drive_goes() {
    let files = [("/a/x", Some("one")), ("/a/y", Some("two")), ("/a/z", Some("three"))];
    // a copy that stops before the sync at its end: none of what was written counts
    let mut d = Fake::new(&files);
    d.settle_wait = usize::MAX as u32;
    let mut j = job(&mut d, &["/a/x", "/a/y", "/a/z"], "/usb", false);
    for _ in 0..100 {
        j.step(&mut d);
    }
    assert!(d.has("/usb/x") && d.has("/usb/z"));
    j.drive_gone();
    j.cancel(&mut d);
    assert_eq!(j.unstored(), (3, 3));
    assert!(j.standing().is_empty(), "{:?}", j.standing());
    // a sync that fails says the same
    let mut d = Fake::new(&files);
    d.fail_settle = true;
    let mut j = job(&mut d, &["/a/x", "/a/y", "/a/z"], "/usb", false);
    assert!(matches!(run(&mut d, &mut j), Status::Failed(_)));
    assert_eq!((j.unstored(), j.standing().len()), ((3, 3), 0));
    // a move syncs after each file: those before the one under way count
    let mut d = Fake::new(&files);
    let mut j = job(&mut d, &["/a/x", "/a/y", "/a/z"], "/usb", true);
    while d.has("/a/x") {
        j.step(&mut d);
    }
    j.step(&mut d); // the second is under way
    j.drive_gone();
    j.cancel(&mut d);
    assert_eq!(j.unstored(), (2, 3));
    assert_eq!(j.standing(), [("/a/x".to_string(), "/usb/x".to_string())]);
    // a job that ends well has stored all of them
    let mut d = Fake::new(&files);
    let mut j = job(&mut d, &["/a/x", "/a/y", "/a/z"], "/usb", false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!((j.unstored(), j.standing().len()), ((0, 3), 3));
}

#[test]
fn a_volume_that_cannot_be_stored_fails_the_job() {
    let mut d = Fake::new(&[("/a/x", Some("one"))]);
    d.fail_settle = true;
    let mut j = job(&mut d, &["/a/x"], "/usb", false);
    assert_eq!(run(&mut d, &mut j), Status::Failed("Cannot write to the drive: Input/output error".into()));
}

#[test]
fn a_name_taken_while_writing_is_asked_again() {
    let mut d = Fake::new(&[("/a/x", Some("a long enough file"))]);
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    j.step(&mut d);
    d.nodes.insert("/b/x".into(), Some(b"someone".to_vec()));
    assert!(matches!(run(&mut d, &mut j), Status::Asking(_)));
    assert_eq!(d.text("/b/x"), Some("someone"));
}

#[test]
fn jobs_of_one_drive_wait_their_turn() {
    let mut d = Fake::new(&[("/a/x", Some("12345678")), ("/a/y", Some("1"))]);
    let mut q = Queue::default();
    let (one, two, other) = (job(&mut d, &["/a/x"], "/b", false), job(&mut d, &["/a/y"], "/b", false), job(&mut d, &["/a/y"], "/usb", false));
    q.add(one);
    q.add(two);
    q.add(other);
    q.step(&mut d);
    q.step(&mut d);
    assert!(!d.has("/b/y") && !d.has("/b/.y.part"));
    assert!(d.has("/usb/.y.part") || d.has("/usb/y"));
    for _ in 0..100 {
        q.step(&mut d);
    }
    assert!(q.jobs.iter().all(|j| *j.status() == Status::Done));
    assert_eq!(d.text("/b/y"), Some("1"));
}

#[test]
fn only_a_file_at_stake_waits_for_the_disk() {
    // a new copy does not
    let mut d = Fake::new(&[("/a/x", Some("new"))]);
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.log, ["rename /b/.x.part /b/x"]);
    // one that replaces a file does, before the old one is touched
    let mut d = Fake::new(&[("/a/x", Some("new")), ("/b/x", Some("old"))]);
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(_)));
    j.answer(Answer::Replace, false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.log, ["sync /b/.x.part", "replace /b/.x.part /b/x"]);
}

#[test]
fn a_file_that_lost_data_on_closing_gets_no_name() {
    let mut d = Fake::new(&[("/a/x", Some("content"))]);
    d.lose_on_close = true;
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    assert!(matches!(run(&mut d, &mut j), Status::Failed(_)));
    assert!(!d.has("/b/x") && !d.has("/b/.x.part"));
}

#[test]
fn a_link_on_the_way_does_not_make_one_folder_two() {
    // "/b/shortcut" is a link to "/a": pasting there is pasting into the file's own folder
    let alias = Some(("/b/shortcut", "/a"));
    let mut d = Fake::new(&[("/a/f", Some("only copy")), ("/a/d", None), ("/a/d/x", Some("x"))]);
    d.alias = alias;
    // cut and paste there: it is where it should be, nothing happens
    let mut j = job(&mut d, &["/a/f"], "/b/shortcut", true);
    assert!(matches!(run(&mut d, &mut j), Status::Done));
    assert_eq!(d.text("/a/f"), Some("only copy"));
    assert!(!d.log.iter().any(|l| l.starts_with("remove") || l.starts_with("rename")), "{:?}", d.log);
    // a folder into itself by its other name is refused
    let mut d = Fake::new(&[("/a/d", None)]);
    d.alias = alias;
    assert!(Job::new(&mut d, &["/a/d".into()], "/b/shortcut/d", false).is_err());
}

#[test]
fn a_link_is_moved_but_not_copied() {
    let mut d = Fake::new(&[("/a/d", None), ("/a/d/f", Some("f")), ("/a/d/l", Some("what it leads to"))]);
    d.links.push("/a/d/l".into());
    let mut j = job(&mut d, &["/a/d"], "/b", false);
    assert!(matches!(run(&mut d, &mut j), Status::Failed(why) if why.contains("symbolic link")));
    assert_eq!(d.text("/b/d/f"), Some("f"));
    assert!(!d.has("/b/d/l"), "a link was followed into the copy");
    // on one drive a move is a rename, links and all
    let mut j = job(&mut d, &["/a/d"], "/a", true);
    assert!(matches!(run(&mut d, &mut j), Status::Done));
}

#[test]
fn a_cut_link_never_replaces_what_it_leads_to() {
    // /b/f leads to /a/f: pasting the link over that file would leave a link to itself and no content
    let mut d = Fake::new(&[("/a/f", Some("only copy")), ("/a/other", Some("o"))]);
    d.link("/b/f", "/a/f");
    let before = d.nodes.clone();
    let mut j = job(&mut d, &["/b/f"], "/a", true);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(c) if !c.can_replace));
    j.answer(Answer::Replace, false);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(_)));
    d.unchanged_but(&before, &[]);
}

#[test]
fn nor_any_link_on_the_way_to_it() {
    // /c/f leads to /b/f, which leads to /a/f
    let mut d = Fake::new(&[("/a/f", Some("only copy")), ("/c", None)]);
    d.link("/b/f", "/a/f");
    d.link("/c/f", "/b/f");
    let before = d.nodes.clone();
    let mut j = job(&mut d, &["/c/f"], "/b", true);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(c) if !c.can_replace));
    d.unchanged_but(&before, &[]);
}

#[test]
fn a_refused_rename_loses_neither_file() {
    for (into, temp) in [("/b", false), ("/usb", true)] {
        let mut d = Fake::new(&[("/a/x", Some("new")), ("/b/x", Some("old")), ("/usb/x", Some("old"))]);
        d.fail_rename = true;
        let before = d.nodes.clone();
        let mut j = job(&mut d, &["/a/x"], into, true);
        run(&mut d, &mut j);
        j.answer(Answer::Replace, false);
        assert!(matches!(run(&mut d, &mut j), Status::Failed(_)), "{into} {temp}");
        d.unchanged_but(&before, &[]);
    }
}

#[test]
fn where_the_place_cannot_be_told_nothing_is_replaced() {
    let mut d = Fake::new(&[("/a/x", Some("new")), ("/b/x", Some("old"))]);
    d.unresolvable = Some("/b");
    let mut j = job(&mut d, &["/a/x"], "/b", false);
    assert!(matches!(run(&mut d, &mut j), Status::Asking(c) if !c.can_replace));
}

#[test]
fn a_link_that_will_be_left_out_is_not_asked_about() {
    let mut d = Fake::new(&[("/a/d", None), ("/b/d", None), ("/b/d/l", Some("mine"))]);
    d.link("/a/d/l", "/a/x");
    let before = d.nodes.clone();
    let mut j = job(&mut d, &["/a/d/l"], "/b/d", false);
    assert!(matches!(run(&mut d, &mut j), Status::Failed(why) if why.contains("symbolic link")));
    d.unchanged_but(&before, &[]);
}

#[test]
fn a_move_changes_only_what_was_chosen() {
    for into in ["/b", "/usb"] {
        let mut d = Fake::new(&[("/a/x", Some("new")), ("/a/xx", Some("1")), ("/a/.x", Some("2")),
                                ("/b/x", Some("old")), ("/usb/x", Some("old")), ("/b/x2", Some("3"))]);
        let before = d.nodes.clone();
        let mut j = job(&mut d, &["/a/x"], into, true);
        run(&mut d, &mut j);
        j.answer(Answer::Replace, false);
        assert_eq!(run(&mut d, &mut j), Status::Done);
        let to = format!("{into}/x");
        d.unchanged_but(&before, &["/a/x", &to]);
        assert_eq!((d.text(&to), d.has("/a/x")), (Some("new"), false));
    }
}

#[test]
fn relocate_gives_the_asked_name_and_leaves_a_taken_one() {
    let mut d = Fake::new(&[("/usb/a (copy)", Some("one")), ("/usb/b", Some("two")), ("/a/b", Some("mine"))]);
    let pairs = [("/usb/a (copy)".to_string(), "/a/a".to_string()), ("/usb/b".to_string(), "/a/b".to_string())];
    let mut j = Job::relocate(&mut d, &pairs).unwrap();
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(d.text("/a/a"), Some("one"));
    assert_eq!(d.text("/a/b"), Some("mine"));
    assert_eq!(d.text("/usb/b"), Some("two"));
}

#[test]
fn what_replaced_something_is_told() {
    let mut d = Fake::new(&[("/a/f", Some("new")), ("/a/g", Some("g")), ("/b/f", Some("old"))]);
    let mut j = job(&mut d, &["/a/f", "/a/g"], "/b", false);
    while j.step(&mut d) == &Status::Working {}
    j.answer(Answer::Replace, false);
    assert_eq!(run(&mut d, &mut j), Status::Done);
    assert_eq!(j.replaced, ["/b/f"]);
    assert_eq!(j.pairs.len(), 2);
}
