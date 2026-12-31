//! The file names below one folder, filled step by step so the box stays responsive while it scans.

use alloc::string::String;
use alloc::vec::Vec;

/// The file system as the scan needs it.
pub trait Folders {
    /// Calls `entry(name, is_folder)` for each entry of the folder `path`. A folder that cannot be read
    /// (no permission, gone) produces no entries.
    fn list(&mut self, path: &str, entry: &mut dyn FnMut(&str, bool));
}

/// Hard bounds on the memory one index takes: `entries * 12 + name_bytes` bytes at most.
#[derive(Clone, Copy, Debug)]
pub struct Limits {
    /// Files and folders kept.
    pub entries: usize,
    /// Bytes of all their names together.
    pub name_bytes: usize,
    /// Folder levels below the root; deeper folders are listed but not entered.
    pub depth: u8,
    /// Also keep entries whose names start with a dot, and enter such folders.
    pub hidden: bool,
}

impl Default for Limits {
    fn default() -> Self {
        Limits {
            entries: 100_000,
            name_bytes: 3 << 20,
            depth: 16,
            hidden: false,
        }
    }
}

const NO_PARENT: u32 = u32::MAX;

#[derive(Clone, Copy)]
struct Node {
    name: u32,
    parent: u32,
    len: u16,
    depth: u8,
    folder: bool,
}

/// Names of files and folders, each with a link to its folder. Entries are added level by level, so the
/// files near the root are searchable first.
pub struct Index {
    root: String,
    limits: Limits,
    nodes: Vec<Node>,
    names: String,
    /// Entry whose folder is listed next; `None` until the root itself has been listed.
    next: Option<usize>,
    done: bool,
    truncated: bool,
}

impl Index {
    /// An empty index of the folder `root`.
    pub fn new(root: &str, limits: Limits) -> Self {
        let root = String::from(if root.len() > 1 {
            root.trim_end_matches('/')
        } else {
            root
        });
        Index {
            root,
            limits,
            nodes: Vec::new(),
            names: String::new(),
            next: None,
            done: false,
            truncated: false,
        }
    }

    /// Lists up to `folders` more folders. Returns false once there is nothing left to scan.
    pub fn step(&mut self, source: &mut dyn Folders, folders: usize) -> bool {
        let mut path = String::new();
        let mut left = folders;
        while left > 0 && !self.done {
            let (parent, depth) = match self.next {
                None => {
                    path.clone_from(&self.root);
                    self.next = Some(0);
                    (NO_PARENT, 0)
                }
                Some(i) => {
                    let Some(node) = self.nodes.get(i).copied() else {
                        self.done = true;
                        break;
                    };
                    self.next = Some(i + 1);
                    if !node.folder || node.depth >= self.limits.depth {
                        continue;
                    }
                    path.clear();
                    self.path_into(i, &mut path);
                    (i as u32, node.depth)
                }
            };
            left -= 1;
            source.list(&path, &mut |name, folder| self.add(name, parent, depth + 1, folder));
        }
        !self.done
    }

    fn add(&mut self, name: &str, parent: u32, depth: u8, folder: bool) {
        // Hidden entries (app data, keys, trash) show up only when asked for.
        if name.is_empty() || (name.starts_with('.') && !self.limits.hidden) {
            return;
        }
        if self.nodes.len() >= self.limits.entries || self.names.len() + name.len() > self.limits.name_bytes {
            self.truncated = true;
            return;
        }
        let at = self.names.len() as u32;
        self.names.push_str(name);
        self.nodes.push(Node {
            name: at,
            parent,
            len: name.len() as u16,
            depth,
            folder,
        });
    }

    /// Number of files and folders found so far.
    pub fn len(&self) -> usize {
        self.nodes.len()
    }

    /// True while no file or folder has been found.
    pub fn is_empty(&self) -> bool {
        self.nodes.is_empty()
    }

    /// True when a limit was reached and some entries are not searchable.
    pub fn truncated(&self) -> bool {
        self.truncated
    }

    pub(crate) fn name(&self, i: usize) -> &str {
        let n = &self.nodes[i];
        &self.names[n.name as usize..n.name as usize + n.len as usize]
    }

    pub(crate) fn is_folder(&self, i: usize) -> bool {
        self.nodes[i].folder
    }

    pub(crate) fn depth(&self, i: usize) -> u8 {
        self.nodes[i].depth
    }

    /// Appends the full path of entry `i` to `out`.
    pub(crate) fn path_into(&self, i: usize, out: &mut String) {
        match self.nodes[i].parent {
            NO_PARENT => out.push_str(&self.root),
            p => self.path_into(p as usize, out), // at most `limits.depth` levels
        }
        if !out.ends_with('/') {
            out.push('/');
        }
        out.push_str(self.name(i));
    }
}
