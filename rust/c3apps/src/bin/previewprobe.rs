//! Test of a preview helper (docs/apps/images.md, "Previews"), only in images built with TESTS=1:
//!
//!     previewprobe SIDE PROGRAM [ARGUMENT] -- FILE...
//!
//! starts the helper without permissions, asks it for a media preview of every file and prints one line for each.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs::{File, Mode, Seek};
use meokit::process::{Child, Command, Stdio};
use meokit::{println, sys};
use thumbs::driver::{Driver, Files, Helper, Io, Spawn};
use thumbs::{Client, Key, Kind, State};

struct Running(Child);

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

struct Start {
    command: Vec<String>,
    count: u32,
}

impl Spawn for Start {
    type Helper = Running;
    fn spawn(&mut self) -> Option<Running> {
        let mut c = Command::new(&self.command[0]);
        c.args(&self.command[1..]).no_permissions().stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
        let mut child = c.spawn().ok()?;
        child.stdin.as_mut()?.set_nonblocking(true).ok()?;
        child.stdout.as_mut()?.set_nonblocking(true).ok()?;
        self.count += 1;
        println!("previewprobe: helper {} started", self.count);
        Some(Running(child))
    }
}

struct Disk(Option<File>);

impl Files for Disk {
    fn load(&mut self, _: &Key) -> Option<Vec<u8>> {
        None
    }
    fn open(&mut self, key: &Key) -> Option<u64> {
        let mut f = File::open(&key.path, Mode::Read).ok()?;
        let len = f.seek(Seek::End(0)).ok()?;
        self.0 = Some(f);
        Some(len)
    }
    fn read(&mut self, pos: u64, buf: &mut [u8]) -> Option<usize> {
        let f = self.0.as_mut()?;
        f.seek(Seek::Start(pos)).ok()?;
        let mut done = 0;
        while done < buf.len() {
            match f.read(&mut buf[done..]).ok()? {
                0 => break,
                n => done += n,
            }
        }
        Some(done)
    }
}

fn start(args: Vec<String>) {
    let Some(split) = args.iter().position(|a| a == "--").filter(|&i| i > 2) else {
        println!("usage: previewprobe SIDE PROGRAM [ARGUMENT] -- FILE...");
        sys::exit(2);
    };
    let side = args[1].parse().unwrap_or(256);
    let key = |p: &String| Key { path: p.clone(), max_side: side, kind: Kind::Media, ..Key::default() };
    let keys: Vec<Key> = args[split + 1..].iter().map(key).collect();
    let mut driver = Driver::new(Client::new(16 << 20), Start { command: args[2..split].to_vec(), count: 0 });
    driver.client.want(keys.clone());
    let mut disk = Disk(None);
    for k in &keys {
        let began = sys::now_ms();
        while driver.client.get(k) == State::Waiting && driver.busy() {
            if !driver.pump(u64::from(sys::now_ms()), &mut disk) {
                sys::sleep_ms(1);
            }
        }
        let c = &driver.client;
        let what = match c.get(k) {
            State::Ready { picture, .. } => {
                // the mean color, to tell a cover from a frame
                let px = picture.image.pixels();
                let mean = |shift: u32| px.iter().map(|p| (p >> shift & 0xFF) as usize).sum::<usize>() / px.len().max(1);
                let rgb = [mean(16), mean(8), mean(0)];
                alloc::format!("{}x{} mean {:?}", picture.width(), picture.height(), rgb)
            }
            State::Failed(f) => alloc::format!("{:?}", f),
            state => alloc::format!("{:?}", state),
        };
        let length = c.media(k).and_then(|m| m.duration).map(|d| d / 1000);
        println!("{}: {}, original {:?}, {:?} ms long, {} ms", k.path, what, c.original(k), length, sys::now_ms() - began);
    }
    println!("previewprobe: done");
}

meokit::app!(start);
