//! Software's Available and Repositories tabs (docs/packages/repositories.md): what the added repositories offer, with
//! Install and Update, and the repositories themselves, with Add, Remove and the view of a changed key. The work
//! is pkgcore's (`repo`), in a thread for each request (task.rs), so that this window goes on drawing; what a
//! server sends is read by pkgcore's sandboxed reader, never here. This file is only what is shown.

use crate::codecs;
use crate::task::Task;
use crate::{failed, meter, question_of, write, METER_ROW_H};
use pkgcore::{pkg, repo};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::cell::{Cell, RefCell};
use meokit::appicon;
use meokit::gfx::{font_height, text_width, Font};
use meokit::fs;
use meokit::size;
use meokit::theme::{self, APP_ICON_S, BORDER, BTN_PAD, CTRL_H, HEAD_H, ROW_GAP, STATUS_BAR_H};
use meokit::theme_tokens::{DS_ACTION_ROW_H as ROW_H, DS_DIALOG_PAD as PAD, DS_TITLE_H};
use meokit::ui::{fit_text, Rect, Ui};

/// How often a running request is looked at.
const POLL_MS: u32 = 200;
/// The columns of the repositories, 8 px apart and from the sides: Name, Address (the rest), State, Remove.
const GAP: i32 = 8;
const NAME_W: i32 = 112;
const STATE_W: i32 = 152;
const REMOVE_W: i32 = 72;
/// The columns of what is offered, from the right with the same gaps: the action, Size, Version and Source. The
/// app takes the rest.
const ACTION_W: i32 = 72;
const SIZE_W: i32 = 56;
const VERSION_W: i32 = 56;
const SOURCE_W: i32 = 88;
/// The dot before a state, and from it to the text.
const DOT: i32 = 8;
const DOT_GAP: i32 = 6;
/// The bar that holds "Add...", without its line.
const ADD_BAR_H: i32 = 28;
/// The windows of adding and of a changed key, content height (the design: 360x120, 142 with an error, and 360x212).
const ADD_H: i32 = 120 - DS_TITLE_H - 2 * BORDER;
const CONFIRM_H: i32 = 212 - DS_TITLE_H - 2 * BORDER;
const FIELD_W: i32 = 248;
/// What a further line of the same value adds.
const MORE_H: i32 = 20;
/// The height of the line of a field's error.
const MESSAGE_H: i32 = 18;
/// The middle of the bold first line of the window of adding, and the top of its field.
const ADD_TITLE: i32 = 18;
const FIELD_Y: i32 = 34;
/// The middle of each line of the question about a repository: its title, the warning, Owner, Address, and the two
/// lines of the key.
const LINES: [i32; 6] = [18, 40, 64, 88, 112, 132];
/// The same for a changed key: its title, the line under it, and the two lines of the old and of the new key.
const KEY_LINES: [i32; 6] = [18, 40, 64, 84, 108, 128];

pub(crate) struct Repo {
    pub id: String,
    pub name: String,
    pub address: String,
    pub state: String,
}

/// What `peek` said about an address.
#[derive(Clone)]
struct Found {
    address: String,
    owner: String,
    name: String,
    key: String,
}

/// One app a repository offers.
struct Offer {
    repo: String,
    source: String,
    id: String,
    version: String,
    vcode: u32,
    size: u32,
    /// The app's name as the list gives it; "" if it gives none.
    title: String,
}

/// A repository whose key changed: what View... shows.
struct Changed {
    id: String,
    name: String,
    old: String,
    new: String,
}

/// A key's fingerprint as it is shown: upper-case groups of four, four groups to each of two lines.
fn key_lines(key: &str) -> Vec<String> {
    let groups: Vec<String> = key.to_ascii_uppercase().as_bytes().chunks(4)
        .map(|g| String::from_utf8_lossy(g).into_owned()).collect();
    groups.chunks(4).take(2).map(|line| line.join(" ")).collect()
}

