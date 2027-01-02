//! "keyapp ask": the question KeyApp puts over another app that wants a web password saved or filled
//! (include/keyapp.h; docs/security/keyapp-design.md, "Web passwords"). The system starts it for the first request and
//! hands it every following one. After the user has unlocked the vault here, it stays, without a window, for
//! `ASK_UNLOCKED_MIN` so that the next request takes one click; then, or at once when the system says so (lock,
//! log out, Lock in KeyApp), it ends and the key is gone. The app gets only what it saved itself.
use super::keyapp_store::*;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::c_int;
use keyvault::{Item, KdfParams, Vault};
use meokit::editor::{wipe_password, PASSWORD_MAX};
use meokit::fs;
use meokit::gfx::{font_height, Font};
use meokit::settings;
use meokit::sys;
use meokit::ui::{self, theme, wrap_text, Ui};

/// How long the vault stays open here after the user's last yes, at most: a shorter auto-lock time of KeyApp
/// (`keyapp.autolock_min`) wins. The only place this is set.
const ASK_UNLOCKED_MIN: u32 = 5;
const IDLE_END_MS: u32 = 3000; // nothing held and nothing asked: no process is kept for that
const ARM_MS: u32 = 500; // the buttons do nothing at first, so a dialog is not answered by accident
const WORK_DELAY_MS: u32 = 100; // "Working..." is on screen before Argon2id runs
const GIVE_UP_MS: u32 = 110_000;
const WIDTH: i32 = 320;
const BASE_H: i32 = 160; // the heading, the origin, the app, "Kept in KeyApp" and the buttons
const FIELD_H: i32 = 30; // a row with a field
const LINE_H: i32 = 16; // one more line: a long origin, "Not secure", what went wrong
const ECANCELED: c_int = -125;
const EPERM: c_int = -1;

// include/keyapp.h
const ORIGIN_MAX: usize = 256;
const SECRET_MAX: usize = 256;
const SAVE: u32 = 1;
const SAVED: u32 = 1;
const FILLED: u32 = 2;
const NOT_NOW: u32 = 3;
const NEVER: u32 = 4;
const NONE: u32 = 5;
const FAILED: u32 = 6;
const CANCELLED: u32 = 0;

#[repr(C)]
struct Ask {
    size: u32,
    kind: u32,
    origin: [u8; ORIGIN_MAX],
    account: [u8; SECRET_MAX],
    secret: [u8; SECRET_MAX],
}

#[repr(C)]
struct Request {
    id: u32,
    kind: u32,
    app_id: [u8; 32],
    app_name: [u8; 64],
    ask: Ask,
}

#[repr(C)]
struct Answer {
    size: u32,
    result: u32,
    account: [u8; SECRET_MAX],
    secret: [u8; SECRET_MAX],
}

extern "C" {
    fn keyapp_agent_request(out: *mut Request, timeout_ms: u32) -> c_int;
    fn keyapp_agent_attach(win: i32) -> c_int;
    fn keyapp_agent_pending(id: u32) -> c_int;
    fn keyapp_agent_answer(id: u32, result: *const Answer) -> c_int;
    fn time_now() -> u32;
}

fn text(field: &[u8]) -> &str {
    let n = field.iter().position(|&b| b == 0).unwrap_or(field.len());
    core::str::from_utf8(&field[..n]).unwrap_or("")
}

fn wipe(field: &mut [u8]) {
    for b in field {
        // SAFETY: a valid byte; volatile so that the write is not left out
        unsafe { core::ptr::write_volatile(b, 0) };
    }
}

fn reply(id: u32, result: u32, account: &str, secret: &str) {
    let mut a = Answer { size: core::mem::size_of::<Answer>() as u32, result, account: [0; SECRET_MAX], secret: [0; SECRET_MAX] };
    let (n, m) = (account.len().min(SECRET_MAX - 1), secret.len().min(SECRET_MAX - 1));
    a.account[..n].copy_from_slice(&account.as_bytes()[..n]);
    a.secret[..m].copy_from_slice(&secret.as_bytes()[..m]);
    // an answer to a request that is gone by now is dropped by the system
    unsafe { keyapp_agent_answer(id, &a) };
    wipe(&mut a.secret);
}

