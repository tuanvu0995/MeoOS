//! Things done to files from the desktop: open, rename, new, Trash, delete, copy and paste, sort. Every
//! failure is told in a window: nothing fails or is deleted silently.

use super::dialogs::Ask;
use super::items::{Item, Kind};
use super::{shortcuts, Desk, KEY_SORT};
use crate::apps::explorer::{clipboard_files, CLIP_TAG};
use crate::assoc;
use crate::files_rules::check_name;
use crate::desktop::shortcut::EXT;
use crate::desktop as wallpaper;
use crate::pins;
use crate::trash::{self, TrashError};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs::{self, TreeCopy};
use meokit::{settings, sys};
use meokit::ui::Ui;

/// How long a paste works before the window looks at its input again, in milliseconds.
const PASTE_SLICE_MS: u32 = 40;

pub fn tell(d: &mut Desk, what: String) {
    d.ask = Some(Ask::Notice(what));
}

/// A name in `dir` that is not taken yet: "a.txt", then "a (copy).txt", "a (copy 2).txt" ...
/// `taken` lists names that are about to be created there and so are not free either.
pub fn free_name(dir: &str, name: &str, taken: &[String]) -> String {
    let free = |n: &str| !taken.iter().any(|t| t == n) && !fs::exists(&fs::join(dir, n));
    if free(name) {
        return String::from(name);
    }
    let (stem, dot_ext) = name.split_at(name.rfind('.').filter(|&i| i > 0).unwrap_or(name.len()));
    for i in 1..1000 {
        let cand = if i == 1 { format!("{} (copy){}", stem, dot_ext) } else { format!("{} (copy {}){}", stem, i, dot_ext) };
        if free(&cand) {
            return cand;
        }
    }
    format!("{} (copy {}){}", stem, sys::now_ms(), dot_ext)
}

/// Start a program with one argument. The argument is a name from the disk: it is never part of a command.
pub fn start(d: &mut Desk, program: &str, arg: Option<&str>) {
    let args: Vec<&str> = arg.into_iter().collect();
    if sys::launch_args(program, &args).is_err() {
        tell(d, format!("Cannot start {}", program));
    }
}

pub fn open(d: &mut Desk, shown: usize) {
    let Some(item) = d.item(shown).cloned() else { return };
    if let Some(target) = &item.target {
        return shortcuts::open(d, &item, target);
    }
    let path = fs::join(&d.dir, &item.name);
    match item.kind {
        Kind::Trash => {
            let trash = fs::join(&d.home, ".trash");
            let files = fs::join(&trash, "files");
            // there is no trash folder before the first item goes into it
            let _ = fs::create_dir(&trash);
            let _ = fs::create_dir(&files);
            start(d, "explorer", Some(&files));
        }
        Kind::Folder => start(d, "explorer", Some(&path)),
        Kind::File => open_file(d, &path),
    }
}

/// Open a file with the app Files would open it with.
pub fn open_file(d: &mut Desk, path: &str) {
    if let Err(message) = assoc::open_file(path) {
        tell(d, message);
    }
}

pub fn open_terminal(d: &mut Desk) {
    start(d, "terminal", None);
}

pub fn wallpaper_settings(d: &mut Desk) {
    start(d, "prefs", Some("appearance"));
}

pub fn set_as_wallpaper(d: &mut Desk, shown: usize) {
    let Some(item) = d.item(shown) else { return };
    let name = item.name.clone();
    if let Err(e) = wallpaper::set_wallpaper(&fs::join(&d.dir, &name)) {
        tell(d, format!("Cannot use {}: {}", name, e.reason()));
    }
}

#[derive(Clone, Copy)]
pub enum New {
    Folder,
    Text,
    Markdown,
}

/// Make it under a free name and let the user type the one it should have.
pub fn new_item(d: &mut Desk, what: New) {
    let name = match what {
        New::Folder => "New folder",
        New::Text => "untitled.txt",
        New::Markdown => "untitled.md",
    };
    let name = free_name(&d.dir, name, &[]);
    let path = fs::join(&d.dir, &name);
    let made = match what {
        New::Folder => fs::create_dir(&path),
        _ => fs::write(&path, b""),
    };
    match made {
        Ok(()) => {
            d.select_new(&name);
            d.start_rename();
        }
        Err(e) => tell(d, format!("Cannot create {}: {}", name, e.message())),
    }
}

