//! The Info window: what the system knows of a file or folder, or of several together. A program of its own
//! (`fileinfo <path>...`); `open` starts it, which Files does and a desktop can do with the same call.
//! Only what the system really keeps is shown. A picture adds its size in pixels and what its file says
//! about itself (when it was taken, with what and where), read by the picture helper, never by this program.

use crate::assoc;
use crate::fileinfo::{self, Count, Listed};
use crate::files_rules::{kind, Kind};
use crate::previews::Previews;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::sandbox;
use meokit::settings;
use meokit::sys::{self, LineError};
use meokit::ui::{self, Icon, Ui, CHOICE_ROW_H, GROUP_PAD_Y, HEADER_H, VALUE_ROW_H};

const PROGRAM: &str = "fileinfo";
const WINDOW_W: i32 = 320;
/// Longest a frame counts before it draws again.
const COUNT_SLICE_MS: u32 = 50;

/// Open the Info window of these paths.
pub fn open(paths: &[&str]) -> Result<(), Option<LineError>> {
    sys::launch_args(PROGRAM, paths)
}

/// One item with its details.
struct Single {
    path: String,
    meta: fs::Metadata,
    owner: String,
    owner_access: usize,
    others_access: usize,
    system: bool,
    /// The user may change who can read and write it (their own file, or root).
    editable: bool,
    apps: Vec<&'static assoc::App>,
    app: usize,
}