/// The vault held open, and when the user last agreed to something.
struct Held {
    vault: Option<Vault>,
    agreed_ms: u32,
    locks: u32,
}

impl Held {
    fn drop_if_old(&mut self) {
        let autolock = settings::get_int("keyapp.autolock_min", 0); // 0: never, or not set
        let minutes = if autolock > 0 { ASK_UNLOCKED_MIN.min(autolock as u32) } else { ASK_UNLOCKED_MIN };
        let old = sys::now_ms().wrapping_sub(self.agreed_ms) >= minutes * 60_000;
        if old || sys::lock_count() != self.locks || sys::session_status() != sys::Session::Active {
            self.vault = None; // dropping the vault wipes the key
        }
    }
}

/// The logins this app may have: accounts saved for the origin, narrowed to one account when it named it.
fn matches<'a>(vault: &'a Vault, owner: &'a str, origin: &'a str, account: &'a str) -> impl Iterator<Item = &'a Item> {
    vault.logins(owner, origin).filter(move |i| account.is_empty() || i.account == account)
}

/// What the dialog works with.
struct Dialog<'a> {
    id: u32,
    save: bool,
    app: String,
    origin: &'a str,
    secret: &'a str,
    owner: String,
    user: String,
    path: String,
    tmp: String,
    account: String,
    pw: String,
    msg: String,
    busy: Option<u32>,
    picked: usize,
    focus_pw: bool,
}

impl Dialog<'_> {
    /// Open the vault with the typed login password, or make it when there is none yet and something is to be
    /// saved. The system's check comes first and counts wrong attempts.
    fn unlock(&mut self, held: &mut Held) {
        held.locks = sys::lock_count(); // read first: a lock during the slow work voids it
        match verify_login_password(&self.pw) {
            Verdict::Current => {}
            Verdict::NoPassword => return self.msg = String::from("This account has no login password"),
            Verdict::NotCurrent => return self.msg = String::from("Wrong password"),
            Verdict::Wait(s) => return self.msg = wait_text(s),
            Verdict::Unknown => return self.msg = String::from("The system could not check the password."),
        }
        if let Err(why) = check_storage(&self.path, &self.user, false) {
            return self.msg = why;
        }
        let opened = match fs::read(&self.path) {
            Ok(file) => Vault::open(&file, self.pw.as_bytes()),
            // written to disk with its first item, by `commit`
            Err(_) if self.save && !fs::exists(&self.path) => Vault::create(self.pw.as_bytes(), KdfParams::DEFAULT, &mut secure_random),
            Err(e) => return self.msg = format!("Cannot read the vault: {}", e.message()),
        };
        match opened {
            Ok(v) => {
                held.vault = Some(v);
                held.agreed_ms = sys::now_ms();
                self.msg.clear();
            }
            Err(keyvault::Error::WrongPassword) => self.msg = String::from("Open KeyApp once to update its password"),
            Err(e) => self.msg = String::from(explain(e)),
        }
    }

    /// A save would replace the password of an account that is saved already.
    fn replaces(&self, vault: &Vault) -> bool {
        vault.logins(&self.owner, self.origin).any(|i| i.account == self.account)
    }

    /// Nothing left to choose, so the yes that unlocked the vault is the answer: a save of a new account, or a
    /// fill with one account to give. An update is asked about once it is known to be one.
    fn one_choice(&self, held: &Held) -> bool {
        held.vault.as_ref().is_some_and(|v| match self.save {
            true => !self.replaces(v),
            false => matches(v, &self.owner, self.origin, &self.account).count() == 1,
        })
    }

    /// The height the dialog needs as it is when it opens.
    fn height(&self, held: &Held) -> i32 {
        let origin_lines = wrap_text(Font::Body, self.origin, WIDTH - 2 * theme::PAD_X).len() as i32;
        let mut h = BASE_H + LINE_H * (origin_lines - 1) + if self.origin.starts_with("http://") { LINE_H } else { 0 };
        h += match &held.vault {
            _ if self.save => 2 * FIELD_H,
            Some(v) => theme::ROW_H * matches(v, &self.owner, self.origin, &self.account).count() as i32,
            None => 0,
        };
        if held.vault.is_none() {
            h += FIELD_H + LINE_H;
        }
        h
    }

    /// The user said yes. `false`: stay and show `msg`.
    fn agree(&mut self, held: &mut Held) -> bool {
        let Some(v) = held.vault.as_mut() else { return false };
        if self.save {
            let (owner, origin, account, secret) = (&self.owner, self.origin, &self.account, self.secret);
            let now = unsafe { time_now() as u64 };
            let r = commit(v, &self.path, &self.tmp, &self.user, |v| v.put_login(owner, origin, account, secret.as_bytes(), now, &mut secure_random));
            if let Err(why) = r {
                self.msg = why;
                return false;
            }
            reply(self.id, SAVED, &self.account, "");
        } else {
            let Some(item) = matches(v, &self.owner, self.origin, &self.account).nth(self.picked) else { return false };
            match v.secret(item.id) {
                Ok(s) => reply(self.id, FILLED, &item.account, s.as_str()),
                Err(e) => {
                    self.msg = String::from(explain(e));
                    return false;
                }
            }
        }
        held.agreed_ms = sys::now_ms();
        true
    }
}

