//! Users & Groups: the accounts of the machine, and their password and type. Changing anything but one's own
//! password needs an administrator's consent, which the system asks for in a dialog of its own; this page
//! never sees an administrator's password. Design: SetUsers* and UserDialogs*.
use super::own_picture::OwnPicture;
use meokit::editor;
use meokit::fs;
use meokit::settings;
use meokit::sys;
use meokit::theme;
use meokit::ui::{self, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

/// Accounts from this uid on are people; below it are the system's own, which this page does not show.
const FIRST_UID: u32 = 1000;
const TYPES: [&str; 2] = ["Standard", "Administrator"];
const TYPE_COLUMN: i32 = 120; // 112 px on the boards, and the cell's padding
const LOGIN_COLUMN: i32 = 128;
/// Bytes of a person's name (USER_FULL_NAME_MAX of include/users.h).
const FULL_NAME_MAX: usize = 48;
/// Account pictures: the large and the small size, the chooser's columns, gap and width.
const PICTURE: i32 = 48;
const PICTURE_SMALL: i32 = 16;
const PICTURE_GAP: i32 = 8;
const PICTURE_COLUMNS: usize = 6;
const PICTURE_DIALOG_W: i32 = 346;
/// The row of the selected account that shows its picture.
const PICTURE_ROW_H: i32 = 56;
const UNUSABLE: &str = "This image cannot be used";
/// A dialog's message line under its fields.
const MESSAGE_H: i32 = 18;
/// Between the rows of a dialog.
const ROW_GAP: i32 = 4;
const WINDOW: &str = "System Settings";

struct Account {
    name: String,
    uid: u32,
    /// 0 is the initial, else a built-in picture or `settings::AVATAR_OWN`.
    picture: usize,
    /// The pixels of the account's own image, if it has stored one.
    own_picture: Option<Vec<u32>>,
    full: String,
    home: String,
    admin: bool,
    /// "Now", the day of the last sign-in at the screen, or "-".
    last: String,
    /// Signed in at boot without a password.
    auto: bool,
}

#[derive(Default)]
struct Secrets {
    current: String,
    new: String,
    repeat: String,
}

enum Dialog {
    Password { name: String, own: bool },
    Remove { name: String, secrets: bool },
    Add { name: String, account_type: usize },
    Picture { name: String, uid: u32, chosen: usize },
}

pub struct State {
    list: Vec<Account>,
    selected: Option<usize>,
    /// The account that the fields below show, and what they hold.
    shown: String,
    full: String,
    account_type: usize,
    auto: bool,
    dialog: Option<Dialog>,
    typed: Secrets,
    /// An image chosen in the open dialog, not yet stored; and the work that makes one.
    new_picture: Option<Vec<u32>>,
    making: OwnPicture,
    /// What is wrong with what a dialog holds, under its fields.
    wrong: &'static str,
    /// Why the last action failed, at the foot of the page.
    error: &'static str,
}

impl State {
    pub fn new() -> State {
        let list = load_accounts();
        let own = list.iter().position(|a| is_own(&a.name)).or(if list.is_empty() { None } else { Some(0) });
        State { list, selected: own, shown: String::new(), full: String::new(), account_type: 0, auto: false, dialog: None, typed: Secrets::default(), new_picture: None, making: OwnPicture::default(), wrong: "", error: "" }
    }

    fn reload(&mut self) {
        let keep = self.selected.and_then(|i| self.list.get(i)).map(|a| a.name.clone());
        self.list = load_accounts();
        self.selected = keep.and_then(|n| self.list.iter().position(|a| a.name == n)).or(if self.list.is_empty() { None } else { Some(0) });
        self.shown.clear();
    }

    /// Close the dialog and overwrite every password typed into it.
    fn close(&mut self) {
        self.dialog = None;
        self.wrong = "";
        self.new_picture = None;
        {
            self.making = OwnPicture::default();
        }
        for s in [&mut self.typed.current, &mut self.typed.new, &mut self.typed.repeat] {
            editor::wipe_password(s);
        }
    }
}

/// The members of the administrators' group: "admin:x:10:<name>,<name>".
fn administrators() -> Vec<String> {
    let text = fs::read_to_string("/etc/group").unwrap_or_default();
    let line = text.lines().find(|l| l.starts_with("admin:x:10:")).unwrap_or("");
    line.split(':').nth(3).unwrap_or("").split(',').map(String::from).collect()
}

/// "21 Dec" from the system's way of writing a time ("Mon Dec 21 10:53:02 +07 2026").
fn day(seconds: u32) -> String {
    let text = settings::time_text_of(seconds).unwrap_or_default();
    let mut words = text.split_whitespace().skip(1);
    match (words.next(), words.next()) {
        (Some(month), Some(date)) => format!("{} {}", date, month),
        _ => String::from("-"),
    }
}

fn load_accounts() -> Vec<Account> {
    let admins = administrators();
    let auto = fs::read_to_string("/etc/autologin").unwrap_or_default();
    let log = fs::read_to_string("/etc/lastlog").unwrap_or_default();
    let pictures = fs::read_to_string("/etc/avatars").unwrap_or_default();
    let mut list = Vec::new();
    for l in fs::read_to_string("/etc/passwd").unwrap_or_default().lines() {
        let f: Vec<&str> = l.split(':').collect();
        if f.len() < 6 || f[2].parse::<u32>().unwrap_or(0) < FIRST_UID {
            continue;
        }
        let name = String::from(f[0]);
        let seen = log.lines().filter_map(|l| l.split_once(':')).find(|(n, _)| *n == name).and_then(|(_, t)| t.trim().parse().ok());
        let last = if f[2].parse() == Ok(sys::uid()) { String::from("Now") } else { seen.map(day).unwrap_or_else(|| String::from("-")) };
        let uid = f[2].parse().unwrap_or(0);
        let picture = pictures.lines().filter_map(|l| l.split_once(':')).find(|(n, _)| *n == name).and_then(|(_, p)| p.trim().parse().ok());
        list.push(Account {
            uid,
            picture: picture.unwrap_or(0),
            own_picture: stored_picture(&name),
            admin: admins.iter().any(|a| *a == name),
            full: String::from(f[4]),
            home: String::from(f[5]),
            auto: auto.trim() == name,
            last,
            name,
        });
    }
    // the account files are rewritten line by line, so their order changes: show the oldest account first
    list.sort_by_key(|a| a.uid);
    list
}

/// Is this the account the app runs as?
fn is_own(name: &str) -> bool {
    let uid = sys::uid();
    fs::read_to_string("/etc/passwd").unwrap_or_default().lines().any(|l| {
        let f: Vec<&str> = l.split(':').collect();
        f.len() >= 3 && f[0] == name && f[2].parse::<u32>() == Ok(uid)
    })
}

/// The account's own image as the system stored it.
fn stored_picture(name: &str) -> Option<Vec<u32>> {
    let bytes = fs::read(&format!("/etc/avatar.{}", name)).ok()?;
    (bytes.len() == 48 * 48 * 4).then(|| bytes.chunks_exact(4).map(|p| u32::from_le_bytes([p[0], p[1], p[2], p[3]]) | 0xFF00_0000).collect())
}

/// The picture of an account at (x, y): a built-in one, or the initial on a color (in turn by uid, as the
/// login screen does).
fn picture(ui: &mut Ui, x: i32, y: i32, side: i32, id: usize, own: Option<&[u32]>, name: &str, uid: u32) {
    if id == settings::AVATAR_OWN {
        if let Some(own) = own {
            if side == PICTURE {
                ui.pixels(x, y, side, own);
            } else {
                ui.pixels(x, y, side, &shrink(own, (PICTURE / side) as usize));
            }
            return;
        }
    }
    if let Some(pixels) = settings::avatar(id, side as usize) {
        ui.pixels(x, y, side, &pixels);
        return;
    }
    let color = if uid & 1 == 1 { theme::blue() } else { theme::pink() };
    ui.canvas().fill(x, y, side, side, color);
    let initial: String = name.chars().take(1).flat_map(|c| c.to_uppercase()).collect();
    let font = if side >= PICTURE { meokit::gfx::Font::Large } else { meokit::gfx::Font::Small };
    let (w, h) = (meokit::gfx::text_width(font, &initial), meokit::gfx::font_height(font));
    ui.canvas().text(font, x + (side - w) / 2, y + (side - h) / 2, &initial, theme::on_accent());
}

/// A square of `PICTURE` pixels a side made `by` times smaller, each pixel the mean of `by` x `by`.
fn shrink(pixels: &[u32], by: usize) -> Vec<u32> {
    let from = PICTURE as usize;
    let side = from / by;
    let mut out = Vec::with_capacity(side * side);
    for y in 0..side {
        for x in 0..side {
            let mut sum = [0u32; 3];
            for row in y * by..(y + 1) * by {
                for &p in &pixels[row * from + x * by..row * from + (x + 1) * by] {
                    sum = [sum[0] + (p >> 16 & 0xFF), sum[1] + (p >> 8 & 0xFF), sum[2] + (p & 0xFF)];
                }
            }
            let n = (by * by) as u32;
            out.push(0xFF00_0000 | (sum[0] / n) << 16 | (sum[1] / n) << 8 | sum[2] / n);
        }
    }
    out
}

fn approved(action: &str, target: &str) -> bool {
    sys::admin_request(action, target) == sys::AdminAnswer::Granted
}

pub fn page(ui: &mut Ui, st: &mut State) {
    let rows: Vec<Vec<String>> = st.list.iter().map(|a| vec![a.name.clone(), String::from(TYPES[a.admin as usize]), a.last.clone()]).collect();
    let icons: Vec<ui::Icon> = rows.iter().map(|_| ui::Icon::None).collect();      // painted below
    let cols = [("User", ui::FILL, false), ("Type", TYPE_COLUMN, false), ("Last login", LOGIN_COLUMN, false)];
    let table_h = (1 + rows.len().clamp(2, 8) as i32) * theme::ROW_H;
    ui.section("Accounts", Ui::group_height(0) + table_h - 1, |ui| {
        let at = ui.place(0, 0);
        ui.table_panel(&cols, &rows, &icons, &mut st.selected, table_h);
        for (i, a) in st.list.iter().enumerate().take(8) {
            let y = at.y + (i as i32 + 1) * theme::ROW_H - theme::BORDER + (theme::ROW_H - PICTURE_SMALL) / 2;
            picture(ui, at.x + theme::CELL_PAD, y, PICTURE_SMALL, a.picture, a.own_picture.as_deref(), &a.name, a.uid);
        }
    });
    let account = st.selected.and_then(|i| st.list.get(i)).map(|a| (a.name.clone(), a.full.clone(), a.home.clone(), a.admin, a.auto));
    let Some((name, full, home, admin, auto)) = account else {
        if ui.footer_row(st.error, &[("Add user", ButtonKind::Primary, true)]) == Some(0) {
            st.dialog = Some(Dialog::Add { name: String::new(), account_type: 0 });
        }
        return;
    };
    if st.shown != name {
        st.shown = name.clone();
        st.full = full.clone();
        st.account_type = admin as usize;
        st.auto = auto;
        st.error = "";
    }
    let (uid, shown_picture, own) = st.selected.and_then(|i| st.list.get(i)).map(|a| (a.uid, a.picture, a.own_picture.clone())).unwrap_or((0, 0, None));
    ui.section(&name, Ui::group_height(5) + PICTURE_ROW_H, |ui| {
        picture_row(ui, st, &name, uid, shown_picture, own.as_deref());
        ui.label_row("Full name", |ui| {
            ui.text_input(&mut st.full);
        });
        ui.label_row("Password", |ui| {
            ui.push_right(meokit::gfx::text_width(meokit::gfx::Font::Small, "Change...") + 2 * (theme::BTN_PAD + theme::BORDER));
            if ui.button("Change...") {
                st.dialog = Some(Dialog::Password { name: name.clone(), own: is_own(&name) });
            }
        });
        ui.label_row("Account type", |ui| {
            ui.dropdown(&TYPES, &mut st.account_type);
        });
        ui.toggle("Log in automatically", &mut st.auto);
        ui.value_row("Home folder", &home);
    });
    while st.full.len() > FULL_NAME_MAX {
        st.full.pop();
    }
    let changed = st.account_type != admin as usize || st.full != full || st.auto != auto;
    let buttons = [("Remove user", ButtonKind::Danger, true), ("Add user", ButtonKind::Normal, true), ("Apply", ButtonKind::Primary, changed)];
    match ui.footer_row(st.error, &buttons) {
        Some(0) => {
            if is_own(&name) {
                st.error = "You cannot remove your own account";
            } else {
                st.dialog = Some(Dialog::Remove { name, secrets: false });
            }
        }
        Some(1) => st.dialog = Some(Dialog::Add { name: String::new(), account_type: 0 }),
        Some(2) => {
            apply(st, &name, &full, admin, auto);
            st.reload();
            ui.request_frame();
        }
        _ => {}
    }
}

/// What the fields hold, where it differs from what the account has. Each change that needs an
/// administrator asks for one; a refused one stops the rest.
fn apply(st: &mut State, name: &str, full: &str, admin: bool, auto: bool) {
    st.error = "";
    if st.full != full {
        if !is_own(name) && !approved("user-name", name) {
            return;
        }
        if !settings::set_full_name(name, &st.full) {
            st.error = "That name cannot be used";
            return;
        }
    }
    let on = st.account_type == 1;
    if on != admin {
        if !approved(if on { "user-promote" } else { "user-demote" }, name) {
            return;
        }
        if !settings::set_admin(name, on) {
            st.error = if on { "Set a password for this account first" } else { "The only administrator cannot be changed" };
            return;
        }
    }
    if st.auto != auto && approved("user-autologin", name) && !settings::set_autologin(name, st.auto) {
        st.error = "Automatic login cannot be set for this account";
    }
}

/// Why a new password and its repetition cannot be used, or "".
fn password_refused(new: &str, repeat: &str) -> &'static str {
    if new.len() < sys::USER_PASSWORD_MIN {
        "At least 6 characters"
    } else if new.len() > sys::USER_PASSWORD_MAX {
        "Too long"
    } else if new != repeat {
        "Passwords do not match"
    } else {
        ""
    }
}

