//! tar: create, extract and list.

use super::args::{Tar, TarMode};
use super::{zip, Tool};
use crate::arcfs::{self, Fd, Input};
use crate::arcpath;
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use archive::{Error, Format, Kind, Reader};

pub(super) fn run(tool: &mut Tool, args: Tar) {
    match args.mode {
        TarMode::Create => create(tool, args),
        TarMode::Extract => extract(tool, args),
        TarMode::List => list(tool, args),
    }
}

fn create(tool: &mut Tool, args: Tar) {
    let base = tool.absolute(args.dir.as_deref().unwrap_or("."));
    let sources = tool.sources(&base, &args.names);
    if sources.is_empty() {
        return;
    }
    let format = if args.gzip { Format::TarGz } else { Format::Tar };
    // names go to the error stream when the archive goes to the output
    let mut names = if args.file.is_none() { Fd::stderr() } else { Fd::stdout() };
    let verbose = args.verbose;
    let added = move |name: &str| {
        if verbose {
            let _ = names.write_all(format!("{name}\n").as_bytes());
        }
    };
    match args.file {
        None => drop(tool.compress(format, &sources, Fd::stdout(), vec![], "stdout", added)),
        Some(file) => {
            let path = tool.absolute(&file);
            tool.replace(&path, |tool, sink, temp| {
                let excluded = vec![String::from(temp), path.clone()];
                tool.compress(format, &sources, sink, excluded, &file, added)
            });
        }
    }
}

/// The archive named by `-f`, or the standard input, with the name it is reported by.
fn open(tool: &mut Tool, file: Option<&str>) -> Option<(Reader<'static>, String)> {
    let label = String::from(file.unwrap_or("stdin"));
    let reader = match file {
        None => Ok(Input::stdin()),
        Some(file) => Input::file(&tool.absolute(file)),
    }
    .and_then(|input| Reader::open(Box::new(input), arcpath::name_of(&label)));
    match reader {
        Ok(reader) => Some((reader, label)),
        Err(e) => {
            tool.error(&label, &e);
            None
        }
    }
}

/// A pipe is read to its end, so that the program writing it is not cut off.
fn drain() {
    let mut buf = vec![0; archive::CHUNK];
    while Fd::stdin().read(&mut buf).is_ok_and(|n| n > 0) {}
}

fn extract(tool: &mut Tool, args: Tar) {
    let Some((reader, label)) = open(tool, args.file.as_deref()) else { return };
    let dir = arcfs::real_folder(&tool.absolute(args.dir.as_deref().unwrap_or(".")));
    match arcfs::stat(&dir) {
        Ok(Some(info)) if info.kind == Kind::Dir => {}
        Ok(_) => return tool.fail(&dir, "Not a directory"),
        Err(e) => return tool.error(&dir, &e),
    }
    let verbose = args.verbose;
    let done = zip::extract_into(tool, reader, &dir, &label, true, |name| {
        if verbose {
            let _ = Fd::stdout().write_all(format!("{name}\n").as_bytes());
        }
    });
    if done && args.file.is_none() {
        drain();
    }
}

fn list(tool: &mut Tool, args: Tar) {
    let Some((mut reader, label)) = open(tool, args.file.as_deref()) else { return };
    let listed: Result<(), Error> = loop {
        let entry = match reader.next_entry() {
            Ok(Some(entry)) => entry,
            Ok(None) => break Ok(()),
            Err(e) => break Err(e),
        };
        let line = if args.verbose {
            let kind = match entry.kind {
                Kind::File => '-',
                Kind::Dir => 'd',
                Kind::Link => 'l',
                Kind::Other => '?',
            };
            let size = entry.size.map_or(String::from("-"), |s| format!("{s}"));
            format!("{kind}{} {size:>10} {}\n", if entry.executable { 'x' } else { ' ' }, entry.name)
        } else {
            format!("{}\n", entry.name)
        };
        if let Err(e) = Fd::stdout().write_all(line.as_bytes()) {
            break Err(e);
        }
    };
    match listed {
        Err(e) => tool.error(&label, &e),
        Ok(()) if args.file.is_none() => drain(),
        Ok(()) => {}
    }
}
