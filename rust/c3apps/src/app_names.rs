//! The names the system's own apps are shown under, by the name of their command. The list and the order of
//! the start menu (`start_apps` in gui/compositor.c) are the same: keep them so. An installed app is never
//! given one of these names.

pub const SYSTEM_APPS: [(&str, &str); 12] = [
    ("explorer", "Files"),
    ("terminal", "Terminal"),
    ("editor", "Editor"),
    ("photos", "Photos"),
    ("taskmgr", "Task Manager"),
    ("keyapp", "KeyApp"),
    ("music", "Music"),
    ("prefs", "System Settings"),
    ("software", "Software"),
    ("video", "Video"),
    ("notes", "Notes"),
    ("stickynotes", "Sticky Notes"),
];

pub fn system_name(command: &str) -> Option<&'static str> {
    SYSTEM_APPS.iter().find(|a| a.0 == command).map(|a| a.1)
}