/// The line under the fields of a dialog, at the right.
fn message_line(ui: &mut Ui, text: &str) {
    let r = ui.place(ui.width_available(), MESSAGE_H);
    let w = meokit::gfx::text_width(meokit::gfx::Font::Small, text);
    let y = r.y + (r.h - meokit::gfx::font_height(meokit::gfx::Font::Small)) / 2;
    ui.canvas().text(meokit::gfx::Font::Small, r.x + r.w - w, y, text, theme::text_red());
}

fn rows_height(rows: i32, message: bool) -> i32 {
    rows * (theme::ROW_H + ROW_GAP) + if message { ROW_GAP + MESSAGE_H } else { 0 }
}

fn secret_row(ui: &mut Ui, label: &str, text: &mut String, entered: &mut bool, bad: bool) {
    ui.label_row(label, |ui| {
        if bad {
            ui.mark_error();
        }
        *entered |= ui.password_input(text).1;
    });
}

/// "Picture", the picture and the button that changes it.
fn picture_row(ui: &mut Ui, st: &mut State, name: &str, uid: u32, id: usize, own: Option<&[u32]>) {
    let r = ui.place(ui.width_available(), PICTURE_ROW_H);
    let fh = meokit::gfx::font_height(meokit::gfx::Font::Body);
    ui.canvas().text(meokit::gfx::Font::Body, r.x, r.y + (r.h - fh) / 2, "Picture", theme::fg());
    let button_w = meokit::gfx::text_width(meokit::gfx::Font::Small, "Change...") + 2 * (theme::BTN_PAD + theme::BORDER);
    picture(ui, r.x + r.w - button_w - PICTURE_GAP - PICTURE, r.y + (r.h - PICTURE) / 2, PICTURE, id, own, name, uid);
    if ui.button_at(r.x + r.w - button_w, r.y + (r.h - theme::CTRL_H) / 2, "Change...") {
        st.dialog = Some(Dialog::Picture { name: String::from(name), uid, chosen: id });
    }
}