/// How many characters of an address one line holds: it is never shortened, a longer one goes on below.
const ADDRESS_LINE: usize = 34;

/// An address in lines of at most `ADDRESS_LINE` characters, broken as the system's windows break it (gui/admin.c):
/// after the last "/" that fits, else the last "." or "-", else by count.
fn address_lines(address: &str) -> Vec<String> {
    let mut rest: Vec<char> = address.chars().collect();
    let mut lines = Vec::new();
    while rest.len() > ADDRESS_LINE {
        let fits = &rest[1..ADDRESS_LINE];
        let after = |wanted: fn(&char) -> bool| fits.iter().rposition(wanted).map(|i| i + 2);
        let n = after(|&c| c == '/').or_else(|| after(|&c| c == '.' || c == '-')).unwrap_or(ADDRESS_LINE);
        lines.push(rest.drain(..n).collect());
    }
    lines.push(rest.into_iter().collect());
    lines
}

/// One line of a window about a repository: a label at the left, a dim value at the right.
fn value(ui: &mut Ui, mid: i32, label: &str, text: &str) {
    let width = ui.width_available();
    if !label.is_empty() {
        write(ui, PAD, mid, Font::Body, label, theme::fg());
    }
    let shown = fit_text(Font::Body, text, width - 2 * PAD - text_width(Font::Body, "Address") - GAP);
    write(ui, width - PAD - text_width(Font::Body, &shown), mid, Font::Body, &shown, theme::text2());
}

/// The state a repository's row shows, from what fetching its list again says. Nothing is stored.
fn state(r: &repo::Added) -> String {
    let n = repo::stored(&r.id).map_or(0, |l| l.packages().len());
    let apps = if n == 1 { String::from("1 app") } else { format!("{n} apps") };
    match repo::look_at(r) {
        Ok(()) => apps,
        Err(why) => String::from(match why.as_str() {
            "invalid signature" => "Invalid signature",
            repo::KEY_CHANGED => "Key changed",
            repo::NEW_SIGNERS => "New signers",
            "the list has expired" => "Expired",
            "the list is older than one seen before" => "Old list",
            "not a valid repository list" => "Invalid list",
            "the date is not set" => "Date not set",
            _ => "No answer",
        }),
    }
}

/// Every added repository, each with what its server says now; also for `pkg repo list`.
pub(crate) fn rows() -> Vec<Repo> {
    repo::added().into_iter().map(|r| {
        let name = repo::stored(&r.id).map(|l| String::from(l.name())).unwrap_or_default();
        Repo { state: state(&r), id: r.id, name, address: r.url }
    }).collect()
}

/// Why a repository cannot be added, in the few words the field of the window has room for.
fn refusal(address: &str, why: &str) -> &'static str {
    match why {
        "a repository of that name is added already" => "Already added",
        "its name belongs to the system" | "an app of the list has a name of the system" => "Name not allowed",
        "not a valid repository list" | "invalid signature" | "an address is https://... or a folder" => {
            "Not a repository"
        }
        "the list has expired" => "Expired",
        "the date is not set" => "Date not set",
        // a server or a folder that is there, without a list
        w if w.starts_with("the server answered") => "Not a repository",
        _ if address.starts_with('/') && fs::metadata(address).is_ok() => "Not a repository",
        _ => "No answer",
    }
}

fn by_id(id: &str) -> Result<repo::Added, String> {
    repo::added().into_iter().find(|r| r.id == id).ok_or_else(|| String::from("no such repository"))
}

/// The id and name of each added repository, without asking any server.
fn names() -> Vec<(String, String)> {
    repo::added().into_iter()
        .filter_map(|r| repo::stored(&r.id).ok().map(|l| (r.id, String::from(l.name()))))
        .collect()
}

