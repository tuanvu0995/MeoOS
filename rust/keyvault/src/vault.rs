//! The vault: header with key slots, one encrypted body, items with individually sealed secrets.
//! Format and rationale: docs/security/keyapp-design.md, sections 3 and 4.

use crate::mono::{self, Secret, KEY_LEN, MAC_LEN, NONCE_LEN};
use alloc::string::String;
use alloc::vec::Vec;

/// Random source: fill the buffer with cryptographically secure bytes; false = no secure source
/// (the buffer must then not be used).
pub type Rng<'a> = &'a mut dyn FnMut(&mut [u8]) -> bool;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// Not a vault file, or a damaged header.
    Format,
    /// A vault written by a newer KeyApp.
    Version,
    /// No key slot opens with this password.
    WrongPassword,
    /// The password is right but the content was altered or damaged.
    Corrupt,
    /// The secure random source failed: nothing was changed.
    Rng,
    /// Not enough memory for the key derivation.
    NoMemory,
    /// A field or the vault is larger than the limits below.
    TooLarge,
    NotFound,
}

pub const MAX_FIELD: usize = 1024; // title, account, url, owner
/// Secret and note of an item that is added or changed. The same as what KeyApp's secret editor holds.
pub const MAX_SECRET: usize = 16 * 1024;
/// What format version 1 allows for them: a file with larger ones, up to this, is still read.
pub(crate) const READ_MAX_SECRET: usize = 64 * 1024;
pub const MAX_ITEMS: usize = 10_000;

const MAGIC: &[u8; 4] = b"C3KV";
const VERSION: u16 = 1;
const HEADER_LEN: usize = 32;
const SLOT_LEN: usize = 104;
const SLOT_AD_LEN: usize = 32; // type, reserved, KDF parameters, salt
const MAX_SLOTS: usize = 4;
const SLOT_PASSWORD: u8 = 1;
const SEAL_OVERHEAD: usize = NONCE_LEN + MAC_LEN + 4;
const BODY_PAD: usize = 256;
const FIELD_SECRET: u8 = 1;
const FIELD_NOTE: u8 = 2;

/// Argon2id cost. `kib` is the memory in KiB.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KdfParams {
    pub kib: u32,
    pub passes: u32,
    pub lanes: u32,
}

impl KdfParams {
    /// 19 MiB, 2 passes, 1 lane: the OWASP minimum for Argon2id.
    pub const DEFAULT: KdfParams = KdfParams { kib: 19456, passes: 2, lanes: 1 };

    /// Bounds that a file is allowed to ask for (a hostile file must not cause unbounded work).
    fn acceptable(&self) -> bool {
        (1..=4).contains(&self.lanes) && (1..=16).contains(&self.passes) && self.kib >= 8 * self.lanes && self.kib <= 262_144
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Login = 0,
    Note = 1,
    Key = 2,
}

impl Kind {
    fn from_u8(v: u8) -> Option<Kind> {
        match v {
            0 => Some(Kind::Login),
            1 => Some(Kind::Note),
            2 => Some(Kind::Key),
            _ => None,
        }
    }
}

#[derive(Clone)]
struct Sealed {
    nonce: [u8; NONCE_LEN],
    mac: [u8; MAC_LEN],
    ct: Vec<u8>,
}

/// One entry. The descriptive fields are readable while the vault is unlocked; the secret and the note
/// stay encrypted in memory until `Vault::secret` / `Vault::note` is called.
pub struct Item {
    pub id: u64,
    pub kind: Kind,
    /// Seconds since 1970, or 0 if the clock was not set.
    pub created: u64,
    pub modified: u64,
    /// App id of the owning app; empty for items the user created in KeyApp.
    pub owner: String,
    /// Title (for app items: the service name).
    pub title: String,
    pub account: String,
    pub url: String,
    secret: Sealed,
    note: Sealed,
}

impl Drop for Item {
    fn drop(&mut self) {
        for s in [&mut self.owner, &mut self.title, &mut self.account, &mut self.url] {
            // wiping with zero bytes keeps the string valid UTF-8
            mono::wipe(unsafe { s.as_bytes_mut() });
        }
    }
}

/// What the caller supplies to add or change an item.
pub struct ItemData<'a> {
    pub kind: Kind,
    pub owner: &'a str,
    pub title: &'a str,
    pub account: &'a str,
    pub url: &'a str,
    pub secret: &'a [u8],
    pub note: &'a [u8],
}

