//! What awk needs from the system, and the reading of records.

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

/// The longest record.
const MAX_RECORD: usize = 16 * 1024 * 1024;

pub trait Read {
    /// 0 at the end.
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, String>;
}

pub trait Write {
    fn write(&mut self, data: &[u8]) -> Result<(), String>;
}

/// What awk needs from the system. Paths may be relative to the working folder.
pub trait Os {
    fn open(&mut self, path: &str) -> Result<Box<dyn Read>, String>;
    /// A file to write, emptied first unless `append`.
    fn create(&mut self, path: &str, append: bool) -> Result<Box<dyn Write>, String>;
    fn stdin(&mut self) -> Box<dyn Read>;
    fn stdout(&mut self) -> Box<dyn Write>;
    fn stderr(&mut self) -> Box<dyn Write>;
    fn env(&mut self, name: &str) -> Option<String>;
    fn seconds(&mut self) -> u64;
}

/// The records of one input.
pub struct Reader {
    stream: Box<dyn Read>,
    buffer: Vec<u8>,
    at: usize,
    ended: bool,
}

impl Reader {
    pub fn new(stream: Box<dyn Read>) -> Reader {
        Reader { stream, buffer: Vec::new(), at: 0, ended: false }
    }

    fn fill(&mut self) -> Result<(), String> {
        if self.at > 0 {
            self.buffer.drain(..self.at);
            self.at = 0;
        }
        if self.buffer.len() > MAX_RECORD {
            return Err(String::from("record too long"));
        }
        let mut chunk = [0u8; 4096];
        let n = self.stream.read(&mut chunk)?;
        self.ended = n == 0;
        self.buffer.extend_from_slice(&chunk[..n]);
        Ok(())
    }

    /// The next record. `separator` is RS: its first byte ends a record, and when it is empty, blank lines do.
    pub fn next(&mut self, separator: &[u8]) -> Result<Option<Vec<u8>>, String> {
        let paragraphs = separator.is_empty();
        let end = separator.first().copied().unwrap_or(b'\n');
        let mut searched = 0;
        loop {
            if paragraphs {
                while self.buffer.get(self.at) == Some(&b'\n') {
                    self.at += 1;
                }
            }
            let rest = &self.buffer[self.at..];
            let found = if paragraphs {
                rest.windows(2).skip(searched).position(|w| w == b"\n\n").map(|i| i + searched)
            } else {
                rest[searched..].iter().position(|&b| b == end).map(|i| i + searched)
            };
            if let Some(length) = found {
                let record = rest[..length].to_vec();
                self.at += length + 1;
                return Ok(Some(record));
            }
            searched = if paragraphs { rest.len().saturating_sub(1) } else { rest.len() };
            if self.ended {
                let mut record = rest.to_vec();
                self.at = self.buffer.len();
                if paragraphs {
                    while record.last() == Some(&b'\n') {
                        record.pop();
                    }
                }
                return Ok((!record.is_empty()).then_some(record));
            }
            self.fill()?;
        }
    }
}
