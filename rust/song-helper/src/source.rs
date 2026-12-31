//! The file behind the pipes. Each question costs a trip to the client and back, and the readers of containers ask
//! for a few bytes at a time, so small reads are served from a block.
use alloc::vec::Vec;

use songfile::{Error, Source};
use thumbs::server::{File, Pipes};

const BLOCK: usize = 16 << 10;

pub(crate) struct Ranges<'a, 'p, P: Pipes> {
    file: &'a mut File<'p, P>,
    /// Bytes of the file from `at` on.
    block: Vec<u8>,
    at: u64,
}

impl<'a, 'p, P: Pipes> Ranges<'a, 'p, P> {
    pub fn new(file: &'a mut File<'p, P>) -> Self {
        Ranges {
            file,
            block: Vec::new(),
            at: 0,
        }
    }

    /// What the block holds from `pos` on.
    fn held(&self, pos: u64) -> &[u8] {
        let skip = pos.checked_sub(self.at).and_then(|n| usize::try_from(n).ok());
        skip.and_then(|n| self.block.get(n..)).unwrap_or_default()
    }
}

impl<P: Pipes + Send + Sync> Source for Ranges<'_, '_, P> {
    fn size(&self) -> u64 {
        self.file.len()
    }

    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        if self.held(pos).is_empty() {
            if buf.len() >= BLOCK {
                return self.file.read_at(pos, buf).map_err(|_| Error::Io);
            }
            self.block.resize(BLOCK, 0);
            let read = self.file.read_at(pos, &mut self.block);
            self.block.truncate(*read.as_ref().unwrap_or(&0));
            self.at = pos;
            read.map_err(|_| Error::Io)?;
        }
        let held = self.held(pos);
        let n = held.len().min(buf.len());
        buf[..n].copy_from_slice(&held[..n]);
        Ok(n)
    }
}
