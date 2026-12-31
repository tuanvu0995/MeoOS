//! What the box lists besides files, and how a result is opened.

use alloc::string::String;
use alloc::vec::Vec;

use c3apps::{apps::prefs, assoc};
use searchcore::{Entry, Hit, Target};
use meokit::{applist, fs, sys};

/// The program of System Settings and of Files.
const SETTINGS: &str = "prefs";
const FILES: &str = "explorer";

/// The fixed entries: the apps of "All apps", then the pages of System Settings.
pub struct Fixed {
    pub entries: Vec<Entry>,
    /// The apps, in the order of the first entries.
    pub apps: Vec<applist::App>,
}

impl Fixed {
    pub fn load() -> Self {
        let apps = applist::all();
        let app = |a: &applist::App| Entry { name: a.name.clone(), words: String::new(), setting: false };
        let page = |name: &str| Entry { name: String::from(name), words: String::new(), setting: true };
        let entries = apps.iter().map(app).chain(prefs::page_names().map(page)).collect();
        Fixed { entries, apps }
    }
}

/// Open what `hit` stands for; `folder_of`: for a file or folder, the folder that holds it. False when it
/// could not be started, and the box then stays.
pub fn open(fixed: &Fixed, hit: &Hit, folder_of: bool) -> bool {
    match &hit.target {
        Target::Entry(i) => match fixed.apps.get(*i) {
            Some(app) => sys::launch(&app.cmd),
            // "prefs network": the first word of a page's name is enough
            None => sys::launch_args(SETTINGS, &[hit.name.split(' ').next().unwrap_or("")]).is_ok(),
        },
        Target::File { path, folder } => {
            if folder_of {
                return sys::launch_args(FILES, &[&fs::parent(path)]).is_ok();
            }
            if *folder {
                return sys::launch_args(FILES, &[path]).is_ok();
            }
            match assoc::app_for(&hit.name) {
                Some(app) => sys::launch_args(app.program, &assoc::open_args(app, path, true)).is_ok(),
                // no app opens it: show where it is
                None => sys::launch_args(FILES, &[&fs::parent(path)]).is_ok(),
            }
        }
    }
}
