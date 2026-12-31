//! Which apps open a file and with what command, as pure rules (host test: tools/test_assoc.rs). The settings
//! and the look for installed programs are in assoc.rs.

use crate::files_rules::{kind, Kind};
use alloc::string::String;
use alloc::vec::Vec;

/// An app that can open files.
#[derive(Debug, PartialEq)]
pub struct App {
    /// The program, as it is launched.
    pub program: &'static str,
    pub name: &'static str,
    /// The word a double click gives the program before the path, when opening is not just showing.
    double_click: Option<&'static str>,
}

const fn app(program: &'static str, name: &'static str, double_click: Option<&'static str>) -> App {
    App { program, name, double_click }
}

pub const EDITOR: App = app("editor", "Editor", None);
pub const VIDEO: App = app("video", "Video", None);
pub const PHOTOS: App = app("photos", "Photos", None);
pub const ARCHIVER: App = app("archiver", "Archiver", Some("extract"));
pub const SOFTWARE: App = app("software", "Software", None);
pub const PDF: App = app("pdf", "PDF", None);
pub const MUSIC: App = app("music", "Music", None);
pub const CONTACTS: App = app("contacts", "Contacts", None);

/// The table: by extension, whatever the kind of the file. A type that stands here or has a kind of its own
/// is not text, and never opens in Editor, also while its app is not installed.
const BY_EXTENSION: [(&[&str], &App); 7] = [
    (&["pdf"], &PDF),
    (&["webm", "mkv", "mp4", "mov", "m4v"], &VIDEO),
    (&["jpg", "jpeg", "png", "bmp", "gif"], &PHOTOS),
    (&["zip", "tar", "gz", "tgz"], &ARCHIVER),
    (&["c3pkg"], &SOFTWARE),
    (&["mp3", "flac", "ogg", "opus", "wav", "m4a", "aac"], &MUSIC),
    (&["vcf"], &CONTACTS),
];

/// Types without a kind of their own that are not text either: documents and pictures. A picture never opens as
/// text, also one that no app here shows (an SVG file is a picture, although it is written as text).
const NOT_TEXT: [&str; 8] = ["pdf", "avif", "heic", "ico", "qoi", "svg", "tif", "tiff"];

/// The extension of a file name, in lower case; empty when it has none.
pub fn extension(name: &str) -> String {
    match name.rfind('.') {
        Some(i) if i > 0 => name[i + 1..].chars().flat_map(|c| c.to_lowercase()).collect(),
        _ => String::new(),
    }
}

/// The apps that can open `name`, the usual one first, of those `installed` says are there. Empty: nothing on
/// the system shows such a file.
pub fn apps_for(name: &str, installed: impl Fn(&str) -> bool) -> Vec<&'static App> {
    let ext = extension(name);
    let listed = BY_EXTENSION.iter().find(|(list, _)| list.contains(&ext.as_str())).map(|&(_, app)| app);
    let app = match listed {
        Some(app) => Some(app),
        None => match kind(name) {
            Kind::Text | Kind::Other if !NOT_TEXT.contains(&ext.as_str()) => Some(&EDITOR),
            _ => None,
        },
    };
    app.into_iter().filter(|a| installed(a.program)).collect()
}

/// The app that opens `name`: the user's choice for its extension (`chosen`, a program) when that app can open
/// it, else the usual one.
pub fn app_for(name: &str, chosen: Option<&str>, installed: impl Fn(&str) -> bool) -> Option<&'static App> {
    let apps = apps_for(name, installed);
    apps.iter().find(|a| Some(a.program) == chosen).or_else(|| apps.first()).copied()
}

/// The apps that open every one of `names`, for "Open with": the one a double click on the first would start
/// comes first, the others by name.
pub fn common_apps(names: &[&str], chosen: impl Fn(&str) -> Option<String>, installed: impl Fn(&str) -> bool) -> Vec<&'static App> {
    let Some((first, rest)) = names.split_first() else { return Vec::new() };
    let mut apps = apps_for(first, &installed);
    for name in rest {
        let other = apps_for(name, &installed);
        apps.retain(|a| other.contains(a));
    }
    let usual = app_for(first, chosen(first).as_deref(), &installed);
    apps.sort_by_key(|&a| (Some(a) != usual, a.name));
    apps
}

/// The arguments that open `path` with `app`: `double_clicked` asks for what the app does then, otherwise the
/// app just shows the file.
pub fn open_args<'a>(app: &App, path: &'a str, double_clicked: bool) -> Vec<&'a str> {
    match app.double_click.filter(|_| double_clicked) {
        Some(word) => alloc::vec![word, path],
        None => alloc::vec![path],
    }
}

/// The arguments that have the Archiver pack `paths` into one file.
pub fn compress_args(paths: &[String]) -> Vec<&str> {
    core::iter::once("compress").chain(paths.iter().map(|p| p.as_str())).collect()
}
