//! AF_UNIX sockets and pipes: how the processes of a browser talk.

use super::sync::spawn;
use crate::measure::{self, Config, Report};
use crate::sys::{self, call, nr, read, write, Fd, Result};
use std::thread;

const MESSAGE: usize = 64;
const BLOCK: usize = 64 << 10;
const PER_SAMPLE: usize = 16; // blocks of one throughput sample: 1 MB

fn read_all(fd: u64, buf: &mut [u8]) -> Result<()> {
    let mut done = 0;
    while done < buf.len() {
        match read(fd, &mut buf[done..])? {
            0 => return Err(32 /* EPIPE */),
            n => done += n,
        }
    }
    Ok(())
}

fn write_all(fd: u64, buf: &[u8]) -> Result<()> {
    let mut done = 0;
    while done < buf.len() {
        done += write(fd, &buf[done..])?;
    }
    Ok(())
}

/// One thread: a message into one end and out of the other, without any wake-up.
fn roundtrip(config: &Config, kind: u64) -> Result<Report> {
    let (a, b) = sys::socketpair(kind)?;
    let mut buf = [0u8; MESSAGE];
    measure::each(config, 100, || {
        write_all(a.0, &buf)?;
        read_all(b.0, &mut buf)
    })
}

pub fn unix_roundtrip(config: &Config) -> Result<Report> {
    roundtrip(config, sys::SOCK_STREAM)
}

pub fn seqpacket_roundtrip(config: &Config) -> Result<Report> {
    roundtrip(config, sys::SOCK_SEQPACKET)
}

/// A message to another thread and its answer. `out` and `back` are (reader, writer) of each direction.
/// A first byte of 1 ends the other thread.
fn pingpong(config: &Config, out: (u64, u64), back: (u64, u64)) -> Result<Report> {
    let mut buf = [0u8; MESSAGE];
    thread::scope(|scope| {
        spawn(scope, || {
            let mut buf = [0u8; MESSAGE];
            while read_all(out.0, &mut buf).is_ok() && buf[0] == 0 && write_all(back.1, &buf).is_ok() {}
        })?;
        let report = measure::latency(config, || {
            write_all(out.1, &buf)?;
            read_all(back.0, &mut buf)
        });
        let mut stop = [0u8; MESSAGE];
        stop[0] = 1;
        write_all(out.1, &stop)?;
        report
    })
}

pub fn unix_pingpong(config: &Config) -> Result<Report> {
    let (a, b) = sys::socketpair(sys::SOCK_STREAM)?;
    pingpong(config, (b.0, a.0), (a.0, b.0))
}

pub fn pipe_pingpong(config: &Config) -> Result<Report> {
    let (out, back) = (sys::pipe()?, sys::pipe()?);
    pingpong(config, (out.0 .0, out.1 .0), (back.0 .0, back.1 .0))
}

/// MB/s from one thread to another in blocks of 64 KB.
fn stream(config: &Config, reader: Fd, writer: Fd) -> Result<Report> {
    let total = measure::rounds(config) * PER_SAMPLE;
    let mut buf = vec![0u8; BLOCK];
    thread::scope(|scope| {
        // the writer owns its end: should it fail, the reader sees the end of the data instead of waiting
        spawn(scope, move || {
            let writer = writer; // the descriptor itself, not a copy of its number
            let block = vec![0u8; BLOCK];
            for _ in 0..total {
                if write_all(writer.0, &block).is_err() {
                    break;
                }
            }
        })?;
        let report = measure::throughput(config, BLOCK * PER_SAMPLE, || {
            (0..PER_SAMPLE).try_for_each(|_| read_all(reader.0, &mut buf))
        });
        drop(reader); // a writer that still sends, after an error, gets EPIPE and ends
        report
    })
}

pub fn unix_stream(config: &Config) -> Result<Report> {
    let (a, b) = sys::socketpair(sys::SOCK_STREAM)?;
    stream(config, b, a)
}

pub fn pipe_stream(config: &Config) -> Result<Report> {
    let (reader, writer) = sys::pipe()?;
    stream(config, reader, writer)
}

#[repr(C)]
#[allow(dead_code)] // read by the kernel
struct Iovec {
    base: *mut u8,
    len: usize,
}

#[repr(C)]
#[allow(dead_code)] // read by the kernel
struct Message {
    name: u64,
    name_len: u64,
    iov: *mut Iovec,
    iov_len: usize,
    control: *mut Control,
    control_len: usize,
    flags: u64,
}

/// A control message with one descriptor (SCM_RIGHTS).
#[repr(C)]
#[allow(dead_code)] // read by the kernel
struct Control {
    len: u64,
    level: i32,
    kind: i32,
    fd: i32,
    pad: i32,
}

/// Send a descriptor, receive it, close the copy.
pub fn pass_fd(config: &Config) -> Result<Report> {
    let (a, b) = sys::socketpair(sys::SOCK_STREAM)?;
    let passed = sys::eventfd()?;
    measure::each(config, 100, || {
        let mut byte = 0u8;
        let mut iov = Iovec { base: &mut byte, len: 1 };
        let mut control = Control { len: 20, level: 1, kind: 1, fd: passed.0 as i32, pad: 0 };
        let message = Message { name: 0, name_len: 0, iov: &mut iov, iov_len: 1, control: &mut control,
                                control_len: std::mem::size_of::<Control>(), flags: 0 };
        // SAFETY: the message and everything it points to live across both calls.
        unsafe { call(nr::SENDMSG, [a.0, &message as *const Message as u64, 0]) }?;
        control = Control { len: 0, level: 0, kind: 0, fd: -1, pad: 0 };
        let mut answer = Message { name: 0, name_len: 0, iov: &mut iov, iov_len: 1, control: &mut control,
                                   control_len: std::mem::size_of::<Control>(), flags: 0 };
        // SAFETY: as above; the kernel writes into answer, iov, byte and control.
        unsafe { call(nr::RECVMSG, [b.0, &mut answer as *mut Message as u64, 0]) }?;
        // SAFETY: written by the kernel.
        let got = unsafe { std::ptr::read_volatile(&control.fd) };
        if got < 0 {
            return Err(5 /* EIO: nothing arrived */);
        }
        drop(Fd(got as u64));
        Ok(())
    })
}
