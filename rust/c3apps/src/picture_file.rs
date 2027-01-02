//! What every program that decodes picture files with `c3pixel` needs from the system (docs/apps/images.md): how
//! much memory there is for it, and the decompressor for PNG.

use alloc::boxed::Box;
use c3pixel::png_dec::{Packed, Unzip};
use meokit::fs;

/// Most memory a program plans with, whatever is free: the heap of a process ends at 256 MB.
const BUDGET_MAX: usize = 192 << 20;

/// Memory a program may use for pictures now: three quarters of what is free.
pub fn budget() -> usize {
    let text = fs::read("/proc/meminfo").unwrap_or_default();
    let text = core::str::from_utf8(&text).unwrap_or("");
    let kb = |key: &str| {
        let line = text.lines().find(|l| l.starts_with(key));
        line.and_then(|l| l.split_whitespace().nth(1)).and_then(|v| v.parse::<usize>().ok()).unwrap_or(0)
    };
    // A process takes its memory from the page pool; where apps run in the kernel there is no pool.
    let free = match kb("PagesTotal") {
        0 => kb("MemTotal").saturating_sub(kb("MemUsed")),
        _ => kb("PagesFree"),
    };
    let free = free.saturating_mul(1024);
    (free / 4 * 3).min(BUDGET_MAX)
}

/// The zlib stream inside a PNG file, read by the `archive` crate.
struct Idat<'a>(Packed<'a>);

impl archive::Source for Idat<'_> {
    fn read_at(&mut self, _pos: u64, buf: &mut [u8]) -> archive::Result<usize> {
        Ok(self.0.read(buf))
    }
    fn size(&self) -> Option<u64> {
        None
    }
}

struct Zlib<'a>(archive::ZlibReader<'a>);

impl Unzip for Zlib<'_> {
    fn read(&mut self, out: &mut [u8]) -> Option<usize> {
        self.0.read(out).ok()
    }
}

/// What `c3pixel::file::decode` takes as `unzip`.
pub fn unzip<'a>(packed: Packed<'a>) -> Box<dyn Unzip + 'a> {
    Box::new(Zlib(archive::ZlibReader::new(Box::new(Idat(packed)))))
}
