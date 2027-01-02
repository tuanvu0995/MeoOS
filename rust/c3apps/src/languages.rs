//! The installed languages (docs/apps/languages.md): each is a data package at /data/languages/lang-<name>/ with one
//! file, language.conf. The files are not trusted; one that cannot be used is left out, and its text is plain.

use alloc::format;
use alloc::rc::Rc;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::highlight::{lang, Language};

const FOLDER: &str = "/data/languages";
/// The most languages read.
const MAX: usize = 64;

/// The languages installed now, by name.
pub fn installed() -> Vec<Rc<Language>> {
    let mut list = Vec::new();
    for entry in fs::read_dir(FOLDER).unwrap_or_default() {
        if !entry.is_dir || !entry.name.starts_with("lang-") {
            continue;
        }
        let path = fs::join(&fs::join(FOLDER, &entry.name), "language.conf");
        // one byte more than is taken, so that a larger file is refused and not cut
        let language = fs::read_max(&path, lang::FILE_MAX + 1).ok().and_then(|bytes| Language::parse(&bytes));
        list.extend(language.map(Rc::new));
        if list.len() == MAX {
            break;
        }
    }
    list.sort_by(|a, b| a.name.cmp(&b.name));
    list
}

/// The language for a file of this name: a whole name counts before an ending.
pub fn for_file(list: &[Rc<Language>], name: &str) -> Option<Rc<Language>> {
    list.iter().find(|l| l.is_file(name)).or_else(|| list.iter().find(|l| l.has_ending(name))).cloned()
}

/// What the status bar calls a text of `language`.
pub fn shown_name(language: Option<&Language>) -> String {
    language.map_or_else(|| String::from("Plain text"), |l| format!("{}", l.name))
}