impl ItemData<'_> {
    fn check(&self) -> Result<(), Error> {
        if self.owner.len() > MAX_FIELD || self.title.len() > MAX_FIELD || self.account.len() > MAX_FIELD || self.url.len() > MAX_FIELD {
            return Err(Error::TooLarge);
        }
        if self.secret.len() > MAX_SECRET || self.note.len() > MAX_SECRET {
            return Err(Error::TooLarge);
        }
        Ok(())
    }
}

#[derive(Clone)]
struct Slot {
    raw: [u8; SLOT_LEN],
}

impl Slot {
    fn kind(&self) -> u8 {
        self.raw[0]
    }
    fn params(&self) -> KdfParams {
        KdfParams { kib: le32(&self.raw[4..]), passes: le32(&self.raw[8..]), lanes: le32(&self.raw[12..]) }
    }
    fn salt(&self) -> &[u8] {
        &self.raw[16..32]
    }
    fn nonce(&self) -> [u8; NONCE_LEN] {
        self.raw[32..56].try_into().unwrap()
    }
    fn mac(&self) -> [u8; MAC_LEN] {
        self.raw[56..72].try_into().unwrap()
    }
    fn wrapped(&self) -> &[u8] {
        &self.raw[72..104]
    }
}

/// An unlocked vault. Dropping it wipes the master key and the items: that is "lock".
pub struct Vault {
    vault_id: [u8; 16],
    generation: u64,
    slots: Vec<Slot>,
    master: Secret,
    items: Vec<Item>,
    next_id: u64,
}

fn le32(b: &[u8]) -> u32 {
    u32::from_le_bytes(b[..4].try_into().unwrap())
}
fn le64(b: &[u8]) -> u64 {
    u64::from_le_bytes(b[..8].try_into().unwrap())
}

fn random<const N: usize>(rng: Rng) -> Result<[u8; N], Error> {
    let mut b = [0u8; N];
    if rng(&mut b) {
        Ok(b)
    } else {
        Err(Error::Rng)
    }
}

fn slot_ad(vault_id: &[u8; 16], slot_head: &[u8]) -> Vec<u8> {
    let mut ad = Vec::with_capacity(9 + 6 + 16 + SLOT_AD_LEN);
    ad.extend_from_slice(b"C3KV-slot");
    ad.extend_from_slice(MAGIC);
    ad.extend_from_slice(&VERSION.to_le_bytes());
    ad.extend_from_slice(vault_id);
    ad.extend_from_slice(&slot_head[..SLOT_AD_LEN]);
    ad
}

fn body_ad(header: &[u8]) -> Vec<u8> {
    let mut ad = Vec::with_capacity(9 + HEADER_LEN);
    ad.extend_from_slice(b"C3KV-body");
    ad.extend_from_slice(&header[..HEADER_LEN]);
    ad
}

fn item_ad(vault_id: &[u8; 16], id: u64, field: u8) -> [u8; 34] {
    let mut ad = [0u8; 34];
    ad[..9].copy_from_slice(b"C3KV-item");
    ad[9..25].copy_from_slice(vault_id);
    ad[25..33].copy_from_slice(&id.to_le_bytes());
    ad[33] = field;
    ad
}

/// Derive the key-encryption key of a password slot.
fn kek(password: &[u8], salt: &[u8], p: KdfParams) -> Result<Secret, Error> {
    mono::argon2id(password, salt, p.kib, p.passes, p.lanes, &[], &[], KEY_LEN).ok_or(Error::NoMemory)
}

