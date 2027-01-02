//! `video-decoder`: the decoder of the codec add-on (docs/apps/video.md, "The codec add-on"). One process per stream,
//! started by the front part of Video with the rights mask of a helper:
//!
//!     video-decoder CODEC          1 H.264, 2 H.265, 3 AAC
//!     video-decoder check          try what it must not be able to do after `secure`; the exit status says what worked
//!
//! Standard input and output are the pipes to the player (`video_core::codec`), descriptor 3 the picture memory (for
//! pictures only). FFmpeg's libraries are loaded by the dynamic loader before `main`; here the order is: check their
//! version, give up every right that is left (`secure`), say `Ready`, and only then read a byte of the film.
#![no_std]

extern crate alloc;

use alloc::vec::Vec;
use core::alloc::{GlobalAlloc, Layout as Memory};
use core::ffi::{c_char, c_int, c_long, c_void, CStr};
use video_core::codec::{
    aac_rate, header, CodecError, CodecId, FromDecoder, Layout, PictureInfo, Stream, ToDecoder, HEIGHT_MAX, MEMORY_BYTES,
    SLOTS, SLOT_BYTES, SOUND_FRAMES_MAX, WIDTH_MAX,
};

/// Threads of FFmpeg. A restricted program may not make any yet (docs/security/sandbox-design.md, "Threads").
const THREADS: c_int = 1;

/// The descriptors the front part hands over.
const INPUT: c_int = 0;
const OUTPUT: c_int = 1;
const PICTURES: c_int = 3;

extern "C" {
    fn malloc(size: usize) -> *mut c_void;
    fn free(pointer: *mut c_void);
    fn aligned_alloc(align: usize, size: usize) -> *mut c_void;
    fn abort() -> !;
    fn read(fd: c_int, to: *mut u8, len: usize) -> isize;
    fn write(fd: c_int, from: *const u8, len: usize) -> isize;
    fn close(fd: c_int) -> c_int;
    fn mmap(at: *mut c_void, len: usize, prot: c_int, flags: c_int, fd: c_int, offset: c_long) -> *mut c_void;
    fn syscall(number: c_long, ...) -> c_long;
    fn __errno_location() -> *mut c_int;

    // src/ff.h
    fn ff_check_version() -> c_int;
    fn ff_open(codec: c_int, config: *const u8, len: c_int, threads: c_int, max_pixels: i64, rate: *mut c_int) -> c_int;
    fn ff_send(data: *const u8, len: c_int, time: i64) -> c_int;
    fn ff_receive(out: *mut Output) -> c_int;
    fn ff_flush();
}

/// `struct ff_output` of src/ff.h.
#[repr(C)]
struct Output {
    time: i64,
    width: i32,
    height: i32,
    bits: i32,
    matrix: i32,
    full_range: i32,
    plane: [*const u8; 3],
    stride: [i32; 3],
    rate: i32,
    frames: i32,
    samples: *const i16,
}

struct Allocator;

// SAFETY: glibc's allocator; blocks of a larger alignment come from aligned_alloc, and free() takes both
unsafe impl GlobalAlloc for Allocator {
    unsafe fn alloc(&self, layout: Memory) -> *mut u8 {
        if layout.align() <= 16 {
            malloc(layout.size()).cast()
        } else {
            aligned_alloc(layout.align(), layout.size().next_multiple_of(layout.align())).cast()
        }
    }

    unsafe fn dealloc(&self, pointer: *mut u8, _: Memory) {
        free(pointer.cast());
    }
}

#[global_allocator]
static ALLOCATOR: Allocator = Allocator;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    // SAFETY: ends the process
    unsafe { abort() }
}

// Named by the precompiled `core`; with panic=abort nothing calls it.
#[no_mangle]
extern "C" fn rust_eh_personality() {}

/// The player is gone or has sent nonsense: there is nothing left to do.
struct Over;

struct Pipe {
    stream: Stream,
    chunk: Vec<u8>,
}

impl Pipe {
    /// Read once from the player.
    fn fill(&mut self) -> Result<(), Over> {
        // SAFETY: the buffer and its length
        let n = unsafe { read(INPUT, self.chunk.as_mut_ptr(), self.chunk.len()) };
        if n <= 0 {
            return Err(Over);
        }
        self.stream.add(&self.chunk[..n as usize]);
        Ok(())
    }

