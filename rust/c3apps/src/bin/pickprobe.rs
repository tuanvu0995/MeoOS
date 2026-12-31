//! TEST PROGRAM, in the image only with `make TEST=1`: asks for a file as a sandboxed app does and prints what it
//! got (tests/cases/53_file_pick.py installs it). Typed keys: `o` asks for a text file; `f` with a filter of its
//! own (`.srt`); `b` asks twice at once; `s` asks too long after the key press. Save: `w` saves "out.txt";
//! `d` writes and drops it without a commit; `c` writes and ends without one, as a crash would; `h` writes and
//! holds it: `k` then commits, `x` closes its descriptor. `n` suggests names that must be refused;
//! `u` suggests one of them through the toolkit.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::chooser::{self, Answer, Chooser, Filter, Saving};
use meokit::{println, ui};

/// The delay after `s`: beyond the second the system gives a key press.
const LONG_MS: u32 = 1800;

fn ask(ui: &mut ui::Ui, filter: Filter) -> Option<Chooser> {
    match chooser::choose_open(ui, filter, "/") {
        Ok(c) => {
            println!("pickprobe: asked");
            Some(c)
        }
        Err(e) => {
            println!("pickprobe: refused {}", e.errno());
            None
        }
    }
}

fn ask_save(ui: &mut ui::Ui, name: &str) -> Option<Chooser> {
    match chooser::choose_save(ui, Filter::All, name, "/") {
        Ok(c) => {
            println!("pickprobe: asked");
            Some(c)
        }
        Err(e) => {
            println!("pickprobe: refused {}", e.errno());
            None
        }
    }
}

/// `struct c3_file_pick` of include/filepick.h: a suggestion is asked for directly, as the toolkit would put
/// "Untitled" in place of a refused one.
#[repr(C)]
struct Pick {
    size: u32,
    kind: u32,
    endings: [u8; 64],
    name: [u8; 256],
}

unsafe extern "C" {
    fn vfs_close(fd: i32) -> i32;
    fn file_pick(window: i32, pick: *const Pick) -> i32;
}

/// Names a saving app may not suggest (include/filepick.h), and one of 129 bytes, added below.
const BAD_NAMES: [&str; 7] = [
    "a/b.txt",
    "a..txt",
    ".profile",
    "tab\there.txt",
    "invoice\u{202e}fdp.exe",
    "zero\u{200b}width.txt",
    "invoice.pdf  .exe",
];

fn suggest_bad(ui: &mut ui::Ui) {
    let window = ui.window_id();
    let long = "a".repeat(125) + ".txt";
    let refused = BAD_NAMES.iter().copied().chain([long.as_str()]).filter(|n| {
        let mut pick = Pick { size: core::mem::size_of::<Pick>() as u32, kind: 3, endings: [0; 64], name: [0; 256] };
        pick.name[..n.len()].copy_from_slice(n.as_bytes());
        unsafe { file_pick(window, &pick) == -22 }
    });
    println!("pickprobe: refused {} of {} names", refused.count(), BAD_NAMES.len() + 1);
}

fn commit(saving: Saving, name: &str) {
    match saving.commit() {
        Ok(()) => println!("pickprobe: saved name={}", name),
        Err(e) => println!("pickprobe: not saved: {}", e.0),
    }
}

/// Write the new content and end as `how` says: `w` commits, `d` drops, `c` ends the program, `h` gives it back.
fn save(answer: Answer, how: char) -> Option<(Saving, String)> {
    let Answer::Chosen(choice) = answer else {
        println!("pickprobe: cancelled");
        return None;
    };
    let name = String::from(choice.name());
    let Ok(mut saving) = choice.saving() else {
        println!("pickprobe: no file");
        return None;
    };
    if saving.write(b"new-content\n").is_err() {
        println!("pickprobe: not written");
        return None;
    }
    match how {
        'w' => commit(saving, &name),
        'h' => {
            println!("pickprobe: holding");
            return Some((saving, name));
        }
        'd' => {
            drop(saving);
            println!("pickprobe: dropped");
        }
        _ => {
            println!("pickprobe: ending");
            meokit::sys::exit(1);
        }
    }
    None
}

fn report(answer: Answer) {
    let Answer::Chosen(choice) = answer else {
        println!("pickprobe: cancelled");
        return;
    };
    let (name, path) = (String::from(choice.name()), String::from(choice.path()));
    let Ok(mut file) = choice.file() else {
        println!("pickprobe: no file");
        return;
    };
    let mut data = [0u8; 64];
    let n = file.read(&mut data).unwrap_or(0);
    let text = String::from_utf8_lossy(&data[..n]).into_owned();
    let write = if file.write_all(b"x").is_ok() { "written" } else { "read-only" };
    println!("pickprobe: chosen name={} path=[{}] text={} {}", name, path, text.trim_end(), write);
}

fn start(_args: Vec<String>) {
    let mut open: Option<Chooser> = None;
    let mut at: Option<u32> = None;
    let mut saving: Option<char> = None;
    let mut held: Option<(Saving, String)> = None;
    ui::run("Pick probe", 720, 480, |ui| {
        match ui.char_typed() {
            Some('k') => {
                if let Some((saving, name)) = held.take() {
                    commit(saving, &name);
                }
            }
            // every descriptor past the standard ones: this program has no other that it needs
            Some('x') => {
                (3..32).for_each(|fd| unsafe {
                    vfs_close(fd);
                });
                println!("pickprobe: closed");
            }
            Some('n') => suggest_bad(ui),
            Some('u') => {
                saving = Some('d');
                open = ask_save(ui, "a..txt");
            }
            Some(c @ ('w' | 'd' | 'c' | 'h')) => {
                saving = Some(c);
                open = ask_save(ui, "out.txt");
            }
            Some('o') => open = ask(ui, Filter::Text),
            Some('f') => open = ask(ui, Filter::Only("Sign in to MeoOS", "srt")),
            Some('b') => {
                open = ask(ui, Filter::All);
                drop(ask(ui, Filter::All));
            }
            Some('s') => at = Some(ui.now.wrapping_add(LONG_MS)),
            _ => {}
        }
        if let Some(t) = at {
            let left = t.wrapping_sub(ui.now) as i32;
            if left <= 0 {
                at = None;
                open = ask(ui, Filter::All);
            } else {
                ui.request_frame_in(left as u32);
            }
        }
        if let Some(answer) = open.as_mut().and_then(|c| c.poll(ui)) {
            open = None;
            match saving.take() {
                Some(how) => held = save(answer, how),
                None => report(answer),
            }
        }
        ui.label("o: open a file, w: save one.");
    });
}

meokit::app!(start);
meokit::app_manifest!([]);
