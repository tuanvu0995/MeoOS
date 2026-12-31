//! A file system in memory and helpers shared by the tests.
#![allow(dead_code)]

use archive::{Entry, Error, Extract, ExtractOptions, FileInfo, Format, Fs, Kind, Reader, Result, Source, Writer};
use std::cell::RefCell;
use std::collections::BTreeMap;
use std::rc::Rc;

type Bytes = Rc<RefCell<Vec<u8>>>;

#[derive(Clone)]
pub enum Node {
    Dir,
    Link,
    File { data: Bytes, executable: bool },
}

/// Paths to nodes. Panics on any path outside `/d`, the destination in every test.
#[derive(Default)]
pub struct MemFs {
    pub nodes: BTreeMap<String, Node>,
    /// Fail with an I/O error once this many bytes were written.
    pub room: Option<usize>,
}

pub struct MemFile {
    data: Bytes,
    pos: usize,
}

pub fn fs() -> MemFs {
    MemFs { nodes: BTreeMap::from([("/d".into(), Node::Dir)]), room: None }
}

impl MemFs {
    pub fn put(&mut self, path: &str, data: &[u8]) {
        self.nodes.insert(path.into(), Node::File { data: Rc::new(RefCell::new(data.to_vec())), executable: false });
    }
    pub fn data(&self, path: &str) -> Option<Vec<u8>> {
        match self.nodes.get(path)? {
            Node::File { data, .. } => Some(data.borrow().clone()),
            _ => None,
        }
    }
    pub fn paths(&self) -> Vec<&str> {
        self.nodes.keys().map(|k| k.as_str()).filter(|k| *k != "/d").collect()
    }
    fn check(&self, path: &str) {
        assert!(path.starts_with("/d/") || path == "/d", "outside the destination: {path}");
        assert!(path.split('/').skip(1).all(|p| !p.is_empty() && p != "." && p != ".."), "odd path: {path}");
        let mut parent = path;
        while let Some(i) = parent.rfind('/').filter(|&i| i > 0) {
            parent = &parent[..i];
            assert!(!matches!(self.nodes.get(parent), Some(Node::Link)), "through a link: {path}");
        }
    }
    fn new_node(&mut self, path: &str, node: Node) -> Result<()> {
        self.check(path);
        assert!(matches!(self.nodes.get(&path[..path.rfind('/').unwrap()]), Some(Node::Dir)), "no parent: {path}");
        if self.nodes.contains_key(path) {
            return Err(Error::Exists);
        }
        self.nodes.insert(path.into(), node);
        Ok(())
    }
}

fn info(path: &str, node: &Node) -> FileInfo {
    let (kind, size, executable) = match node {
        Node::Dir => (Kind::Dir, 0, false),
        Node::Link => (Kind::Link, 0, false),
        Node::File { data, executable } => (Kind::File, data.borrow().len() as u64, *executable),
    };
    FileInfo { name: path[path.rfind('/').unwrap() + 1..].into(), kind, size, executable, mtime: Some(1_700_000_000) }
}

