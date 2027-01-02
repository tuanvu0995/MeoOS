//! The repository part of the terminal's `pkg` command (docs/packages/packages.md, docs/packages/repositories.md). `pkg` is a kernel
//! command; what needs the network it hands to this program, which then runs as `pkg`:
//!
//!     pkg refresh                       fetch the lists of the repositories again
//!     pkg search [<text>]               what they offer: id, version, size, repository, title
//!     pkg install <id> [<repository>]   download and install, from that repository
//!     pkg repo [list]                   the repositories that were added
//!     pkg repo add <address>            add one (an https address or a folder)
//!     pkg repo remove <name>            forget one; its apps stay
//!     pkg driver [list]                 devices and the drivers offered for them, one line each, fields by tabs
//!     pkg driver install <name> [<repository id>]
//!     pkg driver remove <name>
//!     pkg firmware [list]               installed firmware files, and the ones drivers are missing
//!     pkg firmware install <file> [<name>]   keep a downloaded file for its driver (docs/drivers/firmware.md)
//!     pkg firmware remove <name>        root only
//!
//! What needs an administrator asks in the system's dialog (pkgcore::admin). Status 0, 1 on a failure, 2 for a
//! wrong use.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use pkgcore::{drivers, firmware, repo, write_all};

const OK: i32 = 0;
const FAILURE: i32 = 1;
const USAGE: i32 = 2;

pub fn say(line: &str) {
    write_all(1, format!("{line}\n").as_bytes());
}

/// A download's progress, in percent on one line.
fn percent(label: &'static str) -> impl FnMut(u64, u64) -> bool {
    let mut shown = 0;
    move |done, total| {
        let p = done * 100 / total.max(1);
        if total > 0 && p > shown {
            shown = p;
            write_all(1, format!("\r{label} {p}%").as_bytes());
            if p == 100 {
                write_all(1, b"\n");
            }
        }
        true
    }
}

fn name_of(r: &repo::Added) -> String {
    repo::stored(&r.id).map_or_else(|_| r.id.clone(), |l| String::from(l.name()))
}

fn by_name(name: &str) -> Result<repo::Added, String> {
    repo::added().into_iter().find(|r| name_of(r) == name || r.id == name).ok_or_else(|| String::from("no such repository"))
}

/// A driver row's field: tabs and line ends would break the line.
fn field(s: &str) -> String {
    s.replace(['\t', '\n'], " ")
}

fn driver_row(row: &drivers::Row) -> String {
    use drivers::Row::*;
    match row {
        Available { id, kind, driver: d } => format!("available\t{}\t{}\t{}\t{}\t{id}\t{kind}\t{}\t{}", d.name,
                                                     field(&d.title), field(&d.version), d.size(), d.source.id,
                                                     field(&d.source.name)),
        Unsupported { id, kind } => format!("unsupported\t{id}\t{kind}"),
        Unknown { id, kind, why } => format!("unknown\t{id}\t{kind}\t{}", field(why)),
        Restart { name, title, removed } => {
            format!("restart\t{name}\t{}\t{}", field(title), if *removed { "removed" } else { "installed" })
        }
        Failed { name, title, why } => format!("failed\t{name}\t{}\t{}", field(title), field(why)),
        Graphics { id, kind, package: p } => {
            format!("graphics\t{}\t{}\t{}\t{id}\t{kind}", p.id, field(&p.version), p.size)
        }
        Starting { id, kind } => format!("starting\t{id}\t{kind}"),
        Firmware { id, kind, driver, file } => format!("firmware\t{driver}\t{}\t{id}\t{kind}", field(file)),
        Added { id, kind } => format!("added\t{id}\t{kind}"),
    }
}

/// Without a name the file is kept under the name a driver asked for with the same file name.
fn install_firmware(file: &str, name: Option<&str>) -> Result<(), String> {
    let path = match fs::current_dir() {
        Some(here) if !file.starts_with('/') => fs::join(&here, file),
        _ => String::from(file),
    };
    let base = file.rsplit('/').next().unwrap_or(file);
    let name = match name {
        Some(name) => String::from(name),
        None => firmware::wants().into_iter()
            .map(|w| w.name)
            .find(|n| n.rsplit('/').next() == Some(base))
            .ok_or_else(|| format!("no driver asked for {base}: give the name, as in brcm/{base}"))?,
    };
    firmware::install(&path, &name)?;
    say(&format!("installed {name}: it is used after a restart"));
    Ok(())
}