fn make_password_slot(vault_id: &[u8; 16], master: &Secret, password: &[u8], params: KdfParams, rng: Rng) -> Result<Slot, Error> {
    if !params.acceptable() {
        return Err(Error::Format);
    }
    let salt: [u8; 16] = random(rng)?;
    let nonce: [u8; NONCE_LEN] = random(rng)?;
    let mut raw = [0u8; SLOT_LEN];
    raw[0] = SLOT_PASSWORD;
    raw[4..8].copy_from_slice(&params.kib.to_le_bytes());
    raw[8..12].copy_from_slice(&params.passes.to_le_bytes());
    raw[12..16].copy_from_slice(&params.lanes.to_le_bytes());
    raw[16..32].copy_from_slice(&salt);
    raw[32..56].copy_from_slice(&nonce);
    let key = kek(password, &salt, params)?;
    let (ct, mac) = mono::seal(key.as_bytes(), &nonce, &slot_ad(vault_id, &raw), master.as_bytes());
    raw[56..72].copy_from_slice(&mac);
    raw[72..104].copy_from_slice(&ct);
    let slot = Slot { raw };
    Ok(slot)
}

struct Reader<'a> {
    b: &'a [u8],
    pos: usize,
}

impl<'a> Reader<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8], Error> {
        if n > self.b.len() - self.pos {
            return Err(Error::Corrupt);
        }
        let s = &self.b[self.pos..self.pos + n];
        self.pos += n;
        Ok(s)
    }
    fn u8(&mut self) -> Result<u8, Error> {
        Ok(self.take(1)?[0])
    }
    fn u32(&mut self) -> Result<u32, Error> {
        Ok(le32(self.take(4)?))
    }
    fn u64(&mut self) -> Result<u64, Error> {
        Ok(le64(self.take(8)?))
    }
    fn string(&mut self) -> Result<String, Error> {
        let n = self.u32()? as usize;
        if n > MAX_FIELD {
            return Err(Error::Corrupt);
        }
        core::str::from_utf8(self.take(n)?).map(String::from).map_err(|_| Error::Corrupt)
    }
    fn sealed(&mut self) -> Result<Sealed, Error> {
        let nonce = self.take(NONCE_LEN)?.try_into().unwrap();
        let mac = self.take(MAC_LEN)?.try_into().unwrap();
        let n = self.u32()? as usize;
        if n > READ_MAX_SECRET {
            return Err(Error::Corrupt);
        }
        Ok(Sealed { nonce, mac, ct: Vec::from(self.take(n)?) })
    }
}

fn open_body(master: &Secret, file: &[u8], body: &[u8]) -> Result<Secret, Error> {
    let nonce: [u8; NONCE_LEN] = body[..NONCE_LEN].try_into().unwrap();
    let mac: [u8; MAC_LEN] = body[NONCE_LEN..NONCE_LEN + MAC_LEN].try_into().unwrap();
    mono::open(master.as_bytes(), &nonce, &mac, &body_ad(file), &body[SEAL_OVERHEAD..]).ok_or(Error::Corrupt)
}

/// The items and the next item id of a decrypted body.
fn parse_items(plain: &[u8]) -> Result<(Vec<Item>, u64), Error> {
    let mut r = Reader { b: plain, pos: 0 };
    let count = r.u32()? as usize;
    let next_id = r.u64()?;
    if count > MAX_ITEMS {
        return Err(Error::Corrupt);
    }
    let mut items = Vec::with_capacity(count);
    for _ in 0..count {
        let id = r.u64()?;
        let kind = Kind::from_u8(r.u8()?).ok_or(Error::Corrupt)?;
        let created = r.u64()?;
        let modified = r.u64()?;
        let owner = r.string()?;
        let title = r.string()?;
        let account = r.string()?;
        let url = r.string()?;
        let secret = r.sealed()?;
        let note = r.sealed()?;
        if id == 0 || id >= next_id {
            return Err(Error::Corrupt);
        }
        items.push(Item { id, kind, created, modified, owner, title, account, url, secret, note });
    }
    if r.b[r.pos..].iter().any(|&b| b != 0) {
        return Err(Error::Corrupt);
    }    Ok((items, next_id))
}