/// The square that opens the file chooser.
fn plus_square(ui: &mut Ui, x: i32, y: i32) {
    ui.canvas().fill(x, y, PICTURE, PICTURE, theme::line());
    ui.canvas().fill(x + 1, y + 1, PICTURE - 2, PICTURE - 2, theme::ctrl());
    ui.canvas().fill(x + PICTURE / 2 - 6, y + PICTURE / 2 - 1, 12, 2, theme::fg());
    ui.canvas().fill(x + PICTURE / 2 - 1, y + PICTURE / 2 - 6, 2, 12, theme::fg());
}

/// The dialog of the page; call after the page layout so that it covers it.
pub fn overlay(ui: &mut Ui, st: &mut State) {
    let Some(mut dialog) = st.dialog.take() else {
        return;
    };
    let wrong = st.wrong;
    let typed = &mut st.typed;
    let mut entered = false;
    let pressed = match &mut dialog {
        Dialog::Password { name, own } => {
            let own = *own;
            let height = rows_height(if own { 3 } else { 2 }, !wrong.is_empty());
            ui.form_dialog(WINDOW, &format!("Change password for {}", name), theme::FORM_W, height, &["Cancel", "Change"], false, |ui| {
                if own {
                    secret_row(ui, "Current password", &mut typed.current, &mut entered, wrong == "Wrong password");
                }
                secret_row(ui, "New password", &mut typed.new, &mut entered, wrong == "At least 6 characters");
                secret_row(ui, "Repeat password", &mut typed.repeat, &mut entered, wrong == "Passwords do not match");
                if !wrong.is_empty() {
                    message_line(ui, wrong);
                }
            })
        }
        Dialog::Remove { name, secrets } => {
            let height = rows_height(2, false) + ROW_GAP;
            let home = format!("Files in /home/{} are kept.", name);
            ui.form_dialog(WINDOW, &format!("Remove {}?", name), theme::FORM_W, height, &["Cancel", "Remove"], true, |ui| {
                ui.colored(&home, theme::text2());
                ui.spacer(2);                                   // as drawn: the box a little below the text
                ui.checkbox("Also delete saved passwords", secrets);
            })
        }
        Dialog::Add { name, account_type } => {
            let height = rows_height(4, !wrong.is_empty()) - 2;         // as drawn: the buttons sit closer here
            ui.form_dialog(WINDOW, "Add user", theme::FORM_W, height, &["Cancel", "Add"], false, |ui| {
                ui.label_row("User name", |ui| {
                    if wrong == "Invalid name" || wrong == "Name taken or invalid" {
                        ui.mark_error();
                    }
                    entered |= ui.text_input(name).1;
                });
                secret_row(ui, "Password", &mut typed.new, &mut entered, wrong == "At least 6 characters");
                secret_row(ui, "Repeat password", &mut typed.repeat, &mut entered, wrong == "Passwords do not match");
                if !wrong.is_empty() {
                    message_line(ui, wrong);
                }
                ui.label_row("Account type", |ui| {
                    ui.dropdown(&TYPES, account_type);
                });
            })
        }
        Dialog::Picture { name, uid, chosen } => {
            let (title, uid) = (format!("Picture for {}", name), *uid);
            // the image of the last square: the one just chosen, else the one the account has stored
            let own = st.new_picture.clone().or_else(|| st.list.iter().find(|a| a.name == *name).and_then(|a| a.own_picture.clone()));
            let failed = wrong == UNUSABLE;
            let body = 2 * PICTURE + PICTURE_GAP + 7;     // as drawn: the squares a little below the title
            let mut choose = false;
            let mut picked = false;                         // the next choice clears what was wrong
            let pressed = ui.form_dialog(WINDOW, &title, PICTURE_DIALOG_W, body, &["Cancel", "Change"], false, |ui| {
                ui.spacer(4);                               // as drawn, under the title
                // PICTURE_GAP between the squares both ways: what the layout leaves and the rest
                let more = PICTURE_GAP - theme::ROW_GAP;
                for row in 0..2 {
                    ui.spacer(if row > 0 { more } else { 0 });
                    ui.row(|ui| {
                        // the initial, the built-in pictures, then one's own image or "+" to choose one
                        for id in (row * PICTURE_COLUMNS)..((row + 1) * PICTURE_COLUMNS) {
                            ui.spacer(if id % PICTURE_COLUMNS > 0 { more } else { 0 });
                            if id < settings::AVATAR_OWN {
                                if ui.choice(PICTURE, *chosen == id, |ui, x, y| picture(ui, x, y, PICTURE, id, None, name, uid)) {
                                    *chosen = id;
                                    picked = true;
                                }
                            } else {
                                let clicked = ui.choice(PICTURE, *chosen == id, |ui, x, y| match &own {
                                    Some(own) => ui.pixels(x, y, PICTURE, own),
                                    None => plus_square(ui, x, y),
                                });
                                if clicked {
                                    picked = true;
                                    // a second press on one's own image chooses another one
                                    if own.is_none() || *chosen == id {
                                        choose = true;
                                    }
                                    if own.is_some() {
                                        *chosen = id;
                                    }
                                }
                            }
                        }
                    });
                }
                if failed {
                    ui.form_error(UNUSABLE);
                }
            });
            if picked && failed {
                st.wrong = "";
                ui.request_frame();
            }
            {
                if choose {
                    st.wrong = if st.making.choose(ui) { "" } else { UNUSABLE };
                }
                if let Some(made) = st.making.poll(ui) {
                    match made {
                        Some(pixels) => {
                            st.new_picture = Some(pixels);
                            st.wrong = "";
                            *chosen = settings::AVATAR_OWN;
                        }
                        None => st.wrong = UNUSABLE,
                    }
                    ui.request_frame();
                }
            }
            pressed
        }
    };
    let confirmed = pressed == Some(1) || (entered && pressed.is_none());
    st.dialog = Some(dialog);
    if pressed == Some(0) {
        st.close();
    } else if confirmed {
        confirm(st);
        ui.request_frame();
    }
}