/// Bring the held vault up to what is on disk; drop it when the key held no longer opens the file.
fn refresh(held: &mut Held, path: &str) {
    if let Some(v) = held.vault.as_mut() {
        match fs::read(path) {
            Ok(file) => {
                if v.reload(&file).is_err() {
                    held.vault = None;
                }
            }
            Err(_) => held.vault = None,
        }
    }
}

fn line(ui: &mut Ui, font: Font, text: &str, dim: bool) {
    for part in wrap_text(font, text, ui.w - 2 * theme::PAD_X) {
        let r = ui.place(ui.w, font_height(font));
        ui.canvas().text(font, r.x + theme::PAD_X, r.y, &part, if dim { theme::text2() } else { theme::fg() });
    }
}

fn title(d: &Dialog, held: &Held) -> &'static str {
    let update = held.vault.as_ref().is_some_and(|v| d.replaces(v));
    match (d.save, update) {
        (false, _) => "Fill password?",
        (true, false) => "Save password?",
        (true, true) => "Update password?",
    }
}

/// The content of the dialog. `Some(true)`: the request is answered.
fn draw(ui: &mut Ui, d: &mut Dialog, held: &mut Held, armed: bool) -> bool {
    let mut done = false;
    ui.spacer(theme::SP2);
    line(ui, Font::Bold, title(d, held), false);
    ui.spacer(theme::SP2);
    // the origin is what the user agrees to: wrapped, never cut
    line(ui, Font::Body, d.origin, false);
    if d.origin.starts_with("http://") {
        let r = ui.place(ui.w, font_height(Font::Small));
        ui.canvas().text(Font::Small, r.x + theme::PAD_X, r.y, "Not secure", theme::text_red());
    }
    line(ui, Font::Small, &d.app, true);
    ui.spacer(theme::SP4);
    if d.save {
        ui.label_row("Name", |ui| {
            ui.text_input(&mut d.account);
        });
        ui.label_row("Password", |ui| ui.label("********"));
    } else if let Some(v) = &held.vault {
        let names: Vec<String> = matches(v, &d.owner, d.origin, &d.account).map(|i| i.account.clone()).collect();
        for (i, name) in names.iter().enumerate() {
            if ui.radio(if name.is_empty() { "(no name)" } else { name }, d.picked == i) {
                d.picked = i;
            }
        }
    }
    let locked = held.vault.is_none();
    let mut enter = false;
    if locked {
        if core::mem::take(&mut d.focus_pw) {
            ui.autofocus();
        }
        ui.label_row("Login password", |ui| {
            enter = ui.password_input(&mut d.pw).1;
        });
    }
    let status = if d.busy.is_some() { "Working..." } else { d.msg.as_str() };
    if !status.is_empty() {
        line(ui, Font::Small, status, d.busy.is_some());
    }
    ui.spacer(theme::SP4);
    line(ui, Font::Small, "Kept in KeyApp", true);
    let mut yes = false;
    let ready = armed && d.busy.is_none();
    ui.row(|ui| {
        if d.save {
            if ui.button("Never") && ready {
                reply(d.id, NEVER, "", "");
                done = true;
            }
            if ui.button("Not now") && ready {
                reply(d.id, NOT_NOW, "", "");
                done = true;
            }
        } else if ui.button("Cancel") && ready {
            reply(d.id, CANCELLED, "", "");
            done = true;
        }
        yes = ui.primary_button_enabled(if d.save { "Save" } else { "Fill" }, ready);
    });
    // Enter confirms only from the password field
    if (yes || (enter && ready)) && !done {
        if locked {
            if !d.pw.is_empty() {
                d.busy = Some(ui.now);
                d.msg.clear();
            }
        } else {
            done = d.agree(held);
        }
    }
    done
}