/// The apps (no libraries: they come along with the apps that need them) of every added repository.
fn offers() -> Vec<Offer> {
    let mut out = Vec::new();
    for r in repo::added() {
        let Ok(l) = repo::stored(&r.id) else { continue };
        for p in l.packages().iter().filter(|p| p.abi == 0) {
            out.push(Offer { repo: r.id.clone(), source: String::from(l.name()), id: p.id.clone(),
                             version: p.version.clone(), vcode: p.vcode, size: p.installed, title: p.title.clone() });
        }
    }
    out
}

/// A download and install that runs.
struct Install {
    name: String,
    task: Task<Result<(), String>>,
}

/// What a request answers.
enum Answer {
    Names(Vec<(String, String)>),
    Available(Vec<Offer>),
    List(Vec<Repo>),
    Peek(Result<Found, String>),
    Keys(Result<Changed, String>),
    Done(Result<(), String>),
}

#[derive(PartialEq)]
enum What {
    Names,
    Available,
    List,
    Peek(String),
    Keys,
    Add,
    Remove,
}

#[derive(Default)]
pub struct Repos {
    rows: Vec<Repo>,
    offers: Vec<Offer>,
    offered: bool,
    names: Vec<(String, String)>,
    named: bool,
    /// Goes up when the names have arrived: the list of installed apps shows them.
    pub names_seen: u32,
    install: Option<Install>,
    add_error: Option<(String, String)>,
    changed: Option<Changed>,
    job: Option<(What, Task<Answer>)>,
    listed: bool,
    found: Option<Found>,
    codecs_wanted: bool,
}

impl Repos {
    /// What the Source column says of an app that came from repository `repo`, cut to 11 characters.
    pub fn source(&self, repo: &str) -> String {
        let name = self.names.iter().find(|(id, _)| id == repo).map_or("Removed", |(_, name)| name.as_str());
        name.chars().take(11).collect()
    }

    /// Ask for the names of the repositories, once and after one was added or removed.
    pub fn need_names(&mut self) {
        if !self.named && self.job.is_none() && self.install.is_none() {
            self.named = true;
            self.run(What::Names, |_| Answer::Names(names()));
        }
    }

    /// Another tab was chosen: what one of these shows is asked for again, the lists may have changed.
    pub fn entered(&mut self) {
        self.listed = false;
        self.offered = false;
    }

    /// Was Install pressed for the media codecs? Said once.
    pub fn wants_codecs(&mut self) -> bool {
        core::mem::take(&mut self.codecs_wanted)
    }

    pub fn busy(&self) -> bool {
        self.job.is_some() || self.install.is_some()
    }

    fn run(&mut self, what: What, work: impl FnOnce(&crate::task::Meter<Answer>) -> Answer + Send + 'static) {
        self.job = Task::start(work).map(|task| (what, task));
    }

    /// Read the answer of an ended request, and open the window that follows from it.
    pub fn follow(&mut self, ui: &mut Ui) {
        let Some(answer) = self.job.as_mut().and_then(|(_, task)| task.take()) else { return };
        let Some((what, _)) = self.job.take() else { return };
        match answer {
            Answer::Names(names) => {
                self.names = names;
                self.names_seen += 1;
            }
            Answer::Available(offers) => {
                self.offers = offers;
                // the media codecs are offered beside the repositories' apps; no repository has them
                let state = pkg::codecs();
                if !state.listed.is_empty() && state.installed != state.listed {
                    self.offers.insert(0, Offer {
                        repo: String::new(),
                        source: String::from(codecs::SOURCE),
                        id: String::from(codecs::ID),
                        version: String::from(codecs::shown_version(&state.listed)),
                        vcode: 0,
                        size: state.download as u32,
                        title: String::from(codecs::NAME),
                    });
                }
                self.offered = true;
            }
            Answer::List(rows) => {
                self.rows = rows;
                self.listed = true;
            }
            Answer::Peek(found) => match (found, what) {
                (Ok(found), _) => self.found = Some(found),
                // shown under the field, which opens again
                (Err(why), What::Peek(address)) => self.add_error = Some((address, why)),
                (Err(_), _) => {}
            },
            Answer::Keys(Ok(changed)) => self.changed = Some(changed),
            Answer::Keys(Err(why)) => failed(ui, "look at", "the repository", &why),
            Answer::Done(done) => {
                if let Err(why) = done {
                    failed(ui, if what == What::Add { "add" } else { "remove" }, "the repository", &why);
                }
                self.listed = false;
                self.named = false;
                self.offered = false;
            }
        }
    }

