//! The commands on a file system in memory; diff and patch also against the computer's own tools.

use shtools::{Error, Meta, Stream, Sys, Task, Terminal};
use std::cell::RefCell;
use std::collections::BTreeMap;
use std::rc::Rc;

#[derive(Clone)]
enum Node {
    Dir(u16),
    File(Vec<u8>, u16),
}

type Shared<T> = Rc<RefCell<T>>;

#[derive(Default)]
struct Mock {
    /// Paths of `files` that are symbolic links.
    links: Vec<String>,
    /// (a link, the folder it leads to), both as full paths
    folder_link: Option<(&'static str, &'static str)>,
    files: Shared<BTreeMap<String, Node>>,
    out: Shared<Vec<u8>>,
    err: Shared<Vec<u8>>,
    input: Vec<u8>,
    tasks: Vec<Task>,
    killed: Vec<u32>,
    seed: u8,
    /// The keys typed at a terminal of 4 rows and 20 columns; None: no terminal.
    keys: Option<Vec<u8>>,
}

struct Typed(Vec<u8>, usize);

impl Terminal for Typed {
    fn size(&mut self) -> (usize, usize) {
        (4, 20)
    }
    fn read_key(&mut self) -> Option<u8> {
        self.1 += 1;
        self.0.get(self.1 - 1).copied()
    }
}

struct Reader(Vec<u8>, usize);

impl Stream for Reader {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, Error> {
        let n = buf.len().min(self.0.len() - self.1).min(7); // short reads, as from a pipe
        buf[..n].copy_from_slice(&self.0[self.1..self.1 + n]);
        self.1 += n;
        Ok(n)
    }
    fn write_all(&mut self, _: &[u8]) -> Result<(), Error> {
        Err(Error("read only".into()))
    }
}

struct FileWriter(Shared<BTreeMap<String, Node>>, String);

impl Stream for FileWriter {
    fn read(&mut self, _: &mut [u8]) -> Result<usize, Error> {
        Ok(0)
    }
    fn write_all(&mut self, data: &[u8]) -> Result<(), Error> {
        match self.0.borrow_mut().get_mut(&self.1) {
            Some(Node::File(content, _)) => content.extend_from_slice(data),
            _ => return Err(Error("gone".into())),
        }
        Ok(())
    }
}

struct Sink(Shared<Vec<u8>>);

impl Stream for Sink {
    fn read(&mut self, _: &mut [u8]) -> Result<usize, Error> {
        Ok(0)
    }
    fn write_all(&mut self, data: &[u8]) -> Result<(), Error> {
        self.0.borrow_mut().extend_from_slice(data);
        Ok(())
    }
}

impl Mock {
    fn path(&self, path: &str) -> String {
        let full = if path.starts_with('/') { path.to_string() } else { format!("/work/{path}") };
        let full = full.split('/').filter(|n| !n.is_empty() && *n != ".").fold(String::new(), |path, name| path + "/" + name);
        // what is below a link to a folder is in that folder
        match self.folder_link.and_then(|(link, to)| Some((full.strip_prefix(link)?.strip_prefix('/')?, to))) {
            Some((below, to)) => format!("{to}/{below}"),
            None => full,
        }
    }
    /// `path` as a system that follows the link would take it: the folder, where it ends in "/".
    fn followed(&self, path: &str) -> String {
        let full = self.path(path);
        match self.folder_link {
            Some((link, to)) if full == link && path.ends_with('/') => to.into(),
            _ => full,
        }
    }
    fn add(&mut self, path: &str, node: Node) -> Result<(), Error> {
        let full = self.path(path);
        if self.files.borrow().contains_key(&full) {
            return Err(Error("File exists".into()));
        }
        self.files.borrow_mut().insert(full, node);
        Ok(())
    }
}

