//! What Files shows of a folder, as pure rules (host test: tools/test_files_rules.rs): hidden files, names
//! without their extension, and the saved form of the sort order.

/// Settings keys (docs/system/settings.md); saved per user by the settings system.
use alloc::format;
use alloc::string::String;

pub const KEY_SHOW_HIDDEN: &str = "files.show_hidden";
pub const KEY_SHOW_EXTENSIONS: &str = "files.show_extensions";
pub const KEY_SORT: &str = "files.sort";
pub const KEY_VIEW: &str = "files.view";
pub const KEY_ICON_SIZE: &str = "files.icon_size";

/// What an extension says a file is, for its tile.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Kind {
    Package,
    Picture,
    Archive,
    Music,
    Text,
    Other,
}

pub fn kind(name: &str) -> Kind {
    let ext = match name.rfind('.') {
        Some(i) if i > 0 => &name[i + 1..],
        _ => return Kind::Other,
    };
    let is = |list: &[&str]| list.iter().any(|e| e.eq_ignore_ascii_case(ext));
    if is(&["c3pkg"]) {
        Kind::Package
    } else if is(&["png", "jpg", "jpeg", "gif", "bmp", "webp"]) {
        Kind::Picture
    } else if is(&["zip", "tar", "gz", "tgz"]) {
        Kind::Archive
    } else if is(&["mp3", "wav", "ogg", "flac", "m4a", "opus"]) {
        Kind::Music
    } else if is(&["txt", "md", "conf", "cfg", "ini", "log", "sh", "c", "h", "rs", "py", "json", "toml", "csv", "xml", "html", "css", "js", "mk"]) {
        Kind::Text
    } else {
        Kind::Other
    }
}

/// The extensions that may be left out of a name. Any other ending after a dot is part of the name.
const KNOWN_EXTENSIONS: [&str; 39] = [
    "txt", "md", "conf", "cfg", "ini", "log", "sh", "c", "h", "rs", "py", "json", "toml", "csv", "xml", "html", "css",
    "js", "mk", "c3pkg", "png", "jpg", "jpeg", "gif", "bmp", "webp", "pdf", "zip", "tar", "gz", "tgz", "mp3", "wav", "ogg", "mp4",
    "flac", "m4a", "opus", "webm",
];

/// The name a new item gets: "New folder", then "New folder (2)", ... before the extension.
pub fn numbered_name(stem: &str, ext: &str, n: u32) -> String {
    if n < 2 {
        format!("{}{}", stem, ext)
    } else {
        format!("{} ({}){}", stem, n, ext)
    }
}

/// `path` as seen from the folder `dir` ("a/b"), or `None` when it is not below it.
pub fn below<'a>(dir: &str, path: &'a str) -> Option<&'a str> {
    let rest = path.strip_prefix(dir.trim_end_matches('/'))?.strip_prefix('/')?;
    Some(rest).filter(|r| !r.is_empty())
}

/// The path that `path` has after `from` was moved to `to`, or `None` when the move did not take it along.
pub fn moved_path(path: &str, from: &str, to: &str) -> Option<String> {
    let rest = path.strip_prefix(from)?;
    (rest.is_empty() || rest.starts_with('/')).then(|| format!("{}{}", to, rest))
}

/// Folders that a search does not enter (their names can still be found): the virtual file systems, the
/// drives mounted at `mounts`, and the Trashes, which are searched only when they are open.
pub fn search_skips<'a>(folder: &str, home: &str, mounts: impl IntoIterator<Item = &'a str>) -> bool {
    let name = &folder[folder.rfind('/').map_or(0, |i| i + 1)..];
    folder == "/proc"
        || folder == "/dev"
        || name == ".Trash"
        || name.starts_with(".Trash-")
        || (name == ".trash" && below(home, folder) == Some(".trash"))
        || mounts.into_iter().any(|m| m == folder)
}

/// What a tab of the folder at `dir` is called: "Home", "System" for the root, else the folder's name (of a
/// drive's top folder that is the drive's).
pub fn tab_title<'a>(dir: &'a str, home: &str) -> &'a str {
    if dir == home {
        "Home"
    } else if dir == "/" {
        "System"
    } else {
        &dir[dir.rfind('/').map_or(0, |i| i + 1)..]
    }
}

/// A name that begins with a dot is hidden.
pub fn is_hidden(name: &str) -> bool {
    name.starts_with('.')
}

/// The name as the list shows it. With extensions off, only the last known one is left out; folders and
/// hidden files keep their whole name.
pub fn display_name(name: &str, is_dir: bool, show_extensions: bool) -> &str {
    if show_extensions || is_dir || is_hidden(name) {
        return name;
    }
    match name.rfind('.') {
        Some(i) if KNOWN_EXTENSIONS.iter().any(|e| e.eq_ignore_ascii_case(&name[i + 1..])) => &name[..i],
        _ => name,
    }
}

/// (column, descending) as one number, for the settings.
pub fn sort_to_setting(sort: (usize, bool)) -> i32 {
    (sort.0 * 2) as i32 + sort.1 as i32
}

/// The sort order of a saved number; anything out of range is the default, the first column ascending.
pub fn sort_from_setting(v: i32, columns: usize) -> (usize, bool) {
    if v < 0 || v as usize >= columns * 2 {
        return (0, false);
    }
    (v as usize / 2, v % 2 == 1)
}

/// Is `name` acceptable as a new file or folder name in `dir`? The error is a message for the user. The limits
/// are the file system's, in bytes and with the terminating zero (`fs::NAME_MAX`, `fs::PATH_MAX`).
pub fn check_name(dir: &str, name: &str, name_max: usize, path_max: usize) -> Result<(), String> {
    if name.trim().is_empty() {
        return Err(String::from("The name is empty"));
    }
    if name == "." || name == ".." {
        return Err(String::from("\".\" and \"..\" cannot be used as a name"));
    }
    if name.contains('/') || name.chars().any(|c| c.is_control()) {
        return Err(String::from("A name cannot contain \"/\" or control characters"));
    }
    if name.len() >= name_max {
        return Err(format!("The name is too long (at most {} bytes)", name_max - 1));
    }
    if dir.trim_end_matches('/').len() + 1 + name.len() >= path_max {
        return Err(format!("The path is too long (at most {} bytes)", path_max - 1));
    }
    Ok(())
}

/// A name as it is drawn: a file name is untrusted, and a control character in it is shown as "?".
pub fn drawn(name: &str) -> String {
    name.chars().map(|c| if c.is_control() { '?' } else { c }).collect()
}

/// The folders of a home folder that are shown with an icon of their own.
const SPECIAL_FOLDERS: [&str; 5] = ["Documents", "Downloads", "Music", "Pictures", "Videos"];

/// Which of those `path` is: the one directly inside `home`, by the whole path, never by the name alone. None
/// for a user without a home folder (`home` empty or "/").
pub fn home_folder(path: &str, home: &str) -> Option<&'static str> {
    let home = home.trim_end_matches('/');
    let name = path.strip_prefix(home)?.strip_prefix('/')?;
    if home.is_empty() {
        return None;
    }
    SPECIAL_FOLDERS.into_iter().find(|&f| f == name)
}
