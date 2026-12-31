//! Which app opens which file: one table for double click, "Open with" and the Info window. The user's choice
//! for an extension is the setting `open.<extension>`.

use crate::assoc_rules::{self, EDITOR};
pub use crate::assoc_rules::{compress_args, extension, open_args, App, ARCHIVER};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::settings;
use meokit::sys;

/// What "New" can make: the menu's label, the name a new one gets and its extension (none: a folder).
pub const NEW_TYPES: [(&str, &str, &str); 3] = [("Folder", "New folder", ""), ("Text file", "New text file", ".txt"), ("Markdown file", "New markdown file", ".md")];

/// Is the program there to be launched?
pub fn installed(program: &str) -> bool {
    sys::app_exists(program)
}

/// The installed apps that can open `name`, the usual one first.
pub fn apps_for(name: &str) -> Vec<&'static App> {
    assoc_rules::apps_for(name, installed)
}

/// The app that opens `name`: the user's choice for its extension, else the usual one.
pub fn app_for(name: &str) -> Option<&'static App> {
    assoc_rules::app_for(name, settings::get_string(&key(name)).as_deref(), installed)
}

/// Open the file at `path` as a double click does (Files, the desktop): start the app for it. The error is the
/// message to show the user.
pub fn open_file(path: &str) -> Result<&'static App, String> {
    let name = fs::file_name(path);
    let app = app_for(name).ok_or_else(|| format!("No app opens {}", name))?;
    // the name comes from outside: it is passed as one argument, never as part of a command
    launched(sys::launch_args(app.program, &open_args(app, path, true)), name, app).map(|()| app)
}

/// The installed apps that open every one of the files `names` ([`assoc_rules::common_apps`]).
pub fn common_apps(names: &[&str]) -> Vec<&'static App> {
    assoc_rules::common_apps(names, |name| settings::get_string(&key(name)), installed)
}

/// Show the files at `paths` with `app`, as "Open with" does: the choice of the usual app stays as it is.
pub fn open_with(app: &App, paths: &[String]) -> Result<(), String> {
    let refs: Vec<&str> = paths.iter().map(|p| p.as_str()).collect();
    let Some(&first) = refs.first() else { return Ok(()) };
    // the Editor has a tab for each file and takes them together; other apps take one a launch
    if *app == EDITOR {
        return launched(sys::launch_args(app.program, &refs), fs::file_name(first), app);
    }
    refs.iter().try_for_each(|&path| launched(sys::launch_args(app.program, &open_args(app, path, false)), fs::file_name(path), app))
}

fn launched(result: Result<(), Option<sys::LineError>>, name: &str, app: &App) -> Result<(), String> {
    match result {
        Ok(()) => Ok(()),
        Err(Some(sys::LineError::TooLong)) => Err(format!("Cannot open {}: its path is too long to pass to {}", name, app.name)),
        Err(Some(_)) => Err(format!("Cannot open {}: its name cannot be passed to {}", name, app.name)),
        Err(None) => Err(format!("Cannot open {}: {} could not be started", name, app.name)),
    }
}

/// Use `app` from now on for every file with the extension of `name`.
pub fn set_app(name: &str, app: &App) -> bool {
    settings::set_string(&key(name), app.program)
}

fn key(name: &str) -> String {
    format!("open.{}", extension(name))
}

/// Is `name` a file the Archiver extracts?
pub fn is_archive(name: &str) -> bool {
    apps_for(name).first().is_some_and(|app| app.program == ARCHIVER.program)
}
