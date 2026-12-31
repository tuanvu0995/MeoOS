//! Shortcut files: a small text file that names one app, or one file or folder. It never holds a command
//! line, so opening a shortcut from an untrusted source can only do what a double click on its target does.

use alloc::string::String;

/// Ending of a shortcut's file name. Not shown to the user (`display_name`).
pub const EXT: &str = ".shortcut";
/// Largest shortcut file that is read, in bytes. The longest path with the other lines is shorter.
pub const FILE_MAX: usize = 1200;
/// Longest app id, in bytes (the rule of the program loader).
pub const APP_ID_MAX: usize = 31;
/// Longest target path, in bytes.
pub const PATH_MAX: usize = 1023;
/// First line of every shortcut file; the number is the version of the format.
const MAGIC: &str = "shortcut 1";

/// What a shortcut opens.
#[derive(Clone, Debug, PartialEq)]
pub enum Target {
    /// An installed app, by its id.
    App(String),
    /// A file or folder, by its absolute path.
    Path(String),
}

/// Is this file name a shortcut?
pub fn is_shortcut(name: &str) -> bool {
    name.len() > EXT.len() && name.ends_with(EXT)
}

/// The name shown for a file on the desktop: a shortcut without its ending, any other name as it is.
pub fn display_name(name: &str) -> &str {
    if is_shortcut(name) {
        &name[..name.len() - EXT.len()]
    } else {
        name
    }
}

/// Read a shortcut file. `None` when it is not a valid one: too long, not UTF-8, another version, no target,
/// more than one target, or a target that is not a valid app id or path. Lines with other keys are skipped.
pub fn parse(data: &[u8]) -> Option<Target> {
    if data.len() > FILE_MAX {
        return None;
    }
    let mut lines = core::str::from_utf8(data).ok()?.lines();
    if lines.next()? != MAGIC {
        return None;
    }
    let mut target = None;
    for line in lines {
        let Some((key, value)) = line.split_once('=') else { continue };
        let found = match key {
            "app" => Target::App(String::from(current_id(value))),
            "path" => Target::Path(String::from(value)),
            _ => continue,
        };
        if target.is_some() || !valid(&found) {
            return None;
        }
        target = Some(found);
    }
    target
}

/// TextEdit became the Editor. A shortcut made before then still names the old id, which no other app may
/// take (kernel/pkg_format.c); it is read as the new one and the file is left as it is.
fn current_id(id: &str) -> &str {
    if id == "textedit" {
        "editor"
    } else {
        id
    }
}

/// The content of a shortcut file. `None` when the target is not valid.
pub fn write(target: &Target) -> Option<String> {
    if !valid(target) {
        return None;
    }
    let (key, value) = match target {
        Target::App(id) => ("app", id),
        Target::Path(path) => ("path", path),
    };
    Some(alloc::format!("{MAGIC}\n{key}={value}\n"))
}

fn valid(target: &Target) -> bool {
    match target {
        Target::App(id) => {
            (1..=APP_ID_MAX).contains(&id.len())
                && id.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-')
        }
        Target::Path(p) => {
            p.len() <= PATH_MAX
                && p.starts_with('/')
                && !p.chars().any(char::is_control)
                && !p.split('/').any(|part| part == "." || part == "..")
        }
    }
}