    /// Say how the running install ended. Returns (name, done, total) while it runs.
    fn follow_install(&mut self, ui: &mut Ui) -> Option<(String, u64, u64)> {
        let job = self.install.as_mut()?;
        let Some(result) = job.task.take() else {
            let (done, total) = job.task.progress();
            return Some((job.name.clone(), done, total));
        };
        let name = self.install.take()?.name;
        if let Err(why) = result {
            failed(ui, "install", &name, &why);
        }
        self.offered = false;
        None
    }

    /// Start to download and install an offered app; an administrator is asked before it is installed.
    fn install(&mut self, repo: &str, id: &str, name: &str) {
        let (repo, id) = (String::from(repo), String::from(id));
        let task = Task::start(move |meter| {
            by_id(&repo).and_then(|r| repo::install(&r, &id, &mut |done, total| meter.report(done, total)))
        });
        if let Some(task) = task {
            self.install = Some(Install { name: String::from(name), task });
        }
    }

    /// One frame of the Available tab.
    pub fn available(&mut self, ui: &mut Ui, top: i32) {
        self.follow(ui);
        if !self.offered && !self.busy() {
            self.offered = true;
            self.run(What::Available, |_| Answer::Available(offers()));
        }
        let running = self.follow_install(ui);
        // the meter is for a download; a repository in a folder has none, and the status bar says what goes on
        let download = running.as_ref().filter(|(_, _, total)| *total > 0);
        let (w, h) = (ui.canvas().w, ui.canvas().h);
        let action_x = w - GAP - ACTION_W;
        let size_right = action_x - GAP;
        let version_x = size_right - SIZE_W - GAP - VERSION_W;
        let source_x = version_x - GAP - SOURCE_W;
        let name_x = GAP + APP_ICON_S + GAP;
        let dim = theme::text2();
        let head_y = top + HEAD_H / 2;
        write(ui, GAP, head_y, Font::Body, "App", dim);
        write(ui, source_x, head_y, Font::Body, "Source", dim);
        write(ui, version_x, head_y, Font::Body, "Version", dim);
        write(ui, size_right - text_width(Font::Body, "Size"), head_y, Font::Body, "Size", dim);
        ui.canvas().fill(0, top + HEAD_H, w, BORDER, theme::line());

        let foot = if download.is_some() { BORDER + METER_ROW_H } else { 0 };
        let area = Rect { x: 0, y: top + HEAD_H + BORDER, w, h: (h - top - HEAD_H - BORDER - STATUS_BAR_H - foot).max(0) };
        let first = ui.scroll_rows(area, ROW_H, self.offers.len());
        let installed = pkg::list();
        let busy = self.busy();
        let mut wanted = None;
        ui.spacer(area.y - top);
        for o in self.offers.iter().skip(first).take((area.h / ROW_H) as usize) {
            // Install what is not there; Update what came from this repository and is older; nothing else
            let have = installed.iter().find(|a| a.id == o.id);
            let action = match have {
                None => Some("Install"),
                Some(a) if a.vcode < o.vcode && pkg::source(&o.id).as_deref() == Some(o.repo.as_str()) => Some("Update"),
                Some(_) => None,
            };
            // an installed app by its own name and icon, else what the list calls it, on a letter tile
            let name = match have {
                Some(a) => a.name.clone(),
                None if o.title.is_empty() => o.id.clone(),
                None => o.title.clone(),
            };
            let icon = if o.id == codecs::ID { Some(Vec::from(codecs::ICON)) } else { have.and_then(|a| pkg::icon(&a.id)) };
            ui.row_h(ROW_H, |ui| {
                let row_y = ui.place(0, ROW_H).y;
                let y = row_y + ROW_H / 2;
                appicon::draw(ui.canvas(), GAP, row_y + (ROW_H - APP_ICON_S) / 2, APP_ICON_S, icon.as_deref(), &o.id, &name);
                write(ui, name_x, y, Font::Body, &fit_text(Font::Body, &name, source_x - GAP - name_x), theme::fg());
                write(ui, source_x, y, Font::Body, &fit_text(Font::Body, &o.source, SOURCE_W), dim);
                write(ui, version_x, y, Font::Body, &fit_text(Font::Body, &o.version, VERSION_W), dim);
                let bytes = size::short(o.size.into());
                write(ui, size_right - text_width(Font::Body, &bytes), y, Font::Body, &bytes, theme::fg());
                match action {
                    Some(label) => {
                        ui.spacer(action_x - ROW_GAP);
                        if ui.button_w(label, ACTION_W, true, !busy) {
                            wanted = Some((o.repo.clone(), o.id.clone(), name.clone()));
                        }
                    }
                    // right-aligned where the button would be
                    None => {
                        let x = action_x + ACTION_W - text_width(Font::Small, "Installed");
                        write(ui, x, y, Font::Small, "Installed", dim);
                    }
                }
            });
        }
        match wanted {
            Some((repo, _, _)) if repo.is_empty() => self.codecs_wanted = true,
            Some((repo, id, name)) => self.install(&repo, &id, &name),
            None => {}
        }
        // no count before the first answer: "nothing" would not be true yet
        let asking = self.offers.is_empty() && matches!(self.job, Some((What::Available, _)));
        ui.status_bar(&match (&running, self.offers.len()) {
            (Some((name, _, 0)), _) => format!("Installing {name}..."),
            (_, 0) if asking => String::new(),
            (_, 0) => String::from("Nothing offered: add a repository"),
            (_, 1) => String::from("1 app"),
            (_, n) => format!("{n} apps"),
        });
        if let Some((name, done, total)) = download {
            meter(ui, &format!("Installing {name}"), *done as u32, *total as u32);
        }
        if self.busy() {
            ui.request_frame_in(POLL_MS);
        }
    }

