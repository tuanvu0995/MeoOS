//! The developer tools (docs/packages/developer-tools.md): `devtools install` puts Debian's gcc, make, Python, git, bash and what they need into
//! /usr. The packages are those of a pinned list, fetched from snapshot.debian.org or taken from a folder that has
//! them, and each is checked against its SHA-256 before a byte of it is unpacked. A package of a folder is copied
//! first: what is checked and unpacked is always a file that only root can change. Runs as root. Every name that is
//! made is recorded first, so that an install which stopped can be continued and `devtools remove` takes away all of
//! it and nothing else. `devtools install rust` adds the Rust toolchain of the Rust project's own release and
//! `devtools install sdk` the App SDK (`meoapp`), both pinned and checked the same way.

use alloc::boxed::Box;
use alloc::collections::BTreeSet;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use archive::{Kind, Reader, Source};
use meokit::{fs, sys};

use pkgcore::codecs::{download, open_data, open_xz, snapshot_url, Package};
use crate::devtools_rules::{place, place_rust, place_sdk, take, Place, Store};
use pkgcore::repo::{downloads, make_downloads, room};
use crate::cli::say;

#[cfg(target_arch = "x86_64")]
const LIST: &str = include_str!("../../../devtools/toolchain-amd64.list");
#[cfg(not(target_arch = "x86_64"))]
const LIST: &str = "";
#[cfg(target_arch = "x86_64")]
const RUST_LIST: &str = include_str!("../../../devtools/rust-amd64.list");
#[cfg(not(target_arch = "x86_64"))]
const RUST_LIST: &str = "";
// the SDK is the same files on every computer, but it needs the tools, which are for amd64
#[cfg(target_arch = "x86_64")]
const SDK_LIST: &str = include_str!("../../../devtools/sdk.list");
#[cfg(not(target_arch = "x86_64"))]
const SDK_LIST: &str = "";

/// Where the files of a Rust release are.
const RUST_DIST: &str = "https://static.rust-lang.org/dist";

const STATE: &str = "/var/lib/devtools";
/// The names that were made, one per line: "f <path>" for a file or a link, "d <path>" for a folder.
const MADE: &str = "/var/lib/devtools/made";
/// The version of a complete install.
const VERSION: &str = "/var/lib/devtools/version";
/// The same for the Rust toolchain.
const RUST_VERSION: &str = "/var/lib/devtools/rust";
/// The same for the App SDK.
const SDK_VERSION: &str = "/var/lib/devtools/sdk";

/// Where the archive of one commit of the App SDK is.
const SDK_DIST: &str = "https://codeload.github.com/tuanvu0995/meoos-sdk/tar.gz";
/// The command. Its defaults are for a developer's computer, so it is told what this one is: amd64, Debian's
/// names of the tools, and a build folder where a marked program may write (the SDK is root's).
const MEOAPP: &str = "#!/usr/bin/sh\n\
export MEOAPP_ARCH=\"${MEOAPP_ARCH:-amd64}\" CROSS=\"${CROSS:-x86_64-linux-gnu-}\"\n\
export MEOAPP_BUILD=\"${MEOAPP_BUILD:-$HOME/Developer/.cache/meoapp}\"\n\
exec /usr/bin/python3 /usr/share/meoapp/meoapp \"$@\"\n";

const CHUNK: usize = 64 * 1024;

