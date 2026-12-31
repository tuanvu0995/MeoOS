//! TEST PROGRAM, in the image only with `make TESTS=1`: meokit::process against its real children (chello).
//! Run by tools/proc-test.py; prints one line per check and "spawnprobe: all passed".
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

use meokit::poll::{Event, Poll, HUP, IN};
use meokit::process::{Command, Stdio};
use meokit::{fs, println, sys};

meokit::app!(probe);

struct Checks {
    failed: u32,
}

impl Checks {
    fn check(&mut self, what: &str, ok: bool) {
        println!("  {} {}", if ok { "ok  " } else { "FAIL" }, what);
        self.failed += u32::from(!ok);
    }
}

/// The output of a child that ends by itself, as text; None when it did not start or did not succeed.
fn output(c: &mut Command) -> Option<String> {
    let (status, out, _) = c.stdout(Stdio::Piped).spawn().ok()?.wait_with_output().ok()?;
    status.success().then(|| String::from_utf8_lossy(&out).into_owned())
}

fn probe(_args: Vec<String>) {
    let mut t = Checks { failed: 0 };

    let out = output(Command::new("chello").args(["args", "a", "b c", "d"]));
    t.check("arguments arrive as given", out.is_some_and(|s| s.contains("3 arguments")));

    let out = output(Command::new("chello").args(["env", "C3_PROBE"]).env("C3_PROBE", "from-rust").current_dir("/tmp"));
    t.check("environment and working directory", out.is_some_and(|s| s.contains("C3_PROBE=from-rust cwd=/tmp")));

    // both pipes at once, a little: far below what would fill them
    let filtered = Command::new("chello").arg("filter").stdin(Stdio::Piped).stdout(Stdio::Piped).spawn().ok().and_then(|mut c| {
        c.stdin.take()?.write_all(b"through the child and back").ok()?;
        c.wait_with_output().ok()
    });
    t.check("piped stdin and stdout", filtered.is_some_and(|(s, out, _)| s.success() && out == b"through the child and back"));

    let file = "/tmp/spawnprobe.out";
    let ran = fs::File::open(file, fs::Mode::Write)
        .ok()
        .and_then(|f| Command::new("chello").args(["args", "x"]).stdout(Stdio::File(f)).spawn().ok()?.wait().ok());
    t.check("output into a file", ran.is_some_and(|s| s.success()) && fs::read_to_string(file).is_ok_and(|s| s.contains("1 arguments")));
    let _ = fs::remove(file);

    match Command::new("chello").args(["sleep", "500"]).stdout(Stdio::Piped).spawn() {
        Ok(mut c) => {
            t.check("try_wait of a running child", c.try_wait() == Ok(None));
            let out = c.stdout.as_mut().unwrap();
            let blocked = out.set_nonblocking(true).is_ok() && out.read(&mut [0; 16]).is_err_and(|e| e.would_block());
            t.check("an empty non-blocking pipe would block", blocked);
            let mut ended = Ok(None);
            for _ in 0..200 {                               // up to 10 s: a busy host makes the machine slow
                ended = c.try_wait();
                if ended != Ok(None) {
                    break;
                }
                sys::sleep_ms(50);
            }
            t.check("try_wait of an ended child", ended.is_ok_and(|s| s.is_some_and(|s| s.code() == Some(0))));
        }
        Err(_) => t.check("start a sleeping child", false),
    }

    let killed = Command::new("chello").args(["sleep", "30000"]).spawn().ok().and_then(|mut c| {
        c.kill().ok()?;
        c.wait().ok()
    });
    t.check("kill", killed.is_some_and(|s| s.signal() == Some(9) && s.code().is_none()));

    let out = output(Command::new("chello").arg("noperm").no_permissions());
    t.check("a child without permissions", out.is_some_and(|s| s.contains("0 calls were not refused")));
    let refused = Command::new("chello").no_permissions().stdout(Stdio::Inherit).spawn();
    t.check("which cannot be given the terminal", refused.is_err_and(|e| e.errno() == 22));

    // meokit::poll: a child's pipe and an event counter in one wait
    let event = Event::new();
    let child = Command::new("chello").args(["args", "x"]).stdout(Stdio::Piped).spawn();
    let polled = event.ok().zip(child.ok()).and_then(|(event, mut c)| {
        let mut out = c.stdout.take()?;
        let (mut text, mut ended) = (Vec::new(), false);
        while !ended {
            let mut poll = Poll::new();
            let p = poll.add(&out, IN);
            poll.add(&event, IN);
            if poll.wait(Some(10_000)).ok()? == 0 {
                return None;
            }
            if poll.ready(p) & (IN | HUP) != 0 {
                let mut buf = [0u8; 64];
                let n = out.read(&mut buf).ok()?;
                text.extend_from_slice(&buf[..n]);
                ended = n == 0;
            }
        }
        c.wait().ok()?;
        event.signal(3).ok()?;
        event.signal(4).ok()?;
        let mut poll = Poll::new();
        let e = poll.add(&event, IN);
        let woke = poll.wait(Some(0)).ok()? == 1 && poll.ready(e) == IN;
        Some(woke && event.take().ok()? == 7 && event.take().ok()? == 0 && String::from_utf8_lossy(&text).contains("1 arguments"))
    });
    t.check("poll: a child's pipe to its end, and an event counter", polled == Some(true));

    if t.failed == 0 {
        println!("spawnprobe: all passed");
    }
    sys::exit(i32::from(t.failed != 0));
}
