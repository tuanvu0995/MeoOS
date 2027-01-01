//! What KeyApp's window (keyapp.rs) and its question over another app (keyask.rs) share: the calls only KeyApp
//! may make (include/keyapp.h), and the one way the vault file is written. Both programs can run at once, so a
//! change is always made to what is on disk now, under the vault's lock (`commit`).
use meokit::fs;
use meokit::sys;
use alloc::format;
use alloc::string::String;
use core::ffi::{c_char, c_int};
use keyvault::{Error, Secret, Vault};

extern "C" {
    fn keyapp_account(name: *mut u8, max: usize) -> c_int;
    fn keyapp_verify_password(password: *const c_char, wait_s: *mut c_int) -> c_int;
    fn keyapp_vault_dir(dir: *mut u8, max: usize, create: c_int) -> c_int;
    fn keyapp_ctl(op: c_int) -> c_int;
}

const CTL_LOCK: c_int = 0; // KEYAPP_CTL_*
const CTL_UNLOCK: c_int = 1;
const CTL_FORGET: c_int = 2;
const LOCK_TRIES: u32 = 40; // a save of the other program takes far less than these 2 s
const LOCK_WAIT_MS: u32 = 50;
pub(crate) const VAULT_MAX: usize = 4 * 1024 * 1024; // what `fs::read` takes: a larger file could not be opened again

/// SEAM (network thread): the secure random source, the kernel generator behind `random::fill`.
/// false = it has no hardware entropy: the buffer must not be used and nothing falls back to a weaker source.
pub(crate) fn secure_random(buf: &mut [u8]) -> bool {
    meokit::random::fill(buf)
}

pub(crate) fn random_available() -> bool {
    let mut probe = [0u8; 1];
    secure_random(&mut probe)
}

#[derive(PartialEq, Clone, Copy)]
pub(crate) enum Verdict {
    Current,
    NotCurrent,
    NoPassword,
    /// Too many wrong passwords: the system did not check this one; seconds until it will.
    Wait(u32),
    Unknown,
}

pub(crate) fn wait_text(secs: u32) -> String {
    format!("Too many wrong passwords. Wait {} s.", secs.max(1))
}

/// Name of the account KeyApp runs for (empty = the system cannot tell), and whether it has no login password.
pub(crate) fn account() -> (String, bool) {
    let mut name = [0u8; 32];
    let r = unsafe { keyapp_account(name.as_mut_ptr(), name.len()) };
    let n = name.iter().position(|&c| c == 0).unwrap_or(0);
    (String::from_utf8_lossy(&name[..n]).into_owned(), r == 2)
}

/// Is this the current login password of the user who runs KeyApp? The system counts wrong attempts per
/// account and makes each next one wait longer (`session_verify`, through lib/keyapp_sys.c).
pub(crate) fn verify_login_password(password: &str) -> Verdict {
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
pub(crate) fn session_locked_since(locks: u32) -> bool {
    sys::lock_count() != locks || sys::session_status() != sys::Session::Active
}

/// What `keyapp_vault_dir` found (include/keyapp.h).
#[derive(PartialEq, Clone, Copy)]
pub(crate) enum Storage {
    Ready,
    Missing,
    UnsafeDir,
    UnsafeFile,
    Failed(i32),
}

/// The folder of this user's vault, checked and, with `create`, made by the system.
/// It is the one place that decides where a vault lives and the only step that needs more rights than the
/// user has. Existing folders and files are only checked, never changed.
pub(crate) fn vault_dir(create: bool) -> (String, Storage) {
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

/// Where the calling user's vault is: (vault.kv, vault.tmp). Both empty paths' folder is "" when the system
/// gave none.
pub(crate) fn vault_paths() -> (String, String) {
    let (dir, _) = vault_dir(false);
    (fs::join(&dir, "vault.kv"), fs::join(&dir, "vault.tmp"))
}

/// Refuse to use a vault folder or file that is not this user's alone (or that cannot be made).
pub(crate) fn check_storage(path: &str, user: &str, create: bool) -> Result<(), String> {
    let dir = fs::parent(path);
    match vault_dir(create).1 {
        Storage::Ready => Ok(()),
        Storage::Missing if !create => Ok(()),
        Storage::Missing => Err(format!("Cannot create {}.", dir)),
        Storage::UnsafeDir => Err(format!("Wrong owner or permissions on {} or above it (expected: owner {}, mode 0700, under folders of root)", dir, user)),
        Storage::UnsafeFile => Err(format!("Wrong owner or permissions on {} (expected: owner {}, mode 0600)", path, user)),
        Storage::Failed(e) => Err(format!("Cannot prepare the vault folder {}: {}", dir, fs::Error(e).message())),
    }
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

fn take_lock() -> bool {
    for _ in 0..LOCK_TRIES {
        if unsafe { keyapp_ctl(CTL_LOCK) } == 0 {
            return true;
        }
        sys::sleep_ms(LOCK_WAIT_MS);
    }
    false
}

fn unlock() {
    unsafe { keyapp_ctl(CTL_UNLOCK) };
}

/// End the "keyapp ask" that holds this user's vault open, if there is one.
pub(crate) fn forget_held_key() {
    unsafe { keyapp_ctl(CTL_FORGET) };
}

/// Remove what an interrupted save left, unless a save is going on right now.
pub(crate) fn remove_leftover(tmp: &str) {
    if unsafe { keyapp_ctl(CTL_LOCK) } == 0 {
        let _ = fs::remove(tmp);
        unlock();
    }
}

/// Apply `change` to the vault as it is on disk and write it: a complete new file, then an atomic rename over
/// the old one. `vault` takes over what another program saved first. Nothing is written when the file can no
/// longer be opened with the key held, or when `change` fails.
pub(crate) fn commit<T>(vault: &mut Vault, path: &str, tmp: &str, user: &str, change: impl FnOnce(&mut Vault) -> Result<T, Error>) -> Result<T, String> {
    check_storage(path, user, true)?;
    if !take_lock() {
        return Err(String::from("The vault is busy"));
    }
    let r = commit_locked(vault, path, tmp, change);
    unlock();
    r
}

fn commit_locked<T>(vault: &mut Vault, path: &str, tmp: &str, change: impl FnOnce(&mut Vault) -> Result<T, Error>) -> Result<T, String> {
    match fs::read(path) {
        Ok(file) => vault.reload(&file).map_err(|e| match e {
            Error::WrongPassword => String::from("The vault was changed elsewhere; lock and open it again"),
            e => String::from(explain(e)),
        })?,
        // a vault that was never written has no file yet; one that was must still be there
        Err(_) if vault.generation() == 0 && !fs::exists(path) => {}
        Err(e) => return Err(format!("Cannot read the vault: {}", e.message())),
    }
    let value = change(vault).map_err(|e| String::from(explain(e)))?;
    let bytes = vault.to_bytes(&mut secure_random).map_err(|e| String::from(explain(e)))?;
    if bytes.len() > VAULT_MAX {
        return Err(String::from("The vault is full (4 MB)"));
    }
    write_private(tmp, &bytes).map_err(|e| format!("Cannot write the vault: {}", e))?;
    fs::rename(tmp, path).map_err(|e| {
        let _ = fs::remove(tmp);
        format!("Cannot replace the vault: {}", e.message())
    })?;
    Ok(value)
}

pub(crate) fn explain(e: Error) -> &'static str {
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