/// The name field of the grid was confirmed.
pub fn rename(d: &mut Desk) {
    let Some((i, mut new)) = d.rename.take() else { return };
    let Some(item) = d.item(i) else { return };
    let old = item.name.clone();
    // a shortcut's ending is not shown, so it is not typed either
    if item.target.is_some() && !new.is_empty() {
        new.push_str(EXT);
    }
    if new == old {
        return;
    }
    if let Err(m) = check_name(&d.dir, &new, fs::NAME_MAX, fs::PATH_MAX) {
        return tell(d, m);
    }
    let to = fs::join(&d.dir, &new);
    if fs::exists(&to) {
        return tell(d, format!("\"{}\" already exists", new));
    }
    match fs::rename(&fs::join(&d.dir, &old), &to) {
        Ok(()) => {
            pins::renamed(&fs::join(&d.dir, &old), &to);
            d.places.rename(&old, &new);
            d.select_new(&new);
        }
        Err(e) => tell(d, format!("Cannot rename {}: {}", old, e.message())),
    }
}

/// The selected files and folders; Trash is not one.
fn selected_files(d: &Desk) -> Vec<Item> {
    d.selected().into_iter().filter(|i| i.kind != Kind::Trash).cloned().collect()
}

pub fn why(e: TrashError) -> &'static str {
    match e {
        TrashError::NotFound => "it is not there",
        TrashError::Denied => "not allowed",
        TrashError::NoSpace => "the disk is full",
        _ => "the system refused it",
    }
}

pub fn to_trash(d: &mut Desk) {
    let names = selected_files(d).into_iter().map(|i| i.name).collect();
    trash_all(d, names);
}

/// One item by its name, selected or not (a shortcut whose original is gone).
pub fn trash_named(d: &mut Desk, name: &str) {
    trash_all(d, alloc::vec![String::from(name)]);
}

fn trash_all(d: &mut Desk, names: Vec<String>) {
    let mut refused = Vec::new();
    let mut failed = None;
    for name in names {
        let path = fs::join(&d.dir, &name);
        match trash::trash(&path) {
            Ok(()) => pins::removed(&path),
            Err(e) if TrashError::can_delete_instead(&e) => refused.push(name),
            Err(e) => failed = Some(format!("Cannot move {} to Trash: {}", name, why(e))),
        }
    }
    d.rescan();
    if let Some(m) = failed {
        tell(d, m);
    } else if !refused.is_empty() {
        d.ask = Some(Ask::Delete(refused));
    }
}

/// Shift+Del: ask before deleting for good.
pub fn ask_delete(d: &mut Desk) {
    let names: Vec<String> = selected_files(d).into_iter().map(|i| i.name).collect();
    if !names.is_empty() {
        d.ask = Some(Ask::Delete(names));
    }
}

/// Delete for good what a dialog was answered for.
pub fn delete(d: &mut Desk, names: &[String]) {
    let mut failed = None;
    for name in names {
        if let Err(e) = fs::remove_all(&fs::join(&d.dir, name)) {
            failed = Some(format!("Cannot delete {}: {}", name, e.message()));
            break;
        }
    }
    d.rescan();
    if let Some(m) = failed {
        tell(d, m);
    }
}

pub fn clip(d: &mut Desk, cut: bool) {
    let names = selected_files(d);
    if names.is_empty() {
        return;
    }
    let mut text = format!("{}\n{}", CLIP_TAG, if cut { "cut" } else { "copy" });
    for item in &names {
        text.push('\n');
        text.push_str(&fs::join(&d.dir, &item.name));
    }
    if !sys::clipboard_set(&text) {
        tell(d, String::from("The clipboard refused the items"));
    }
    d.read_cut();
}

pub fn can_paste() -> bool {
    clipboard_files().is_some()
}