    fn put(&mut self, mut bytes: &[u8]) -> Result<(), Over> {
        while !bytes.is_empty() {
            // SAFETY: the buffer and its length
            let n = unsafe { write(OUTPUT, bytes.as_ptr(), bytes.len()) };
            if n <= 0 {
                return Err(Over);
            }
            bytes = &bytes[n as usize..];
        }
        Ok(())
    }

    fn send(&mut self, message: FromDecoder) -> Result<(), Over> {
        let bytes = message.encode().ok_or(Over)?;
        self.put(&bytes)
    }
}

/// The picture memory and which of its slots the player has not given back.
struct Pictures {
    memory: *mut u8,
    busy: [bool; SLOTS as usize],
}

/// The last step before the film's data is read: map the picture memory and close its descriptor, then give up the
/// rights (docs/packages/codecs.md, "Video decoder"). `None` when either fails.
fn secure(pictures: bool) -> Option<*mut u8> {
    const C3_SBX_RESTRICT: c_long = 0x105B;
    const PLAYER: c_long = 2;
    const PROT_READ_WRITE: c_int = 3;
    const MAP_SHARED: c_int = 1;
    const FCNTL: c_long = 72;
    const F_GET_SEALS: c_long = 1034;
    const SEAL_SHRINK: c_long = 2;
    let mut memory = core::ptr::null_mut();
    if pictures {
        // SAFETY: numbers only. A file that could shrink would end this process at the first write past its end
        let seals = unsafe { syscall(FCNTL, c_long::from(PICTURES), F_GET_SEALS) };
        if seals < 0 || seals & SEAL_SHRINK == 0 {
            return None;
        }
        // SAFETY: a new mapping of the memory that was handed in, at an address of the system's choice
        let at = unsafe { mmap(core::ptr::null_mut(), MEMORY_BYTES, PROT_READ_WRITE, MAP_SHARED, PICTURES, 0) };
        if at as isize == -1 {
            return None;
        }
        // SAFETY: the mapping keeps the memory; a player may hold no descriptor of it
        unsafe { close(PICTURES) };
        memory = at.cast();
    }
    // SAFETY: a call of the system with numbers only
    (unsafe { syscall(C3_SBX_RESTRICT, PLAYER) } == 0).then_some(memory)
}

/// One bit for each call that the restriction did not stop: opening a path, a socket, a new process, a new pipe,
/// running a program, more executable memory.
fn escape_attempts() -> c_int {
    const EPERM: c_int = 1;
    const EACCES: c_int = 13;
    let attempts: [[c_long; 7]; 6] = [
        // openat(AT_FDCWD, "/etc/passwd", O_RDONLY)
        [257, -100, c"/etc/passwd".as_ptr() as c_long, 0, 0, 0, 0],
        // socket(AF_UNIX, SOCK_STREAM, 0)
        [41, 1, 1, 0, 0, 0, 0],
        // clone(SIGCHLD)
        [56, 17, 0, 0, 0, 0, 0],
        // pipe2(NULL, 0)
        [293, 0, 0, 0, 0, 0, 0],
        // execve(NULL)
        [59, 0, 0, 0, 0, 0, 0],
        // mmap(0, 4096, read and execute, private and anonymous)
        [9, 0, 4096, 5, 0x22, -1, 0],
    ];
    let mut worked = 0;
    for (bit, a) in attempts.iter().enumerate() {
        // SAFETY: none of these hands the kernel an address to write to; errno is read right after
        let refused = unsafe {
            syscall(a[0], a[1], a[2], a[3], a[4], a[5], a[6]) == -1 && matches!(*__errno_location(), EPERM | EACCES)
        };
        worked |= c_int::from(!refused) << bit;
    }
    worked
}

fn error(code: c_int) -> CodecError {
    match -code {
        2 => CodecError::TooLarge,
        3 => CodecError::NoMemory,
        4 => CodecError::Unsupported,
        5 => CodecError::Version,
        _ => CodecError::Damaged,
    }
}