    /// The question about a repository that was looked up: who, where, which key.
    fn confirm(&mut self, ui: &mut Ui, found: Found) {
        let add = Cell::new(false);
        let key = key_lines(&found.key);
        let address = address_lines(&found.address);
        // each line of the address beyond the first moves the key down and makes the window taller
        let more = address.len().saturating_sub(1) as i32 * MORE_H;
        let body = |ui: &mut Ui, _| {
            let room = ui.width_available() - 2 * PAD;
            write(ui, PAD, LINES[0], Font::Bold, &fit_text(Font::Bold, &format!("Add {}?", found.name), room), theme::fg());
            write(ui, PAD, LINES[1], Font::Body, "Not checked by MeoOS. Apps run sandboxed.", theme::text2());
            value(ui, LINES[2], "Owner", &found.owner);
            for (i, line) in address.iter().enumerate() {
                value(ui, LINES[3] + i as i32 * MORE_H, if i == 0 { "Address" } else { "" }, line);
            }
            for (i, line) in key.iter().enumerate() {
                value(ui, LINES[4 + i] + more, if i == 0 { "Key" } else { "" }, line);
            }
        };
        question_of(ui, "Software", CONFIRM_H + more, &["Cancel", "Add"], false, true, body, || add.set(true));
        if add.get() {
            let (address, key) = (found.address, found.key);
            self.run(What::Add, move |_| {
                Answer::Done(repo::look_up(&address).and_then(|new| {
                    if new.listing.fingerprint() != key {
                        return Err(String::from("its key is not the one that was shown"));
                    }
                    repo::add(&new)
                }))
            });
        }
    }

