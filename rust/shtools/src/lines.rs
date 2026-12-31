//! Lines of an input, one at a time, without holding the whole of it.

use crate::{Error, Stream};
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

/// A longer line is an error: nothing that reads by lines needs one, and it bounds the memory.
const MAX_LINE: usize = 1024 * 1024;

pub struct Lines {
    stream: Box<dyn Stream>,
    buffer: Vec<u8>,
    at: usize,
    ended: bool,
    /// The line given out last had a line end.
    closed: bool,
}

impl Lines {
    pub fn new(stream: Box<dyn Stream>) -> Lines {
        Lines { stream, buffer: Vec::new(), at: 0, ended: false, closed: false }
    }

    pub fn ended_line(&self) -> bool {
        self.closed
    }

    /// The next line into `line`, without its line end; false at the end of the input.
    pub fn next(&mut self, line: &mut Vec<u8>) -> crate::Result<bool> {
        line.clear();
        let mut chunk = [0u8; 4096];
        loop {
            if let Some(end) = self.buffer[self.at..].iter().position(|&b| b == b'\n') {
                line.extend_from_slice(&self.buffer[self.at..self.at + end]);
                self.at += end + 1;
                self.closed = true;
                return Ok(true);
            }
            line.extend_from_slice(&self.buffer[self.at..]);
            self.buffer.clear();
            self.at = 0;
            if line.len() > MAX_LINE {
                return Err(Error(String::from("line too long")));
            }
            if self.ended {
                self.closed = false;
                return Ok(!line.is_empty());
            }
            let n = self.stream.read(&mut chunk)?;
            self.ended = n == 0;
            self.buffer.extend_from_slice(&chunk[..n]);
        }
    }
}
