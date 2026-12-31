//! KeyApp: the system vault for passwords, secure notes and keys (docs/keyapp-design.md).
//! The vault format and all cryptography are in the `keyvault` crate, which runs in this program's own
//! process; this file is the window, the login-password flow and the seams to the rest of the system
//! (include/keyapp.h: three system calls that only this program may make).
use meokit::appicon;
use meokit::editor::{password_prepare, wipe_password, Editor, SecretText, PASSWORD_MAX};
use meokit::fs;
use meokit::gfx::{char_width, font_height, text_width, Color, Font};
use meokit::settings;
use meokit::sys;
use meokit::theme_tokens as tokens;
use meokit::ui::{self, fit_text, theme, wrap_text, Icon, TableEvent, TableOpts, Ui, FILL};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int};
use keyvault::{generate_password, Charset, Error, ItemData, KdfParams, Kind, Secret, Vault, MAX_SECRET};

extern "C" {
    fn keyapp_account(name: *mut u8, max: usize) -> c_int;
    fn keyapp_verify_password(password: *const c_char, wait_s: *mut c_int) -> c_int;
    fn keyapp_vault_dir(dir: *mut u8, max: usize, create: c_int) -> c_int;
    fn time_now() -> u32;
    fn time_format(buf: *mut c_char, max: usize, t: u32, utc: bool) -> c_int;
}

const REVEAL_MS: u32 = 30_000; // a shown secret hides itself again
// The toolkit may run the closure twice for one event, so the slow password check waits this long instead of
// for "the next run": the frame with "Working..." is shown first.
const WORK_DELAY_MS: u32 = 100;
const CLIPBOARD_MS: u32 = 30_000; // the system removes a copied secret from the clipboard
const VAULT_MAX: usize = 4 * 1024 * 1024; // what `fs::read` takes: a larger file could not be opened again
const AUTOLOCK_KEY: &str = "keyapp.autolock_min"; // system setting: idle minutes before the vault locks
const DEFAULT_AUTOLOCK_MIN: i32 = 5;
const AUTOLOCK_MAX_MIN: i32 = 240;
/// What the Lock panel offers: (minutes, label). 0 = never.
const AUTOLOCK_CHOICES: [(i32, &str); 5] = [(1, "1 min"), (5, "5 min"), (15, "15 min"), (30, "30 min"), (0, "Never")];
/// The messages of the status bar that report success; every other one is drawn as an error.
const STATUS_OK: [&str; 5] = ["Saved", "Deleted", "Copied", "Vault created", "Vault now uses the new password"];
/// The kinds of an item, in the order of the sidebar (after "All") and of the Type dropdown.
const KINDS: [Kind; 3] = [Kind::Login, Kind::Note, Kind::Key];
const KIND_NAMES: [&str; 3] = ["Login", "Note", "Key"]; // short: the segmented control sits in a form row
/// The kind each row of the category sidebar shows, in the order of the design; `None` = all items.
const CATEGORIES: [Option<Kind>; 4] = [None, Some(Kind::Login), Some(Kind::Key), Some(Kind::Note)];
const ACCOUNT_COL_W: i32 = 128; // the second column of the item table
const ITEM_ROW_H: i32 = 24; // a row of it

// ---------------------------------------------------------------------- seams

/// SEAM (network thread): the secure random source, the kernel generator behind `random::fill`.
/// false = it has no hardware entropy: the buffer must not be used and nothing falls back to a weaker source.
fn secure_random(buf: &mut [u8]) -> bool {
    meokit::random::fill(buf)
}

fn random_available() -> bool {
    let mut probe = [0u8; 1];
    secure_random(&mut probe)
}

#[derive(PartialEq, Clone, Copy)]
enum Verdict {
    Current,
    NotCurrent,
    NoPassword,
    /// Too many wrong passwords: the system did not check this one; seconds until it will.
    Wait(u32),
    Unknown,
}

fn wait_text(secs: u32) -> String {
    format!("Too many wrong passwords. Wait {} s.", secs.max(1))
}

/// Name of the account KeyApp runs for (empty = the system cannot tell), and whether it has no login password.
fn account() -> (String, bool) {
    let mut name = [0u8; 32];
    let r = unsafe { keyapp_account(name.as_mut_ptr(), name.len()) };
    let n = name.iter().position(|&c| c == 0).unwrap_or(0);
    (String::from_utf8_lossy(&name[..n]).into_owned(), r == 2)
}

/// Is this the current login password of the user who runs KeyApp? The system counts wrong attempts per
/// account and makes each next one wait longer (`session_verify`, through lib/keyapp_sys.c).
fn verify_login_password(password: &str) -> Verdict {
    let mut z = Secret::with_capacity(password.len() + 1);
    z.push(password.as_bytes());
    z.push(&[0]);
    let mut wait: c_int = 0;
    match unsafe { keyapp_verify_password(z.as_bytes().as_ptr() as *const c_char, &mut wait) } {
        0 => Verdict::Current,
        1 => Verdict::NotCurrent,
        2 => Verdict::NoPassword,
        3 => Verdict::Wait(wait.max(0) as u32),
        _ => Verdict::Unknown,
    }
}

/// Was the screen locked, or did the session end, since `locks` was read? The lock count cannot be missed; the
/// `WIN_EV_SESSION` event only wakes the app so that it is looked at.
fn session_locked_since(locks: u32) -> bool {
    sys::lock_count() != locks || sys::session_status() != sys::Session::Active
}

/// What `keyapp_vault_dir` found (include/keyapp.h).
#[derive(PartialEq, Clone, Copy)]
enum Storage {
    Ready,
    Missing,
    UnsafeDir,
    UnsafeFile,
    Failed(i32),
}

/// The folder of this user's vault, checked and, with `create`, made by the system.
/// It is the one place that decides where a vault lives and the only step that needs more rights than the
/// user has. Existing folders and files are only checked, never changed.
fn vault_dir(create: bool) -> (String, Storage) {
    let mut dir = [0u8; 64];
    let r = unsafe { keyapp_vault_dir(dir.as_mut_ptr(), dir.len(), create as c_int) };
    let n = dir.iter().position(|&c| c == 0).unwrap_or(0);
    let state = match r {
        0 => Storage::Ready,
        1 => Storage::Missing,
        2 => Storage::UnsafeDir,
        3 => Storage::UnsafeFile,
        e => Storage::Failed(e),
    };
    (String::from_utf8_lossy(&dir[..n]).into_owned(), state)
}

// ---------------------------------------------------------------------- small helpers

/// An input buffer that does not reallocate while a text of ordinary length is typed.
fn input() -> String {
    String::with_capacity(PASSWORD_MAX)
}

/// Replace the content of a password field, which holds at most `PASSWORD_MAX` bytes (the caller checks).
fn set_password(field: &mut String, value: &str) {
    wipe_password(field);
    password_prepare(field);
    field.push_str(value);
}

/// Write a new file that only its owner can read: the mode is set on the open file, before any content goes in.
/// The file is made anew, so nothing put under its name is written through. Any failure removes the file and is
/// returned as a message.
fn write_private(path: &str, data: &[u8]) -> Result<(), String> {
    let _ = fs::remove(path); // never reuse a file somebody else may have prepared
    let mut file = fs::File::create_new(path).map_err(|e| e.message())?;
    let written = file.set_mode(0o600).and_then(|()| file.write_all(data));
    drop(file);
    written.map_err(|e| {
        let _ = fs::remove(path);
        e.message()
    })
}

