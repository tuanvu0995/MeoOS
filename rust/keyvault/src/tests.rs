//! Host tests (`cargo test` in rust/keyvault). All passwords and secrets here are made up.
use crate::mono;
use crate::vault::READ_MAX_SECRET;
use crate::*;

const FAST: KdfParams = KdfParams { kib: 64, passes: 1, lanes: 1 };

fn hex(s: &str) -> Vec<u8> {
    (0..s.len() / 2).map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap()).collect()
}

/// The host OS generator.
fn os_rng(buf: &mut [u8]) -> bool {
    use std::io::Read;
    std::fs::File::open("/dev/urandom").and_then(|mut f| f.read_exact(buf)).is_ok()
}

/// A fixed stream (NOT random): only for the golden image, where the output must be reproducible.
fn counter_rng() -> impl FnMut(&mut [u8]) -> bool {
    let mut n = 0u8;
    move |buf: &mut [u8]| {
        for b in buf.iter_mut() {
            *b = n;
            n = n.wrapping_add(1);
        }
        true
    }
}

fn no_rng(_: &mut [u8]) -> bool {
    false
}

fn login<'a>(title: &'a str, account: &'a str, secret: &'a [u8]) -> ItemData<'a> {
    ItemData { kind: Kind::Login, owner: "", title, account, url: "https://example.test", secret, note: b"made-up note" }
}

fn sample() -> (Vault, Vec<u8>) {
    let mut v = Vault::create(b"correct horse", FAST, &mut os_rng).unwrap();
    v.add(&login("Example Mail", "ada@example.test", b"S3cret-Made-Up-Value"), 1000, &mut os_rng).unwrap();
    v.add(&ItemData { kind: Kind::Note, owner: "", title: "Door code", account: "", url: "", secret: b"4711-not-real", note: b"" }, 1001, &mut os_rng).unwrap();
    let bytes = v.to_bytes(&mut os_rng).unwrap();
    (v, bytes)
}

// ---- known answers: prove the FFI layer drives Monocypher correctly ----

#[test]
fn argon2id_rfc9106() {
    let out = mono::argon2id(&[1u8; 32], &[2u8; 16], 32, 3, 4, &[3u8; 8], &[4u8; 12], 32).unwrap();
    assert_eq!(out.as_bytes(), &hex("0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659")[..]);
}

#[test]
fn xchacha20_poly1305_draft_vector() {
    // draft-irtf-cfrg-xchacha-03, A.3.1
    let key: Vec<u8> = (0x80..0xa0).collect();
    let nonce: [u8; 24] = core::array::from_fn(|i| 0x40 + i as u8);
    let ad = hex("50515253c0c1c2c3c4c5c6c7");
    let plain = b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    let (ct, mac) = mono::seal(&key, &nonce, &ad, plain);
    assert_eq!(&ct[..16], &hex("bd6d179d3e83d43b9576579493c0e939")[..]);
    assert_eq!(&mac[..], &hex("c0875924c1c7987947deafd8780acf49")[..]);
    assert_eq!(mono::open(&key, &nonce, &mac, &ad, &ct).unwrap().as_bytes(), &plain[..]);
    let mut bad = mac;
    bad[0] ^= 1;
    assert!(mono::open(&key, &nonce, &bad, &ad, &ct).is_none());
    assert!(mono::open(&key, &nonce, &mac, b"other ad", &ct).is_none());
}

// ---- format stability ----

fn golden_vault() -> Vec<u8> {
    let mut rng = counter_rng();
    let mut v = Vault::create(b"golden-password", FAST, &mut rng).unwrap();
    v.add(&login("Golden", "user@example.test", b"golden-secret"), 1_800_000_000, &mut rng).unwrap();
    let app = ItemData { kind: Kind::Key, owner: "org.example.app", title: "api", account: "token", url: "", secret: b"golden-token", note: &[] };
    v.add(&app, 1_800_000_001, &mut rng).unwrap();
    v.to_bytes(&mut rng).unwrap()
}