impl Sys for Mock {
    fn open(&mut self, path: &str) -> Result<Box<dyn Stream>, Error> {
        match self.files.borrow().get(&self.path(path)) {
            Some(Node::File(data, _)) => Ok(Box::new(Reader(data.clone(), 0))),
            _ => Err(Error("No such file or directory".into())),
        }
    }
    fn create(&mut self, path: &str) -> Result<Box<dyn Stream>, Error> {
        let full = self.path(path);
        self.files.borrow_mut().insert(full.clone(), Node::File(Vec::new(), 0o644));
        Ok(Box::new(FileWriter(self.files.clone(), full)))
    }
    fn create_private(&mut self, path: &str) -> Result<(), Error> {
        self.add(path, Node::File(Vec::new(), 0o600))
    }
    fn create_private_dir(&mut self, path: &str) -> Result<(), Error> {
        self.add(path, Node::Dir(0o700))
    }
    fn create_dir(&mut self, path: &str) -> Result<(), Error> {
        self.add(path, Node::Dir(0o755))
    }
    // as the system answers: absolute, and without the "/" a path ends in
    fn real_path(&mut self, path: &str) -> String {
        self.followed(path)
    }
    fn resolved(&mut self, path: &str) -> Option<String> {
        let full = self.followed(&format!("{}/", self.path(path)));
        self.stat(&full).ok().flatten().map(|_| if full.is_empty() { "/".into() } else { full })
    }
    fn read_link(&mut self, path: &str) -> Option<String> {
        self.links.contains(&self.path(path)).then(|| "elsewhere".into())
    }
    fn read_dir(&mut self, path: &str) -> Result<Vec<(String, bool)>, Error> {
        let full = format!("{}/", self.followed(&format!("{path}/")));
        Ok(self.files.borrow().iter().filter_map(|(name, node)| {
            let rest = name.strip_prefix(&full)?;
            (!rest.contains('/')).then(|| (rest.to_string(), matches!(node, Node::Dir(_))))
        }).collect())
    }
    fn run(&mut self, args: &[String]) -> Result<i32, Error> {
        if args[0] == "missing" {
            return Err(Error("No such file or directory".into()));
        }
        self.out.borrow_mut().extend_from_slice(format!("run:{}\n", args.join(",")).as_bytes());
        Ok(i32::from(args[0] == "false"))
    }
    fn stat(&mut self, path: &str) -> Result<Option<Meta>, Error> {
        let full = self.followed(path);
        if full.is_empty() {
            return Ok(Some(Meta { is_dir: true, is_link: false, size: 0, mode: 0o755 }));
        }
        Ok(self.files.borrow().get(&full).map(|n| match n {
            Node::Dir(mode) => Meta { is_dir: true, is_link: false, size: 0, mode: *mode },
            Node::File(d, mode) => Meta { is_dir: false, is_link: self.links.contains(&full), size: d.len() as u64, mode: *mode },
        }))
    }
    fn set_mode(&mut self, path: &str, mode: u16) -> Result<(), Error> {
        let full = self.path(path);
        match self.files.borrow_mut().get_mut(&full) {
            Some(Node::File(_, m) | Node::Dir(m)) => *m = mode,
            None => return Err(Error("No such file or directory".into())),
        }
        Ok(())
    }
    fn remove(&mut self, path: &str) -> Result<(), Error> {
        let full = self.path(path);
        self.files.borrow_mut().remove(&full).map(|_| ()).ok_or(Error("No such file or directory".into()))
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<(), Error> {
        let (from, to) = (self.path(from), self.path(to));
        let node = self.files.borrow_mut().remove(&from).ok_or(Error("No such file or directory".into()))?;
        self.files.borrow_mut().insert(to, node);
        Ok(())
    }
    fn current_dir(&mut self) -> String {
        "/work".into()
    }
    fn env(&mut self, _: &str) -> Option<String> {
        None
    }
    fn random(&mut self, buf: &mut [u8]) -> bool {
        for b in buf {
            self.seed = self.seed.wrapping_add(37);
            *b = self.seed;
        }
        true
    }
    fn tasks(&mut self) -> Result<Vec<Task>, Error> {
        Ok(self.tasks.clone())
    }
    fn kill(&mut self, pid: u32, _: u32) -> Result<(), Error> {
        if pid == 1 {
            return Err(Error("essential system task, cannot be ended".into()));
        }
        self.killed.push(pid);
        Ok(())
    }
    fn own_pid(&mut self) -> u32 {
        99
    }
    fn stdin(&mut self) -> Box<dyn Stream> {
        Box::new(Reader(self.input.clone(), 0))
    }
    fn stdout(&mut self) -> Box<dyn Stream> {
        Box::new(Sink(self.out.clone()))
    }
    fn stderr(&mut self) -> Box<dyn Stream> {
        Box::new(Sink(self.err.clone()))
    }
    fn terminal(&mut self) -> Option<Box<dyn Terminal>> {
        self.keys.clone().map(|k| Box::new(Typed(k, 0)) as Box<dyn Terminal>)
    }
}

fn mock(files: &[(&str, &str)]) -> Mock {
    let mut m = Mock::default();
    m.add("/tmp", Node::Dir(0o1777)).unwrap();
    m.add("/work", Node::Dir(0o755)).unwrap();
    for (name, content) in files {
        m.add(name, Node::File(content.as_bytes().to_vec(), 0o644)).unwrap();
    }
    m
}

/// Runs a command line (words split at blanks, `~` standing for a blank); (status, output).
fn run(m: &mut Mock, line: &str) -> (i32, String) {
    let args: Vec<String> = line.split(' ').map(|w| w.replace('~', " ")).collect();
    m.out.borrow_mut().clear();
    m.err.borrow_mut().clear();
    let status = shtools::run(m, &args);
    let out = String::from_utf8_lossy(&m.out.borrow()).into_owned();
    (status, out)
}

fn content(m: &mut Mock, path: &str) -> Option<String> {
    let full = m.path(path);
    match m.files.borrow().get(&full) {
        Some(Node::File(d, _)) => Some(String::from_utf8_lossy(d).into_owned()),
        _ => None,
    }
}

fn ok(m: &mut Mock, line: &str) -> String {
    let (status, out) = run(m, line);
    assert_eq!(status, 0, "{line}: {out} {}", String::from_utf8_lossy(&m.err.borrow()));
    out
}

#[test]
fn every_command_answers_to_its_name() {
    for name in shtools::COMMANDS {
        let mut m = mock(&[]);
        let (status, _) = run(&mut m, &format!("/system/apps/{name} --definitely-not-an-option"));
        assert_ne!(status, 127, "{name}");
    }
}

#[test]
fn digests() {
    let mut m = mock(&[("a", "abc"), ("e", "")]);
    assert_eq!(ok(&mut m, "md5sum a"), "900150983cd24fb0d6963f7d28e17f72  a\n");
    assert_eq!(ok(&mut m, "md5sum e"), "d41d8cd98f00b204e9800998ecf8427e  e\n");
    let sha = ok(&mut m, "sha256sum a");
    assert_eq!(sha, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  a\n");
    let long = "x".repeat(1000);
    m.input = long.into_bytes();
    assert_eq!(ok(&mut m, "md5sum"), "398533e48e41c3cae28f2f4e2b9c5efd  -\n".replace("398533e48e41c3cae28f2f4e2b9c5efd", &ok_md5_of_thousand_x()));
    let mut m = mock(&[("a", "abc")]);
    let list = ok(&mut m, "sha256sum a");
    m.add("sums", Node::File(list.into_bytes(), 0o644)).unwrap();
    assert_eq!(ok(&mut m, "sha256sum -c sums"), "a: OK\n");
    m.files.borrow_mut().insert("/work/a".into(), Node::File(b"abd".to_vec(), 0o644));
    assert_eq!(run(&mut m, "sha256sum -c sums"), (1, "a: FAILED\n".into()));
}

fn ok_md5_of_thousand_x() -> String {
    let out = std::process::Command::new("sh").arg("-c").arg("printf 'x%.0s' $(seq 1000) | md5 -q 2>/dev/null || printf 'x%.0s' $(seq 1000) | md5sum | cut -c1-32").output().unwrap();
    String::from_utf8(out.stdout).unwrap().trim().to_string()
}

#[test]
fn base64_both_ways() {
    let mut m = mock(&[("a", "hello, world\n")]);
    assert_eq!(ok(&mut m, "base64 a"), "aGVsbG8sIHdvcmxkCg==\n");
    for len in [0, 1, 2, 3, 57, 58, 5000] {
        let data: Vec<u8> = (0..len).map(|i| (i * 7 % 251) as u8).collect();
        m.input = data.clone();
        let text = ok(&mut m, "base64");
        assert!(text.lines().all(|l| l.len() <= 76));
        m.input = text.into_bytes();
        m.out.borrow_mut().clear();
        assert_eq!(shtools::run(&mut m, &["base64".into(), "-d".into()]), 0);
        assert_eq!(*m.out.borrow(), data, "length {len}");
    }
    for bad in ["abc", "a=bc", "ab!d", "YQ==YQ=="] {
        m.input = bad.into();
        assert_eq!(run(&mut m, "base64 -d").0, 1, "{bad}");
    }
}

#[test]
fn cmp() {
    let mut m = mock(&[("a", "one\ntwo\n"), ("b", "one\ntwx\n"), ("c", "one\n")]);
    assert_eq!(run(&mut m, "cmp a a"), (0, "".into()));
    assert_eq!(run(&mut m, "cmp a b"), (1, "a b differ: byte 7, line 2\n".into()));
    assert_eq!(run(&mut m, "cmp -s a b"), (1, "".into()));
    assert_eq!(run(&mut m, "cmp a c").0, 1);
    assert!(String::from_utf8_lossy(&m.err.borrow()).contains("EOF on c"));
    assert_eq!(run(&mut m, "cmp a nothing").0, 2);
}

#[test]
fn mktemp_makes_private_names() {
    let mut m = mock(&[]);
    let file = ok(&mut m, "mktemp");
    assert!(file.starts_with("/tmp/tmp.") && file.trim().len() == "/tmp/tmp.".len() + 10, "{file}");
    assert_eq!(m.stat(file.trim()).unwrap().unwrap().mode, 0o600);
    let dir = ok(&mut m, "mktemp -d /tmp/job.XXXX");
    assert_eq!(m.stat(dir.trim()).unwrap().map(|s| (s.is_dir, s.mode)), Some((true, 0o700)));
    assert!(ok(&mut m, "mktemp x.XXX").starts_with("x."));
    assert!(ok(&mut m, "mktemp -p /tmp y.XXX").starts_with("/tmp/y."));
    assert_eq!(run(&mut m, "mktemp x.XX").0, 1);
    assert_eq!(run(&mut m, "mktemp /nowhere/x.XXXX").0, 0, "the mock does not check parents");
}

#[test]
fn realpath_and_readlink() {
    let mut m = mock(&[("f", "")]);
    assert_eq!(ok(&mut m, "realpath ./x/../f"), "/work/f\n");
    assert_eq!(ok(&mut m, "realpath new"), "/work/new\n");
    assert_eq!(run(&mut m, "realpath -e new").0, 1);
    assert_eq!(run(&mut m, "realpath no/new").0, 1);
    assert_eq!(ok(&mut m, "realpath -m /a//b/./c/.."), "/a/b\n");
    assert_eq!(ok(&mut m, "readlink -f f"), "/work/f\n");
    assert_eq!(run(&mut m, "readlink f"), (1, "".into()));
    m.links.push("/work/f".into());
    assert_eq!(ok(&mut m, "readlink -n f"), "elsewhere");
    m.folder_link = Some(("/work/d", "/data"));
    m.files.borrow_mut().insert("/data".into(), Node::Dir(0o755));
    assert_eq!(ok(&mut m, "realpath d"), "/data\n");
    assert_eq!(ok(&mut m, "realpath d/new"), "/data/new\n");
}

#[test]
fn expr() {
    let mut m = mock(&[]);
    for (line, out, status) in [
        ("expr 1 + 2 * 3", "7", 0), ("expr ( 1 + 2 ) * 3", "9", 0), ("expr 7 / 2", "3", 0), ("expr 7 % 2", "1", 0),
        ("expr 3 - 3", "0", 1), ("expr 2 < 10", "1", 0), ("expr a < b", "1", 0), ("expr 2 = 3", "0", 1),
        ("expr 0 | 5", "5", 0), ("expr 4 & 0", "0", 1), ("expr abc123 : [a-z]*", "3", 0),
        ("expr file.tar.gz : \\(.*\\)\\.gz", "file.tar", 0), ("expr abc : x", "0", 1),
        ("expr length hello", "5", 0), ("expr substr hello 2 3", "ell", 0), ("expr index hello lo", "3", 0),
        ("expr + length = + length", "1", 0), ("expr -5 + 2", "-3", 0),
    ] {
        assert_eq!(run(&mut m, line), (status, format!("{out}\n")), "{line}");
    }
    for bad in ["expr 1 +", "expr 1 2", "expr a + 1", "expr 1 / 0", "expr ( 1", "expr 9223372036854775807 + 1"] {
        assert_eq!(run(&mut m, bad).0, 2, "{bad}");
    }
    let deep = format!("expr {}1", "( ".repeat(1000));
    assert_eq!(run(&mut m, &deep).0, 2);
}

#[test]
fn pgrep_and_pkill() {
    let mut m = mock(&[]);
    let task = |pid, serial, uid, name: &str| Task { pid, serial, uid, name: name.into(), path: format!("/system/apps/{name}") };
    m.tasks = vec![task(1, 1, 0, "init"), task(5, 9, 1000, "editor"), task(7, 12, 0, "terminal"), task(99, 20, 0, "pgrep")];
    assert_eq!(ok(&mut m, "pgrep r"), "5\n7\n");
    assert_eq!(ok(&mut m, "pgrep -l -x terminal"), "7 terminal\n");
    assert_eq!(ok(&mut m, "pgrep -n r"), "7\n");
    assert_eq!(ok(&mut m, "pgrep -o r"), "5\n");
    assert_eq!(ok(&mut m, "pgrep -u 1000 e"), "5\n");
    assert_eq!(ok(&mut m, "pgrep -f apps/edit"), "5\n");
    assert_eq!(run(&mut m, "pgrep nothing").0, 1);
    assert_eq!(run(&mut m, "pgrep pgrep").0, 1, "not itself");
    assert_eq!(run(&mut m, "pkill -9 editor").0, 0);
    assert_eq!(run(&mut m, "pkill init").0, 1);
    assert_eq!(m.killed, [5]);
}

#[test]
fn diff_formats() {
    let mut m = mock(&[("a", "1\n2\n3\n4\n5\n6\n7\n8\n9\n"), ("b", "1\n2\nthree\n4\n5\n6\n7\n8\n9\n10\n")]);
    assert_eq!(run(&mut m, "diff a b"), (1, "3c3\n< 3\n---\n> three\n9a10\n> 10\n".into()));
    let unified = "--- a\n+++ b\n@@ -1,9 +1,10 @@\n 1\n 2\n-3\n+three\n 4\n 5\n 6\n 7\n 8\n 9\n+10\n";
    assert_eq!(run(&mut m, "diff -u a b"), (1, unified.into()));
    assert_eq!(run(&mut m, "diff a a"), (0, "".into()));
    assert_eq!(run(&mut m, "diff -q a b"), (1, "Files a and b differ\n".into()));
    let mut m = mock(&[("a", "x  y\n"), ("b", "x y\nnew"), ("c", "X y\n"), ("z", "\0"), ("y", "\0\0")]);
    assert_eq!(run(&mut m, "diff -b a b"), (1, "1a2\n> new\n\\ No newline at end of file\n".into()));
    assert_eq!(run(&mut m, "diff -w -i a c"), (0, "".into()));
    assert_eq!(run(&mut m, "diff z y"), (1, "Binary files z and y differ\n".into()));
    assert_eq!(run(&mut m, "diff -N a gone").0, 1);
    assert_eq!(run(&mut m, "diff a gone").0, 2);
}

#[test]
fn patch_applies_moves_and_refuses() {
    let original = "1\n2\n3\n4\n5\n6\n7\n8\n";
    let changed = "1\n2\n3\nfour\n5\n6\n7\n8\n";
    let mut m = mock(&[("f", original), ("g", changed)]);
    let text = run(&mut m, "diff -u f g").1.replace("+++ g", "+++ f");
    m.add("p", Node::File(text.into_bytes(), 0o644)).unwrap();
    assert_eq!(ok(&mut m, "patch -i p"), "patching file f\n");
    assert_eq!(content(&mut m, "f").unwrap(), changed);
    assert_eq!(ok(&mut m, "patch -R -i p"), "patching file f\n");
    assert_eq!(content(&mut m, "f").unwrap(), original);
    // the lines moved down, and a line of context changed: found further on, with one line of fuzz
    let moved = "new\nnew\n1\n2\n3\n4\n5\n6\nseven\n8\n";
    m.files.borrow_mut().insert("/work/f".into(), Node::File(moved.into(), 0o600));
    ok(&mut m, "patch -s -i p");
    assert_eq!(content(&mut m, "f").unwrap(), moved.replace("\n4\n", "\nfour\n"));
    assert_eq!(m.stat("f").unwrap().unwrap().mode, 0o600, "the mode is kept");
    // does not fit: nothing is written
    m.files.borrow_mut().insert("/work/f".into(), Node::File("other\n".into(), 0o644));
    assert_eq!(run(&mut m, "patch -i p").0, 1);
    assert_eq!(content(&mut m, "f").unwrap(), "other\n");
}

#[test]
fn patch_creates_deletes_and_stays_inside() {
    let mut m = mock(&[("old", "bye\n")]);
    m.input = b"--- /dev/null\n+++ b/sub/new\n@@ -0,0 +1,2 @@\n+a\n+b\n--- a/old\n+++ /dev/null\n@@ -1 +0,0 @@\n-bye\n".to_vec();
    ok(&mut m, "patch -p1");
    assert_eq!(content(&mut m, "sub/new").unwrap(), "a\nb\n");
    assert_eq!(content(&mut m, "old"), None);
    for name in ["/etc/passwd", "a/../../etc/passwd"] {
        let mut m = mock(&[]);
        m.input = format!("--- /dev/null\n+++ {name}\n@@ -0,0 +1 @@\n+x\n").into_bytes();
        assert_eq!(run(&mut m, "patch -p0").0, 1, "{name}");
        assert!(m.files.borrow().keys().all(|k| !k.contains("passwd")));
    }
    for damaged in ["", "@@ -1 +1 @@\n", "--- a\n+++ a\n@@ -1,3 +1,3 @@\n x\n"] {
        m.input = damaged.into();
        assert_eq!(run(&mut m, "patch").0, 2, "{damaged:?}");
    }
}

/// Pseudo-random files and edits of them: our diff applied by our patch and by the computer's, and the
/// computer's diff applied by ours, all give the new file.
#[test]
fn diff_and_patch_agree_with_the_computers_tools() {
    let dir = std::env::temp_dir().join(format!("shtools-diff-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let mut seed = 7u64;
    let mut random = move |n: u64| {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        seed % n
    };
    for round in 0..150 {
        let mut a: Vec<String> = (0..random(60)).map(|_| format!("line {}\n", random(12))).collect();
        let mut b = a.clone();
        for _ in 0..random(8) {
            let at = random(b.len() as u64 + 1) as usize;
            match random(3) {
                0 => b.insert(at, format!("new {}\n", random(9))),
                1 if at < b.len() => drop(b.remove(at)),
                _ if at < b.len() => b[at] = format!("changed {}\n", random(9)),
                _ => {}
            }
        }
        if random(5) == 0 {
            if let Some(last) = a.last_mut() {
                last.pop();
            }
        }
        let (a, b) = (a.concat(), b.concat());
        let mut m = mock(&[("f", &a), ("g", &b)]);
        let (status, ours) = run(&mut m, "diff -u f g");
        assert_eq!(status, i32::from(a != b), "round {round}");
        if a == b {
            continue;
        }
        let (old, new) = (dir.join("f"), dir.join("g"));
        std::fs::write(&old, &a).unwrap();
        std::fs::write(&new, &b).unwrap();
        // ours, applied by ours
        m.input = ours.clone().into_bytes();
        ok(&mut m, "patch f");
        assert_eq!(content(&mut m, "f").unwrap(), b, "round {round}\n{ours}");
        // ours, applied by the computer's
        std::fs::write(dir.join("p"), &ours).unwrap();
        let applied = std::process::Command::new("patch").arg("-s").arg(&old).arg("-i").arg(dir.join("p")).status();
        if applied.is_ok() {
            assert_eq!(std::fs::read_to_string(&old).unwrap(), b, "system patch, round {round}\n{ours}");
        }
        // the computer's, applied by ours
        std::fs::write(&old, &a).unwrap();
        if let Ok(theirs) = std::process::Command::new("diff").arg("-u").arg(&old).arg(&new).output() {
            let mut m = mock(&[("f", &a)]);
            m.input = theirs.stdout;
            ok(&mut m, "patch f");
            assert_eq!(content(&mut m, "f").unwrap(), b, "system diff, round {round}");
        }
    }
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn diff_of_files_with_nothing_in_common_ends() {
    let a: String = (0..30_000).map(|i| format!("a{i}\n")).collect();
    let b: String = (0..30_000).map(|i| format!("b{i}\n")).collect();
    let mut m = mock(&[("a", &a), ("b", &b)]);
    let started = std::time::Instant::now();
    assert_eq!(run(&mut m, "diff a b").0, 1);
    assert!(started.elapsed().as_secs() < 60, "{:?}", started.elapsed());
}

#[test]
fn patch_at_the_end_of_a_file_applies_once() {
    let mut m = mock(&[("a", "1\n2\n3\n4\n5\n"), ("p", "--- a\n+++ a\n@@ -3,3 +3,4 @@\n 3\n 4\n 5\n+six\n")]);
    let patch = |m: &mut Mock| {
        let args: Vec<String> = ["patch", "a", "p"].iter().map(|a| a.to_string()).collect();
        shtools::run(m, &args)
    };
    assert_eq!(patch(&mut m), 0);
    assert_eq!(content(&mut m, "a").unwrap(), "1\n2\n3\n4\n5\nsix\n");
    assert_eq!(patch(&mut m), 1);
    assert_eq!(content(&mut m, "a").unwrap(), "1\n2\n3\n4\n5\nsix\n");
}

/// The same command on the same input as the computer's own tool.
fn like_the_computer(command: &str, input: &str) {
    let mut m = mock(&[("a", input)]);
    let ours = ok(&mut m, &format!("{command} a"));
    let path = std::env::temp_dir().join(format!("shtools-{}-{}", std::process::id(), command.replace(' ', "")));
    std::fs::write(&path, input).unwrap();
    let mut words = command.split(' ');
    let theirs = std::process::Command::new(words.next().unwrap()).args(words).arg(&path).output();
    std::fs::remove_file(&path).unwrap();
    if let Ok(theirs) = theirs.map(|o| String::from_utf8_lossy(&o.stdout).into_owned()) {
        let squeeze = |s: &str| s.lines().map(|l| l.split_whitespace().collect::<Vec<_>>().join(" ")).collect::<Vec<_>>();
        assert_eq!(squeeze(&ours), squeeze(&theirs), "{command}");
    }
}

#[test]
fn text_tools_agree_with_the_computers() {
    let input = "alpha beta\n\nTôi là\n\tx\n".to_string() + &"same line of sixteen\n".repeat(9) + "end";
    for command in ["od", "od -c", "od -b", "od -t u1 -N 20", "od -j 5 -t x2", "od -A d -t d1 -v"] {
        like_the_computer(command, &input);
    }
    for command in ["nl", "nl -b a", "rev"] {
        like_the_computer(command, "one\n\ntwo words\nthree");
    }
}

#[test]
fn comm_paste_tac_split() {
    let mut m = mock(&[("a", "1\n3\n5\n"), ("b", "2\n3\n6\n7\n")]);
    assert_eq!(ok(&mut m, "comm a b"), "1\n\t2\n\t\t3\n5\n\t6\n\t7\n");
    assert_eq!(ok(&mut m, "comm -12 a b"), "3\n");
    assert_eq!(ok(&mut m, "comm -3 a b"), "1\n\t2\n5\n\t6\n\t7\n");
    assert_eq!(ok(&mut m, "paste a b"), "1\t2\n3\t3\n5\t6\n\t7\n");
    assert_eq!(ok(&mut m, "paste -d, -s a b"), "1,3,5\n2,3,6,7\n");
    m.input = b"a\nb\nc\nd\ne\n".to_vec();
    assert_eq!(ok(&mut m, "paste - -"), "a\tb\nc\td\ne\t\n");
    assert_eq!(ok(&mut m, "tac a b"), "5\n3\n1\n7\n6\n3\n2\n");

    let text: String = (1..=25).map(|i| format!("{i}\n")).collect();
    let mut m = mock(&[("big", &text)]);
    ok(&mut m, "split -l 10 big part.");
    let parts: Vec<String> = ["aa", "ab", "ac"].iter().map(|s| content(&mut m, &format!("part.{s}")).unwrap()).collect();
    assert_eq!(parts.concat(), text);
    assert_eq!(parts[2], "21\n22\n23\n24\n25\n");
    assert_eq!(content(&mut m, "part.ad"), None);
    ok(&mut m, "split -b 7 big");
    assert_eq!(content(&mut m, "xaa").unwrap(), "1\n2\n3\n4");
    let names: Vec<String> = m.files.borrow().keys().filter(|k| k.starts_with("/work/x")).cloned().collect();
    let all: String = names.iter().map(|k| content(&mut m, k).unwrap()).collect();
    assert_eq!(all, text);
    assert_eq!(run(&mut m, "split -a 1 -b 1 big").0, 1, "more pieces than one letter can name");
}

#[test]
fn killall_and_nproc() {
    let mut m = mock(&[]);
    let task = |pid, name: &str| Task { pid, serial: pid, uid: 0, name: name.into(), path: String::new() };
    m.tasks = vec![task(1, "init"), task(4, "burn"), task(6, "burn"), task(8, "burner")];
    assert_eq!(run(&mut m, "killall burn").0, 0);
    assert_eq!(m.killed, [4, 6]);
    assert_eq!(run(&mut m, "killall nothing").0, 1);
    m.add("/proc", Node::Dir(0o555)).unwrap();
    m.add("/proc/cpus", Node::File(b"cpus 2\ncpu0 1 2\n".to_vec(), 0o444)).unwrap();
    assert_eq!(ok(&mut m, "nproc"), "2\n");
}

#[test]
fn less_and_more() {
    let text: String = (1..=30).map(|i| format!("line {i}\n")).collect();
    let mut m = mock(&[("f", &text)]);
    assert_eq!(ok(&mut m, "less f"), text, "no terminal: copied through");
    assert_eq!(ok(&mut m, "more f"), text);
    // the last screen drawn: what follows the last "clear"
    let shown = |out: &str| -> Vec<String> {
        let screen = out.rsplit("\x1b[2J").next().unwrap();
        screen.split("\r\n").take(3).map(str::to_string).collect()
    };
    for (keys, first) in [("q", 1), (" q", 4), ("jjq", 3), ("Gq", 28), ("Ggq", 1), ("  bq", 4), ("/line 2\rq", 2), ("/line 2\rnq", 20),
                          ("\x1b[6~\x1b[Aq", 3), ("/nothing\rq", 1)] {
        m.keys = Some(keys.into());
        let out = ok(&mut m, "less f");
        assert_eq!(shown(&out)[0], format!("line {first}"), "{keys:?}");
    }
    m.keys = Some(b"q".to_vec());
    assert!(ok(&mut m, "more f").contains("--More--(10%)"));
    m.files.borrow_mut().insert("/work/g".into(), Node::File(b"a\x1b[31m\tb\n".to_vec(), 0o644));
    let out = ok(&mut m, "less g");
    assert!(out.contains("a^[[31m") && !out.contains("\x1b[31m"), "a file cannot send escape sequences: {out:?}");
    assert_eq!(ok(&mut m, "more g"), "a\x1b[31m\tb\n", "more copies a short text as it is");
}

const POEM: &str = "one fish\ntwo fish\nred Fish\nblue fish.\n\nthe end\nfishing\n";

/// The same options on the same text as the computer's grep.
#[test]
fn grep_agrees_with_the_computers() {
    let text = POEM.repeat(50) + "last line without end fish";
    let path = std::env::temp_dir().join(format!("shtools-grep-{}", std::process::id()));
    std::fs::write(&path, &text).unwrap();
    for options in [
        "fish", "-i fish", "-c fish", "-v fish", "-n -w fish", "-o f.sh", "-x one~fish", "-E (one|two)~f", "-F fish.",
        "-B1 end", "-A2 red", "-C1 -n blue", "-m 3 fish", "-e one -e two", "-c -v -i fish", "^$", "-n fish.$",
        "-o -n -E [a-z]+ing|end", "-l fish", "-L nothing", "nothing", "-w fish.", "-o -w fish",
    ] {
        let mut m = mock(&[("a", &text)]);
        let (status, ours) = run(&mut m, &format!("grep {options} a"));
        let args: Vec<String> = options.split(' ').map(|w| w.replace('~', " ")).collect();
        let theirs = std::process::Command::new("grep").args(&args).arg(&path).output().unwrap();
        let expected = String::from_utf8_lossy(&theirs.stdout).replace(path.to_str().unwrap(), "a");
        assert_eq!(ours, expected, "grep {options}");
        assert_eq!(status, theirs.status.code().unwrap(), "status of grep {options}");
    }
    std::fs::remove_file(path).unwrap();
}

#[test]
fn grep_folders_and_errors() {
    let mut m = mock(&[("a", "x\n"), ("b", "y\n")]);
    m.add("d", Node::Dir(0o755)).unwrap();
    m.add("d/c", Node::File(b"x\n".to_vec(), 0o644)).unwrap();
    assert_eq!(ok(&mut m, "grep x a b"), "a:x\n");
    assert_eq!(ok(&mut m, "grep -h x a b"), "x\n");
    assert_eq!(ok(&mut m, "grep -r x d"), "d/c:x\n");
    assert_eq!(run(&mut m, "grep x d").0, 2);
    assert_eq!(run(&mut m, "grep x a nothing"), (2, "a:x\n".into()));
    assert_eq!(run(&mut m, "grep -q x nothing a"), (0, "".into()));
    assert_eq!(run(&mut m, "grep [ a").0, 2);
    m.input = b"abc\n".to_vec();
    assert_eq!(ok(&mut m, "grep b"), "abc\n");
}

#[test]
fn find_expressions() {
    let mut m = mock(&[]);
    for dir in ["t", "t/sub", "t/skip"] {
        m.add(dir, Node::Dir(0o755)).unwrap();
    }
    for (file, content) in [("t/a.c", "x"), ("t/B.h", ""), ("t/sub/c.c", "xxxx"), ("t/skip/d.c", "")] {
        m.add(file, Node::File(content.into(), 0o644)).unwrap();
    }
    assert_eq!(ok(&mut m, "find t"), "t\nt/B.h\nt/a.c\nt/skip\nt/skip/d.c\nt/sub\nt/sub/c.c\n");
    assert_eq!(ok(&mut m, "find t -name *.c"), "t/a.c\nt/skip/d.c\nt/sub/c.c\n");
    assert_eq!(ok(&mut m, "find t -iname b.[hc]"), "t/B.h\n");
    assert_eq!(ok(&mut m, "find t -type d -maxdepth 1 -mindepth 1"), "t/skip\nt/sub\n");
    assert_eq!(ok(&mut m, "find t -name skip -prune -o -name *.c -print"), "t/a.c\nt/sub/c.c\n");
    assert_eq!(ok(&mut m, "find t -type f -empty"), "t/B.h\nt/skip/d.c\n");
    assert_eq!(ok(&mut m, "find t -type f -size +1c"), "t/sub/c.c\n");
    assert_eq!(ok(&mut m, "find t -type f ! -name *.c"), "t/B.h\n");
    assert_eq!(ok(&mut m, "find t ( -name a.c -o -name c.c ) -print0"), "t/a.c\0t/sub/c.c\0");
    assert_eq!(ok(&mut m, "find t -path */sub/* -exec echo found {} ;"), "run:echo,found,t/sub/c.c\n");
    assert_eq!(ok(&mut m, "find t -name *.c -exec ls {} +"), "run:ls,t/a.c,t/skip/d.c,t/sub/c.c\n");
    assert_eq!(run(&mut m, "find t -name a.c -exec missing ;").0, 1);
    for bad in ["find t -nope", "find t -name", "find t (", "find t )", "find nothing"] {
        assert_eq!(run(&mut m, bad).0, 1, "{bad}");
    }
    ok(&mut m, "find t -name skip -prune -o -type f -name *.c -print");
    ok(&mut m, "find t/skip -delete");
    assert_eq!(ok(&mut m, "find t -name *d*"), "");
}

fn sed(m: &mut Mock, args: &[&str]) -> (i32, String) {
    let mut all = vec!["sed".to_string()];
    all.extend(args.iter().map(|a| a.to_string()));
    m.out.borrow_mut().clear();
    m.err.borrow_mut().clear();
    let status = shtools::run(m, &all);
    (status, String::from_utf8_lossy(&m.out.borrow()).into_owned())
}

/// The same script on the same text as the computer's sed (the POSIX part of it).
#[test]
fn sed_agrees_with_the_computers() {
    let text = "alpha beta gamma\nfoo=1\nbar=22\n\n# comment\nfoo bar foo bar foo\nlast line\n";
    let path = std::env::temp_dir().join(format!("shtools-sed-{}", std::process::id()));
    std::fs::write(&path, text).unwrap();
    let cases: &[&[&str]] = &[
        &["s/foo/FOO/"], &["s/foo/FOO/g"], &["s/foo/FOO/2"], &["s/a/&&/g"], &["s/\\([a-z]*\\)=\\([0-9]*\\)/\\2:\\1/"],
        &["-E", "s/([a-z]+)=([0-9]+)/\\2:\\1/"], &["s/x*/-/g"], &["s#=#: #"], &["2d"], &["$d"], &["1,3d"], &["2,$!d"],
        &["/^#/d"], &["/^$/d"], &["-n", "/foo/p"], &["-n", "$p"], &["-n", "2,/last/p"], &["/foo=/,+1d"], &["3q"],
        &["y/abc/xyz/"], &["1i\\\nfirst"], &["$a\\\nend"], &["2c\\\nchanged"], &["2,4c\\\nchanged"], &["-n", "/foo/="],
        &["h;s/.*/[&]/;G"], &["1!G;h;$!d"], &["-n", "h;n;G;p"], &["$!N;s/\\n/ | /"], &[":a\ns/^\\(.\\{0,19\\}\\)$/\\1./\nta"],
        &["-n", "1{p;p};3{p}"], &["-e", "s/a/1/g", "-e", "s/b/2/g"], &["/foo/{s//F/;s/bar/B/g}"], &["$!{N;P;D}"],
        &["s/[[:space:]][[:space:]]*/ /g"], &[":a\nN\n$!ba\ns/\\n/,/g"], &["5,2p"], &["s/bar/\\\n/g"],
    ];
    for case in cases {
        let mut m = mock(&[("a", text)]);
        let mut args = case.to_vec();
        args.push("a");
        let (status, ours) = sed(&mut m, &args);
        let theirs = std::process::Command::new("sed").args(*case).arg(&path).output().unwrap();
        if theirs.status.success() {
            assert_eq!(ours, String::from_utf8_lossy(&theirs.stdout), "sed {case:?}");
            assert_eq!(status, 0, "status of sed {case:?}");
        }
    }
    std::fs::remove_file(path).unwrap();
}

#[test]
fn sed_gnu_forms_and_errors() {
    let mut m = mock(&[("a", "one two\nthree"), ("b", "four\n")]);
    assert_eq!(sed(&mut m, &["s/\\w\\+/\\u&/g", "a"]).1, "One Two\nThree");
    assert_eq!(sed(&mut m, &["s/two/\\U&\\E!/", "a"]).1, "one TWO!\nthree");
    assert_eq!(sed(&mut m, &["s/ONE/1/I", "a"]).1, "1 two\nthree");
    assert_eq!(sed(&mut m, &["a added", "a"]).1, "one two\nadded\nthree\nadded\n");
    assert_eq!(sed(&mut m, &["-n", "$=", "a", "b"]).1, "3\n");
    assert_eq!(sed(&mut m, &["-s", "-n", "$=", "a", "b"]).1, "2\n1\n");
    assert_eq!(sed(&mut m, &["$d", "a"]).1, "one two\n");
    assert_eq!(sed(&mut m, &["q", "a"]).1, "one two\n");
    assert_eq!(sed(&mut m, &["s/e\\|o/_/g", "a"]).1, "_n_ tw_\nthr__");
    m.input = b"in\n".to_vec();
    assert_eq!(sed(&mut m, &["s/in/out/"]).1, "out\n");
    for bad in [&["s/a"][..], &["k"], &["{p"], &["b nowhere"], &["s/a/b/z"], &["y/ab/c/"], &["/[/p"], &["s//x/"]] {
        let mut args = bad.to_vec();
        args.push("a");
        assert_eq!(sed(&mut m, &args).0, 1, "{bad:?}");
    }
    assert_eq!(sed(&mut m, &["p", "missing", "b"]), (2, "four\nfour\n".into()));
}

#[test]
fn sed_in_place() {
    let mut m = mock(&[("a", "x=1\n"), ("b", "x=2\n")]);
    assert_eq!(sed(&mut m, &["-i", "s/x/y/", "a", "b"]), (0, "".into()));
    assert_eq!(content(&mut m, "a").unwrap(), "y=1\n");
    assert_eq!(content(&mut m, "b").unwrap(), "y=2\n");
    assert_eq!(sed(&mut m, &["-i.bak", "-e", "$a z", "a"]).0, 0);
    assert_eq!(content(&mut m, "a").unwrap(), "y=1\nz\n");
    assert_eq!(content(&mut m, "a.bak").unwrap(), "y=1\n");
    assert_eq!(sed(&mut m, &["-i", "s/(/x/;s//", "a"]).0, 1);
    assert_eq!(content(&mut m, "a").unwrap(), "y=1\nz\n", "a bad script changes nothing");
    assert_eq!(sed(&mut m, &["-i", "p", "gone"]).0, 2);
}

#[test]
fn links_are_not_files_to_find_and_grep() {
    let mut m = mock(&[]);
    m.add("t", Node::Dir(0o755)).unwrap();
    m.add("t/a", Node::File("word".into(), 0o644)).unwrap();
    m.add("t/out", Node::File("word".into(), 0o777)).unwrap();  // stands for what the link leads to
    m.links.push("/work/t/out".into());
    assert_eq!(ok(&mut m, "find t -type f"), "t/a\n");
    assert_eq!(ok(&mut m, "find t -type l"), "t/out\n");
    assert_eq!(ok(&mut m, "grep -r word t"), "t/a:word\n");
    assert_eq!(ok(&mut m, "grep word t/out"), "word\n");       // named on the command line
}

#[test]
fn delete_still_removes_what_it_found() {
    let mut m = mock(&[]);
    m.add("t", Node::Dir(0o755)).unwrap();
    m.add("t/a", Node::File("x".into(), 0o644)).unwrap();
    assert_eq!(ok(&mut m, "find t -delete"), "");
    assert!(!m.files.borrow().contains_key("/work/t"));
}

/// The files left after `find`, each neighbour of the tree being a name that a wrong join would hit.
fn left_after(line: &str) -> Vec<String> {
    let mut m = mock(&[]);
    for dir in ["t", "t/sub"] {
        m.add(dir, Node::Dir(0o755)).unwrap();
    }
    for file in ["t/a", "t/sub/b", "ta", "tsub", ".a", "a"] {
        m.add(file, Node::File("x".into(), 0o644)).unwrap();
    }
    assert_eq!(ok(&mut m, line), "", "{line}");
    let left = m.files.borrow().keys().filter_map(|k| k.strip_prefix("/work/")).map(String::from).collect();
    left
}

#[test]
fn delete_from_a_start_that_ends_in_a_slash_keeps_the_neighbours() {
    assert_eq!(left_after("find t/ -delete"), [".a", "a", "ta", "tsub"]);
    assert_eq!(left_after("find t// -delete"), [".a", "a", "ta", "tsub"]);
    assert_eq!(left_after("find /work/t/ -name a -delete"), [".a", "a", "t", "t/sub", "t/sub/b", "ta", "tsub"]);
    assert_eq!(left_after("find ./t/ -name b -delete"), [".a", "a", "t", "t/a", "t/sub", "ta", "tsub"]);
}

#[test]
fn delete_from_a_link_with_a_slash_empties_the_folder_and_keeps_it_and_the_link() {
    let mut m = mock(&[]);
    m.add("d", Node::Dir(0o755)).unwrap();
    m.add("d/a", Node::File("x".into(), 0o644)).unwrap();
    m.add("l", Node::File("d".into(), 0o777)).unwrap();
    m.links.push("/work/l".into());
    m.folder_link = Some(("/work/l", "/work/d"));
    assert_eq!(run(&mut m, "find l/ -delete").0, 1);
    let left: Vec<String> = m.files.borrow().keys().filter_map(|k| k.strip_prefix("/work/")).map(String::from).collect();
    assert_eq!(left, ["d", "l"]);
}