/// The idle time before the vault locks, in minutes; 0 = never. Read from the system setting every time, so
/// a change made here, in the shell or by another KeyApp window applies at once.
fn autolock_min() -> i32 {
    settings::get_int(AUTOLOCK_KEY, DEFAULT_AUTOLOCK_MIN).clamp(0, AUTOLOCK_MAX_MIN)
}

fn now_secs() -> u64 {
    unsafe { time_now() as u64 }
}

/// The local date of `secs` as "12 Dec 2026"; empty if the time was not known.
fn date_text(secs: u64) -> String {
    let t = u32::try_from(secs).unwrap_or(0);
    if t == 0 {
        return String::new();
    }
    let mut buf = [0u8; 48];
    let n = unsafe { time_format(buf.as_mut_ptr().cast(), buf.len(), t, false) };
    // "Fri Dec 18 10:53:02 +07 2026"
    let text = core::str::from_utf8(&buf[..(n.max(0) as usize).min(buf.len())]).unwrap_or("");
    let f: Vec<&str> = text.split_whitespace().collect();
    match f[..] {
        [_, month, day, _, _, year] => format!("{} {} {}", day.trim_start_matches('0'), month, year),
        _ => String::new(),
    }
}

fn lower(s: &str) -> String {
    s.chars().flat_map(|c| c.to_lowercase()).collect()
}

fn explain(e: Error) -> &'static str {
    match e {
        Error::Format => "Damaged or not a KeyApp vault; not changed",
        Error::Version => "Written by a newer KeyApp; not changed",
        Error::WrongPassword => "Wrong password",
        Error::Corrupt => "Vault content is damaged; not changed",
        Error::Rng => "No secure random source; nothing changed",
        Error::NoMemory => "Not enough memory to derive the key.",
        Error::TooLarge => "A field is too long.",
        Error::NotFound => "The item no longer exists.",
    }
}

// ---------------------------------------------------------------------- state

#[derive(PartialEq, Clone, Copy)]
enum Screen {
    /// Cannot work at all (no account, no login password, damaged file): only a message.
    Blocked,
    /// No vault yet: ask for the login password and create one.
    Create,
    Unlock,
    /// The typed password is the current login password but the vault still uses the previous one.
    AskPrevious,
    /// The typed password opened the vault but is not the current login password.
    AskCurrent,
    Main,
}

#[derive(PartialEq, Clone, Copy)]
enum Mode {
    View,
    Edit,
    ConfirmDelete,
    /// The Auto-lock pane (options button > Auto-lock...). Only reachable while the vault is unlocked.
    AutoLock,
}

/// Which context menu is open: the one of the options button, or the one of an item (right click).
#[derive(PartialEq, Clone, Copy)]
enum MenuKind {
    Options,
    Item,
}

/// What an entry of a context menu does.
#[derive(Clone, Copy)]
enum Action {
    Edit,
    Copy,
    Delete,
    AutoLock,
}

struct Form {
    id: Option<u64>,
    kind: usize,
    title: String,
    account: String,
    url: String,
    secret: SecretText, // the password of a login
    note: String,
    body: Editor, // a secure note, or a key or token
    show: bool,
    return_to: Option<u64>, // New item: what was selected before, selected again on Cancel
}

impl Form {
    fn new() -> Form {
        let mut body = Editor::secret(MAX_SECRET);
        body.set_copy_ttl(CLIPBOARD_MS);
        body.line_numbers = false;
        Form { id: None, kind: 0, title: input(), account: input(), url: input(), secret: SecretText::default(), note: input(), body, show: false, return_to: None }
    }
    fn wipe(&mut self) {
        for s in [&mut self.title, &mut self.account, &mut self.url, &mut self.secret.text, &mut self.note] {
            wipe_password(s);
        }
        self.body.wipe();
        self.id = None;
        self.show = false;
        self.return_to = None;
    }
    /// The kind was switched from `before`: a login keeps its secret in the password field, the other kinds in
    /// the editor. It is carried over only into an empty field, so switching back and forth loses nothing.
    fn kind_changed(&mut self, before: usize) {
        self.show = false; // the secret of the new kind starts hidden
        if before == 0 && self.body.text.is_empty() {
            self.body.set_text(&self.secret.text);
        } else if self.kind == 0 && self.secret.text.is_empty() {
            let line = self.body.text.lines().next().unwrap_or("");
            if line.len() <= PASSWORD_MAX {
                set_password(&mut self.secret.text, line);
            }
        }
    }
}

struct App {
    user: String,
    path: String,
    tmp: String,
    screen: Screen,
    blocked: String,
    vault: Option<Vault>,
    /// AskCurrent: the vault, already open with the previous password.
    held_vault: Option<Vault>,
    /// AskPrevious: the current login password, already verified.
    held_new: Option<Secret>,
    pw: String,
    msg: String,
    /// When a password was entered that is still to be checked (`ui.now` of that event).
    busy: Option<u32>,
    fails: u32,
    random_ok: bool,
    /// The system's lock count when the last password was entered or KeyApp locked: a different one means
    /// the screen was locked meanwhile.
    locks: u32,
    // main screen
    query: String,
    shown_query: String,
    rows: Vec<u64>,
    /// The cells of the item table, one `[name, account]` per entry of `rows`.
    table: Vec<Vec<String>>,
    selected: Option<usize>,
    /// The open context menu and where it is.
    menu: Option<(i32, i32, MenuKind)>,
    /// Row of the category sidebar, an index into `CATEGORIES`.
    category: usize,
    mode: Mode,
    form: Form,
    revealed: Option<(u64, Secret, Secret, u32)>,
    status: String,
    last_activity: u32,
    last_mouse: (i32, i32),
    focus_next: bool,
}

impl App {
    fn new() -> App {
        let (dir, _) = vault_dir(false);
        let mut app = App {
            user: account().0,
            path: fs::join(&dir, "vault.kv"),
            tmp: fs::join(&dir, "vault.tmp"),
            screen: Screen::Blocked,
            blocked: String::new(),
            vault: None,
            held_vault: None,
            held_new: None,
            pw: input(),
            msg: String::new(),
            busy: None,
            fails: 0,
            random_ok: random_available(),
            locks: sys::lock_count(),
            query: String::new(),
            shown_query: String::new(),
            rows: Vec::new(),
            table: Vec::new(),
            selected: None,
            menu: None,
            category: 0,
            mode: Mode::View,
            form: Form::new(),
            revealed: None,
            status: String::new(),
            last_activity: sys::now_ms(),
            last_mouse: (0, 0),
            focus_next: true,
        };
        app.screen = app.locked_screen();
        app
    }

    /// Which screen a locked KeyApp shows: depends on the account and on the file.
    fn locked_screen(&mut self) -> Screen {
        if self.user.is_empty() {
            self.blocked = String::from("Unknown account");
            return Screen::Blocked;
        }
        if self.path == "/vault.kv" {
            // the system gave no folder when KeyApp started: never fall back to the root folder
            self.blocked = String::from("The system named no vault folder");
            return Screen::Blocked;
        }
        if let Err(why) = self.check_storage(false) {
            self.blocked = why;
            return Screen::Blocked;
        }
        let _ = fs::remove(&self.tmp); // left over from an interrupted save; vault.kv is complete without it
        match fs::read(&self.path) {
            Ok(file) => match Vault::check_header(&file) {
                Ok(()) => Screen::Unlock,
                Err(e) => {
                    self.blocked = format!("{} ({})", explain(e), self.path);
                    Screen::Blocked
                }
            },
            Err(_) => {
                if account().1 {
                    self.blocked = format!("The account \"{}\" has no login password", self.user);
                    Screen::Blocked
                } else {
                    Screen::Create
                }
            }
        }
    }