fn handle(q: &Request, held: &mut Held) {
    let (path, tmp) = vault_paths();
    let mut d = Dialog {
        id: q.id,
        save: q.kind == SAVE,
        app: format!("{} ({})", text(&q.app_name), text(&q.app_id)),
        origin: text(&q.ask.origin),
        secret: text(&q.ask.secret),
        owner: format!("{}@vendor", text(&q.app_id)),
        user: account().0,
        path,
        tmp,
        account: String::from(text(&q.ask.account)),
        pw: String::with_capacity(PASSWORD_MAX),
        msg: String::new(),
        busy: None,
        picked: 0,
        focus_pw: true,
    };
    held.drop_if_old();
    refresh(held, &d.path);
    if !d.save {
        // nothing to ask when there is nothing to give
        let none = !fs::exists(&d.path) || held.vault.as_ref().is_some_and(|v| matches(v, &d.owner, d.origin, &d.account).next().is_none());
        if none {
            return reply(d.id, NONE, "", "");
        }
    }
    let start = sys::now_ms();
    let mut attached = false;
    let mut answered = false;
    let height = d.height(held);
    ui::run("KeyApp", WIDTH, height, |ui| {
        if !attached {
            // the system makes this window a question over the app's, out of reach of injected input
            if unsafe { keyapp_agent_attach(ui.window_id()) } != 0 {
                ui.close();
                return;
            }
            attached = true;
        }
        ui.request_frame_in(500);
        if d.busy.is_some_and(|since| ui.now.wrapping_sub(since) >= WORK_DELAY_MS) {
            d.unlock(held);
            d.busy = None;
            let mut pw = core::mem::take(&mut d.pw);
            ui.password_wipe(&mut pw);
            d.pw = pw;
            if !d.save && held.vault.as_ref().is_some_and(|v| matches(v, &d.owner, d.origin, &d.account).next().is_none()) {
                reply(d.id, NONE, "", "");
                answered = true;
            } else if held.vault.is_some() && d.one_choice(held) {
                answered = d.agree(held);
            }
        } else if d.busy.is_some() {
            ui.request_frame_in(WORK_DELAY_MS);
        }
        let armed = sys::now_ms().wrapping_sub(start) > ARM_MS;
        answered = answered || draw(ui, &mut d, held, armed);
        // the app can take the question back, and a lock ends it
        let gone = unsafe { keyapp_agent_pending(d.id) } == 0;
        if answered || gone || sys::now_ms().wrapping_sub(start) > GIVE_UP_MS || ui.key_pressed().is_some_and(|k| k.code == ui::key::ESC) {
            ui.close();
        }
    });
    if !answered {
        reply(d.id, if !attached { FAILED } else { CANCELLED }, "", "");
    }
    wipe_password(&mut d.pw);
}

pub fn run() {
    let mut held = Held { vault: None, agreed_ms: 0, locks: sys::lock_count() };
    let mut q: Request = unsafe { core::mem::zeroed() }; // SAFETY: plain integers and bytes
    let mut quiet_since = sys::now_ms();
    loop {
        match unsafe { keyapp_agent_request(&mut q, 1000) } {
            1 => {
                handle(&q, &mut held);
                wipe(&mut q.ask.secret);
                quiet_since = sys::now_ms();
            }
            ECANCELED | EPERM => break, // forget everything
            r => {
                if r < 0 {
                    sys::sleep_ms(20); // not recorded yet
                }
                held.drop_if_old();
                if held.vault.is_none() && sys::now_ms().wrapping_sub(quiet_since) >= IDLE_END_MS {
                    break;
                }
            }
        }
    }
}