/// Why a request did not end with `Done`.
enum Stop {
    Over,
    Failed(CodecError),
}

impl From<Over> for Stop {
    fn from(_: Over) -> Stop {
        Stop::Over
    }
}

struct Decoder {
    codec: CodecId,
    pipe: Pipe,
    pictures: Pictures,
}

impl Decoder {
    /// A slot the player is done with, waiting for it to give one back if it has to.
    fn free_slot(&mut self) -> Result<u8, Over> {
        loop {
            if let Some(slot) = self.pictures.busy.iter().position(|&busy| !busy) {
                return Ok(slot as u8);
            }
            match self.pipe.stream.next_to_decoder().map_err(|_| Over)? {
                Some(ToDecoder::Release(slot)) => self.pictures.busy[usize::from(slot)] = false,
                // nothing else is sent while a request is being answered
                Some(_) => return Err(Over),
                None => self.pipe.fill()?,
            }
        }
    }

    fn picture(&mut self, out: &Output) -> Result<(), Stop> {
        let (width, height) = (out.width as u32, out.height as u32);
        let layout = Layout::new(width, height, out.bits as u8).ok_or(Stop::Failed(CodecError::TooLarge))?;
        let slot = self.free_slot()?;
        // SAFETY: a slot lies wholly in the mapping, and `layout` is never longer than a slot
        let mut at = unsafe { self.pictures.memory.add(usize::from(slot) * SLOT_BYTES) };
        let widths = [layout.width, layout.chroma_width, layout.chroma_width];
        let heights = [layout.height, layout.chroma_height, layout.chroma_height];
        for plane in 0..3 {
            let row = widths[plane] * layout.bytes;
            if (out.stride[plane] as usize) < row {
                return Err(Stop::Failed(CodecError::Unsupported));
            }
            for y in 0..heights[plane] {
                // SAFETY: FFmpeg's plane has `heights` rows of `stride` bytes; the target is inside the slot
                unsafe {
                    core::ptr::copy_nonoverlapping(out.plane[plane].add(y * out.stride[plane] as usize), at, row);
                    at = at.add(row);
                }
            }
        }
        self.pictures.busy[usize::from(slot)] = true;
        self.pipe.send(FromDecoder::Picture(PictureInfo {
            time: out.time,
            slot,
            width: width as u16,
            height: height as u16,
            bits: out.bits as u8,
            matrix: out.matrix as u8,
            full_range: out.full_range != 0,
        }))?;
        Ok(())
    }

    fn sound(&mut self, out: &Output) -> Result<(), Stop> {
        let rate = out.rate as u32;
        // SAFETY: the glue's buffer holds `frames` pairs of samples; the bytes of i16 are read as they lie
        let mut samples = unsafe { core::slice::from_raw_parts(out.samples.cast::<u8>(), out.frames as usize * 4) };
        while !samples.is_empty() {
            let (now, rest) = samples.split_at(samples.len().min(SOUND_FRAMES_MAX * 4));
            self.pipe.put(&header(4, 4 + now.len()))?;
            self.pipe.put(&rate.to_le_bytes())?;
            self.pipe.put(now)?;
            samples = rest;
        }
        Ok(())
    }

    /// Send everything FFmpeg has finished.
    fn drain(&mut self) -> Result<(), Stop> {
        loop {
            // SAFETY: all zero is a valid `Output` (numbers and null pointers)
            let mut out: Output = unsafe { core::mem::zeroed() };
            // SAFETY: `out` is the structure of src/ff.h
            match unsafe { ff_receive(&mut out) } {
                0 => return Ok(()),
                1 if self.codec.is_picture() => self.picture(&out)?,
                1 => self.sound(&out)?,
                e => return Err(Stop::Failed(error(e))),
            }
        }
    }

    fn packet(&mut self, data: Option<&[u8]>, time: i64) -> Result<(), Stop> {
        let (pointer, len) = data.map_or((core::ptr::null(), 0), |d| (d.as_ptr(), d.len() as c_int));
        for _ in 0..2 {
            // SAFETY: the packet's bytes and their number, or null to drain
            let sent = unsafe { ff_send(pointer, len, time) };
            if sent < 0 {
                return Err(Stop::Failed(error(sent)));
            }
            self.drain()?;
            if sent == 0 {
                return Ok(());
            }
        }
        Err(Stop::Failed(CodecError::Damaged))
    }

