//! The player's end of the codec add-on: decoders that are programs of their own (`video-decoder`, started by the
//! front part), spoken to over two pipes each (`video_core::codec`). What a decoder says is not trusted: every number
//! is checked by the protocol, a picture is copied out of the shared memory once, and a decoder that ends or stops
//! answering is given up (`Trouble::Gone`), so that nothing here waits for ever.

use crate::raw::Fd;
use alloc::vec::Vec;
use c3video::{Matrix, Picture, Plane, Samples};
use core::ffi::c_int;
use meokit::poll::{self, Poll, Pollable};
use video_core::codec::{
    CodecError, FromDecoder, Layout, PictureInfo, Stream, ToDecoder, MEMORY_BYTES, SLOT_BYTES,
};
use video_core::{Decode, DecodeSound, Trouble};

/// Longest wait for a decoder to have loaded its libraries, and for any later step of an answer.
const START_MS: u32 = 20_000;
const ANSWER_MS: u32 = 10_000;
/// Frames of AAC that are decoded and thrown away before the wanted place after a jump.
const PREROLL: u32 = 2_048;

/// The decoder is lost.
struct Lost;

struct Handle(Fd);

impl Pollable for Handle {
    fn poll_fd(&self) -> c_int {
        self.0.number()
    }
}

/// The two pipes to one decoder.
pub struct Channel {
    to: Handle,
    from: Handle,
    stream: Stream,
    chunk: Vec<u8>,
    dead: bool,
}

/// An answer, without borrowing the stream. Sound is appended to the caller's buffer.
enum Reply {
    Ready,
    Opened(u32),
    Picture(PictureInfo),
    Sound,
    Done,
    Failed(CodecError),
}

fn wait(on: &Handle, events: u16, timeout_ms: u32) -> Result<(), Lost> {
    let mut poll = Poll::new();
    poll.add(on, events);
    match poll.wait(Some(timeout_ms)) {
        Ok(n) if n > 0 => Ok(()),
        _ => Err(Lost),
    }
}

impl Channel {
    pub fn new(to: Fd, from: Fd) -> Option<Channel> {
        if !to.set_nonblocking() || !from.set_nonblocking() {
            return None;
        }
        let mut chunk = Vec::new();
        chunk.resize(64 << 10, 0);
        Some(Channel { to: Handle(to), from: Handle(from), stream: Stream::default(), chunk, dead: false })
    }

    fn send(&mut self, message: ToDecoder) -> Result<(), Lost> {
        let bytes = message.encode().ok_or(Lost)?;
        let mut rest = &bytes[..];
        while !rest.is_empty() && !self.dead {
            wait(&self.to, poll::OUT, ANSWER_MS).inspect_err(|_| self.dead = true)?;
            match self.to.0.write(rest) {
                Some(n) if n > 0 => rest = &rest[n..],
                _ => self.dead = true,
            }
        }
        if self.dead {
            return Err(Lost);
        }
        Ok(())
    }

    fn receive(&mut self, timeout_ms: u32, sound: &mut Vec<i16>) -> Result<Reply, Lost> {
        while !self.dead {
            match self.stream.next_from_decoder() {
                Ok(Some(message)) => {
                    return Ok(match message {
                        FromDecoder::Ready => Reply::Ready,
                        FromDecoder::Opened { rate } => Reply::Opened(rate),
                        FromDecoder::Picture(info) => Reply::Picture(info),
                        FromDecoder::Sound { samples, .. } => {
                            sound.extend(samples.chunks_exact(2).map(|b| i16::from_le_bytes([b[0], b[1]])));
                            Reply::Sound
                        }
                        FromDecoder::Done => Reply::Done,
                        FromDecoder::Failed(e) => Reply::Failed(e),
                    });
                }
                Ok(None) => {}
                Err(_) => break,
            }
            if wait(&self.from, poll::IN, timeout_ms).is_err() {
                break;
            }
            match self.from.0.file.read(&mut self.chunk) {
                Ok(n) if n > 0 => self.stream.add(&self.chunk[..n]),
                _ => break,
            }
        }
        self.dead = true;
        Err(Lost)
    }

    /// Wait for the decoder to have given up its rights, and only then hand it the codec's set-up data, which comes
    /// from the film. The rate of its sound (0 for pictures); `None` when there is no decoder or it refuses.
    fn open(&mut self, config: &[u8]) -> Option<u32> {
        let none = &mut Vec::new();
        let Ok(Reply::Ready) = self.receive(START_MS, none) else { return None };
        self.send(ToDecoder::Config(config)).ok()?;
        let Ok(Reply::Opened(rate)) = self.receive(ANSWER_MS, none) else { return None };
        let Ok(Reply::Done) = self.receive(ANSWER_MS, none) else { return None };
        Some(rate)
    }
}

/// A decoder of pictures.
pub struct RemotePicture {
    channel: Channel,
    /// The shared memory, mapped to read: `MEMORY_BYTES` that the decoder may change at any moment, so they are only
    /// ever copied, never borrowed.
    memory: *const u8,
    /// A request was sent and its end has not come yet.
    pending: bool,
    bytes: Vec<u8>,
    words: Vec<u16>,
}

fn trouble(e: CodecError) -> Trouble {
    match e {
        CodecError::TooLarge => Trouble::TooLarge,
        CodecError::NoMemory => Trouble::NoMemory,
        _ => Trouble::Damaged,
    }
}

impl RemotePicture {
    /// `memory` is the mapping of the picture memory that `raw::map` made with `MEMORY_BYTES`.
    pub fn open(mut channel: Channel, memory: *const u8, config: &[u8]) -> Option<RemotePicture> {
        channel.open(config)?;
        Some(RemotePicture { channel, memory, pending: false, bytes: Vec::new(), words: Vec::new() })
    }

