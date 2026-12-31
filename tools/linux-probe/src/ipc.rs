//! Local IPC as `std` does it: a socket pair, between threads of one program.

use std::io::{ErrorKind, Read, Write};
use std::net::Shutdown;
use std::os::unix::net::UnixStream;
use std::thread;

/// A socket pair carries data between two threads, ends and does not block when told not to.
pub fn socket_pair() -> std::io::Result<bool> {
    let (mut near, mut far) = UnixStream::pair()?;
    far.set_nonblocking(true)?;
    let mut byte = [0u8; 1];
    let would_block = far.read(&mut byte).is_err_and(|e| e.kind() == ErrorKind::WouldBlock);
    far.set_nonblocking(false)?;
    let echo = thread::spawn(move || -> std::io::Result<()> {
        let mut block = [0u8; 4096];
        loop {
            match far.read(&mut block)? {
                0 => return Ok(()),
                n => far.write_all(&block[..n])?,
            }
        }
    });
    let mut reader = near.try_clone()?;
    let sent: Vec<u8> = (0..300_000u32).map(|i| (i % 251) as u8).collect();
    let expect = sent.len();
    let back = thread::spawn(move || -> std::io::Result<Vec<u8>> {
        let mut got = vec![0; expect];
        reader.read_exact(&mut got)?;
        Ok(got)
    });
    near.write_all(&sent)?;
    let got = back.join().map_err(|_| ErrorKind::Other)??;
    near.shutdown(Shutdown::Write)?;
    echo.join().map_err(|_| ErrorKind::Other)??;
    Ok(would_block && got == sent && near.read(&mut byte)? == 0)
}