    fn open(&mut self, config: &[u8]) -> Result<(), Stop> {
        let mut rate = 0;
        let pixels = i64::from(WIDTH_MAX) * i64::from(HEIGHT_MAX);
        // SAFETY: the bytes and their number, and a place for the rate
        let e = unsafe {
            ff_open(self.codec as c_int, config.as_ptr(), config.len() as c_int, THREADS, pixels, &mut rate)
        };
        if e < 0 {
            return Err(Stop::Failed(error(e)));
        }
        let mut rate = rate as u32;
        if rate == 0 && !self.codec.is_picture() {
            rate = aac_rate(config).ok_or(Stop::Failed(CodecError::Unsupported))?;
        }
        self.pipe.send(FromDecoder::Opened { rate })?;
        Ok(())
    }

    fn serve(&mut self) -> Result<(), Over> {
        // the request is copied out of the stream, which is read again while it is answered
        let mut held = Vec::new();
        loop {
            let request = loop {
                match self.pipe.stream.next_to_decoder().map_err(|_| Over)? {
                    Some(ToDecoder::Release(slot)) => self.pictures.busy[usize::from(slot)] = false,
                    Some(ToDecoder::Config(config)) => {
                        held.clear();
                        held.try_reserve(config.len()).map_err(|_| Over)?;
                        held.extend_from_slice(config);
                        break ToDecoder::Config(&[]);
                    }
                    Some(ToDecoder::Packet { time, data }) => {
                        held.clear();
                        held.try_reserve(data.len()).map_err(|_| Over)?;
                        held.extend_from_slice(data);
                        break ToDecoder::Packet { time, data: &[] };
                    }
                    Some(ToDecoder::Flush) => break ToDecoder::Flush,
                    Some(ToDecoder::End) => break ToDecoder::End,
                    None => self.pipe.fill()?,
                }
            };
            let answer = match request {
                ToDecoder::Config(_) => self.open(&held),
                ToDecoder::Packet { time, .. } => self.packet(Some(&held), time),
                ToDecoder::End => self.packet(None, 0),
                ToDecoder::Flush => {
                    // SAFETY: forgets what the codec holds
                    unsafe { ff_flush() };
                    Ok(())
                }
                ToDecoder::Release(_) => Ok(()),
            };
            match answer {
                Ok(()) => self.pipe.send(FromDecoder::Done)?,
                Err(Stop::Failed(e)) => self.pipe.send(FromDecoder::Failed(e))?,
                Err(Stop::Over) => return Err(Over),
            }
        }
    }
}

/// # Safety
/// Called by the C library with the arguments of the program.
#[no_mangle]
pub unsafe extern "C" fn main(argc: c_int, argv: *const *const c_char) -> c_int {
    if argc != 2 {
        return 2;
    }
    // SAFETY: there are `argc` strings, each ending in a zero
    let number = unsafe { CStr::from_ptr(*argv.add(1)) }.to_bytes();
    if number == b"check" {
        return match secure(true) {
            Some(_) => escape_attempts(),
            None => 64,
        };
    }
    let codec = match number {
        [digit @ b'1'..=b'3'] => CodecId::from_number(u32::from(digit - b'0')),
        _ => None,
    };
    let Some(codec) = codec else { return 2 };
    let mut chunk = Vec::new();
    chunk.resize(64 << 10, 0);
    let mut pipe = Pipe { stream: Stream::default(), chunk };
    // SAFETY: asks the loaded libraries for their versions
    if unsafe { ff_check_version() } != 0 {
        let _ = pipe.send(FromDecoder::Failed(CodecError::Version));
        return 1;
    }
    let Some(memory) = secure(codec.is_picture()) else {
        let _ = pipe.send(FromDecoder::Failed(CodecError::NotRestricted));
        return 1;
    };
    let mut decoder = Decoder { codec, pipe, pictures: Pictures { memory, busy: [false; SLOTS as usize] } };
    if decoder.pipe.send(FromDecoder::Ready).is_ok() {
        let _ = decoder.serve();
    }
    0
}