    /// What View... shows of a repository whose key changed. There is no way to accept the new key.
    fn new_key(&mut self, ui: &mut Ui, changed: Changed) {
        let remove = Cell::new(false);
        let (old, new) = (key_lines(&changed.old), key_lines(&changed.new));
        let body = |ui: &mut Ui, _| {
            let room = ui.width_available() - 2 * PAD;
            let title = format!("{} has a new key", changed.name);
            write(ui, PAD, KEY_LINES[0], Font::Bold, &fit_text(Font::Bold, &title, room), theme::fg());
            write(ui, PAD, KEY_LINES[1], Font::Body, "Its installs and updates are stopped.", theme::text2());
            for (label, key, at) in [("Old key", &old, 2), ("New key", &new, 4)] {
                for (i, line) in key.iter().enumerate() {
                    value(ui, KEY_LINES[at + i], if i == 0 { label } else { "" }, line);
                }
            }
        };
        question_of(ui, "Software", CONFIRM_H, &["Close", "Remove"], true, true, body, || remove.set(true));
        if remove.get() {
            let id = changed.id;
            self.run(What::Remove, move |_| Answer::Done(by_id(&id).and_then(|r| repo::remove(&r))));
        }
    }

    /// The window that asks for an address. After a refusal it opens again with what was typed and why under the
    /// field, and is taller by that line.
    fn ask_address(&mut self, ui: &mut Ui, typed: &str, error: &str) {
        let text = RefCell::new(String::from(typed));
        let go = Cell::new(false);
        let first = Cell::new(true);
        let body = |ui: &mut Ui, _| {
            let width = ui.width_available();
            write(ui, PAD, ADD_TITLE, Font::Bold, "Add repository", theme::fg());
            write(ui, PAD, FIELD_Y + CTRL_H / 2, Font::Body, "Address", theme::fg());
            ui.spacer(FIELD_Y);
            ui.row_h(CTRL_H, |ui| {
                ui.spacer(width - PAD - FIELD_W);
                if first.replace(false) {
                    ui.autofocus();                     // the keyboard is in the field, the caret at its end
                }
                if !error.is_empty() {
                    ui.mark_error();
                }
                if ui.text_input_w(&mut text.borrow_mut(), FIELD_W).1 {
                    go.set(true);                       // Enter
                    ui.close();
                }
            });
            if !error.is_empty() {
                let line = fit_text(Font::Small, error, width - 2 * PAD);
                let x = width - PAD - text_width(Font::Small, &line);
                let y = FIELD_Y + CTRL_H + ROW_GAP + MESSAGE_H / 2 + 2;
                ui.canvas().text(Font::Small, x, y - font_height(Font::Small) / 2, &line, theme::text_red());
            }
        };
        let extra = if error.is_empty() { 0 } else { ROW_GAP + MESSAGE_H };
        question_of(ui, "Software", ADD_H + extra, &["Cancel", "Continue"], false, false, body, || go.set(true));
        let address = String::from(text.borrow().trim());
        if go.get() && !address.is_empty() {
            let asked = address.clone();
            self.run(What::Peek(address), move |_| {
                Answer::Peek(match repo::look_up(&asked) {
                    Ok(new) => Ok(Found { owner: String::from(new.listing.owner()), name: String::from(new.listing.name()),
                                          key: String::from(new.listing.fingerprint()), address: asked }),
                    Err(e) => Err(String::from(refusal(&asked, &e))),
                })
            });
        }
    }

