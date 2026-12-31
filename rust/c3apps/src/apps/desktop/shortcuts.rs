//! Shortcuts on the desktop: reading them, opening what they name, making them and drawing an app's own icon.
//! The file format is `crate::desktop::shortcut`. A target only ever reaches a program as a separate argument.

use super::actions::{self, free_name};
use super::dialogs::Ask;
use super::items::{Item, Kind};
use super::Desk;
use crate::app_names;
use crate::desktop::shortcut::{self, Target};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::sandbox::{self, AppInfo};
use meokit::fs;

/// The target of the file `name` in `dir`; `None` when it is not a shortcut or not a valid one.
pub fn read(dir: &str, name: &str) -> Option<Target> {
    if !shortcut::is_shortcut(name) {
        return None;
    }
    shortcut::parse(&fs::read_limited(&fs::join(dir, name), shortcut::FILE_MAX + 1).ok()?)
}

/// The apps a shortcut can name, each under the name the user knows it by and in that order: the system's
/// apps of the start menu, and what is installed besides.
pub fn apps() -> Vec<AppInfo> {
    let mut apps: Vec<AppInfo> = sandbox::apps()
        .into_iter()
        .filter(|a| a.installed)
        .filter_map(|mut a| {
            if a.system {
                a.name = String::from(app_names::system_name(&a.cmd)?);
            }
            Some(a)
        })
        .collect();
    apps.sort_by(|a, b| fs::lower(&a.name).cmp(&fs::lower(&b.name)));
    apps
}

/// Open what a shortcut names. An app that is gone, or a file that is, offers to remove the shortcut.
pub fn open(d: &mut Desk, item: &Item, target: &Target) {
    let gone = |d: &mut Desk, original: &str| {
        d.ask = Some(Ask::Broken { name: item.name.clone(), original: String::from(original) });
    };
    match target {
        Target::App(id) => match apps().into_iter().find(|a| a.id == *id) {
            Some(app) => actions::start(d, &app.cmd, None),
            None => gone(d, id),
        },
        Target::Path(path) => match fs::metadata(path) {
            Ok(m) if m.is_dir => actions::start(d, "explorer", Some(path)),
            Ok(_) => actions::open_file(d, path),
            Err(_) => gone(d, fs::file_name(path)),
        },
    }
}

/// Show the folder a shortcut's target is in.
pub fn show_original(d: &mut Desk, shown: usize) {
    if let Some(Target::Path(path)) = d.item(shown).and_then(|i| i.target.clone()) {
        actions::start(d, "explorer", Some(&fs::parent(&path)));
    }
}

/// Write a shortcut to `target` on the desktop, called `name` or the nearest free name, and select it.
/// `Err` is the message to show.
pub fn create(d: &mut Desk, name: &str, target: &Target) -> Result<(), String> {
    let text = shortcut::write(target).ok_or_else(|| String::from("A shortcut cannot name that"))?;
    let file = format!("{}{}", name, shortcut::EXT);
    crate::files_rules::check_name(&d.dir, &file, fs::NAME_MAX, fs::PATH_MAX)?;
    let file = free_name(&d.dir, &file, &[]);
    // a new file: whatever took the name meanwhile, a link too, is not written through
    fs::File::create_new(&fs::join(&d.dir, &file))
        .and_then(|mut f| f.write_all(text.as_bytes()))
        .map_err(|e| format!("Cannot create {}: {}", name, e.message()))?;
    d.select_new(&file);
    Ok(())
}

/// "Create shortcut" on a file or folder of the desktop.
pub fn create_for(d: &mut Desk, shown: usize) {
    let Some(item) = d.item(shown).filter(|i| i.kind != Kind::Trash && i.target.is_none()).cloned() else { return };
    let target = Target::Path(fs::join(&d.dir, &item.name));
    if let Err(m) = create(d, &item.name, &target) {
        actions::tell(d, m);
    }
}