/// `cargo test regenerate_golden -- --ignored` rewrites the image; only for a deliberate format change.
#[test]
#[ignore]
fn regenerate_golden() {
    std::fs::write(concat!(env!("CARGO_MANIFEST_DIR"), "/testdata/golden-v1.kv"), golden_vault()).unwrap();
}

#[test]
fn golden_image_is_stable() {
    let golden: &[u8] = include_bytes!("../testdata/golden-v1.kv");
    assert_eq!(golden_vault(), golden, "the version 1 format changed");
    let v = Vault::open(golden, b"golden-password").unwrap();
    assert_eq!(v.items().len(), 2);
    assert_eq!(v.items()[0].title, "Golden");
    assert_eq!(v.secret(v.items()[0].id).unwrap().as_bytes(), b"golden-secret");
    assert_eq!(v.note(v.items()[0].id).unwrap().as_bytes(), b"made-up note");
    let app = v.items().iter().find(|i| i.owner == "org.example.app" && i.title == "api" && i.account == "token").unwrap();
    assert_eq!(v.secret(app.id).unwrap().as_bytes(), b"golden-token");
}

// ---- behavior ----

#[test]
fn round_trip() {
    let (_, bytes) = sample();
    let v = Vault::open(&bytes, b"correct horse").unwrap();
    assert_eq!(v.items().len(), 2);
    let it = &v.items()[0];
    assert_eq!((it.title.as_str(), it.account.as_str(), it.url.as_str(), it.kind), ("Example Mail", "ada@example.test", "https://example.test", Kind::Login));
    assert_eq!((it.created, it.modified), (1000, 1000));
    assert_eq!(v.secret(it.id).unwrap().as_bytes(), b"S3cret-Made-Up-Value");
    assert_eq!(v.items()[1].kind, Kind::Note);
    assert!(Vault::check_header(&bytes).is_ok());
}

#[test]
fn wrong_password() {
    let (_, bytes) = sample();
    assert_eq!(Vault::open(&bytes, b"correct horsf").err(), Some(Error::WrongPassword));
    assert_eq!(Vault::open(&bytes, b"").err(), Some(Error::WrongPassword));
}

#[test]
fn file_has_no_plaintext() {
    let (_, bytes) = sample();
    for needle in [&b"Example Mail"[..], b"ada@example", b"example.test", b"S3cret", b"Door code", b"4711", b"made-up", b"correct horse"] {
        assert!(!bytes.windows(needle.len()).any(|w| w == needle), "plaintext found in the file");
    }
    // the padding hides small size differences
    assert_eq!((bytes.len() - 32 - 104 - 44) % 256, 0);
}

#[test]
fn every_flipped_byte_is_rejected() {
    let (_, bytes) = sample();
    for i in 0..bytes.len() {
        let mut bad = bytes.clone();
        bad[i] ^= 0x01;
        assert!(Vault::open(&bad, b"correct horse").is_err(), "a change at byte {} was accepted", i);
    }
}

#[test]
fn truncated_or_extended_file_is_rejected() {
    let (_, bytes) = sample();
    for n in [0, 3, 31, 32, 135, 136, 180, bytes.len() - 256, bytes.len() - 1] {
        assert!(Vault::open(&bytes[..n], b"correct horse").is_err(), "{} bytes accepted", n);
    }
    let mut longer = bytes.clone();
    longer.push(0);
    assert!(Vault::open(&longer, b"correct horse").is_err());
    assert_eq!(Vault::open(b"hello, this is not a vault at all, just some text....", b"x").err(), Some(Error::Format));
}

#[test]
fn newer_version_is_reported() {
    let (_, mut bytes) = sample();
    bytes[4] = 2;
    assert_eq!(Vault::open(&bytes, b"correct horse").err(), Some(Error::Version));
}