struct Info {
    title: String,
    kind: String,
    icon: Icon,
    location: String,
    single: Option<Single>,
    count: Count,
    any_folder: bool,
    error: String,
    previews: Previews,
    /// When the content of the one item last changed; empty when not known or for several.
    modified: String,
    /// The size of a picture, "1200 x 800", once the helper has told.
    pixels: String,
    /// What a picture says about itself, once the helper has told: (label, value).
    picture: Vec<(&'static str, String)>,
}

fn load(paths: &[String]) -> Result<Info, String> {
    let mut count = Count::default();
    let (mut files, mut folders) = (0u64, 0u64);
    let mut first = None;
    for p in paths {
        let meta = fs::metadata(p).map_err(|e| format!("Cannot read {}: {}", fs::file_name(p), e.message()))?;
        if meta.is_dir {
            folders += 1;
            count.folder(p.clone());
        } else {
            files += 1;
            count.file(meta.size as u64);
        }
        first.get_or_insert((p.clone(), meta));
    }
    let (path, meta) = first.ok_or_else(|| String::from("Nothing to show"))?;
    let location = fs::parent(&path);
    if paths.len() > 1 {
        let s = |n: u64, word: &str| format!("{} {}{}", n, word, if n == 1 { "" } else { "s" });
        return Ok(Info {
            title: format!("{} items", paths.len()),
            kind: format!("{}, {}", s(files, "file"), s(folders, "folder")),
            icon: Icon::GridView,
            location,
            single: None,
            count,
            // several items: their total size and where they are, nothing else
            any_folder: false,
            error: String::new(),
            previews: Previews::new(),
            modified: String::new(),
            pixels: String::new(),
            picture: Vec::new(),
        });
    }
    let name = String::from(fs::file_name(&path));
    let system = fileinfo::is_system(&path);
    let passwd = fs::read_to_string("/etc/passwd").unwrap_or_default();
    let apps = if meta.is_dir { Vec::new() } else { assoc::apps_for(&name) };
    let app = assoc::app_for(&name).and_then(|a| apps.iter().position(|b| b.program == a.program)).unwrap_or(0);
    // a folder's own entry is not part of its contents
    let count = if meta.is_dir {
        let mut c = Count::default();
        c.folder(path.clone());
        c
    } else {
        count
    };
    let modified = fs::followed_modified(&path)
        .ok()
        .and_then(|(seconds, _)| u32::try_from(seconds).ok())
        .and_then(settings::time_text_of)
        .and_then(|text| fileinfo::short_time(&text))
        .unwrap_or_default();
    Ok(Info {
        modified,
        pixels: String::new(),
        kind: fileinfo::kind_name(&name, meta.is_dir, system),
        icon: if meta.is_dir { crate::folder::folder_icon(&path, &sandbox::home_dir()) } else { crate::folder::icon_of(&name, false) },
        title: name,
        location,
        single: Some(Single {
            owner: fileinfo::user_name(&passwd, meta.uid),
            owner_access: fileinfo::access_of(meta.mode >> 6),
            others_access: fileinfo::access_of(meta.mode),
            system,
            editable: !system && (sys::uid() == 0 || sys::uid() == meta.uid as u32),
            apps,
            app,
            path,
            meta,
        }),
        count,
        any_folder: meta.is_dir,
        error: String::new(),
        previews: Previews::new(),
        picture: Vec::new(),
    })
}

/// The height of the window's content.
fn height(info: &Info) -> i32 {
    let group = |rows: i32| 1 + 2 * GROUP_PAD_Y + rows;
    let optional = [&info.pixels, &info.modified].iter().filter(|v| !v.is_empty()).count() as i32;
    let values = if info.any_folder { 3 } else { 2 } + optional;
    let mut h = HEADER_H + group(values * VALUE_ROW_H);
    if !info.picture.is_empty() {
        h += group(info.picture.len() as i32 * VALUE_ROW_H);
    }
    if let Some(s) = &info.single {
        if !s.apps.is_empty() {
            h += group(CHOICE_ROW_H);
        }
        let rows = if s.system {
            2 * VALUE_ROW_H
        } else if s.editable {
            VALUE_ROW_H + 2 * CHOICE_ROW_H
        } else {
            3 * VALUE_ROW_H
        };
        h += group(rows);
    }
    h
}

fn list(dir: &str) -> Option<Vec<Listed>> {
    let entries = fs::read_dir(dir).ok()?;
    Some(entries.into_iter().map(|e| Listed { name: e.name, is_dir: e.is_dir, size: e.size as u64 }).collect())
}

/// Ask the picture helper about the one file shown, and make room for what it says when the answer is there.
fn ask_picture(info: &mut Info, ui: &mut Ui) {
    let Some(single) = info.single.as_ref().filter(|s| !s.meta.is_dir && kind(&info.title) == Kind::Picture) else { return };
    info.previews.begin(&info.location, 0);
    let told = info.previews.details(&info.title, single.meta.size as u64).map(|d| {
        let exposure = d.exposure_line();
        let pixels = if d.width > 0 && d.height > 0 { format!("{} x {}", d.width, d.height) } else { String::new() };
        let rows = fileinfo::picture_rows([
            ("Taken", d.taken.as_str()),
            ("Camera", d.camera.as_str()),
            ("Lens", d.lens.as_str()),
            ("Exposure", exposure.as_str()),
            ("Focal", d.focal.as_str()),
            ("Position", d.position.as_str()),
        ]);
        (pixels, rows)
    });
    if let Some((pixels, rows)) = told.filter(|(p, r)| *p != info.pixels || *r != info.picture) {
        (info.pixels, info.picture) = (pixels, rows);
        ui.resize_window(WINDOW_W, height(info));
        ui.request_frame();
    }
}

fn draw(info: &mut Info, ui: &mut Ui) {
    ask_picture(info, ui);
    let start = sys::now_ms();
    while !info.count.done() && sys::now_ms().wrapping_sub(start) < COUNT_SLICE_MS {
        info.count.step(list);
    }
    if !info.count.done() {
        ui.request_frame(); // the numbers grow while it counts; closing the window ends it
    }
    ui.edge_to_edge();
    // a picture shows itself in the head, through the helper that the icon view uses
    let size = info.single.as_ref().filter(|s| !s.meta.is_dir && kind(&info.title) == Kind::Picture).map(|s| s.meta.size as u64);
    let (previews, title) = (&mut info.previews, &info.title);
    ui.property_header_with(info.icon, title, &info.kind, |surf, tile, under| {
        size.is_some_and(|size| previews.draw(surf, title, size, tile, under))
    });
    info.previews.work(ui);

    ui.property_group();
    // one file also shows the exact number of bytes; a folder or several items only the short form
    let bytes = info.count.bytes;
    let exact = !info.any_folder && info.single.is_some();
    let size = if exact || bytes < 1024 { fileinfo::size_text(bytes, meokit::size::short) } else { meokit::size::short(bytes) };
    ui.property_row("Size", &size);
    if info.any_folder {
        ui.property_row("Contains", &info.count.contents());
    }
    if !info.pixels.is_empty() {
        ui.property_row("Pixels", &info.pixels);
    }
    ui.property_row("Location", &info.location);
    if !info.modified.is_empty() {
        ui.property_row("Modified", &info.modified);
    }
    ui.property_group_end();

    if !info.picture.is_empty() {
        ui.property_group();
        for (label, value) in &info.picture {
            ui.property_row(label, value);
        }
        ui.property_group_end();
    }

    let single = match info.single.as_mut() {
        Some(s) => s,
        None => return,
    };
    if !single.apps.is_empty() {
        ui.property_group();
        let ext = assoc::extension(&info.title);
        let label = if ext.is_empty() { String::from("Open with") } else { format!("Open .{} with", ext) };
        let names: Vec<&str> = single.apps.iter().map(|a| a.name).collect();
        if ui.property_choice(&label, &names, &mut single.app) {
            if !assoc::set_app(&info.title, single.apps[single.app]) {
                info.error = String::from("No permission to change the default app");
            }
        }
        ui.property_group_end();
    }

    ui.property_group();
    ui.property_row("Owner", &single.owner);
    if single.system {
        ui.property_row("Access", fileinfo::ACCESS[single.others_access]);
    } else if single.meta.is_link {
        // a change of access would change what the link leads to, from the link's own bits: offer none
        ui.property_row("Link to", &fs::read_link(&single.path).unwrap_or_default());
    } else if !single.editable {
        ui.property_row("Owner can", fileinfo::ACCESS[single.owner_access]);
        ui.property_row("Others can", fileinfo::ACCESS[single.others_access]);
    } else {
        let is_dir = single.meta.is_dir;
        let mut change = None;
        if ui.property_choice("Owner can", &fileinfo::ACCESS, &mut single.owner_access) {
            change = Some((false, single.owner_access));
        }
        if ui.property_choice("Others can", &fileinfo::ACCESS, &mut single.others_access) {
            change = Some((true, single.others_access));
        }
        if let Some((others, choice)) = change {
            let mode = fileinfo::with_access(single.meta.mode, others, choice, is_dir);
            match fs::set_mode(&single.path, mode) {
                Ok(()) => single.meta.mode = mode,
                Err(e) => info.error = e.explain("change", &single.path),
            }
            // show what the file really has
            single.owner_access = fileinfo::access_of(single.meta.mode >> 6);
            single.others_access = fileinfo::access_of(single.meta.mode);
        }
    }
    ui.property_group_end();
    if !info.error.is_empty() {
        let error = info.error.clone();
        if ui.dialog("Info", &error, &["OK"]).is_some() {
            info.error.clear();
        }
    }
}

pub fn main(args: Vec<String>) {
    match load(args.get(1..).unwrap_or(&[])) {
        Ok(mut info) => {
            let (title, h) = (info.title.clone(), height(&info));
            ui::run_fixed(&title, WINDOW_W, h, |ui: &mut Ui| draw(&mut info, ui));
        }
        Err(message) => {
            ui::run_fixed("Info", WINDOW_W, HEADER_H + VALUE_ROW_H, |ui: &mut Ui| ui.label(&message));
        }
    }
}