    /// Refuse to use a vault folder or file that is not this user's alone (or that cannot be made).
    fn check_storage(&self, create: bool) -> Result<(), String> {
        let dir = fs::parent(&self.path);
        match vault_dir(create).1 {
            Storage::Ready => Ok(()),
            Storage::Missing if !create => Ok(()),
            Storage::Missing => Err(format!("Cannot create {}.", dir)),
            Storage::UnsafeDir => Err(format!("Wrong owner or permissions on {} or above it (expected: owner {}, mode 0700, under folders of root)", dir, self.user)),
            Storage::UnsafeFile => Err(format!("Wrong owner or permissions on {} (expected: owner {}, mode 0600)", self.path, self.user)),
            Storage::Failed(e) => Err(format!("Cannot prepare the vault folder {}: {}", dir, fs::Error(e).message())),
        }
    }

    /// The single lock entry point: drop every key and every decrypted value, and take a copied secret back
    /// from the clipboard (the system does that without the focus, and only if it is still that secret).
    fn lock(&mut self) {
        self.vault = None; // dropping the vault wipes the master key and the items
        self.held_vault = None;
        self.held_new = None;
        self.revealed = None;
        self.form.wipe();
        wipe_password(&mut self.pw);
        wipe_password(&mut self.query);
        self.shown_query.clear();
        self.rows.clear();
        self.table.clear();
        self.selected = None;
        self.menu = None;
        self.category = 0;
        self.mode = Mode::View;
        sys::clipboard_clear_own();
        self.status.clear();
        self.busy = None;
        self.random_ok = random_available();
        self.locks = sys::lock_count();
        self.screen = self.locked_screen();
        self.focus_next = true;
    }

    /// Write the vault: a complete new file, then an atomic rename over the old one.
    fn save(&mut self) -> Result<(), String> {
        let v = self.vault.as_mut().ok_or_else(|| String::from("locked"))?;
        let bytes = v.to_bytes(&mut secure_random).map_err(|e| String::from(explain(e)))?;
        if bytes.len() > VAULT_MAX {
            return Err(String::from("The vault is full (4 MB)"));
        }
        self.check_storage(true)?;
        write_private(&self.tmp, &bytes).map_err(|e| format!("Cannot write the vault: {}", e))?;
        fs::rename(&self.tmp, &self.path).map_err(|e| {
            let _ = fs::remove(&self.tmp);
            format!("Cannot replace the vault: {}", e.message())
        })
    }

    fn enter_main(&mut self, vault: Vault, note: &str) {
        self.vault = Some(vault);
        self.held_vault = None;
        self.held_new = None;
        self.fails = 0;
        self.msg.clear();
        self.screen = Screen::Main;
        self.mode = Mode::View;
        self.status = String::from(note);
        self.random_ok = random_available();
        self.refresh();
        self.focus_next = true;
    }

    /// The slow part of a password prompt (Argon2id runs here). Called one frame after the click so that
    /// "Working..." is on screen first.
    fn submit(&mut self, ui: &mut Ui) {
        let mut pw = core::mem::take(&mut self.pw);
        self.locks = sys::lock_count(); // before the slow work: a lock during it is seen
        match self.screen {
            Screen::Create => self.do_create(&pw),
            Screen::Unlock => self.do_unlock(&pw),
            Screen::AskPrevious => self.do_previous(&pw),
            Screen::AskCurrent => self.do_current(&pw),
            _ => {}
        }
        ui.password_wipe(&mut pw);
        self.pw = pw; // the same buffer, now empty
        self.focus_next = true;
    }

    fn do_create(&mut self, pw: &str) {
        match verify_login_password(pw) {
            Verdict::Current => {}
            Verdict::NoPassword => {
                self.screen = self.locked_screen();
                return;
            }
            Verdict::NotCurrent => return self.msg = String::from("Not your login password"),
            Verdict::Wait(s) => return self.msg = wait_text(s),
            Verdict::Unknown => return self.msg = String::from("The system could not check the password."),
        }
        match Vault::create(pw.as_bytes(), KdfParams::DEFAULT, &mut secure_random) {
            Ok(v) => {
                self.vault = Some(v);
                match self.save() {
                    Ok(()) => {
                        let v = self.vault.take().unwrap();
                        self.enter_main(v, "Vault created");
                    }
                    Err(e) => {
                        self.vault = None;
                        self.msg = e;
                    }
                }
            }
            Err(e) => self.msg = String::from(explain(e)),
        }
    }

    fn do_unlock(&mut self, pw: &str) {
        if let Err(why) = self.check_storage(false) {
            return self.msg = why;
        }
        let file = match fs::read(&self.path) {
            Ok(f) => f,
            Err(e) => return self.msg = format!("Cannot read the vault: {}", e.message()),
        };
        // the system's check comes first: while it refuses to answer, the vault is not tried either
        let verdict = verify_login_password(pw);
        if let Verdict::Wait(s) = verdict {
            return self.msg = wait_text(s);
        }
        match (Vault::open(&file, pw.as_bytes()), verdict) {
            (Ok(v), Verdict::Current | Verdict::Unknown | Verdict::Wait(_)) => self.enter_main(v, ""),
            (Ok(v), Verdict::NoPassword) => self.enter_main(v, "No login password now; the vault uses the previous one"),
            (Ok(v), Verdict::NotCurrent) => {
                self.held_vault = Some(v);
                self.fails = 0;
                self.msg.clear();
                self.screen = Screen::AskCurrent;
            }
            (Err(Error::WrongPassword), Verdict::Current) => {
                self.held_new = Some(Secret::from_slice(pw.as_bytes()));
                self.fails = 0;
                self.msg.clear();
                self.screen = Screen::AskPrevious;
            }
            // the system counted this attempt, unless there is no login password to count against
            (Err(Error::WrongPassword), Verdict::NotCurrent) => self.msg = String::from("Wrong password"),
            (Err(Error::WrongPassword), _) => self.wrong("Wrong password"),
            (Err(e), _) => self.msg = String::from(explain(e)),
        }
    }

    /// The login password changed: `pw` should be the previous one. Re-wrap with the held current one.
    fn do_previous(&mut self, pw: &str) {
        if let Err(why) = self.check_storage(false) {
            return self.msg = why;
        }
        let file = match fs::read(&self.path) {
            Ok(f) => f,
            Err(e) => return self.msg = format!("Cannot read the vault: {}", e.message()),
        };
        match Vault::open(&file, pw.as_bytes()) {
            Ok(v) => {
                let new = self.held_new.take().unwrap_or_else(|| Secret::zeroed(0));
                self.rewrap_and_enter(v, new.as_bytes());
            }
            Err(Error::WrongPassword) => self.wrong("Not the previous password"),
            Err(e) => self.msg = String::from(explain(e)),
        }
    }

    /// The vault is open with the previous password: `pw` should be the current login password.
    fn do_current(&mut self, pw: &str) {
        match verify_login_password(pw) {
            Verdict::Current => {}
            Verdict::Wait(s) => return self.msg = wait_text(s),
            _ => return self.msg = String::from("Not your current login password"),
        }
        if let Some(v) = self.held_vault.take() {
            self.rewrap_and_enter(v, pw.as_bytes());
        }
    }

    fn rewrap_and_enter(&mut self, mut v: Vault, new_password: &[u8]) {
        if let Err(e) = v.rewrap(new_password, KdfParams::DEFAULT, &mut secure_random) {
            // still the user's vault and still open: only the update has to wait
            return self.enter_main(v, &format!("Vault still uses the previous password: {}", explain(e)));
        }
        self.vault = Some(v);
        let r = self.save();
        let v = self.vault.take().unwrap();
        match r {
            Ok(()) => self.enter_main(v, "Vault now uses the new password"),
            Err(e) => self.enter_main(v, &format!("Vault on disk still uses the previous password: {}", e)),
        }
    }

