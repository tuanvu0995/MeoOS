//! The size of a film, asked of this program's preview helper, which has no rights (docs/apps/images.md, "Previews"). The
//! front part reads the ranges that the helper asks for and understands none of them.

use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs::{File, Mode, Seek};
use meokit::process::{Command, Stdio};
use meokit::sys;
use thumbs::driver::{Driver, Files, Helper, Io, Spawn};
use thumbs::{Client, Key, Kind, State};

/// Longest time to wait for the answer.
const WAIT_MS: u32 = 10_000;
/// Sizes a film can have; the helper is not believed beyond them.
const SIDES: core::ops::RangeInclusive<u32> = 1..=16_384;

struct Running(meokit::process::Child);

fn moved(r: meokit::process::Result<usize>) -> Io {
    match r {
        Ok(n) => Io::Moved(n),
        Err(e) if e.would_block() => Io::WouldBlock,
        Err(_) => Io::Broken,
    }
}

impl Helper for Running {
    fn write(&mut self, data: &[u8]) -> Io {
        self.0.stdin.as_mut().map_or(Io::Broken, |p| moved(p.write(data)))
    }
    fn read(&mut self, buf: &mut [u8]) -> Io {
        self.0.stdout.as_mut().map_or(Io::Broken, |p| moved(p.read(buf)))
    }
    fn end(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

struct Start;

impl Spawn for Start {
    type Helper = Running;
    fn spawn(&mut self) -> Option<Running> {
        let mut command = Command::new("video");
        command.arg("--previews").no_permissions().stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
        let mut running = Running(command.spawn().ok()?);
        let ready = running.0.stdin.as_mut().is_some_and(|p| p.set_nonblocking(true).is_ok())
            && running.0.stdout.as_mut().is_some_and(|p| p.set_nonblocking(true).is_ok());
        if ready {
            Some(running)
        } else {
            running.end();
            None
        }
    }
}

struct Disk(Option<File>);

impl Files for Disk {
    fn load(&mut self, _: &Key) -> Option<Vec<u8>> {
        None
    }
    fn open(&mut self, key: &Key) -> Option<u64> {
        let mut file = File::open(&key.path, Mode::Read).ok()?;
        let len = file.seek(Seek::End(0)).ok()?;
        self.0 = Some(file);
        Some(len)
    }
    fn read(&mut self, pos: u64, buf: &mut [u8]) -> Option<usize> {
        let file = self.0.as_mut()?;
        file.seek(Seek::Start(pos)).ok()?;
        let mut done = 0;
        while done < buf.len() {
            match file.read(&mut buf[done..]).ok()? {
                0 => break,
                n => done += n,
            }
        }
        Some(done)
    }
}

/// Width and height at which a film is shown; `None` when it is not a film or the helper cannot say.
pub fn size(path: &str) -> Option<(u32, u32)> {
    let key = Key { path: String::from(path), max_side: 0, kind: Kind::Media, ..Key::default() };
    let mut driver = Driver::new(Client::new(0), Start);
    driver.client.want([key.clone()]);
    let start = sys::now_ms();
    // one for the whole exchange: it keeps the file open between the ranges that the helper asks for
    let mut disk = Disk(None);
    while driver.client.get(&key) == State::Waiting && driver.busy() {
        if sys::now_ms().wrapping_sub(start) >= WAIT_MS {
            return None;
        }
        if !driver.pump(u64::from(sys::now_ms()), &mut disk) {
            sys::sleep_ms(1);
        }
    }
    let (w, h) = driver.client.original(&key)?;
    (SIDES.contains(&w) && SIDES.contains(&h)).then_some((w, h))
}