    fn request(&mut self, message: ToDecoder) -> Result<(), Trouble> {
        // the answer to the last request is taken first
        while self.pending {
            if let Err(Trouble::Gone) = self.take().map(|_| ()) {
                return Err(Trouble::Gone);
            }
        }
        self.channel.send(message).map_err(|_| Trouble::Gone)?;
        self.pending = true;
        Ok(())
    }

    /// The next picture of the answer, copied into this decoder's own memory.
    fn take(&mut self) -> Result<Option<PictureInfo>, Trouble> {
        if !self.pending {
            return Ok(None);
        }
        match self.channel.receive(ANSWER_MS, &mut Vec::new()) {
            Ok(Reply::Done) => {
                self.pending = false;
                Ok(None)
            }
            Ok(Reply::Failed(e)) => {
                self.pending = false;
                Err(trouble(e))
            }
            Ok(Reply::Picture(info)) => {
                let copied = self.copy(&info);
                self.channel.send(ToDecoder::Release(info.slot)).map_err(|_| Trouble::Gone)?;
                copied.map(|()| Some(info))
            }
            _ => {
                self.pending = false;
                self.channel.dead = true;
                Err(Trouble::Gone)
            }
        }
    }

    fn copy(&mut self, info: &PictureInfo) -> Result<(), Trouble> {
        let layout = Layout::new(u32::from(info.width), u32::from(info.height), info.bits).ok_or(Trouble::TooLarge)?;
        let at = usize::from(info.slot) * SLOT_BYTES;
        // the protocol checked the slot and the size, so this always holds
        if at + layout.len() > MEMORY_BYTES {
            return Err(Trouble::Damaged);
        }
        let len = layout.len();
        if layout.bytes == 1 {
            self.bytes.clear();
            self.bytes.try_reserve_exact(len).map_err(|_| Trouble::NoMemory)?;
            // SAFETY: the source lies in the mapping (checked above) and the target has room for `len` bytes
            unsafe {
                core::ptr::copy_nonoverlapping(self.memory.add(at), self.bytes.as_mut_ptr(), len);
                self.bytes.set_len(len);
            }
        } else {
            self.words.clear();
            self.words.try_reserve_exact(len / 2).map_err(|_| Trouble::NoMemory)?;
            // SAFETY: as above; copied as bytes, and any two bytes are a u16
            unsafe {
                core::ptr::copy_nonoverlapping(self.memory.add(at), self.words.as_mut_ptr().cast::<u8>(), len);
                self.words.set_len(len / 2);
            }
        }
        Ok(())
    }

    fn picture(&self, info: &PictureInfo) -> Option<Picture<'_>> {
        let layout = Layout::new(u32::from(info.width), u32::from(info.height), info.bits)?;
        let (luma, chroma) = (layout.width * layout.height, layout.chroma_width * layout.chroma_height);
        let plane = |from: usize, len: usize, stride: usize| Plane {
            samples: if layout.bytes == 1 {
                Samples::Bits8(&self.bytes[from..from + len])
            } else {
                Samples::Wide(&self.words[from..from + len], info.bits)
            },
            stride,
        };
        Some(Picture {
            width: layout.width,
            height: layout.height,
            luma: plane(0, luma, layout.width),
            chroma: Some([
                plane(luma, chroma, layout.chroma_width),
                plane(luma + chroma, chroma, layout.chroma_width),
            ]),
            half_width: true,
            half_height: true,
            matrix: Matrix::from_code(u32::from(info.matrix), layout.height),
            full_range: info.full_range,
        })
    }
}

impl Decode for RemotePicture {
    fn send(&mut self, packet: &[u8], time: i64) -> Result<(), Trouble> {
        if packet.len() > video_core::codec::PACKET_MAX {
            return Err(Trouble::Damaged);
        }
        self.request(ToDecoder::Packet { time, data: packet })
    }

    fn next(&mut self) -> Result<Option<(i64, Picture<'_>)>, Trouble> {
        let Some(info) = self.take()? else { return Ok(None) };
        Ok(self.picture(&info).map(|p| (info.time, p)))
    }

    fn flush(&mut self) {
        if self.request(ToDecoder::Flush).is_ok() {
            while self.pending {
                if let Err(Trouble::Gone) = self.take().map(|_| ()) {
                    break;
                }
            }
        }
    }

    fn end(&mut self) -> Result<(), Trouble> {
        self.request(ToDecoder::End)
    }
}

/// A decoder of sound.
pub struct RemoteSound {
    channel: Channel,
    rate: u32,
}

impl RemoteSound {
    pub fn open(mut channel: Channel, config: &[u8]) -> Option<RemoteSound> {
        let rate = channel.open(config).filter(|&rate| rate != 0)?;
        Some(RemoteSound { channel, rate })
    }

    /// Send a request and take its whole answer.
    fn ask(&mut self, message: ToDecoder, out: &mut Vec<i16>) {
        if self.channel.send(message).is_err() {
            return;
        }
        // a lost decoder gives nothing from here on; the player puts silence in its place
        while let Ok(Reply::Sound) = self.channel.receive(ANSWER_MS, out) {}
    }
}

impl DecodeSound for RemoteSound {
    fn rate(&self) -> u32 {
        self.rate
    }

    fn preroll(&self) -> u32 {
        PREROLL
    }

    fn flush(&mut self) {
        self.ask(ToDecoder::Flush, &mut Vec::new());
    }

    fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) {
        self.ask(ToDecoder::Packet { time: 0, data: packet }, out);
    }
}