    /// A wrong password that only KeyApp can count: the system cannot check an old one.
    fn wrong(&mut self, text: &str) {
        self.fails += 1;
        self.msg = String::from(text);
        if self.fails >= 3 {
            // growing delay against guessing at the keyboard: 2, 4, 8 ... 30 seconds
            let secs = (1u32 << (self.fails - 2).min(5)).min(30);
            sys::sleep_ms(secs * 1000);
        }
    }

    // ---- main screen ----

    /// Rebuild the visible rows from the vault and the search text; keep the selection by id.
    fn refresh(&mut self) {
        let keep = self.selected_id();
        self.rows.clear();
        self.table.clear();
        if let Some(v) = &self.vault {
            let q = lower(&self.query);
            let kind = CATEGORIES[self.category];
            let mut hits: Vec<(String, u64)> = v
                .items()
                .iter()
                .filter(|i| kind.map_or(true, |k| i.kind == k))
                .filter(|i| q.is_empty() || lower(&i.title).contains(&q) || lower(&i.account).contains(&q) || lower(&i.url).contains(&q))
                .map(|i| (lower(&i.title), i.id))
                .collect();
            hits.sort();
            for (_, id) in hits {
                if let Some(i) = v.get(id) {
                    let title = if i.title.is_empty() { "(untitled)" } else { i.title.as_str() };
                    self.table.push(alloc::vec![String::from(title), i.account.clone()]);
                    self.rows.push(id);
                }
            }
        }
        self.shown_query = self.query.clone();
        self.selected = keep.and_then(|id| self.rows.iter().position(|r| *r == id));
    }

    fn selected_id(&self) -> Option<u64> {
        self.selected.and_then(|r| self.rows.get(r).copied())
    }

    fn select_id(&mut self, id: u64) {
        self.selected = self.rows.iter().position(|r| *r == id);
    }

    fn start_new(&mut self) {
        let keep = self.selected_id().or(self.form.return_to);
        self.form.wipe();
        self.form.return_to = keep;
        self.selected = None; // the new item is not in the list yet
        self.revealed = None;
        self.form.kind = KINDS.iter().position(|k| Some(*k) == CATEGORIES[self.category]).unwrap_or(0);
        self.mode = Mode::Edit;
        self.focus_next = true;
    }

    fn start_edit(&mut self, id: u64) {
        let Some(v) = &self.vault else { return };
        let (Some(it), Ok(secret), Ok(note)) = (v.get(id), v.secret(id), v.note(id)) else {
            self.status = String::from(explain(Error::Corrupt));
            return;
        };
        // never cut a value short: what does not fit into its field is not edited here
        let room = if it.kind == Kind::Login { PASSWORD_MAX } else { MAX_SECRET };
        if secret.len() > room {
            self.status = String::from("Secret too long to edit");
            return;
        }
        self.form.wipe();
        self.form.id = Some(id);
        self.form.kind = it.kind as usize;
        self.form.title.push_str(&it.title);
        self.form.account.push_str(&it.account);
        self.form.url.push_str(&it.url);
        if it.kind == Kind::Login {
            set_password(&mut self.form.secret.text, secret.as_str());
        } else {
            self.form.body.set_text(secret.as_str());
        }
        self.form.note.push_str(note.as_str());
        self.revealed = None;
        self.mode = Mode::Edit;
        self.focus_next = true;
    }

    fn save_form(&mut self) {
        let kind = KINDS[self.form.kind.min(KINDS.len() - 1)];
        if self.form.title.trim().is_empty() {
            self.status = String::from("Title required");
            return;
        }
        let secret: &str = if kind == Kind::Login { &self.form.secret.text } else { &self.form.body.text };
        let d = ItemData {
            kind,
            owner: "",
            title: self.form.title.trim(),
            account: if kind == Kind::Note { "" } else { self.form.account.trim() },
            url: if kind == Kind::Login { self.form.url.trim() } else { "" },
            secret: secret.as_bytes(),
            note: if kind == Kind::Note { b"" } else { self.form.note.as_bytes() },
        };
        let Some(v) = self.vault.as_mut() else { return };
        let r = match self.form.id {
            Some(id) => v.update(id, &d, now_secs(), &mut secure_random).map(|_| id),
            None => v.add(&d, now_secs(), &mut secure_random),
        };
        match r {
            Ok(id) => {
                self.status = match self.save() {
                    Ok(()) => String::from("Saved"),
                    Err(e) => format!("NOT saved to disk: {}", e),
                };
                self.form.wipe();
                self.mode = Mode::View;
                wipe_password(&mut self.query);
                if self.category != 0 && CATEGORIES[self.category] != Some(kind) {
                    self.category = 0; // the saved item stays in the list
                }
                self.refresh();
                self.select_id(id);
            }
            Err(e) => self.status = String::from(explain(e)),
        }
    }

    fn delete_selected(&mut self) {
        if let (Some(id), Some(v)) = (self.selected_id(), self.vault.as_mut()) {
            v.remove(id);
            self.status = match self.save() {
                Ok(()) => String::from("Deleted"),
                Err(e) => format!("NOT saved to disk: {}", e),
            };
            self.revealed = None;
            self.refresh();
            self.selected = None;
        }
    }

    fn reveal(&mut self, id: u64, now: u32) {
        if let Some(v) = &self.vault {
            match (v.secret(id), v.note(id)) {
                (Ok(s), Ok(n)) => self.revealed = Some((id, s, n, now)),
                _ => self.status = String::from(explain(Error::Corrupt)),
            }
        }
    }

    fn copy_secret(&mut self, id: u64) {
        if let Some(Ok(s)) = self.vault.as_ref().map(|v| v.secret(id)) {
            self.status = String::from(match sys::clipboard_set_secret(s.as_str(), CLIPBOARD_MS) {
                Ok(()) => "Copied",
                Err(_) => "Copy failed",
            });
        }
    }
}

// ---------------------------------------------------------------------- drawing

/// Stands for a secret that is not shown.
const MASK: &str = "************";

// Widths of the design board.
const USER_FIELD_W: i32 = 136;
const SECRET_FIELD_W: i32 = 136;
const PROMPT_W: i32 = 240; // the password field and its button on the lock and first-use screens
const LOCK_ICON: i32 = 64; // the largest picture an app icon has
/// The height of the box of a secure note, key or token in the form.
const SECRET_BOX_H: i32 = 80;
/// What the board leaves more between the box of a key and its buttons than between rows.
const KEY_BUTTONS_GAP: i32 = 2;
/// A shown login password of up to this many lines wraps inside its field; a longer one goes below the row.
const PASSWORD_LINES: usize = 4;
/// The most lines of a password in the form, where the field is wider.
const FORM_PASSWORD_LINES: usize = 8;
/// The window of the design board: 760 x 372 as framed on screen. Above the app's part are the frame line, the
/// title bar and the line under it; the bottom line of the frame lies over the app's last row.
const WINDOW_W: i32 = 760;
const WINDOW_H: i32 = 372 - (theme::BORDER + tokens::DS_TITLE_H + theme::BORDER);

const SIDEBAR_TOP: i32 = tokens::DS_SP2; // the space above the first category

/// The pixels a read-only field needs to show `text` in full.
fn field_w(text: &str) -> i32 {
    text_width(Font::Small, text) + 2 * (theme::BORDER + theme::CELL_PAD)
}

