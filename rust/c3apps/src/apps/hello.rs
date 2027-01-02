//! The smallest GUI app: a greeting. This is the "hello window" of docs/ui/ui-guide.md.
use meokit::editor::Editor;
use meokit::{sys, ui};
use alloc::string::String;
use alloc::vec::Vec;

pub fn main(args: Vec<String>) {
    if args.get(1).map(|a| a == "panic").unwrap_or(false) {
        panic!("requested panic (crash test)");    // only this app ends; see docs/ui/ui-guide.md
    }
    if args.get(1).map(|a| a == "secrets").unwrap_or(false) {
        return secrets_test();
    }
    if args.get(1).map(|a| a == "files").unwrap_or(false) {
        return files_test();
    }
    let mut name = String::from("MeoOS");
    let mut greeting = String::new();
    ui::run("Hello", 360, 220, |ui| {
        ui.title("Hello!");
        ui.label("What is your name?");
        let (_, enter) = ui.text_input(&mut name);
        ui.row(|ui| {
            if ui.primary_button("Say hello") || enter {
                greeting = alloc::format!("Hello, {}!", name);
            }
        });
        if !greeting.is_empty() {
            ui.bold(&greeting);
        }
    });
}

/// `hellogui secrets`: a test window for the clipboard's secret items, the password field and the secret
/// editor (docs/ui/text-input.md, "Secrets" and "Which fields are safe for secrets"). Not an example to copy.
fn secrets_test() {
    let mut status = String::from("ready");
    let mut clear_at: Option<u32> = None;
    let mut pw = String::new();
    let mut ed = Editor::secret(64);
    ed.set_copy_ttl(30000);
    ui::run("Secrets test", 420, 400, |ui| {
        ui.row(|ui| {
            if ui.button("Secret 30 s") {
                status = alloc::format!("set_secret: {:?}", sys::clipboard_set_secret("hunter2-secret", 30000));
            }
            if ui.button("Plain copy") {
                status = alloc::format!("set: {}", sys::clipboard_set("plain-text"));
            }
            if ui.button("Clear own") {
                status = alloc::format!("clear_own: {}", sys::clipboard_clear_own());
            }
            if ui.button("in 8 s") {
                clear_at = Some(ui.now.wrapping_add(8000));
                status = String::from("clear_own in 8 s");
            }
        });
        if let Some(t) = clear_at {
            ui.request_frame_in(t.wrapping_sub(ui.now).min(8000));
        }
        if matches!(clear_at, Some(t) if ui.now.wrapping_sub(t) < 0x8000_0000) {
            clear_at = None;
            status = alloc::format!("timed clear_own (focused: {}): {}", ui.focused, sys::clipboard_clear_own());
            meokit::println!("[secrets] {}", status);
        }
        ui.label(&status);
        ui.row(|ui| {
            ui.password_input(&mut pw);
            if ui.button("Wipe") {
                ui.password_wipe(&mut pw);
            }
        });
        ui.muted(&alloc::format!("password: {} bytes, capacity {}", pw.len(), pw.capacity()));
        ui.text_area(&mut ed, 150);
        ui.muted(&alloc::format!("secret editor: {} of 64 bytes, capacity {}", ed.text.len(), ed.text.capacity()));
    });
}

/// `hellogui files`: a self-test of `fs::File` (append, seek, read at a position, sync), without a window.
/// Prints "file test passed" or what went wrong; tools/proc-test.py runs it.
fn files_test() {
    use meokit::fs::{self, File, Mode, Seek};
    let path = "/tmp/hello-files.txt";
    let run = || -> fs::Result<bool> {
        let _ = fs::remove(path);
        let mut f = File::open(path, Mode::Append)?;
        f.write_all(b"one\n")?;
        f.sync()?;
        drop(f);
        let mut f = File::open(path, Mode::Append)?;
        f.write_all(b"two\n")?;
        drop(f);
        let mut f = File::open(path, Mode::ReadWrite)?;
        let end = f.seek(Seek::End(0))?;
        f.seek(Seek::Start(4))?;
        let mut buf = [0u8; 3];
        let n = f.read(&mut buf)?;
        f.seek(Seek::Start(0))?;
        f.write_all(b"ONE")?;
        drop(f);
        Ok(end == 8 && n == 3 && &buf == b"two" && fs::read(path)? == b"ONE\ntwo\n")
    };
    match run() {
        Ok(true) => meokit::println!("file test passed"),
        Ok(false) => meokit::println!("file test FAILED: wrong content"),
        Err(e) => meokit::println!("file test FAILED: {}", e.message()),
    }
    let _ = fs::remove(path);
}