impl Fs for MemFs {
    type File = MemFile;
    fn stat(&mut self, path: &str) -> Result<Option<FileInfo>> {
        self.check(path);
        Ok(self.nodes.get(path).map(|n| info(path, n)))
    }
    fn read_dir(&mut self, path: &str) -> Result<Vec<FileInfo>> {
        self.check(path);
        let start = format!("{path}/");
        let inside = |k: &str| k.strip_prefix(&start).is_some_and(|rest| !rest.contains('/'));
        Ok(self.nodes.iter().filter(|(k, _)| inside(k)).map(|(k, n)| info(k, n)).collect())
    }
    fn open(&mut self, path: &str) -> Result<MemFile> {
        match self.nodes.get(path) {
            Some(Node::File { data, .. }) => Ok(MemFile { data: data.clone(), pos: 0 }),
            _ => Err(Error::Io(-2)),
        }
    }
    fn read(&mut self, file: &mut MemFile, buf: &mut [u8]) -> Result<usize> {
        let n = (&file.data.borrow()[..]).read_at(file.pos as u64, buf)?;
        file.pos += n;
        Ok(n)
    }
    fn create(&mut self, path: &str, executable: bool) -> Result<MemFile> {
        let data = Bytes::default();
        self.new_node(path, Node::File { data: data.clone(), executable })?;
        Ok(MemFile { data, pos: 0 })
    }
    fn write_all(&mut self, file: &mut MemFile, data: &[u8]) -> Result<()> {
        if let Some(room) = &mut self.room {
            *room = room.checked_sub(data.len()).ok_or(Error::Io(-28))?;
        }
        file.data.borrow_mut().extend_from_slice(data);
        Ok(())
    }
    fn patch(&mut self, file: &mut MemFile, pos: u64, data: &[u8]) -> Result<()> {
        file.data.borrow_mut()[pos as usize..pos as usize + data.len()].copy_from_slice(data);
        Ok(())
    }
    fn create_dir(&mut self, path: &str) -> Result<()> {
        self.new_node(path, Node::Dir)
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<()> {
        self.check(to);
        assert!(self.nodes.contains_key(from));
        let start = format!("{from}/");
        let moved: Vec<String> = self.nodes.keys().filter(|k| *k == from || k.starts_with(&start)).cloned().collect();
        for old in moved {
            let node = self.nodes.remove(&old).unwrap();
            self.nodes.insert(format!("{to}{}", &old[from.len()..]), node);
        }
        Ok(())
    }
    fn remove_all(&mut self, path: &str) -> Result<()> {
        self.check(path);
        assert_ne!(path, "/d");
        let start = format!("{path}/");
        self.nodes.retain(|k, _| k != path && !k.starts_with(&start));
        Ok(())
    }
}

/// A source without a size that insists on being read in order, a few bytes at a time.
pub struct Pipe(pub Vec<u8>, pub usize);

impl Source for Pipe {
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize> {
        assert_eq!(pos, self.1 as u64, "a stream was read out of order");
        let n = buf.len().min(977).min(self.0.len() - self.1);
        buf[..n].copy_from_slice(&self.0[self.1..self.1 + n]);
        self.1 += n;
        Ok(n)
    }
    fn size(&self) -> Option<u64> {
        None
    }
}

pub fn entry(name: &str, kind: Kind, size: usize) -> Entry {
    Entry {
        name: name.into(),
        kind,
        size: Some(size as u64),
        mtime: Some(1_700_000_001),
        executable: false,
        encrypted: false,
    }
}

/// An archive of files; a name ending in `/` is a folder.
pub fn make(format: Format, items: &[(&str, &[u8])]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut w = Writer::new(format);
    for (name, data) in items {
        let kind = if name.ends_with('/') { Kind::Dir } else { Kind::File };
        w.begin(&entry(name, kind, data.len()), &mut out).unwrap();
        for part in data.chunks(1000) {
            w.data(part, &mut out).unwrap();
        }
        w.end(&mut out).unwrap();
    }
    w.finish(&mut out).unwrap();
    out
}

pub fn read_all(r: &mut Reader) -> Result<Vec<u8>> {
    let mut out = Vec::new();
    let mut buf = [0; 3000];
    loop {
        match r.read(&mut buf)? {
            0 => return Ok(out),
            n => out.extend_from_slice(&buf[..n]),
        }
    }
}

pub fn list(data: &[u8], name: &str) -> Result<Vec<(Entry, Vec<u8>)>> {
    let mut r = Reader::open(Box::new(data), name)?;
    let mut out = Vec::new();
    while let Some(e) = r.next_entry()? {
        let data = read_all(&mut r)?;
        out.push((e, data));
    }
    Ok(out)
}

/// Runs an extraction to its end; returns the job for its report.
pub fn extract<'a>(fs: &mut MemFs, data: &'a [u8], name: &str, options: ExtractOptions) -> Result<Extract<'a, MemFs>> {
    let mut job = Extract::new(Reader::open(Box::new(data), name)?, "/d", name, options);
    while !job.step(fs)? {}
    Ok(job)
}

/// Bytes that do not compress, the same on every run.
pub struct Random(pub u64);

impl Random {
    pub fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    pub fn below(&mut self, n: usize) -> usize {
        (self.next() % n as u64) as usize
    }
    pub fn bytes(&mut self, n: usize) -> Vec<u8> {
        (0..n).map(|_| self.next() as u8).collect()
    }
}