#[test]
fn hostile_kdf_parameters_are_refused_without_work() {
    let (_, bytes) = sample();
    for (off, val) in [(36usize, u32::MAX), (36, 4), (40, 0), (40, 1000), (44, 0), (44, 99)] {
        let mut bad = bytes.clone();
        bad[off..off + 4].copy_from_slice(&val.to_le_bytes());
        assert_eq!(Vault::open(&bad, b"correct horse").err(), Some(Error::Format));
    }
    assert_eq!(Vault::create(b"x", KdfParams { kib: 1, passes: 1, lanes: 1 }, &mut os_rng).err(), Some(Error::Format));
}

#[test]
fn rewrap_changes_the_password_and_keeps_the_items() {
    let (_, bytes) = sample();
    let mut v = Vault::open(&bytes, b"correct horse").unwrap();
    let g = v.generation();
    v.rewrap(b"new login password", FAST, &mut os_rng).unwrap();
    let again = v.to_bytes(&mut os_rng).unwrap();
    assert_eq!(v.generation(), g + 1);
    assert_eq!(Vault::open(&again, b"correct horse").err(), Some(Error::WrongPassword));
    let v2 = Vault::open(&again, b"new login password").unwrap();
    assert_eq!(v2.items().len(), 2);
    assert_eq!(v2.secret(v2.items()[0].id).unwrap().as_bytes(), b"S3cret-Made-Up-Value");
    // the old image is untouched and still opens with the old password (crash before the rename)
    assert!(Vault::open(&bytes, b"correct horse").is_ok());
}

#[test]
fn rewrap_needs_the_old_password_first() {
    let (_, bytes) = sample();
    // the recovery path: the new password does not open the vault, a wrong "previous" one does not either
    assert_eq!(Vault::open(&bytes, b"new login password").err(), Some(Error::WrongPassword));
    assert_eq!(Vault::open(&bytes, b"not the previous one").err(), Some(Error::WrongPassword));
}

#[test]
fn failed_rewrap_changes_nothing() {
    let (_, bytes) = sample();
    let mut v = Vault::open(&bytes, b"correct horse").unwrap();
    assert_eq!(v.rewrap(b"new", FAST, &mut no_rng).err(), Some(Error::Rng));
    let again = v.to_bytes(&mut os_rng).unwrap();
    assert!(Vault::open(&again, b"correct horse").is_ok());
    assert_eq!(Vault::open(&again, b"new").err(), Some(Error::WrongPassword));
}

#[test]
fn nothing_is_made_without_a_secure_random_source() {
    assert_eq!(Vault::create(b"pw", FAST, &mut no_rng).err(), Some(Error::Rng));
    let (mut v, _) = sample();
    assert_eq!(v.add(&login("t", "a", b"s"), 0, &mut no_rng).err(), Some(Error::Rng));
    assert_eq!(v.items().len(), 2);
    let id = v.items()[0].id;
    assert_eq!(v.update(id, &login("t", "a", b"s"), 0, &mut no_rng).err(), Some(Error::Rng));
    assert_eq!(v.items()[0].title, "Example Mail");
    assert_eq!(v.to_bytes(&mut no_rng).err(), Some(Error::Rng));
    assert_eq!(generate_password(20, Charset::ALL, &mut no_rng).err(), Some(Error::Rng));
    // a source that runs dry part of the way through
    let mut left = 1;
    let mut once = |b: &mut [u8]| {
        left -= 1;
        left >= 0 && os_rng(b)
    };
    assert_eq!(Vault::create(b"pw", FAST, &mut once).err(), Some(Error::Rng));
}

