//! gzip, gunzip and zcat: one stream, or one file to another beside it.

use super::args::Gzip;
use super::Tool;
use crate::arcfs::{self, Fd, Input};
use crate::arcpath;
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec;
use archive::{Error, GzipReader, GzipWriter, Kind, Source, CHUNK};

pub(super) fn run(tool: &mut Tool, args: Gzip) {
    if args.files.is_empty() {
        if let Err(e) = pump(args.decompress, Input::stdin(), &mut Fd::stdout(), u64::MAX) {
            tool.error("stdin", &e);
        }
        return;
    }
    for file in &args.files {
        if file == "-" {
            if let Err(e) = pump(args.decompress, Input::stdin(), &mut Fd::stdout(), u64::MAX) {
                tool.error("stdin", &e);
            }
        } else {
            one(tool, &args, file);
        }
    }
}

/// Compresses or unpacks all of `input` into `out`, writing at most `room` bytes of unpacked data.
fn pump(decompress: bool, mut input: Input, out: &mut Fd, room: u64) -> Result<(), Error> {
    let mut buf = vec![0; CHUNK];
    if decompress {
        let mut reader = GzipReader::new(Box::new(input));
        let mut written = 0u64;
        loop {
            let n = reader.read(&mut buf)?;
            if n == 0 {
                return Ok(());
            }
            written += n as u64;
            if written > room {
                return Err(Error::NoSpace);
            }
            out.write_all(&buf[..n])?;
        }
    }
    let mut writer = GzipWriter::new(0);
    let mut pos = 0;
    loop {
        let n = input.read_at(pos, &mut buf)?;
        if n == 0 {
            return writer.finish(out);
        }
        pos += n as u64;
        writer.write(&buf[..n], out)?;
    }
}

fn one(tool: &mut Tool, args: &Gzip, file: &str) {
    let path = tool.absolute(file);
    let info = match arcfs::stat(&path) {
        Ok(Some(info)) => info,
        Ok(None) => return tool.fail(file, "No such file or directory"),
        Err(e) => return tool.error(file, &e),
    };
    // packing what a link leads to and then removing the link would lose the link and copy a file from elsewhere
    if info.kind == Kind::Link && !args.to_stdout {
        return tool.fail(file, "is a symbolic link");
    }
    if info.kind == Kind::Dir {
        return tool.fail(file, "is a directory");
    }
    let input = match Input::file(&path) {
        Ok(input) => input,
        Err(e) => return tool.error(file, &e),
    };
    if args.to_stdout {
        if let Err(e) = pump(args.decompress, input, &mut Fd::stdout(), u64::MAX) {
            tool.error(file, &e);
        }
        return;
    }
    let out = if args.decompress {
        match arcpath::gunzipped_name(&path) {
            Some(out) => out,
            None => return tool.fail(file, "unknown suffix, not .gz or .tgz"),
        }
    } else if arcpath::is_gzip_name(&path) && !args.force {
        return tool.fail(file, "has a .gz suffix already");
    } else {
        String::from(&path) + ".gz"
    };
    match arcfs::stat(&out) {
        Ok(None) => {}
        Ok(Some(there)) if args.force && there.kind != Kind::Dir => {}
        Ok(Some(_)) => return tool.fail(&out, "exists already (use -f to replace it)"),
        Err(e) => return tool.error(&out, &e),
    }
    let room = arcfs::room();
    let done = tool.replace(&out, |_, mut sink, temp| {
        pump(args.decompress, input, &mut sink, room).map_err(Some)?;
        if info.executable {
            arcfs::set_executable(temp).map_err(Some)?;
        }
        Ok(())
    });
    if done && !args.keep {
        if let Err(e) = meokit::fs::remove(&path) {
            tool.error(file, &Error::Io(e.0));
        }
    }
}