impl Vault {
    /// A new, empty vault that opens with `password`.
    pub fn create(password: &[u8], params: KdfParams, rng: Rng) -> Result<Vault, Error> {
        let vault_id: [u8; 16] = random(rng)?;
        let mut master = Secret::zeroed(KEY_LEN);
        if !rng(master.as_mut_bytes()) {
            return Err(Error::Rng);
        }
        let slot = make_password_slot(&vault_id, &master, password, params, rng)?;
        Ok(Vault { vault_id, generation: 0, slots: alloc::vec![slot], master, items: Vec::new(), next_id: 1 })
    }

    /// Cheap check that `file` looks like a vault this version can read (no password needed).
    pub fn check_header(file: &[u8]) -> Result<(), Error> {
        Self::parse_header(file).map(|_| ())
    }

    /// (vault id, generation, slots, offset of the body)
    #[allow(clippy::type_complexity)]
    fn parse_header(file: &[u8]) -> Result<([u8; 16], u64, Vec<Slot>, usize), Error> {
        if file.len() < HEADER_LEN || &file[..4] != MAGIC {
            return Err(Error::Format);
        }
        if u16::from_le_bytes([file[4], file[5]]) != VERSION {
            return Err(Error::Version);
        }
        let count = file[6] as usize;
        if count == 0 || count > MAX_SLOTS || file[7] != 0 {
            return Err(Error::Format);
        }
        let body_at = HEADER_LEN + count * SLOT_LEN;
        if file.len() < body_at + SEAL_OVERHEAD {
            return Err(Error::Format);
        }
        let vault_id: [u8; 16] = file[8..24].try_into().unwrap();
        let generation = le64(&file[24..]);
        let slots = (0..count).map(|i| Slot { raw: file[HEADER_LEN + i * SLOT_LEN..HEADER_LEN + (i + 1) * SLOT_LEN].try_into().unwrap() }).collect();
        Ok((vault_id, generation, slots, body_at))
    }

    /// Unlock a vault image. `WrongPassword` if no slot opens; `Corrupt` if the password is right but the
    /// content does not authenticate.
    pub fn open(file: &[u8], password: &[u8]) -> Result<Vault, Error> {
        let (vault_id, generation, slots, body_at) = Self::parse_header(file)?;
        let body = &file[body_at..];
        let body_len = le32(&body[NONCE_LEN + MAC_LEN..]) as usize;
        if body.len() != SEAL_OVERHEAD + body_len {
            return Err(Error::Format);
        }
        let mut master = None;
        for slot in slots.iter().filter(|s| s.kind() == SLOT_PASSWORD) {
            let p = slot.params();
            if !p.acceptable() {
                return Err(Error::Format);
            }
            let key = kek(password, slot.salt(), p)?;
            if let Some(m) = mono::open(key.as_bytes(), &slot.nonce(), &slot.mac(), &slot_ad(&vault_id, &slot.raw), slot.wrapped()) {
                master = Some(m);
                break;
            }
        }
        let master = master.ok_or(Error::WrongPassword)?;
        let plain = open_body(&master, file, body)?;
        let (items, next_id) = parse_items(plain.as_bytes())?;
        Ok(Vault { vault_id, generation, slots, master, items, next_id })
    }

    /// Take over what `file`, the same vault written since, holds: another program of the same user has saved
    /// it. The key already held opens it, so no password is asked. `WrongPassword` when the file is another
    /// vault or its password was changed: the caller drops this one and asks again. Nothing changes on error.
    pub fn reload(&mut self, file: &[u8]) -> Result<(), Error> {
        let (vault_id, generation, slots, body_at) = Self::parse_header(file)?;
        let same_password = self.slots.len() == slots.len() && self.slots.iter().zip(&slots).all(|(a, b)| a.raw == b.raw);
        if vault_id != self.vault_id || !same_password {
            return Err(Error::WrongPassword);
        }
        let body = &file[body_at..];
        if body.len() != SEAL_OVERHEAD + le32(&body[NONCE_LEN + MAC_LEN..]) as usize {
            return Err(Error::Format);
        }
        let plain = open_body(&self.master, file, body)?;
        let (items, next_id) = parse_items(plain.as_bytes())?;
        self.items = items;
        self.next_id = next_id;
        self.generation = generation;
        Ok(())
    }