#[test]
fn update_and_remove() {
    let (mut v, _) = sample();
    let id = v.items()[0].id;
    v.update(id, &ItemData { kind: Kind::Key, owner: "ignored", title: "Renamed", account: "bob", url: "", secret: b"other", note: b"n2" }, 2000, &mut os_rng).unwrap();
    let bytes = v.to_bytes(&mut os_rng).unwrap();
    let v = Vault::open(&bytes, b"correct horse").unwrap();
    let it = v.get(id).unwrap();
    assert_eq!((it.title.as_str(), it.account.as_str(), it.kind, it.created, it.modified, it.owner.as_str()), ("Renamed", "bob", Kind::Key, 1000, 2000, ""));
    assert_eq!(v.secret(id).unwrap().as_bytes(), b"other");
    assert_eq!(v.note(id).unwrap().as_bytes(), b"n2");
    let mut v = v;
    assert!(v.remove(id));
    assert!(!v.remove(id));
    assert_eq!(v.secret(id).err(), Some(Error::NotFound));
    assert_eq!(v.update(id, &login("a", "b", b"c"), 0, &mut os_rng).err(), Some(Error::NotFound));
    // ids are never reused
    let new = v.add(&login("a", "b", b"c"), 0, &mut os_rng).unwrap();
    assert!(new > id + 1);
}

#[test]
fn limits() {
    let (mut v, _) = sample();
    let long = "x".repeat(MAX_FIELD + 1);
    assert_eq!(v.add(&login(&long, "a", b"s"), 0, &mut os_rng).err(), Some(Error::TooLarge));
    let big = vec![7u8; MAX_SECRET + 1];
    assert_eq!(v.add(&login("t", "a", &big), 0, &mut os_rng).err(), Some(Error::TooLarge));
    let ok = vec![7u8; MAX_SECRET];
    let id = v.add(&login("t", "a", &ok), 0, &mut os_rng).unwrap();
    let bytes = v.to_bytes(&mut os_rng).unwrap();
    assert_eq!(Vault::open(&bytes, b"correct horse").unwrap().secret(id).unwrap().len(), MAX_SECRET);
}

#[test]
fn a_secret_larger_than_the_limit_for_new_ones_is_still_read() {
    let (mut v, _) = sample();
    let id = v.add_unchecked(&login("t", "a", &vec![7u8; READ_MAX_SECRET]), 0, &mut os_rng).unwrap();
    let bytes = v.to_bytes(&mut os_rng).unwrap();
    assert_eq!(Vault::open(&bytes, b"correct horse").unwrap().secret(id).unwrap().len(), READ_MAX_SECRET);
}

#[test]
fn saving_twice_never_repeats_a_nonce() {
    let (mut v, a) = sample();
    let b = v.to_bytes(&mut os_rng).unwrap();
    let at = 32 + 104;
    assert_ne!(a[at..at + 24], b[at..at + 24]);
    assert_ne!(a[at + 44..], b[at + 44..]);
}

#[test]
fn an_app_sees_only_its_own_logins() {
    let (mut v, _) = sample();
    let site = "https://shop.example";
    let a = v.put_login("one@vendor", site, "sam", b"pw-1", 5, &mut os_rng).unwrap();
    let b = v.put_login("two@vendor", site, "sam", b"pw-2", 5, &mut os_rng).unwrap();
    assert_ne!(a, b);
    // the same (owner, origin, account) replaces the password
    assert_eq!(v.put_login("one@vendor", site, "sam", b"pw-1b", 6, &mut os_rng).unwrap(), a);
    assert_eq!(v.secret(a).unwrap().as_bytes(), b"pw-1b");
    assert_eq!(v.get(a).unwrap().title, "shop.example");
    assert_eq!(v.logins("one@vendor", site).count(), 1);
    assert_eq!(v.logins("one@vendor", "http://shop.example").count(), 0);
    assert_eq!(v.logins("one@vendor", "https://shop.example:8443").count(), 0);
    assert_eq!(v.logins("three@vendor", site).count(), 0);
    // a login the user typed, with the same address, is nobody else's
    let mine = ItemData { kind: Kind::Login, owner: "", title: "Shop", account: "sam", url: site, secret: b"typed", note: &[] };
    v.add(&mine, 7, &mut os_rng).unwrap();
    assert_eq!(v.logins("", site).count(), 0);
    assert_eq!(v.logins("one@vendor", site).count(), 1);
    assert!(v.put_login("", site, "sam", b"x", 8, &mut os_rng).is_err());
    // uninstall of "two": only its items go; user items stay even if `exists` says no to everything
    let users = v.items().iter().filter(|i| i.owner.is_empty()).count();
    assert_eq!(v.purge_owners(|o| o == "one@vendor"), 1);
    assert_eq!(v.purge_owners(|_| false), 1);
    assert_eq!(v.items().len(), users);
}