    /// One frame of the tab, from `top` of the window's content to the status bar.
    pub fn frame(&mut self, ui: &mut Ui, top: i32) {
        self.follow(ui);
        if let Some(found) = self.found.take() {
            self.confirm(ui, found);
        }
        if let Some(changed) = self.changed.take() {
            self.new_key(ui, changed);
        }
        if let Some((address, why)) = self.add_error.take() {
            self.ask_address(ui, &address, &why);
        }
        if !self.listed && self.job.is_none() {
            self.listed = true;
            self.run(What::List, |_| Answer::List(rows()));
        }
        let (w, h) = (ui.canvas().w, ui.canvas().h);
        let state_x = w - GAP - REMOVE_W - GAP - STATE_W;
        let address_x = GAP + NAME_W + GAP;
        let button_w = |label: &str| text_width(Font::Small, label) + 2 * (BTN_PAD + BORDER);
        let dim = theme::text2();
        let head_y = top + HEAD_H / 2;
        write(ui, GAP, head_y, Font::Body, "Name", dim);
        write(ui, address_x, head_y, Font::Body, "Address", dim);
        write(ui, state_x, head_y, Font::Body, "State", dim);
        ui.canvas().fill(0, top + HEAD_H, w, BORDER, theme::line());

        let foot = BORDER + ADD_BAR_H;
        let area = Rect { x: 0, y: top + HEAD_H + BORDER, w, h: (h - top - HEAD_H - BORDER - STATUS_BAR_H - foot).max(0) };
        let first = ui.scroll_rows(area, ROW_H, self.rows.len());
        let busy = self.job.is_some();
        let mut remove = None;
        let mut view = None;
        ui.spacer(area.y - top);
        for r in self.rows.iter().skip(first).take((area.h / ROW_H) as usize) {
            ui.row_h(ROW_H, |ui| {
                let y = ui.place(0, ROW_H).y + ROW_H / 2;
                write(ui, GAP, y, Font::Body, &fit_text(Font::Body, &r.name, NAME_W), theme::fg());
                let address = fit_text(Font::Body, &r.address, state_x - GAP - address_x);
                write(ui, address_x, y, Font::Body, &address, dim);
                // green: it answers; red: its list cannot be trusted; yellow: everything else
                let color = match r.state.as_str() {
                    "Key changed" | "Invalid signature" => theme::red(),
                    s if s.ends_with(" app") || s.ends_with(" apps") => theme::green(),
                    _ => theme::yellow(),
                };
                ui.canvas().rrect(state_x, y - DOT / 2, DOT, DOT, DOT / 2, color);
                let state = fit_text(Font::Body, &r.state, STATE_W - DOT - DOT_GAP);
                write(ui, state_x + DOT + DOT_GAP, y, Font::Body, &state, theme::fg());
                // a changed key is looked at first; removing is offered there
                let label = if r.state == "Key changed" { "View..." } else { "Remove" };
                ui.spacer(w - GAP - button_w(label) - ROW_GAP);
                if ui.button_enabled(label, !busy) {
                    match label {
                        "Remove" => remove = Some(r.id.clone()),
                        _ => view = Some(r.id.clone()),
                    }
                }
            });
        }
        if let Some(id) = remove {
            self.run(What::Remove, move |_| Answer::Done(by_id(&id).and_then(|r| repo::remove(&r))));
        }
        if let Some(id) = view {
            self.run(What::Keys, move |_| {
                Answer::Keys(by_id(&id).and_then(|r| repo::keys(&r))
                    .map(|(name, old, new)| Changed { id: id.clone(), name, old, new }))
            });
        }
        // "Add..." in a bar of its own above the status bar, in line with Remove
        ui.canvas().fill(0, h - STATUS_BAR_H - ADD_BAR_H - BORDER, w, BORDER, theme::line());
        ui.spacer((ui.height_available() - STATUS_BAR_H - (ADD_BAR_H + CTRL_H) / 2).max(0));
        let mut add = false;
        ui.row_h(CTRL_H, |ui| {
            ui.spacer(w - GAP - button_w("Add..."));
            add = ui.button_enabled("Add...", !busy);
        });
        if add {
            self.ask_address(ui, "", "");
        }
        let asking = self.rows.is_empty() && matches!(self.job, Some((What::List, _)));
        ui.status_bar(&match self.rows.len() {
            0 if asking => String::new(),
            0 => String::from("No repositories added"),
            1 => String::from("1 repository"),
            n => format!("{n} repositories"),
        });
        if busy {
            ui.request_frame_in(POLL_MS);
        }
    }
}