/// A paste that takes longer than one slice.
pub struct Paste {
    copy: TreeCopy,
    /// Originals to remove once their copy is complete (a move that could not be a rename), and their copies.
    remove_after: Vec<(String, String)>,
}

/// Put the clipboard's files on the desktop. Nothing is overwritten: a taken name gets a new one.
pub fn paste(d: &mut Desk) {
    let Some((cut, sources)) = clipboard_files() else { return };
    if d.paste.is_some() {
        return;
    }
    let mut job = Paste { copy: TreeCopy::new(), remove_after: Vec::new() };
    let mut names: Vec<String> = Vec::new();
    for src in &sources {
        let name = fs::file_name(src);
        if d.dir == *src || d.dir.starts_with(&format!("{}/", src)) {
            return tell(d, format!("Cannot paste the folder {} into itself", name));
        }
        if cut && fs::parent(src) == d.dir {
            continue;
        }
        let new = free_name(&d.dir, name, &names);
        if let Err(m) = check_name(&d.dir, &new, fs::NAME_MAX, fs::PATH_MAX) {
            return tell(d, m);
        }
        let dst = fs::join(&d.dir, &new);
        names.push(new);
        if cut && fs::rename(src, &dst).is_ok() {
            pins::renamed(src, &dst);
            continue;
        }
        if let Err(e) = job.copy.add(src, &dst) {
            return tell(d, format!("Cannot paste {}: {}", name, e.message()));
        }
        if cut {
            job.remove_after.push((src.clone(), dst));
        }
    }
    if !job.copy.is_empty() {
        d.paste = Some(job);
    }
    d.rescan();
}

/// Carry a paste on for one slice, with a Cancel button while it lasts.
pub fn carry_on(d: &mut Desk, ui: &mut Ui) {
    let Some(job) = d.paste.as_mut() else { return };
    let started = sys::now_ms();
    let end = loop {
        match job.copy.step() {
            Ok(true) => break Some(None),
            Ok(false) => {}
            Err(e) => break Some(Some(format!("Cannot paste: {}", e.message()))),
        }
        if sys::now_ms().wrapping_sub(started) >= PASTE_SLICE_MS {
            break None;
        }
    };
    let cancelled = end.is_none() && ui.progress_dialog("Pasting", "", job.copy.percent(), "Cancel");
    if end.is_none() && !cancelled {
        ui.request_frame();
        return;
    }
    let Some(job) = d.paste.take() else { return };
    let mut error = end.flatten();
    if cancelled || error.is_some() {
        job.copy.abort(); // the half-written file goes; what was copied completely stays
    } else {
        for (src, dst) in &job.remove_after {
            match fs::remove_all(src) {
                Ok(()) => pins::renamed(src, dst),
                Err(e) => error = Some(format!("Copied, but cannot remove {}: {}", src, e.message())),
            }
        }
    }
    d.rescan();
    if let Some(m) = error {
        tell(d, m);
    }
    ui.request_frame();
}

#[derive(Clone, Copy)]
pub enum Sort {
    Name,
    Type,
    Size,
}

/// Put the icons in order from the top left: Trash, then folders, then files.
pub fn sort(d: &mut Desk, by: Sort) {
    fn ext(n: &str) -> String {
        n.rfind('.').filter(|&i| i > 0).map_or(String::new(), |i| fs::lower(&n[i + 1..]))
    }
    d.items.sort_by(|a, b| {
        let group = |k: Kind| match k {
            Kind::Trash => 0,
            Kind::Folder => 1,
            Kind::File => 2,
        };
        let name = || fs::lower(&a.name).cmp(&fs::lower(&b.name));
        group(a.kind).cmp(&group(b.kind)).then_with(|| match by {
            Sort::Name => name(),
            Sort::Type => ext(&a.name).cmp(&ext(&b.name)).then_with(name),
            Sort::Size => a.size.cmp(&b.size).then_with(name),
        })
    });
    settings::set_int(KEY_SORT, by as i32);
    d.places.forget();
    d.arrange();
    // the next reading of the folder lists by name again; the cells stay where this put them
}
