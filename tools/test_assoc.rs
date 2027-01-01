// Host test wrapper for which app opens which file (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/files_rules.rs"]
mod files_rules;
#[path = "../rust/c3apps/src/assoc_rules.rs"]
mod assoc_rules;
#[path = "../sdk/rust/meokit/src/cmdline.rs"]
mod cmdline;
use assoc_rules::*;

fn programs(name: &str, installed: &[&str]) -> Vec<&'static str> {
    apps_for(name, |p| installed.contains(&p)).iter().map(|a| a.program).collect()
}

const ALL: [&str; 8] = ["editor", "video", "photos", "archiver", "software", "pdf", "music", "contacts"];

#[test]
fn open_with_lists_what_opens_all_of_them() {
    let all = |_: &str| true;
    let none = |_: &str| None;
    assert_eq!(common_apps(&["a.txt", "b.md"], none, all), vec![&EDITOR]);
    assert_eq!(common_apps(&["a.png"], none, all), vec![&PHOTOS]);
    assert!(common_apps(&["a.png", "b.txt"], none, all).is_empty());
    assert!(common_apps(&["a.png"], none, |_| false).is_empty());
    assert!(common_apps(&[], none, all).is_empty());
}

#[test]
fn each_type_has_its_app() {
    for (name, app) in [
        ("a.txt", "editor"), ("notes", "editor"), ("x.unknown", "editor"), (".profile", "editor"),
        ("film.MP4", "video"), ("p.JPG", "photos"), ("p.jpeg", "photos"), ("p.png", "photos"), ("p.bmp", "photos"),
        ("p.gif", "photos"), ("a.zip", "archiver"), ("a.tar", "archiver"), ("a.gz", "archiver"),
        ("a.tgz", "archiver"), ("a.tar.gz", "archiver"), ("tool.c3pkg", "software"), ("doc.pdf", "pdf"),
        ("song.mp3", "music"), ("song.FLAC", "music"), ("a.ogg", "music"), ("a.opus", "music"), ("a.wav", "music"),
        ("a.m4a", "music"), ("a.aac", "music"), ("ann.vcf", "contacts"), ("ALL.VCF", "contacts"),
    ] {
        assert_eq!(programs(name, &ALL), [app], "{}", name);
    }
}

#[test]
fn what_is_not_text_never_opens_as_text() {
    // without its app, or with none at all
    for name in ["p.jpg", "p.webp", "film.mkv", "a.zip", "a.tgz", "tool.c3pkg", "song.mp3", "song.flac", "doc.pdf", "ann.vcf"] {
        assert!(programs(name, &["editor"]).is_empty(), "{}", name);
    }
}

#[test]
fn a_picture_never_opens_as_text() {
    for ext in ["png", "jpg", "jpeg", "gif", "bmp", "webp", "tif", "tiff", "qoi", "svg", "heic", "avif", "ico"] {
        for name in [format!("p.{}", ext), format!("P.{}", ext.to_uppercase())] {
            assert!(!programs(&name, &ALL).contains(&"editor"), "{}", name);
            // the viewer is not there: nothing opens it, the window that asked says so
            assert!(programs(&name, &["editor"]).is_empty(), "{}", name);
        }
    }
}

#[test]
fn a_double_click_takes_the_app_of_the_type() {
    let pick = |name, chosen| app_for(name, chosen, |p| ALL.contains(&p)).map(|a| a.program);
    assert_eq!(pick("view.png", None), Some("photos"));
    // a choice that cannot open the type does not count
    assert_eq!(pick("view.png", Some("editor")), Some("photos"));
    // a song opens in Music, never as text
    assert_eq!(pick("song.mp3", None), Some("music"));
    assert_eq!(pick("song.mp3", Some("editor")), Some("music"));
    assert_eq!(pick("notes.txt", None), Some("editor"));
}

#[test]
fn a_double_click_on_an_archive_extracts() {
    assert_eq!(open_args(&ARCHIVER, "/a/x.zip", true), ["extract", "/a/x.zip"]);
    assert_eq!(open_args(&ARCHIVER, "/a/x.zip", false), ["/a/x.zip"]);
    assert_eq!(open_args(&SOFTWARE, "/a/t.c3pkg", true), ["/a/t.c3pkg"]);
}

#[test]
fn any_name_arrives_as_one_argument() {
    let names = ["/d/with space.zip", "/d/qu\"ote's.zip", "/d/-rf.zip", "/d/two\nlines.zip", "/d/$(reboot);&|>.zip"];
    let paths: Vec<String> = names.iter().map(|n| n.to_string()).collect();
    let line = cmdline::build("archiver", &compress_args(&paths)).unwrap();
    let words = cmdline::words(&line);
    assert_eq!(words.len(), 2 + names.len(), "{}", line);
    assert_eq!(&words[2..], &names[..]);
}
