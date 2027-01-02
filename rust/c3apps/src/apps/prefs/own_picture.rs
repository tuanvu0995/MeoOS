//! A picture of one's own for an account: choose an image file, have it decoded and keep its middle square at
//! 48 px. The file is not trusted, and this program does not decode it: the bytes go to a helper (this program as
//! `prefs --previews`) that has no file rights and answers with pixels (docs/apps/images.md, "Previews").
use alloc::string::String;
use alloc::vec::Vec;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::fs;
use meokit::process::{Child, Command, Stdio};
use meokit::ui::Ui;
use thumbs::driver::{Driver, Files, Helper, Io, Spawn};
use thumbs::{Client, Key, Kind, State};

/// The side of an account's picture.
const SIDE: usize = 48;
/// The longest side asked of the helper: the shorter one of an image of up to 8:1 still has `SIDE` pixels.
const PREVIEW_SIDE: u16 = 384;
/// Files above this are refused without being read.
const FILE_MAX: u64 = 16 << 20;
const PUMP_MS: u32 = 20;
/// What shows where an image is transparent.
const BEHIND: u32 = 0xFFFFFF;

struct Running(Child);

fn moved(r: meokit::process::Result<usize>) -> Io {
    match r {
        Ok(0) => Io::Broken,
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
        let mut c = Command::new("prefs");
        c.arg("--previews").no_permissions().stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
        let mut child = c.spawn().ok()?;
        child.stdin.as_mut()?.set_nonblocking(true).ok()?;
        child.stdout.as_mut()?.set_nonblocking(true).ok()?;
        Some(Running(child))
    }
}

struct Disk;

impl Files for Disk {
    fn load(&mut self, key: &Key) -> Option<Vec<u8>> {
        fs::read_max(&key.path, FILE_MAX as usize).ok()
    }
    fn open(&mut self, _: &Key) -> Option<u64> {
        None
    }
    fn read(&mut self, _: u64, _: &mut [u8]) -> Option<usize> {
        None
    }
}

struct Decoding {
    driver: Driver<Start>,
    key: Key,
}

/// The work from the button to the pixels; nothing until `choose` is called. Dropping it ends the chooser and
/// the helper.
#[derive(Default)]
pub struct OwnPicture {
    chooser: Option<Chooser>,
    decoding: Option<Decoding>,
}

impl Drop for Decoding {
    fn drop(&mut self) {
        self.driver.stop();
    }
}

impl OwnPicture {
    /// Open the file chooser. False when it cannot be started.
    pub fn choose(&mut self, ui: &mut Ui) -> bool {
        self.decoding = None;
        self.chooser = chooser::choose_open(ui, Filter::Pictures, "").ok();
        self.chooser.is_some()
    }

    /// Call every frame. `Some` once for each choice: the 48 x 48 pixels, or None for a file that cannot be used.
    pub fn poll(&mut self, ui: &mut Ui) -> Option<Option<Vec<u32>>> {
        if let Some(answer) = self.chooser.as_mut().and_then(|c| c.poll(ui)) {
            self.chooser = None;
            if let Answer::Chosen(choice) = answer {
                let Some(key) = usable(choice.path()) else { return Some(None) };
                let mut driver = Driver::new(Client::new(PREVIEW_SIDE as usize * PREVIEW_SIDE as usize * 4), Start);
                driver.client.want([key.clone()]);
                self.decoding = Some(Decoding { driver, key });
            }
        }
        let work = self.decoding.as_mut()?;
        work.driver.pump(u64::from(ui.now), &mut Disk);
        let result = match work.driver.client.get(&work.key) {
            State::Waiting => {
                ui.request_frame_in(PUMP_MS);
                return None;
            }
            State::Ready { picture, .. } => {
                let image = picture.clone().flatten(BEHIND);
                Some(middle_square(image.pixels(), image.width(), image.height()))
            }
            _ => None,
        };
        self.decoding = None;
        Some(result)
    }
}

/// The request for a file worth sending: a plain file of a bounded size.
fn usable(path: &str) -> Option<Key> {
    // the size of what is read: through a symbolic link, the file it leads to
    let m = fs::followed_metadata(path).ok()?;
    if m.is_dir || m.is_device || m.size == 0 || m.size > FILE_MAX {
        return None;
    }
    Some(Key { path: String::from(path), size: m.size, stamp: 0, max_side: PREVIEW_SIDE, kind: Kind::Picture })
}

/// A `SIDE` x `SIDE` square from the middle of a picture, each pixel the mean of those it covers.
fn middle_square(pixels: &[u32], width: usize, height: usize) -> Vec<u32> {
    let crop = width.min(height);
    let (left, top) = ((width - crop) / 2, (height - crop) / 2);
    let mut out = Vec::with_capacity(SIDE * SIDE);
    for y in 0..SIDE {
        let y0 = top + y * crop / SIDE;
        let y1 = (top + (y + 1) * crop / SIDE).max(y0 + 1);
        for x in 0..SIDE {
            let x0 = left + x * crop / SIDE;
            let x1 = (left + (x + 1) * crop / SIDE).max(x0 + 1);
            let (mut r, mut g, mut b) = (0u32, 0u32, 0u32);
            for row in y0..y1 {
                for &p in &pixels[row * width + x0..row * width + x1] {
                    r += p >> 16 & 0xFF;
                    g += p >> 8 & 0xFF;
                    b += p & 0xFF;
                }
            }
            let n = ((y1 - y0) * (x1 - x0)) as u32;
            out.push(0xFF00_0000 | (r / n) << 16 | (g / n) << 8 | b / n);
        }
    }
    out
}