    /// The complete file image for the current content. Uses a fresh nonce; the generation goes up by one.
    pub fn to_bytes(&mut self, rng: Rng) -> Result<Vec<u8>, Error> {
        let nonce: [u8; NONCE_LEN] = random(rng)?;
        let mut len = 12;
        for it in &self.items {
            len += 25 + 16 + it.owner.len() + it.title.len() + it.account.len() + it.url.len() + 2 * SEAL_OVERHEAD + it.secret.ct.len() + it.note.ct.len();
        }
        let padded = len.div_ceil(BODY_PAD) * BODY_PAD;
        let mut plain = Secret::with_capacity(padded);
        plain.push(&(self.items.len() as u32).to_le_bytes());
        plain.push(&self.next_id.to_le_bytes());
        for it in &self.items {
            plain.push(&it.id.to_le_bytes());
            plain.push(&[it.kind as u8]);
            plain.push(&it.created.to_le_bytes());
            plain.push(&it.modified.to_le_bytes());
            for s in [&it.owner, &it.title, &it.account, &it.url] {
                plain.push(&(s.len() as u32).to_le_bytes());
                plain.push(s.as_bytes());
            }
            for s in [&it.secret, &it.note] {
                plain.push(&s.nonce);
                plain.push(&s.mac);
                plain.push(&(s.ct.len() as u32).to_le_bytes());
                plain.push(&s.ct);
            }
        }
        while plain.len() < padded {
            plain.push(&[0]);
        }
        let generation = self.generation + 1;
        let mut out = Vec::with_capacity(HEADER_LEN + self.slots.len() * SLOT_LEN + SEAL_OVERHEAD + padded);
        out.extend_from_slice(MAGIC);
        out.extend_from_slice(&VERSION.to_le_bytes());
        out.push(self.slots.len() as u8);
        out.push(0);
        out.extend_from_slice(&self.vault_id);
        out.extend_from_slice(&generation.to_le_bytes());
        for s in &self.slots {
            out.extend_from_slice(&s.raw);
        }
        let (ct, mac) = mono::seal(self.master.as_bytes(), &nonce, &body_ad(&out), plain.as_bytes());
        out.extend_from_slice(&nonce);
        out.extend_from_slice(&mac);
        out.extend_from_slice(&(ct.len() as u32).to_le_bytes());
        out.extend_from_slice(&ct);
        self.generation = generation;
        Ok(out)
    }

    /// Replace the password slot: the vault then opens with `new_password` only. The items are not
    /// touched. Nothing changes if this fails; call `to_bytes` and store the result afterwards.
    pub fn rewrap(&mut self, new_password: &[u8], params: KdfParams, rng: Rng) -> Result<(), Error> {
        let slot = make_password_slot(&self.vault_id, &self.master, new_password, params, rng)?;
        self.slots.retain(|s| s.kind() != SLOT_PASSWORD);
        self.slots.insert(0, slot);
        Ok(())
    }

    pub fn generation(&self) -> u64 {
        self.generation
    }

    pub fn items(&self) -> &[Item] {
        &self.items
    }

    pub fn get(&self, id: u64) -> Option<&Item> {
        self.items.iter().find(|i| i.id == id)
    }

    fn seal_field(&self, id: u64, field: u8, data: &[u8], rng: Rng) -> Result<Sealed, Error> {
        let nonce: [u8; NONCE_LEN] = random(rng)?;
        let (ct, mac) = mono::seal(self.master.as_bytes(), &nonce, &item_ad(&self.vault_id, id, field), data);
        Ok(Sealed { nonce, mac, ct })
    }

    fn open_field(&self, id: u64, field: u8, s: &Sealed) -> Result<Secret, Error> {
        mono::open(self.master.as_bytes(), &s.nonce, &s.mac, &item_ad(&self.vault_id, id, field), &s.ct).ok_or(Error::Corrupt)
    }

    /// Add an item; returns its id. `now` is seconds since 1970 (0 if unknown).
    pub fn add(&mut self, d: &ItemData, now: u64, rng: Rng) -> Result<u64, Error> {
        d.check()?;
        self.add_unchecked(d, now, rng)
    }

