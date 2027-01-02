//! Host tests of what `devtools install` accepts (rust/software/src/devtools_rules.rs).
//! rustc --edition 2021 --test tools/test_devtools.rs -o /tmp/devtools && /tmp/devtools

extern crate alloc;

#[path = "../rust/software/src/devtools_rules.rs"]
mod rules;

use rules::*;
use std::collections::BTreeMap;

const GOOD: &[u8] = b"the listed package";
const EVIL: &[u8] = b"another package!!!";

/// A disk where somebody replaces the package in the folder as soon as a file has been checked.
struct Swapped(BTreeMap<String, Vec<u8>>);

impl Store for Swapped {
    fn copy(&mut self, from: &str, to: &str, max: u64) -> Result<(), String> {
        let data = self.0.get(from).ok_or("cannot read")?.clone();
        if data.len() as u64 > max {
            return Err("too long".into());
        }
        self.0.insert(to.into(), data);
        Ok(())
    }

    fn matches(&mut self, path: &str) -> bool {
        let good = self.0.get(path).is_some_and(|d| d == GOOD);
        self.0.insert("/usb/gcc.deb".into(), EVIL.into());
        good
    }

    fn remove(&mut self, path: &str) {
        self.0.remove(path);
    }
}

fn folder_with(data: &[u8]) -> Swapped {
    Swapped(BTreeMap::from([("/usb/gcc.deb".to_string(), data.to_vec())]))
}

#[test]
fn what_is_unpacked_is_what_was_checked_although_the_original_changes() {
    let mut disk = folder_with(GOOD);
    let unpacked = take(&mut disk, "/usb/gcc.deb", "/data/downloads/x.deb", GOOD.len() as u64).unwrap().unwrap();
    assert_eq!(disk.0[unpacked], GOOD);
}

#[test]
fn a_file_that_is_not_the_listed_one_leaves_no_copy() {
    let mut disk = folder_with(EVIL);
    assert_eq!(take(&mut disk, "/usb/gcc.deb", "/data/downloads/x.deb", GOOD.len() as u64), Ok(None));
    assert!(!disk.0.contains_key("/data/downloads/x.deb"));
}

#[test]
fn files_go_into_the_program_folders_only() {
    for name in ["usr/bin/gcc", "./usr/lib/x.so", "lib/x", "lib64/ld.so", "bin/sh"] {
        assert_eq!(place(name), Place::At(format!("/{}", name.trim_start_matches("./"))));
    }
    for name in ["etc/passwd", "var/x", "data/x", "system/x", "usr", "usrx/a", "usr/share/doc/a", "./", "usr/lib/"] {
        assert_eq!(place(name), Place::Skip, "{name}");
    }
}

#[test]
fn names_that_escape_or_break_the_record_are_refused() {
    for name in ["/etc/passwd", "/usr/bin/x", ".//etc/x", "usr/../etc/passwd", "../x", "usr/a\nf /etc/passwd", "usr/a\r"] {
        assert_eq!(place(name), Place::Refuse, "{name:?}");
    }
}

#[test]
fn a_rust_archive_gives_its_programs_and_libraries_to_usr() {
    let at = |p: &str| Place::At(p.into());
    assert_eq!(place_rust("rustc-1.0-x/rustc/bin/rustc"), at("/usr/bin/rustc"));
    assert_eq!(place_rust("./rust-std-1.0-x/rust-std-x/lib/rustlib/x/lib/libcore.rlib"),
               at("/usr/lib/rustlib/x/lib/libcore.rlib"));
    assert_eq!(place_rust("cargo-1.0-x/cargo/libexec/helper"), at("/usr/libexec/helper"));
    for skipped in ["rustc-1.0-x/install.sh", "rustc-1.0-x/rustc/manifest.in", "rustc-1.0-x/rustc/share/doc/a",
                    "rustc-1.0-x/rustc/etc/a", "rustc-1.0-x/rustc/bin/", "rustc-1.0-x/bin"] {
        assert_eq!(place_rust(skipped), Place::Skip, "{skipped}");
    }
}

#[test]
fn a_rust_archive_cannot_leave_usr() {
    for refused in ["/a/b/bin/sh", "a/b/bin/../../etc/passwd", "a/b/lib/x\nf /etc/passwd"] {
        assert_eq!(place_rust(refused), Place::Refuse, "{refused}");
    }
}

#[test]
fn the_app_sdk_goes_into_one_folder_of_its_own() {
    assert_eq!(place_sdk("meoos-sdk-0abc/meoapp"), Place::At("/usr/share/meoapp/meoapp".into()));
    assert_eq!(place_sdk("meoos-sdk-0abc/include/gfx.h"), Place::At("/usr/share/meoapp/include/gfx.h".into()));
    for skipped in ["meoos-sdk-0abc/", "meoos-sdk-0abc/include/", "pax_global_header"] {
        assert_eq!(place_sdk(skipped), Place::Skip, "{skipped}");
    }
    for refused in ["/x/meoapp", "x/../../etc/passwd", "x/a\nf /etc/passwd"] {
        assert_eq!(place_sdk(refused), Place::Refuse, "{refused}");
    }
}
