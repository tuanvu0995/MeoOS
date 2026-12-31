//! What the Info window says about files, as pure rules (host test: tools/test_fileinfo.rs): the kind of a
//! file, sizes, permissions, user names and counting a folder a step at a time.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Folders nested deeper than this are not counted; it also ends a loop of links.
pub const MAX_DEPTH: u32 = 16;

/// A file of the system itself: its permissions are shown, never offered for change.
pub fn is_system(path: &str) -> bool {
    path == "/system" || path.starts_with("/system/") || path == "/proc" || path.starts_with("/proc/")
}

/// The kind in words.
pub fn kind_name(name: &str, is_dir: bool, system: bool) -> String {
    if system && !is_dir {
        return String::from("System file");
    }
    if is_dir {
        return String::from("Folder");
    }
    let ext = match name.rfind('.') {
        Some(i) if i > 0 && i + 1 < name.len() => &name[i + 1..],
        _ => return String::from("File"),
    };
    let lower: String = ext.chars().flat_map(|c| c.to_lowercase()).collect();
    String::from(match lower.as_str() {
        "txt" => "Text file",
        "md" => "Markdown file",
        "jpg" | "jpeg" => "JPEG picture",
        "png" => "PNG picture",
        "gif" => "GIF picture",
        "zip" => "ZIP archive",
        "c3pkg" => "Package",
        _ => {
            let upper: String = ext.chars().flat_map(|c| c.to_uppercase()).collect();
            return format!("{} file", upper);
        }
    })
}

/// "4,198"
pub fn thousands(n: u64) -> String {
    let digits = format!("{}", n);
    let mut out = String::new();
    for (i, c) in digits.chars().enumerate() {
        if i > 0 && (digits.len() - i) % 3 == 0 {
            out.push(',');
        }
        out.push(c);
    }
    out
}

/// "4.1K (4,198 bytes)"; under a kilobyte only the bytes. `short` is `meokit::size::short`, the one way the
/// system writes a size.
pub fn size_text(n: u64, short: fn(u64) -> String) -> String {
    let bytes = if n == 1 { String::from("1 byte") } else { format!("{} bytes", thousands(n)) };
    if n >= 1024 {
        format!("{} ({})", short(n), bytes)
    } else {
        bytes
    }
}

/// The system's text of a time, such as "Fri Dec 18 10:53:02 +07 2026", as a details column writes it:
/// "18 Dec 2026 10:53". None for a text of another form.
pub fn short_time(text: &str) -> Option<String> {
    let mut parts = text.split_whitespace().skip(1);
    let (month, day, time, _zone, year) = (parts.next()?, parts.next()?, parts.next()?, parts.next()?, parts.next()?);
    Some(format!("{day} {month} {year} {}", time.get(..5)?))
}

/// The time in the Modified column of a list, from the system's text of the time and of now: "24 Dec 09:15",
/// and with the year in the place of the time when it is another year ("24 Dec 2025").
pub fn list_time(text: &str, now: &str) -> Option<String> {
    let mut parts = text.split_whitespace().skip(1);
    let (month, day, time, _zone, year) = (parts.next()?, parts.next()?, parts.next()?, parts.next()?, parts.next()?);
    Some(if now.split_whitespace().nth(5) == Some(year) { format!("{day} {month} {}", time.get(..5)?) } else { format!("{day} {month} {year}") })
}

/// What a class of users may do, as the drop-down offers it.
pub const ACCESS: [&str; 3] = ["Read and write", "Read", "No access"];

/// The choice that fits the read and write bits of one class (`bits` = mode >> 6 for the owner, mode for the
/// others). Write without read is listed as no access to reading: it counts as "Read and write".
pub fn access_of(bits: u16) -> usize {
    if bits & 2 != 0 {
        0
    } else if bits & 4 != 0 {
        1
    } else {
        2
    }
}

/// `mode` with the access of the owner (`others` false) or of everybody else (group and other) set. A folder
/// that can be read can also be entered; a file keeps its execute bits.
pub fn with_access(mode: u16, others: bool, choice: usize, is_dir: bool) -> u16 {
    let rw: u16 = [6, 4, 0][choice.min(2)];
    let shifts: &[u16] = if others { &[3, 0] } else { &[6] };
    let mut m = mode;
    for &s in shifts {
        m &= !(6 << s);
        m |= rw << s;
        if is_dir {
            m &= !(1 << s);
            if rw != 0 {
                m |= 1 << s;
            }
        }
    }
    m
}

/// The name of a user id in the text of /etc/passwd; the number itself when it is not listed.
pub fn user_name(passwd: &str, uid: u16) -> String {
    for line in passwd.lines() {
        let mut fields = line.split(':');
        let name = fields.next().unwrap_or("");
        let _password = fields.next();
        if fields.next().and_then(|f| f.parse::<u16>().ok()) == Some(uid) && !name.is_empty() {
            return String::from(name);
        }
    }
    format!("{}", uid)
}

/// What a folder listing gives the counter.
pub struct Listed {
    pub name: String,
    pub is_dir: bool,
    pub size: u64,
}

/// Counts what is in folders, one folder per step, so that a window stays alive while it counts.
#[derive(Default)]
pub struct Count {
    pending: Vec<(String, u32)>,
    pub files: u64,
    pub folders: u64,
    pub bytes: u64,
    /// Folders that could not be read or are nested too deep: what they hold is not in the numbers.
    pub unread: u64,
}

impl Count {
    pub fn file(&mut self, size: u64) {
        self.files += 1;
        self.bytes += size;
    }

    /// Count the contents of this folder (the folder itself is not counted).
    pub fn folder(&mut self, path: String) {
        self.pending.push((path, 0));
    }

    pub fn done(&self) -> bool {
        self.pending.is_empty()
    }

    /// Read one folder with `list` (None: it cannot be read).
    pub fn step(&mut self, list: impl FnOnce(&str) -> Option<Vec<Listed>>) {
        let (dir, depth) = match self.pending.pop() {
            Some(p) => p,
            None => return,
        };
        let entries = match list(&dir) {
            Some(e) => e,
            None => {
                self.unread += 1;
                return;
            }
        };
        for e in entries {
            if !e.is_dir {
                self.file(e.size);
                continue;
            }
            self.folders += 1;
            if depth + 1 >= MAX_DEPTH {
                self.unread += 1;
            } else {
                let sep = if dir.ends_with('/') { "" } else { "/" };
                self.pending.push((format!("{}{}{}", dir, sep, e.name), depth + 1));
            }
        }
    }

    /// "214 files, 18 folders", with what could not be read.
    pub fn contents(&self) -> String {
        let s = |n: u64, word: &str| format!("{} {}{}", thousands(n), word, if n == 1 { "" } else { "s" });
        let mut text = format!("{}, {}", s(self.files, "file"), s(self.folders, "folder"));
        if self.unread > 0 {
            text.push_str(&format!(", {} not readable", thousands(self.unread)));
        }
        text
    }
}

/// The rows of what a picture says about itself, from (label, value) pairs. The values come from the file:
/// control characters are dropped, and a row with nothing left is left out.
pub fn picture_rows<const N: usize>(values: [(&'static str, &str); N]) -> Vec<(&'static str, String)> {
    let shown = |v: &str| v.chars().filter(|c| !c.is_control()).collect::<String>();
    values.into_iter().map(|(label, v)| (label, shown(v))).filter(|(_, v)| !v.trim().is_empty()).collect()
}