#[test]
fn reload_takes_over_another_writers_save() {
    let (mut held, bytes) = sample();
    let mut other = Vault::open(&bytes, b"correct horse").unwrap();
    other.put_login("one@vendor", "https://shop.example", "sam", b"pw", 5, &mut os_rng).unwrap();
    let newer = other.to_bytes(&mut os_rng).unwrap();
    held.reload(&newer).unwrap();
    assert_eq!(held.items().len(), other.items().len());
    assert_eq!(held.generation(), other.generation());

    // another password, or another vault: the key held is not to be used any more
    other.rewrap(b"new password", FAST, &mut os_rng).unwrap();
    let rewrapped = other.to_bytes(&mut os_rng).unwrap();
    assert_eq!(held.reload(&rewrapped), Err(Error::WrongPassword));
    let (_, stranger) = sample();
    assert_eq!(held.reload(&stranger), Err(Error::WrongPassword));
    let mut damaged = newer.clone();
    *damaged.last_mut().unwrap() ^= 1;
    assert_eq!(held.reload(&damaged), Err(Error::Corrupt));
    assert_eq!(held.items().len(), other.items().len());
}

#[test]
fn generator() {
    let p = generate_password(64, Charset::ALL, &mut os_rng).unwrap();
    assert_eq!(p.len(), 64);
    let digits = generate_password(200, Charset { lower: false, upper: false, digits: true, symbols: false }, &mut os_rng).unwrap();
    assert!(digits.as_bytes().iter().all(|c| c.is_ascii_digit()));
    // every digit shows up and none dominates (10 symbols, 2000 draws: expect 200 each)
    let many: Vec<u8> = (0..10).flat_map(|_| generate_password(200, Charset { lower: false, upper: false, digits: true, symbols: false }, &mut os_rng).unwrap().as_bytes().to_vec()).collect();
    for d in b'0'..=b'9' {
        let n = many.iter().filter(|&&c| c == d).count();
        assert!((120..=280).contains(&n), "digit {} appeared {} times", d as char, n);
    }
    assert_ne!(generate_password(32, Charset::ALL, &mut os_rng).unwrap().as_bytes(), generate_password(32, Charset::ALL, &mut os_rng).unwrap().as_bytes());
    assert_eq!(generate_password(0, Charset::ALL, &mut os_rng).err(), Some(Error::Format));
    assert_eq!(generate_password(8, Charset { lower: false, upper: false, digits: false, symbols: false }, &mut os_rng).err(), Some(Error::Format));
    // rejection sampling: a source of only 0xFF bytes (rejected for a 10-letter alphabet) must fail, not loop or bias
    let mut ff = |b: &mut [u8]| {
        b.fill(0xFF);
        true
    };
    assert_eq!(generate_password(8, Charset { lower: false, upper: false, digits: true, symbols: false }, &mut ff).err(), Some(Error::Rng));
}

#[test]
fn default_parameters_work() {
    // the real cost (19 MiB, 2 passes): slow on purpose, one round only
    let mut v = Vault::create(b"pw", KdfParams::DEFAULT, &mut os_rng).unwrap();
    let bytes = v.to_bytes(&mut os_rng).unwrap();
    assert!(Vault::open(&bytes, b"pw").is_ok());
}
