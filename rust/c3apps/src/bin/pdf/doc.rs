//! A document that the render helper (the program `pdfrender`, rust/pdfrender) has open. The file is read here
//! and handed to the helper, which has no permission of its own; pages come back as pixels. Nothing here waits
//! for the helper longer than a few milliseconds: call `poll` in every frame while `busy`.

use alloc::vec::Vec;
use meokit::pdfproto::{self as proto, Tile};
use meokit::poll::{Poll, IN};
use meokit::process::{Child, Command, PipeReader, Stdio};
use meokit::sys;

/// The most memory the helper may use: a document that needs more ends it, not the app.
const HELPER_MEM: usize = 256 << 20;
/// How long one `poll` takes in replies before it lets the app draw, in milliseconds.
const BUDGET_MS: u32 = 40;
/// A helper that sends nothing for this long while something is asked of it is given up.
const PATIENCE_MS: u32 = 20_000;
/// The side of the squares a whole page is asked for in.
const SQUARE: u32 = 1024;

pub enum Reply {
    /// The sizes of the pages, in hundredths of a point.
    Opened(Vec<(u32, u32)>),
    Pixels(Tile, Vec<u32>),
    /// One of `proto::FAIL_*`; the document is of no further use.
    Failed(u8),
}

pub struct Document {
    child: Child,
    read: Vec<u8>,
    /// A request is out and its reply is not there yet.
    busy: bool,
    heard: u32,
}

impl Document {
    /// Start a helper on `file`, the whole content of a document. `Reply::Opened` or `Failed` follows.
    pub fn open(file: &[u8], password: &str) -> Option<Document> {
        let mut child = Command::new("pdfrender")
            .no_permissions()
            .mem_max(HELPER_MEM)
            .stdin(Stdio::Piped)
            .stdout(Stdio::Piped)
            .spawn()
            .ok()?;
        let len = 2 + password.len() + file.len();
        let sent = child.stdin.as_mut().map(|to| {
            to.write_all(&proto::header(proto::OPEN, len))?;
            to.write_all(&(password.len() as u16).to_le_bytes())?;
            to.write_all(password.as_bytes())?;
            to.write_all(file)
        });
        let ready = child.stdout.as_mut().map(|from| from.set_nonblocking(true));
        if !matches!((sent, ready), (Some(Ok(())), Some(Ok(())))) {
            let _ = child.kill();
            let _ = child.wait();
            return None;
        }
        Some(Document { child, read: Vec::new(), busy: true, heard: sys::now_ms() })
    }

    pub fn busy(&self) -> bool {
        self.busy
    }

    /// The whole of `page` (`page_width` hundredths of a point wide) drawn `width` pixels wide, `height` rows of
    /// it; this waits for the helper. `None`: the helper failed or there is no memory.
    pub fn page(&mut self, page: usize, page_width: u32, width: u32, height: u32) -> Option<Vec<u32>> {
        self.settle()?;
        let scale = (u64::from(width) * 100_000 / u64::from(page_width.max(1))).clamp(1, u64::from(u32::MAX)) as u32;
        let mut out = Vec::new();
        out.try_reserve_exact(width as usize * height as usize).ok()?;
        out.resize(width as usize * height as usize, 0x00FF_FFFF);
        for y in (0..height).step_by(SQUARE as usize) {
            for x in (0..width).step_by(SQUARE as usize) {
                let tile = Tile { page: page as u32, scale, x, y, w: SQUARE.min(width - x), h: SQUARE.min(height - y) };
                self.ask(tile);
                let pixels = match self.settle()? {
                    Some(Reply::Pixels(got, pixels)) if got == tile => pixels,
                    _ => return None,
                };
                for (row, line) in pixels.chunks_exact(tile.w as usize).enumerate() {
                    let at = (y as usize + row) * width as usize + x as usize;
                    out[at..at + line.len()].copy_from_slice(line);
                }
            }
        }
        Some(out)
    }