/// The height of a read-only field of `lines` lines; an empty one is as high as a field of one.
fn field_h(lines: usize) -> i32 {
    theme::CTRL_H + (lines.max(1) as i32 - 1) * font_height(Font::Small)
}

/// The lines of `text` as a read-only field `w` wide shows them.
fn field_lines(text: &str, w: i32, max: usize) -> Vec<&str> {
    hard_lines(text, w - field_w(""), char_width(Font::Small), max)
}

/// A field that only shows a value: the box of a text field, with no caret, selection or focus. The toolkit
/// has no such widget. The lines are drawn straight from the borrowed strings, so no copy of a secret is kept.
fn read_only_field(ui: &mut Ui, lines: &[&str], w: i32) {
    let r = ui.place(w, field_h(lines.len()));
    let lh = font_height(Font::Small);
    let y = r.y + (theme::CTRL_H - lh) / 2;
    let x = r.x + theme::BORDER + theme::CELL_PAD;
    let s = ui.canvas();
    s.rrect(r.x, r.y, r.w, r.h, theme::RADIUS, theme::line());
    s.rrect(r.x + theme::BORDER, r.y + theme::BORDER, r.w - 2 * theme::BORDER, r.h - 2 * theme::BORDER, theme::RADIUS - theme::BORDER, theme::bg());
    for (i, line) in lines.iter().enumerate() {
        s.text(Font::Small, x, y + i as i32 * lh, line, theme::fg());
    }
}

/// The height of a panel row that holds a read-only field of `lines` lines.
fn field_row_h(lines: usize) -> i32 {
    theme::ROW_H.max(field_h(lines) + theme::ROW_H - theme::CTRL_H)
}

/// The editor of a secure note, key or token, in a box; `masked` draws one `*` per character, and the text
/// can still be typed and pasted. A paste over the secret's limit is refused whole: the status bar says so.
fn secret_editor(ui: &mut Ui, app: &mut App, masked: bool, height: i32) {
    let ed = &mut app.form.body;
    if ed.is_masked() != masked {
        ed.set_masked(masked); // only on a change: it also scrolls back to the caret
    }
    ed.radius = theme::RADIUS; // round corners, and with them a frame in this window without margins
    ui.text_area(ed, height);
    if ed.take_paste_refused() {
        app.status = format!("Too long to paste: {} KB at most", MAX_SECRET / 1024);
    }
}

/// Width of a push button with this label (to right-align buttons in a row).
fn button_w(label: &str) -> i32 {
    text_width(Font::Small, label) + 2 * (theme::BTN_PAD + theme::BORDER)
}

/// The height `Ui::group` needs for `content` pixels.
fn panel_h(content: i32) -> i32 {
    font_height(Font::Small) / 2 + theme::PANEL_PAD_TOP + content + theme::PANEL_PAD_BOTTOM + 2 * theme::BORDER
}

/// The width inside a panel that fills the rest of the current column.
fn panel_inner_w(ui: &Ui) -> i32 {
    ui.width_available() - 2 * (theme::BORDER + theme::PANEL_PAD_X)
}

/// `text` as the lines of a box `width` wide, in a face `cell` pixels per character: broken at its line ends
/// and then by character, at most `max` lines. The lines borrow from `text`, so no copy of a secret is made.
fn hard_lines(text: &str, width: i32, cell: i32, max: usize) -> Vec<&str> {
    let per_line = (width / cell).max(1) as usize;
    let mut out = Vec::new();
    for line in text.lines() {
        let mut rest = line;
        while out.len() < max {
            let cut = rest.char_indices().nth(per_line).map_or(rest.len(), |(i, _)| i);
            out.push(&rest[..cut]);
            rest = &rest[cut..];
            if rest.is_empty() {
                break;
            }
        }
    }
    out
}

/// An error or state message, wrapped to the column.
fn error_text(ui: &mut Ui, text: &str) {
    for line in wrap_text(Font::Body, text, ui.width_available()) {
        ui.colored(&line, theme::text_red());
    }
}

/// The content of the detail pane, with the window padding around it (the pane itself runs edge to edge).
fn inset(ui: &mut Ui, f: impl FnOnce(&mut Ui)) {
    ui.spacer(theme::PAD_Y + theme::BORDER); // the board's panel starts one pixel below the padding
    ui.columns(theme::PAD_X, |_| {}, |ui| {
        let w = ui.width_available() - theme::PAD_X;
        ui.columns(w, f, |_| {});
    });
}

/// One line of text in the middle of the window.
fn centered_text(ui: &mut Ui, font: Font, text: &str, color: Color) {
    let r = ui.place(ui.w, font_height(font));
    let x = r.x + (r.w - text_width(font, text)) / 2;
    ui.canvas().text(font, x, r.y, text, color);
}

/// The lock and first-use screens, and the two that follow a changed login password: the app icon, what is
/// asked, the password field with its button, and below them what went wrong.
fn prompt_screen(ui: &mut Ui, app: &mut App) {
    let (heading, placeholder, button) = match app.screen {
        Screen::Create => ("Create your vault", "Login password", "Create"),
        Screen::AskPrevious => ("Login password changed", "Previous password", "Update"),
        Screen::AskCurrent => ("Login password changed", "Current password", "Update"),
        _ => ("KeyApp is locked", "Login password", "Unlock"),
    };
    let can_cancel = app.screen == Screen::AskPrevious || app.screen == Screen::AskCurrent;
    ui.edge_to_edge();
    ui.reserve_bottom(theme::STATUS_BAR_H);
    // What goes wrong is not counted: nothing moves when the line appears. Cancel stands below its room.
    let mut block = LOCK_ICON + theme::SP4 + font_height(Font::Bold) + theme::SP4 + theme::CTRL_H;
    if can_cancel {
        block += theme::SP2 + font_height(Font::Small) + theme::SP4 + theme::CTRL_H;
    }
    ui.spacer(((ui.height_available() - block) / 2).max(0));
    let r = ui.place(ui.w, LOCK_ICON);
    appicon::draw(ui.canvas(), r.x + (r.w - LOCK_ICON) / 2, r.y, LOCK_ICON, appicon::builtin("keyapp"), "keyapp", "KeyApp");
    ui.spacer(theme::SP4);
    centered_text(ui, Font::Bold, heading, theme::fg());
    ui.spacer(theme::SP4);
    if app.screen == Screen::Create && !app.random_ok {
        centered_text(ui, Font::Small, "No secure random source", theme::text_red());
        return;
    }
    if app.focus_next {
        ui.autofocus();
        app.focus_next = false;
    }
    let failed = app.busy.is_none() && !app.msg.is_empty();
    let (mut go, mut cancel) = (false, false);
    let left = (ui.w - PROMPT_W) / 2;
    ui.columns(left, |_| {}, |ui| {
        ui.columns(PROMPT_W, |ui| {
            let at = ui.place(0, 0);
            ui.row(|ui| {
                if failed {
                    ui.mark_error();
                }
                let (_, enter) = ui.password_input(&mut app.pw);
                go = ui.primary_button_enabled(button, app.busy.is_none()) || enter;
            });
            if app.pw.is_empty() {
                let y = at.y + (theme::CTRL_H - font_height(Font::Small)) / 2;
                ui.canvas().text(Font::Small, at.x + theme::BORDER + theme::CELL_PAD, y, placeholder, theme::text2());
            }
        }, |_| {});
    });
    // under the field, from its left edge
    ui.spacer(theme::SP2);
    let (text, color) = if app.busy.is_some() { ("Working...", theme::text2()) } else { (app.msg.as_str(), theme::text_red()) };
    let mut lines = wrap_text(Font::Small, text, ui.w - left - theme::PAD_X);
    if can_cancel && lines.is_empty() {
        lines.push(String::new()); // keeps the room, so that Cancel does not move either
    }
    for line in &lines {
        let r = ui.place(ui.w, font_height(Font::Small));
        ui.canvas().text(Font::Small, left, r.y, line, color);
    }
    if can_cancel {
        ui.spacer(theme::SP4);
        ui.row(|ui| {
            ui.spacer((ui.w - button_w("Cancel")) / 2);
            cancel = ui.button("Cancel");
        });
    }
    if cancel {
        app.lock();
    } else if go && app.busy.is_none() && !app.pw.is_empty() {
        app.busy = Some(ui.now); // checked `WORK_DELAY_MS` later, when "Working..." is on screen
        app.msg.clear();
    }
}