fn run(words: &[&str]) -> Result<i32, String> {
    match words {
        ["refresh"] => {
            let mut failed = false;
            for r in repo::added() {
                let name = name_of(&r);
                match repo::update(&r) {
                    Ok(()) => say(&format!("{name}: up to date")),
                    Err(e) => {
                        say(&format!("{name}: {e}"));
                        failed = true;
                    }
                }
            }
            return Ok(if failed { FAILURE } else { OK });
        }
        ["search"] | ["search", _] => {
            let text = words.get(1).copied().unwrap_or("").to_lowercase();
            for r in repo::added() {
                let Ok(l) = repo::stored(&r.id) else { continue };
                for p in l.packages().iter().filter(|p| p.id.contains(&text) || p.title.to_lowercase().contains(&text)) {
                    say(&format!("{:<24} {:<10} {:>8}  {}  {}", p.id, p.version, p.installed, l.name(), p.title));
                }
            }
        }
        ["install", id] | ["install", id, _] => {
            let offers: Vec<repo::Added> = match words.get(2) {
                Some(name) => alloc::vec![by_name(name)?],
                None => repo::added().into_iter()
                    .filter(|r| repo::stored(&r.id).is_ok_and(|l| l.packages().iter().any(|p| p.id == *id)))
                    .collect(),
            };
            match offers.len() {
                0 => return Err(String::from("no repository offers it")),
                1 => {}
                _ => return Err(String::from("more than one repository offers it: name one")),
            }
            repo::install(&offers[0], id, &mut percent("downloading"))?;
            say(&format!("installed {id}"));
        }
        ["repo"] | ["repo", "list"] => {
            let all = repo::added();
            for r in &all {
                match repo::stored(&r.id) {
                    Ok(l) => say(&format!("{}  {}  {} package(s){}", l.name(), r.url, l.packages().len(),
                                          if l.expired() { "  expired" } else { "" })),
                    Err(e) => say(&format!("{}  {}  {e}", r.id, r.url)),
                }
            }
            if all.is_empty() {
                say("no repositories added");
            }
        }
        ["repo", "add", address] => {
            let new = repo::look_up(address)?;
            say(&format!("  owner    {}\n  name     {}\n  address  {address}\n  key      {}", new.listing.owner(),
                         new.listing.name(), new.listing.fingerprint()));
            say("Not checked by MeoOS. Apps run sandboxed.");
            repo::add(&new)?;
            say("added");
        }
        ["repo", "remove", name] => {
            repo::remove(&by_name(name)?)?;
            say("removed: its apps stay, without updates");
        }
        ["driver"] | ["driver", "list"] => {
            for r in &drivers::rows()? {
                say(&driver_row(r));
            }
        }
        ["driver", "install", name] | ["driver", "install", name, _] => {
            drivers::install(name, words.get(3).unwrap_or(&""), &mut percent("downloading"))?;
            if drivers::is_package(name) {
                say(&format!("installed {name}: the desktop changes over by itself"));
            } else {
                say(&format!("installed {name}: it starts after a restart"));
            }
        }
        ["driver", "remove", name] => {
            drivers::remove(name)?;
            if drivers::is_package(name) {
                say(&format!("removed {name}"));
            } else {
                say(&format!("removed {name}: it stops after a restart"));
            }
        }
        ["firmware"] | ["firmware", "list"] => {
            for name in firmware::installed() {
                say(&format!("installed\t{name}"));
            }
            for w in firmware::wants() {
                let state = match w.state {
                    firmware::State::Missing => "missing",
                    firmware::State::Optional => "optional",
                    _ => continue,
                };
                say(&format!("{state}\t{}\t{}", w.name, w.device));
            }
        }
        ["firmware", "install", file] => install_firmware(file, None)?,
        ["firmware", "install", file, name] => install_firmware(file, Some(name))?,
        ["firmware", "remove", name] => {
            firmware::remove(name)?;
            say(&format!("removed {name}: the device stops using it after a restart"));
        }
        _ => {
            say("usage: pkg refresh | search [<text>] | install <id> [<repository>] | repo [list | add <address> | \
                 remove <name>] | driver [list | install <name> [<repository id>] | remove <name>] | \
                 firmware [list | install <file> [<name>] | remove <name>]");
            return Ok(USAGE);
        }
    }
    Ok(OK)
}

/// `pkg` (from the kernel command) or `devtools`: the words after the name.
pub fn main(devtools: bool, words: &[&str]) -> i32 {
    let (name, result) = if devtools { ("devtools", crate::devtools::run(words)) } else { ("pkg", run(words)) };
    match result {
        Ok(status) => status,
        Err(e) => {
            say(&format!("{name}: {e}"));
            FAILURE
        }
    }
}