/// The confirming button of the open dialog.
fn confirm(st: &mut State) {
    match st.dialog.take() {
        Some(Dialog::Password { name, own }) => {
            st.wrong = password_refused(&st.typed.new, &st.typed.repeat);
            if st.wrong.is_empty() && own {
                st.wrong = match sys::change_password(&name, &st.typed.current, &st.typed.new) {
                    sys::PasswordChange::Changed => "",
                    sys::PasswordChange::Wrong => "Wrong password",
                    sys::PasswordChange::Wait(_) => "Too many tries, wait a moment",
                    _ => "Could not change the password",
                };
            } else if st.wrong.is_empty() && approved("user-password", &name) && !settings::set_password(&name, &st.typed.new) {
                st.wrong = "Could not change the password";
            }
            if st.wrong.is_empty() {
                st.close();
            } else {
                st.dialog = Some(Dialog::Password { name, own });
            }
        }
        Some(Dialog::Remove { name, secrets }) => {
            st.close();
            let action = if secrets { "user-delete-data" } else { "user-delete" };
            if approved(action, &name) {
                st.error = if settings::delete_user(&name, secrets) { "" } else { "This account cannot be removed now" };
                st.reload();
            }
        }
        Some(Dialog::Add { name, account_type }) => {
            st.wrong = if name.is_empty() { "Invalid name" } else { password_refused(&st.typed.new, &st.typed.repeat) };
            let admin = account_type == 1;
            if st.wrong.is_empty() {
                match sys::admin_request(if admin { "user-add-admin" } else { "user-add" }, &name) {
                    sys::AdminAnswer::Granted if settings::create_user(&name, &st.typed.new, admin) => {
                        st.close();
                        st.reload();
                        return;
                    }
                    // refused without a question: the name is one that no question can be put about
                    sys::AdminAnswer::Granted | sys::AdminAnswer::Refused => st.wrong = "Name taken or invalid",
                    sys::AdminAnswer::Cancelled => {}
                }
            }
            st.dialog = Some(Dialog::Add { name, account_type });
        }
        Some(Dialog::Picture { name, chosen, .. }) => {
            let image = st.new_picture.take().filter(|_| chosen == settings::AVATAR_OWN);
            st.close();
            if is_own(&name) || approved("user-picture", &name) {
                let done = match image {
                    Some(pixels) => settings::set_picture_image(&name, &pixels),
                    None => settings::set_picture(&name, chosen),
                };
                st.error = if done { "" } else { "The picture cannot be changed" };
                st.reload();
            }
        }
        None => {}
    }
}