fn item_view(ui: &mut Ui, app: &mut App, id: u64) {
    let now = ui.now;
    let Some((kind, title, account, url, owner, modified)) = app.vault.as_ref().and_then(|v| v.get(id)).map(|i| (i.kind, i.title.clone(), i.account.clone(), i.url.clone(), i.owner.clone(), i.modified)) else {
        return;
    };
    let title = if title.is_empty() { "(untitled)" } else { title.as_str() };
    let secret = match &app.revealed {
        Some((rid, s, _, _)) if *rid == id => Some(s.as_str()),
        _ => None,
    };
    let note = match &app.revealed {
        Some((rid, _, n, _)) if *rid == id && !n.is_empty() => Some(n.as_str()),
        _ => None,
    };
    let shown = secret.is_some();
    let inner = panel_inner_w(ui);
    let line_h = font_height(Font::Body);
    let label = match kind {
        Kind::Login => "Password",
        Kind::Note => "Note",
        Kind::Key => "Secret",
    };
    let panel = fit_text(Font::Small, title, inner);
    let changed = date_text(modified);
    // A shown secret sits in the field of its row if it fits there (a login password may wrap in it),
    // otherwise on lines of its own below the row. A secure note is always shown on lines of its own.
    let toggle_label = if shown { "Hide" } else { "Show" };
    let buttons_w = button_w(toggle_label) + theme::ROW_GAP + button_w("Copy");
    let max = if kind == Kind::Login { PASSWORD_LINES } else { 1 };
    let per_line = ((SECRET_FIELD_W - field_w("")) / char_width(Font::Small)) as usize;
    let in_field = secret.map_or(true, |s| !s.contains('\n') && s.chars().count() <= per_line * max);
    let field = match secret {
        Some(s) if in_field => field_lines(s, SECRET_FIELD_W, max),
        _ => alloc::vec![MASK],
    };
    let lines = match secret {
        Some(s) if kind == Kind::Note || !in_field => hard_lines(s, inner, theme::CELL_W, 12),
        _ => Vec::new(),
    };
    // the rows of the design: the user above the secret; the website and the date of the last change below it
    let above = [("User", account.as_str())];
    let below = [("Website", url.as_str()), ("Changed", changed.as_str()), ("Stored by", owner.as_str())];
    let rows = above.iter().chain(&below).filter(|(_, v)| !v.is_empty()).count() as i32 + if kind == Kind::Note { 0 } else { 1 };
    // a secure note has no secret row: its buttons get a row of their own
    let note_rows = if kind != Kind::Note { 0 } else if shown { theme::ROW_H } else { 2 * theme::ROW_H };
    let field_extra = if kind != Kind::Note && in_field { field_row_h(field.len()) - theme::ROW_H } else { 0 };
    let height = rows * theme::ROW_H + field_extra + lines.len() as i32 * line_h + note_rows;
    let (mut toggle, mut copy) = (false, false);
    ui.group(&panel, panel_h(height), |ui| {
        for (name, value) in above {
            if !value.is_empty() {
                ui.row_h(theme::ROW_H, |ui| {
                    ui.label(name);
                    ui.push_right(USER_FIELD_W);
                    read_only_field(ui, &[&fit_text(Font::Small, value, USER_FIELD_W - field_w(""))], USER_FIELD_W);
                });
            }
        }
        if kind != Kind::Note {
            let h = if in_field { field_row_h(field.len()) } else { theme::ROW_H };
            ui.row_h(h, |ui| {
                ui.label(label);
                if in_field {
                    ui.push_right(SECRET_FIELD_W + theme::ROW_GAP + buttons_w);
                    read_only_field(ui, &field, SECRET_FIELD_W);
                } else {
                    ui.push_right(buttons_w);
                }
                toggle = ui.button(toggle_label);
                copy = ui.button("Copy");
            });
        } else if !shown {
            ui.value_row(label, MASK);
        }
        for line in &lines {
            ui.label(line);
        }
        for (name, value) in below {
            if value.is_empty() {
                continue;
            }
            if name != "Website" {
                ui.value_row(name, value);
                continue;
            }
            ui.row_h(theme::ROW_H, |ui| {
                ui.label(name);
                let room = inner - text_width(Font::Body, name) - theme::LABEL_GAP;
                let value = fit_text(Font::Body, value, room);
                ui.push_right(text_width(Font::Body, &value));
                ui.colored(&value, theme::text_blue());
            });
        }
        if kind == Kind::Note {
            ui.row_h(theme::ROW_H, |ui| {
                ui.push_right(buttons_w);
                toggle = ui.button(toggle_label);
                copy = ui.button("Copy");
            });
        }
    });
    if let Some(n) = note.filter(|_| kind != Kind::Note) {
        let lines = hard_lines(n, inner, theme::CELL_W, 4);
        ui.spacer(theme::PANEL_GAP);
        ui.group("Note", panel_h(lines.len() as i32 * line_h), |ui| {
            for line in &lines {
                ui.label(line);
            }
        });
    }
    if toggle {
        if shown {
            app.revealed = None;
        } else {
            app.reveal(id, now);
        }
    }
    if copy {
        app.copy_secret(id);
    }
}