    /// Wait until nothing is asked of the helper and return the last reply, if one came. `None`: it failed.
    fn settle(&mut self) -> Option<Option<Reply>> {
        let mut last = None;
        while self.busy {
            match self.poll() {
                Some(Reply::Failed(_)) => return None,
                Some(reply) => last = Some(reply),
                None => {
                    if let Some(from) = self.child.stdout.as_ref() {
                        waits(from);
                    }
                }
            }
        }
        Some(last)
    }

    /// Ask for a rectangle of a page. Only while not `busy`.
    pub fn ask(&mut self, tile: Tile) {
        let Some(to) = self.child.stdin.as_mut() else { return };
        // a helper that is gone shows as the end of its output
        let _ = to.write_all(&proto::header(proto::RENDER, Tile::SIZE)).and_then(|()| to.write_all(&tile.encode()));
        self.busy = true;
        self.heard = sys::now_ms();
    }

    /// The reply, once it is whole.
    pub fn poll(&mut self) -> Option<Reply> {
        if !self.busy {
            return None;
        }
        let ended = self.take_in();
        match self.message() {
            Some(reply) => {
                self.busy = false;
                Some(reply)
            }
            None if ended || sys::now_ms().wrapping_sub(self.heard) > PATIENCE_MS => {
                self.busy = false;
                Some(Reply::Failed(proto::FAIL_DAMAGED))
            }
            None => None,
        }
    }

    /// Read what has arrived, for at most `BUDGET_MS`. True when the helper's output has ended.
    fn take_in(&mut self) -> bool {
        let Some(from) = self.child.stdout.as_mut() else { return true };
        let start = sys::now_ms();
        let mut buf = [0u8; 16 << 10];
        while sys::now_ms().wrapping_sub(start) < BUDGET_MS {
            match from.read(&mut buf) {
                Ok(0) => return true,
                Ok(n) => {
                    if self.read.try_reserve(n).is_err() {
                        return true;
                    }
                    self.read.extend_from_slice(&buf[..n]);
                    self.heard = sys::now_ms();
                }
                Err(e) if e.would_block() => {
                    // the helper is in the middle of a reply: its next part is a moment away
                    if whole(&self.read) || !waits(from) {
                        return false;
                    }
                }
                Err(_) => return true,
            }
        }
        false
    }

    /// Take the reply out of what was read, if all of it is there.
    fn message(&mut self) -> Option<Reply> {
        if !whole(&self.read) {
            return None;
        }
        let body = &self.read[proto::HEADER..];
        let reply = match self.read[0] {
            proto::OPENED => {
                let n = proto::number(body, 0).unwrap_or(0).min(proto::MAX_PAGES as u32) as usize;
                let size = |i: usize| Some((proto::number(body, 4 + i * 8)?, proto::number(body, 8 + i * 8)?));
                let pages: Vec<(u32, u32)> = (0..n).map_while(size).collect();
                if pages.is_empty() { Reply::Failed(proto::FAIL_DAMAGED) } else { Reply::Opened(pages) }
            }
            proto::PIXELS => match Tile::decode(body) {
                Some(tile) if body.len() == Tile::SIZE + (tile.w * tile.h * 4) as usize => {
                    let pixels = body[Tile::SIZE..].chunks_exact(4).map(|p| u32::from_le_bytes([p[0], p[1], p[2], p[3]]));
                    Reply::Pixels(tile, pixels.collect())
                }
                _ => Reply::Failed(proto::FAIL_DAMAGED),
            },
            proto::FAILED => Reply::Failed(body.first().copied().unwrap_or(proto::FAIL_DAMAGED)),
            _ => Reply::Failed(proto::FAIL_DAMAGED),
        };
        self.read.clear();
        Some(reply)
    }
}

/// A whole message is in `read`, or one that is too long ever to be one.
fn whole(read: &[u8]) -> bool {
    match proto::number(read, 1) {
        Some(len) => len > proto::MAX_SIDE * proto::MAX_SIDE * 4 + 64 || read.len() >= proto::HEADER + len as usize,
        None => false,
    }
}

/// Wait a moment for more; false when nothing came.
fn waits(from: &PipeReader) -> bool {
    let mut poll = Poll::new();
    poll.add(from, IN);
    matches!(poll.wait(Some(5)), Ok(n) if n > 0)
}

impl Drop for Document {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}