    /// `add` without the limits on field sizes (the tests make a file with larger ones).
    pub(crate) fn add_unchecked(&mut self, d: &ItemData, now: u64, rng: Rng) -> Result<u64, Error> {
        if self.items.len() >= MAX_ITEMS {
            return Err(Error::TooLarge);
        }
        let id = self.next_id;
        let secret = self.seal_field(id, FIELD_SECRET, d.secret, rng)?;
        let note = self.seal_field(id, FIELD_NOTE, d.note, rng)?;
        self.items.push(Item {
            id,
            kind: d.kind,
            created: now,
            modified: now,
            owner: String::from(d.owner),
            title: String::from(d.title),
            account: String::from(d.account),
            url: String::from(d.url),
            secret,
            note,
        });
        self.next_id += 1;
        Ok(id)
    }

    /// Replace everything but the id, the owner and the creation time.
    pub fn update(&mut self, id: u64, d: &ItemData, now: u64, rng: Rng) -> Result<(), Error> {
        d.check()?;
        let pos = self.items.iter().position(|i| i.id == id).ok_or(Error::NotFound)?;
        let secret = self.seal_field(id, FIELD_SECRET, d.secret, rng)?;
        let note = self.seal_field(id, FIELD_NOTE, d.note, rng)?;
        let it = &mut self.items[pos];
        it.kind = d.kind;
        it.modified = now;
        // wipe the strings that are replaced: a plain assignment would free them with their content
        for (old, new) in [(&mut it.title, d.title), (&mut it.account, d.account), (&mut it.url, d.url)] {
            mono::wipe(unsafe { old.as_bytes_mut() });
            *old = String::from(new);
        }
        it.secret = secret;
        it.note = note;
        Ok(())
    }

    pub fn remove(&mut self, id: u64) -> bool {
        let n = self.items.len();
        self.items.retain(|i| i.id != id);
        self.items.len() != n
    }

    /// Decrypt an item's secret. The result is wiped when dropped.
    pub fn secret(&self, id: u64) -> Result<Secret, Error> {
        let it = self.get(id).ok_or(Error::NotFound)?;
        self.open_field(id, FIELD_SECRET, &it.secret)
    }

    pub fn note(&self, id: u64) -> Result<Secret, Error> {
        let it = self.get(id).ok_or(Error::NotFound)?;
        self.open_field(id, FIELD_NOTE, &it.note)
    }

    // ---- web logins of apps (docs/security/keyapp-design.md, "Web passwords") ----
    // `owner` must come from the kernel, never from the app.

    /// The logins `owner` saved for `origin`, and only those: never a user's item or another app's.
    pub fn logins<'a>(&'a self, owner: &'a str, origin: &'a str) -> impl Iterator<Item = &'a Item> {
        self.items.iter().filter(move |i| !owner.is_empty() && i.kind == Kind::Login && i.owner == owner && i.url == origin)
    }

    /// Store the login `owner` has for (origin, account), replacing the password of an existing one.
    pub fn put_login(&mut self, owner: &str, origin: &str, account: &str, secret: &[u8], now: u64, rng: Rng) -> Result<u64, Error> {
        if owner.is_empty() {
            return Err(Error::NotFound);
        }
        let found = self.logins(owner, origin).find(|i| i.account == account).map(|i| (i.id, i.title.clone()));
        let title = origin.split_once("://").map_or(origin, |(_, host)| host);
        match found {
            Some((id, title)) => {
                let note = self.note(id)?;
                let d = ItemData { kind: Kind::Login, owner, title: &title, account, url: origin, secret, note: note.as_bytes() };
                self.update(id, &d, now, rng).map(|_| id)
            }
            None => self.add(&ItemData { kind: Kind::Login, owner, title, account, url: origin, secret, note: &[] }, now, rng),
        }
    }

    /// Remove the items of apps that no longer exist. `exists` is asked once per item with a non-empty
    /// owner; user-owned items (empty owner) are never removed. Returns how many were removed.
    pub fn purge_owners(&mut self, mut exists: impl FnMut(&str) -> bool) -> usize {
        let n = self.items.len();
        self.items.retain(|i| i.owner.is_empty() || exists(&i.owner));
        n - self.items.len()
    }
}