fn item_form(ui: &mut Ui, app: &mut App) {
    let new = app.form.id.is_none();
    let before = app.form.kind;
    let kind = before;
    let shown = app.form.show;
    // a shown password is only looked at, in a read-only field: the ordinary text field would keep copies of
    // what is typed into it
    let password_h = if kind == 0 && shown {
        field_row_h(field_lines(&app.form.secret.text, theme::FIELD_W, FORM_PASSWORD_LINES).len())
    } else {
        theme::ROW_H
    };
    // rows of the panel that are there for every item of the kind, and the height of the secret's own part
    let rows = match kind {
        0 => 7, // type, title, account, URL, password, buttons, note
        1 => 2, // type, title
        _ => 6, // type, title, account, secret, buttons, note
    };
    let fixed = rows * theme::ROW_H + password_h - theme::ROW_H;
    let area = match kind {
        0 => 0,
        1 => SECRET_BOX_H,
        _ => SECRET_BOX_H + KEY_BUTTONS_GAP,
    };
    let toggle_label = if shown { "Hide" } else { "Show" };
    let (mut save, mut cancel, mut generate) = (false, false, false);
    ui.group(if new { "New item" } else { "Edit item" }, panel_h(fixed + area), |ui| {
        ui.segmented_row("Type", &KIND_NAMES, &mut app.form.kind);
        ui.label_row("Title", |ui| {
            if app.focus_next {
                ui.autofocus();
                app.focus_next = false;
            }
            ui.text_input(&mut app.form.title);
        });
        if kind == 1 {
            secret_editor(ui, app, false, area);
            return;
        }
        ui.label_row("User", |ui| {
            ui.text_input(&mut app.form.account);
        });
        if kind == 0 {
            ui.label_row("Website", |ui| {
                ui.text_input(&mut app.form.url);
            });
            // both branches take one widget id, so that the widgets after them keep their state
            if shown {
                ui.row_h(password_h, |ui| {
                    ui.label("Password");
                    ui.push_right(theme::FIELD_W);
                    read_only_field(ui, &field_lines(&app.form.secret.text, theme::FIELD_W, FORM_PASSWORD_LINES), theme::FIELD_W);
                });
            } else {
                ui.label_row("Password", |ui| {
                    ui.password_input(&mut app.form.secret.text);
                });
            }
        } else {
            ui.id_skip(1);
            ui.value_row("Secret", "");
            secret_editor(ui, app, !shown, SECRET_BOX_H);
            ui.spacer(KEY_BUTTONS_GAP);
        }
        ui.row_h(theme::ROW_H, |ui| {
            ui.push_right(button_w(toggle_label) + theme::ROW_GAP + button_w("Generate"));
            if ui.button(toggle_label) {
                app.form.show = !app.form.show;
            }
            generate = ui.button("Generate");
        });
        ui.label_row("Note", |ui| {
            ui.text_input(&mut app.form.note);
        });
    });
    ui.spacer(theme::PANEL_GAP);
    ui.row(|ui| {
        ui.push_right(button_w("Cancel") + theme::ROW_GAP + button_w("Save"));
        cancel = ui.button("Cancel");
        save = ui.primary_button("Save");
    });
    if before != app.form.kind {
        app.form.kind_changed(before);
        ui.request_frame(); // the panel above was drawn for the kind it had
    }
    if generate {
        match generate_password(20, Charset::ALL, &mut secure_random) {
            Ok(p) => {
                if kind == 0 {
                    set_password(&mut app.form.secret.text, p.as_str());
                } else {
                    app.form.body.set_text(p.as_str());
                }
            }
            Err(e) => app.status = String::from(explain(e)),
        }
    }
    if save || ui.ctrl_key('s') {
        app.save_form();
    } else if cancel {
        if let Some(id) = app.form.return_to {
            app.select_id(id);
        }
        app.form.wipe();
        app.mode = Mode::View;
    }
}

/// The Lock panel: the idle time of `AUTOLOCK_CHOICES`, stored in the system setting. It needs no random
/// bytes, so it also works while the vault is read-only.
fn autolock_pane(ui: &mut Ui, app: &mut App) {
    let current = autolock_min();
    let known = AUTOLOCK_CHOICES.iter().position(|c| c.0 == current);
    // a time set outside KeyApp is listed too, so that the dropdown shows what applies
    let other = format!("{} min", current);
    let mut names: Vec<&str> = AUTOLOCK_CHOICES.iter().map(|c| c.1).collect();
    if known.is_none() {
        names.push(&other);
    }
    let mut choice = known.unwrap_or(AUTOLOCK_CHOICES.len());
    let mut picked = false;
    let mut done = false;
    ui.group("Lock", panel_h(theme::ROW_H), |ui| {
        ui.label_row("Lock after", |ui| picked = ui.dropdown(&names, &mut choice));
    });
    ui.spacer(theme::PANEL_GAP);
    ui.row(|ui| {
        ui.push_right(button_w("Done"));
        done = ui.button("Done");
    });
    if let Some((minutes, _)) = AUTOLOCK_CHOICES.get(choice).filter(|_| picked) {
        app.status = if settings::set_int(AUTOLOCK_KEY, *minutes) { String::new() } else { String::from("Save failed: auto-lock time") };
    }
    if done {
        app.mode = Mode::View;
    }
}

/// Add, Edit, Delete and, at the right, the search field, the options button and Lock. Returns whether Lock
/// was pressed.
fn toolbar(ui: &mut Ui, app: &mut App) -> bool {
    let viewing = app.mode == Mode::View && app.selected.is_some();
    let (mut add, mut edit, mut delete, mut lock) = (false, false, false, false);
    ui.toolbar(|ui| {
        // a read-only vault has no Add, Edit and Delete at all
        if app.random_ok {
            add = ui.primary_button("Add");
            edit = ui.button_enabled("Edit", viewing);
            delete = ui.button_enabled("Delete", viewing);
        }
        ui.push_right(theme::SEARCH_W + theme::ICON_BTN_W + button_w("Lock") + 2 * theme::ROW_GAP);
        ui.search_field(&mut app.query, "Search");
        let x = ui.w - theme::TOOLBAR_PAD_X - ui.width_available();
        let y = (theme::TOOLBAR_H - theme::CTRL_H) / 2;
        let open = matches!(app.menu, Some((_, _, MenuKind::Options)));
        if ui.icon_button_toggled(Icon::None, open) {
            // the menu ends where the button does; it has its least width, `MENU_W`
            let left = x + theme::ICON_BTN_W - theme::MENU_W;
            app.menu = Some((left, y + theme::CTRL_H + theme::SP1, MenuKind::Options));
        }
        // the glyph has no 10 px form for `icon_button` to draw
        let ink = if open { theme::on_accent() } else { theme::fg() };
        ui.canvas().icon12("quick", x + (theme::ICON_BTN_W - theme::ICON) / 2, y + (theme::CTRL_H - theme::ICON) / 2, ink);
        lock = ui.button("Lock");
    });
    if add {
        app.start_new();
    }
    if edit {
        if let Some(id) = app.selected_id() {
            app.start_edit(id);
        }
    }
    if delete {
        app.mode = Mode::ConfirmDelete;
    }
    lock
}

/// Draw the open context menu and do what was chosen in it. Call it last in the frame.
fn context_menu(ui: &mut Ui, app: &mut App) {
    let Some((x, y, kind)) = app.menu else { return };
    let selected = app.selected_id();
    let viewing = app.mode == Mode::View;
    // "!" marks an entry that cannot be chosen, "-" is a separator
    let copy = (if selected.is_some() { "Copy secret" } else { "!Copy secret" }, Some(Action::Copy));
    let entries = match kind {
        MenuKind::Options => alloc::vec![("Auto-lock...", Some(Action::AutoLock))],
        MenuKind::Item if app.random_ok => alloc::vec![
            (if viewing { "Edit\tCtrl+E" } else { "!Edit" }, Some(Action::Edit)),
            copy,
            ("-", None),
            (if viewing { "Delete" } else { "!Delete" }, Some(Action::Delete)),
        ],
        MenuKind::Item => alloc::vec![copy],
    };
    let labels: Vec<&str> = entries.iter().map(|e| e.0).collect();
    let Some(choice) = ui.popup_menu(x, y, &labels) else { return };
    app.menu = None;
    match (choice.and_then(|i| entries.get(i)).and_then(|e| e.1), selected) {
        (Some(Action::Edit), Some(id)) => app.start_edit(id),
        (Some(Action::Copy), Some(id)) => app.copy_secret(id),
        (Some(Action::Delete), Some(_)) => app.mode = Mode::ConfirmDelete,
        (Some(Action::AutoLock), _) => {
            app.form.wipe();
            app.revealed = None;
            app.mode = Mode::AutoLock;
        }
        _ => {}
    }
    ui.request_frame(); // what was drawn above is from before the choice
}

/// The selection moved, by the list or the sidebar: nothing of the previous item stays on screen.
fn selection_changed(app: &mut App) {
    app.revealed = None;
    app.status.clear();
    if app.mode == Mode::Edit {
        app.form.wipe();
    }
    if app.mode != Mode::ConfirmDelete {
        app.mode = Mode::View;
    }
}