/// One of the two pinned lists.
#[derive(Clone, Copy)]
struct List(&'static str);

impl List {
    fn rows(self, kind: &'static str) -> impl Iterator<Item = Vec<&'static str>> {
        self.0.lines().map(|l| l.split(' ').collect::<Vec<_>>()).filter(move |w| w[0] == kind)
    }

    fn value(self, kind: &'static str) -> &'static str {
        self.rows(kind).next().and_then(|w| w.get(1).copied()).unwrap_or("")
    }

    fn packages(self) -> Vec<Package<'static>> {
        self.rows("package")
            .filter(|w| w.len() == 6)
            .map(|w| Package { name: w[1], size: w[3].parse().unwrap_or(0), sha256: w[4], pool: w[5] })
            .collect()
    }
}

/// The version that `record` says is installed.
fn installed(record: &str) -> Option<String> {
    let mut buf = [0u8; 64];
    let n = fs::File::open(record, fs::Mode::Read).ok()?.read(&mut buf).ok()?;
    Some(String::from(core::str::from_utf8(&buf[..n]).ok()?.trim()))
}

fn disk(_: fs::Error) -> String {
    String::from("cannot write to the disk")
}

/// The record of what was made. A name goes in before it exists.
struct Made {
    file: fs::File,
    names: BTreeSet<String>,
}

fn read_made() -> Vec<(bool, String)> {
    let text = fs::read(MADE).unwrap_or_default();
    String::from_utf8_lossy(&text)
        .lines()
        .filter_map(|l| l.split_once(' '))
        .map(|(kind, path)| (kind == "d", String::from(path)))
        .collect()
}

impl Made {
    fn open() -> Result<Made, String> {
        for dir in ["/var", "/var/lib", STATE] {
            if !fs::exists(dir) {
                fs::create_dir(dir).map_err(disk)?;
            }
        }
        let names = read_made().into_iter().map(|(_, p)| p).collect();
        let mut file = fs::File::open(MADE, fs::Mode::Append).map_err(disk)?;
        file.sync().map_err(disk)?;
        Ok(Made { file, names })
    }

    fn note(&mut self, dir: bool, path: &str) -> Result<(), String> {
        if self.names.insert(String::from(path)) {
            let line = format!("{} {path}\n", if dir { "d" } else { "f" });
            self.file.write_all(line.as_bytes()).map_err(disk)?;
        }
        Ok(())
    }

    /// The folders above `path`, made where they are missing.
    fn parents(&mut self, path: &str) -> Result<(), String> {
        for (at, _) in path.match_indices('/').skip(1) {
            let dir = &path[..at];
            if !fs::exists(dir) {
                self.note(true, dir)?;
                fs::create_dir(dir).map_err(disk)?;
            }
        }
        Ok(())
    }

    /// Make room for the file or link `path`: nothing that this command did not make is replaced.
    fn claim(&mut self, path: &str) -> Result<(), String> {
        self.parents(path)?;
        if fs::exists(path) {
            if !self.names.contains(path) {
                return Err(format!("{path} exists and is not part of the developer tools"));
            }
            fs::remove(path).map_err(disk)?;
        }
        self.note(false, path)
    }
}

/// The disk for taking package `0` out of a folder.
struct Disk<'a>(&'a Package<'a>);

impl Store for Disk<'_> {
    fn copy(&mut self, from: &str, to: &str, max: u64) -> Result<(), String> {
        let unreadable = || format!("cannot read {from}");
        let mut source = fs::File::open(from, fs::Mode::Read).map_err(|_| unreadable())?;
        let _ = fs::remove(to);
        let mut out = fs::File::create_new(to).map_err(disk)?;
        out.set_mode(0o600).map_err(disk)?;
        let mut buf = alloc::vec![0u8; CHUNK];
        let mut left = max;
        loop {
            let n = source.read(&mut buf).map_err(|_| unreadable())?;
            if n == 0 {
                return Ok(());
            }
            // longer than the listed package: enough is known, and the disk is not filled
            let Some(rest) = left.checked_sub(n as u64) else { return Ok(()) };
            left = rest;
            out.write_all(&buf[..n]).map_err(disk)?;
        }
    }

    fn matches(&mut self, path: &str) -> bool {
        self.0.is_at(path)
    }

    fn remove(&mut self, path: &str) {
        let _ = fs::remove(path);
    }
}

/// Write the files of `tar` where `place` puts them.
fn unpack(mut tar: Reader, package: &str, place: fn(&str) -> Place, made: &mut Made, buf: &mut [u8]) -> Result<(), String> {
    let damaged = || format!("{package}: the package is damaged");
    while let Some(entry) = tar.next_entry().map_err(|_| damaged())? {
        if entry.kind != Kind::File {
            continue;
        }
        let to = match place(&entry.name) {
            Place::At(to) => to,
            Place::Skip => continue,
            Place::Refuse => return Err(format!("{package}: it has a file name that is not allowed")),
        };
        made.claim(&to)?;
        let mut out = fs::File::open(&to, fs::Mode::Write).map_err(disk)?;
        loop {
            let n = tar.read(buf).map_err(|_| damaged())?;
            if n == 0 {
                break;
            }
            out.write_all(&buf[..n]).map_err(disk)?;
        }
        fs::set_mode(&to, if entry.executable { 0o755 } else { 0o644 }).map_err(disk)?;
    }
    Ok(())
}

/// A downloaded file, read once from its start: what the tar reader unpacks itself (gzip).
struct Whole(fs::File);

impl Source for Whole {
    fn read_at(&mut self, _pos: u64, out: &mut [u8]) -> archive::Result<usize> {
        self.0.read(out).map_err(|_| archive::Error::Damaged("read"))
    }

    fn size(&self) -> Option<u64> {
        None
    }
}

/// What one install takes: the gcc tools, the Rust toolchain or the App SDK.
struct Set {
    list: List,
    record: &'static str,
    /// What it is called in the messages.
    what: &'static str,
    url: fn(List, &Package) -> String,
    /// The tar archive inside the file at the given path.
    open: fn(&str, &Package) -> Option<Box<dyn Source>>,
    place: fn(&str) -> Place,
    /// Programs that are not in an archive: (path, text). They are made as the files are.
    scripts: &'static [(&'static str, &'static str)],
}

const TOOLS: Set = Set {
    list: List(LIST),
    record: VERSION,
    what: "gcc, make, Python, git and bash from Debian",
    url: |list, p| snapshot_url(list.value("snapshot"), p),
    // the links of a Debian package are not read: the list has them
    open: |path, _| Some(Box::new(open_data(path)?)),
    place,
    scripts: &[],
};

const RUST: Set = Set {
    list: List(RUST_LIST),
    record: RUST_VERSION,
    what: "Rust from rust-lang.org",
    url: |_, p| format!("{RUST_DIST}/{}", p.pool),
    open: |path, p| Some(Box::new(open_xz(path, p.size)?)),
    place: place_rust,
    scripts: &[],
};

const SDK: Set = Set {
    list: List(SDK_LIST),
    record: SDK_VERSION,
    what: "the MeoOS App SDK from GitHub",
    url: |list, _| format!("{SDK_DIST}/{}", list.value("commit")),
    open: |path, _| Some(Box::new(Whole(fs::File::open(path, fs::Mode::Read).ok()?))),
    place: place_sdk,
    scripts: &[("/usr/bin/meoapp", MEOAPP)],
};

fn install(set: &Set, from: Option<&str>) -> Result<(), String> {
    let version = set.list.value("version");
    if version.is_empty() {
        return Err(String::from("not offered for this computer"));
    }
    match installed(set.record) {
        Some(v) if v == version => {
            say(&format!("{} {v} is installed", set.what));
            return Ok(());
        }
        Some(v) => return Err(format!("version {v} is installed: run `devtools remove` first")),
        None => {}
    }
    let packages = set.list.packages();
    make_downloads();
    let need: u64 = set.list.value("installed").parse().unwrap_or(0);
    room(need + packages.iter().map(|p| p.size).max().unwrap_or(0))?;
    let total: u64 = packages.iter().map(|p| p.size).sum();
    say(&format!("installing {}: {} MB to get, {} MB on the disk", set.what, total >> 20, need >> 20));

    let mut made = Made::open()?;
    let mut buf = alloc::vec![0u8; CHUNK];
    let (mut done, mut shown) = (0u64, 0u64);
    for p in &packages {
        let kept = format!("{}/{}.pkg", downloads(), p.sha256);
        let file = match from {
            Some(dir) => {
                let original = format!("{}/{}", dir.trim_end_matches('/'), p.pool.rsplit('/').next().unwrap_or(""));
                take(&mut Disk(p), &original, &kept, p.size)?
            }
            None => {
                if !p.is_at(&kept) {
                    download(&(set.url)(set.list, p), p, &kept, &mut |_| true)?;
                }
                let good = p.is_at(&kept);
                if !good {
                    let _ = fs::remove(&kept);
                }
                good.then_some(kept.as_str())
            }
        };
        let Some(file) = file else {
            return Err(format!("{}: not the file the list names", p.name));
        };
        let damaged = || format!("{}: the package is damaged", p.name);
        let source = (set.open)(file, p).ok_or_else(damaged)?;
        let tar = Reader::open(source, "data.tar").map_err(|_| damaged())?;
        unpack(tar, p.name, set.place, &mut made, &mut buf)?;
        let _ = fs::remove(&kept);
        done += p.size;
        let tenth = done * 10 / total.max(1);
        if tenth > shown {
            shown = tenth;
            say(&format!("{}%", tenth * 10));
        }
    }
    for w in set.list.rows("link").filter(|w| w.len() == 3) {
        let (name, target) = (format!("/{}", w[1]), format!("/{}", w[2]));
        made.claim(&name)?;
        fs::hard_link(&target, &name).map_err(|_| format!("cannot link {name} to {target}"))?;
    }
    for (path, text) in set.scripts {
        made.claim(path)?;
        let mut out = fs::File::open(path, fs::Mode::Write).map_err(disk)?;
        out.write_all(text.as_bytes()).map_err(disk)?;
        fs::set_mode(path, 0o755).map_err(disk)?;
    }
    let mut file = fs::File::open(set.record, fs::Mode::Write).map_err(disk)?;
    file.write_all(format!("{version}\n").as_bytes()).map_err(disk)?;
    file.sync().map_err(disk)?;
    say(&format!("installed {} {version}", set.what));
    Ok(())
}

fn remove() -> Result<(), String> {
    let made = read_made();
    if made.is_empty() {
        return Err(String::from("the developer tools are not installed"));
    }
    for record in [VERSION, RUST_VERSION, SDK_VERSION] {
        if fs::exists(record) {
            fs::remove(record).map_err(disk)?;
        }
    }
    for (_, path) in made.iter().filter(|(dir, path)| !dir && fs::exists(path)) {
        fs::remove(path).map_err(disk)?;
    }
    // folders in the reverse of the order they were made; one that holds something else stays
    for (_, path) in made.iter().rev().filter(|(dir, _)| *dir) {
        let _ = fs::remove(path);
    }
    fs::remove(MADE).map_err(disk)?;
    let _ = fs::remove(STATE);
    say("removed the developer tools");
    Ok(())
}

fn status() {
    match installed(VERSION) {
        Some(v) => say(&format!("the developer tools {v} are installed")),
        None => say("the developer tools are not installed"),
    }
    if let Some(v) = installed(RUST_VERSION) {
        say(&format!("Rust {v} is installed"));
    }
    if let Some(v) = installed(SDK_VERSION) {
        say(&format!("the App SDK {v} is installed"));
    }
}

fn root() -> Result<(), String> {
    if sys::uid() != 0 {
        return Err(String::from("only root can do this: run `su` first"));
    }
    Ok(())
}

/// The `devtools` command: its exit status.
pub fn run(words: &[&str]) -> Result<i32, String> {
    match words {
        [] => status(),
        ["remove"] => {
            root()?;
            remove()?;
        }
        ["install", "rust"] | ["install", "rust", _] => {
            root()?;
            // rustc links with gcc and needs glibc
            if installed(VERSION).is_none() {
                return Err(String::from("run `devtools install` first"));
            }
            install(&RUST, words.get(2).copied())?;
        }
        ["install", "sdk"] | ["install", "sdk", _] => {
            root()?;
            // meoapp is Python and builds with gcc and make
            if installed(VERSION).is_none() {
                return Err(String::from("run `devtools install` first"));
            }
            install(&SDK, words.get(2).copied())?;
        }
        ["install"] | ["install", _] => {
            root()?;
            install(&TOOLS, words.get(1).copied())?;
        }
        _ => {
            say("usage: devtools [install [rust | sdk] [<folder with the packages>] | remove]");
            return Ok(2);
        }
    }
    Ok(0)
}