fn main_screen(ui: &mut Ui, app: &mut App) {
    if !ui.modal_open() && app.random_ok {
        if ui.ctrl_key('n') {
            app.start_new();
        }
        if let (true, Mode::View, Some(id)) = (ui.ctrl_key('e'), app.mode, app.selected_id()) {
            app.start_edit(id);
        }
    }
    ui.edge_to_edge();
    let clicked_lock = toolbar(ui, app);
    ui.reserve_bottom(theme::STATUS_BAR_H);
    // the sidebar writes it, the rest of the window reads it: both closures of `columns` exist at once
    let category = core::cell::Cell::new(app.category);
    ui.columns(
        tokens::DS_KEYAPP_SIDEBAR_W + theme::BORDER, // 128 px of content, then its line
        |ui| {
            let mut row = category.get();
            // the sidebar fills its column from where it starts: the space above it is filled here
            let at = ui.place(0, 0);
            let w = ui.width_available();
            ui.canvas().fill(at.x, at.y, w, SIDEBAR_TOP, theme::bar_bg());
            ui.canvas().fill(at.x + w - theme::BORDER, at.y, theme::BORDER, SIDEBAR_TOP, theme::line());
            ui.spacer(SIDEBAR_TOP);
            ui.sidebar_plain(&["All items", "Passwords", "Keys", "Secure notes"], &mut row);
            category.set(row);
        },
        |ui| {
            if category.get() != app.category {
                app.category = category.get();
                let before = app.selected_id();
                app.refresh();
                if app.selected_id() != before {
                    selection_changed(app);
                }
            }
            let before = app.selected;
            let list_w = tokens::DS_KEYAPP_LIST_W; // the content; the line comes after it
            let shared = core::cell::RefCell::new(&mut *app);
            ui.columns(
                list_w + theme::BORDER,
                |ui| {
                    let app = &mut **shared.borrow_mut();
                    let at = ui.place(0, 0);
                    let h = ui.height_available();
                    let cols = [("Name", FILL, false), ("Account", ACCOUNT_COL_W, false)];
                    let icons = alloc::vec![Icon::Key; app.table.len()];
                    let mut event = TableEvent::None;
                    ui.columns(
                        list_w,
                        |ui| {
                            let opts = TableOpts { header: false, row_h: ITEM_ROW_H, dim_small: Some(1), first_yields: true };
                            event = ui.table_view_with(&cols, &app.table, &icons, &mut app.selected, None, FILL, opts);
                        },
                        |_| {},
                    );
                    // a click below the last row does not drop the selection
                    app.selected = app.selected.or(before);
                    if let TableEvent::Menu(Some(_)) = event {
                        app.menu = Some((ui.mouse.0, ui.mouse.1, MenuKind::Item));
                    }
                    ui.canvas().fill(at.x + list_w, at.y, theme::BORDER, h, theme::line());
                    if app.selected != before {
                        selection_changed(app);
                    }
                },
                |ui| {
                    let app = &mut **shared.borrow_mut();
                    inset(ui, |ui| {
                        if !app.random_ok {
                            error_text(ui, "Read-only: no secure random source");
                        }
                        match (app.mode, app.selected_id()) {
                            (Mode::Edit, _) => item_form(ui, app),
                            (Mode::AutoLock, _) => autolock_pane(ui, app),
                            (_, Some(id)) => item_view(ui, app, id),
                            _ => {}
                        }
                    });
                },
            );
        },
    );
    if app.query != app.shown_query {
        let before = app.selected_id();
        app.refresh();
        if app.selected_id() != before {
            selection_changed(app);
        }
    }
    let count = app.vault.as_ref().map(|v| v.items().len()).unwrap_or(0);
    let info = if app.status.is_empty() { format!("{} item{}", count, if count == 1 { "" } else { "s" }) } else { app.status.clone() };
    ui.status_bar_parts(&info, "Unlocked", !app.status.is_empty() && !STATUS_OK.contains(&app.status.as_str()));
    if app.mode == Mode::ConfirmDelete {
        let title = app.selected_id().and_then(|id| app.vault.as_ref().and_then(|v| v.get(id)).map(|i| i.title.clone())).unwrap_or_default();
        match ui.dialog_danger(&format!("Delete \"{}\"?", title), "This cannot be undone.", &["Cancel", "Delete"]) {
            Some(1) => {
                app.mode = Mode::View;
                app.delete_selected();
            }
            Some(_) => app.mode = Mode::View,
            None => {}
        }
    }
    context_menu(ui, app);
    if clicked_lock {
        app.lock();
    }
}

/// Ask for the next run of the closure where something changes without input: a password to be checked,
/// the end of the time a secret is shown, and the auto-lock. Called every frame.
fn schedule(ui: &mut Ui, app: &App) {
    if app.busy.is_some() {
        ui.request_frame_in(WORK_DELAY_MS);
        return;
    }
    if app.screen != Screen::Main && app.screen != Screen::AskPrevious && app.screen != Screen::AskCurrent {
        return;
    }
    let now = ui.now;
    let left = |since: u32, after: u32| after.saturating_sub(now.wrapping_sub(since)).max(1);
    let idle_ms = autolock_min() as u32 * 60_000;
    let lock = (idle_ms > 0).then(|| left(app.last_activity, idle_ms));
    let hide = app.revealed.as_ref().map(|(_, _, _, at)| left(*at, REVEAL_MS));
    if let Some(ms) = lock.into_iter().chain(hide).min() {
        ui.request_frame_in(ms);
    }
}

pub fn main(_args: Vec<String>) {
    let mut app = App::new();
    ui::run("KeyApp", WINDOW_W, WINDOW_H, |ui| {
        ui.menubar("KeyApp", &[]); // no menus: the toolbar and the context menus hold the actions
        if !ui.modal_open() && ui.ctrl_key('w') {
            ui.request_close();
        }
        let lock_key = !ui.modal_open() && ui.ctrl_key('l');
        // activity, idle lock, timers
        let now = ui.now;
        if ui.key_pressed().is_some() || ui.mouse != app.last_mouse || ui.mouse_down {
            app.last_activity = now;
            app.last_mouse = ui.mouse;
        }
        let idle_min = autolock_min() as u32;
        let idle = idle_min > 0 && now.wrapping_sub(app.last_activity) >= idle_min * 60_000;
        // keys are held on the unlocked screens; a lock of the screen also empties a half-typed password
        let holds_keys = matches!(app.screen, Screen::Main | Screen::AskPrevious | Screen::AskCurrent);
        let holds_input = app.busy.is_some() || !app.pw.is_empty();
        let locked = session_locked_since(app.locks);
        if ((holds_keys || holds_input) && locked) || (holds_keys && (idle || lock_key)) {
            app.lock();
        } else if locked {
            app.locks = sys::lock_count(); // nothing to wipe; what is typed from now on is kept
        }
        if matches!(&app.revealed, Some((_, _, _, at)) if now.wrapping_sub(*at) >= REVEAL_MS) {
            app.revealed = None;
        }
        if app.busy.is_some_and(|since| ui.now.wrapping_sub(since) >= WORK_DELAY_MS) {
            app.submit(ui);
            app.busy = None;
            app.last_activity = ui.now;
        }
        if app.screen == Screen::Main {
            main_screen(ui, &mut app);
        } else if app.screen == Screen::Blocked {
            ui.bold("KeyApp cannot open the vault");
            error_text(ui, &app.blocked);
            ui.status_bar_parts("", "Locked", false);
        } else {
            prompt_screen(ui, &mut app);
            ui.status_bar_parts("", "Locked", false);
        }
        schedule(ui, &app);
    });
    app.lock(); // however the window was closed: wipe the keys, take back a copied secret
}
